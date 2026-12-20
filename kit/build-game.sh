#!/usr/bin/env bash
# build-game.sh — de tu disco a un port de PortMaster para la RG35XX H.
#
# Pocket Native GC/Wii — GPL-3.0-or-later.
#
# Uso (en WSL/Linux, en la raíz del repo):
#   kit/build-game.sh <juego.iso | carpeta extraída> [--wii] [--scale 0.75] [--name "Nombre"]
#                     [--dolphin-map archivo.map] [-j N] [--solo-runtime]
#                     [--pgo-generar | --pgo-usar]
#
# --pgo-generar: binario con contadores (más lento). Juega con él un rato, sal
#   con Select + Start y copia data/<ID>/perfil/*.gcda de la consola a
#   pgo/<ID>/ en este repo.
# --pgo-usar: compila con ese perfil (pgo/<ID>/). Las dos recompilan todo.
#
# --solo-runtime: no vuelve a buscar ganchos ni a generar C; reutiliza work/<ID>
#   y solo recompila el runtime y enlaza (para actualizar Pocket Native sin
#   rehacer el juego: el C generado no cambia, ninja no lo vuelve a compilar).
#
# GameCube: DOL -> DolRecomp -> Docker ARM64 -> PortMaster.
# Wii, además:
#   - busca en tu DOL las funciones del SDK que el runtime hace él mismo
#     (OSLink, KPADReadEx...) con las firmas de Dolphin; para Skyward
#     Sword también con los símbolos de la versión de EE. UU. (zeldaret/ss)
#   - extrae los RELs (rels.arc), los recompila en una dirección fija a
#     menos de 32 MiB del DOL (alcance de un bl) y guarda
#     sus imágenes reubicadas en rels.bin
# Ningún archivo del juego entra al repositorio ni al port: el binario, rels.bin
# y hooks.conf salen de TU disco y se quedan en tu PC y tu consola.
set -euo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
src="${1:?falta el juego (ISO de GameCube o carpeta extraída)}"; shift
wii=0; scale=1.0; name=""; jobs="$(nproc)"; dmap=""; runtime_only=0; pgo=""
while [ $# -gt 0 ]; do
    case "$1" in
        --wii) wii=1 ;;
        --scale) scale="$2"; shift ;;
        --name) name="$2"; shift ;;
        --dolphin-map) dmap="$(realpath "$2")"; shift ;;
        -j) jobs="$2"; shift ;;
        --solo-runtime) runtime_only=1 ;;
        --pgo-generar) pgo=generar ;;
        --pgo-usar) pgo=usar ;;
        *) echo "opción desconocida: $1"; exit 1 ;;
    esac
    shift
done
dolrecomp="$here/third_party/DolRecomp/build/dolrecomp"
[ -x "$dolrecomp" ] || "$here/kit/fetch-deps.sh"
py="python3 -I $here/kit/pnwii.py"

# huella de contenido: decide si hay que regenerar algo. Antes se usaba la
# fecha de los archivos, y como sigscan reescribe hooks.txt en cada pasada,
# el DOL se recompilaba siempre; y los RELs nunca, aunque cambiara el disco.
fp() {
    for x in "$@"; do
        if [ -d "$x" ]; then (cd "$x" && find . -type f -print0 | LC_ALL=C sort -z | xargs -0 -r sha256sum)
        elif [ -f "$x" ]; then sha256sum < "$x"
        else printf '%s\n' "$x"; fi
    done | sha256sum | cut -c1-64
}
# copia solo los archivos cuyo contenido cambió: los iguales conservan su
# fecha y ninja no vuelve a compilar (bajo qemu son horas)
sync_tree() {
    local new="$1" old="$2"
    mkdir -p "$old"
    if command -v rsync >/dev/null; then
        rsync -rc --delete "$new"/ "$old"/
    else
        (cd "$new" && find . -type f) | while read -r f; do
            cmp -s "$new/$f" "$old/$f" || { mkdir -p "$(dirname "$old/$f")"; cp "$new/$f" "$old/$f"; }
        done
        (cd "$old" && find . -type f) | while read -r f; do [ -e "$new/$f" ] || rm -f "$old/$f"; done
    fi
    rm -rf "$new"
}
# Primer resultado de find SIN tuberías: con pipefail, `find | head -1` puede
# morir por SIGPIPE cuando hay cientos de resultados (636 RELs de SOUP01).
first() { find "$@" -print -quit; }

# TODOS los encabezados generados tienen que llevar la CPU pedida (Broadway en
# Wii). Escribe en stdout cuántos revisó.
check_cpu() {
    local want; want="DOLRECOMP_CPU_$(echo "$cpu" | tr a-z A-Z) 1"
    local n=0 bad=0 h
    while IFS= read -r -d '' h; do
        n=$((n + 1))
        grep -q "$want" "$h" || { echo "error: $h no dice $want" >&2; bad=1; }
    done < <(find "$1" -name generated.h -print0)
    [ $n -gt 0 ] || { echo "error: DolRecomp no generó ningún generated.h en $1" >&2; exit 1; }
    [ $bad = 0 ] || exit 1
    echo $n
}
sha_of() { [ -f "$1" ] && sha256sum < "$1" | cut -c1-64 || echo none; }
manifest_get() { sed -n "s/^$1=//p" "$gen/manifest.txt" 2>/dev/null; }
kitfp="$(fp "$dolrecomp" "$here/patches/dolrecomp" "$here/kit/pnwii.py" "$here/kit/build-game.sh")"

work="$here/work"
mkdir -p "$work"

# ---- 1. main.dol ----
if [ -f "$src" ]; then
    id="$(head -c 6 "$src")"
    disc="$work/$id/disc"
    # identidad de la imagen (tamaño, fecha y huella del principio y el final):
    # otra ISO con el mismo ID no reutiliza la extracción vieja
    img="$(stat -c '%s %Y' "$src") $(head -c 1048576 "$src" | sha256sum | cut -c1-16) $(tail -c 1048576 "$src" | sha256sum | cut -c1-16)"
    if [ ! -f "$disc/sys/main.dol" ] || [ "$(cat "$work/$id/disc.manifest" 2>/dev/null)" != "$img" ]; then
        echo ">> extrayendo $src"
        rm -rf "$disc"
        "$dolrecomp" extract "$src" "$disc"
        echo "$img" > "$work/$id/disc.manifest"
    fi
else
    disc="$src"
    [ -f "$disc/sys/boot.bin" ] || disc="$src/DATA"
    id="$(head -c 6 "$disc/sys/boot.bin")"
    # número mágico de Wii en 0x18 (od viene con coreutils; xxd no siempre está)
    [ "$(od -An -tx1 -j24 -N4 "$disc/sys/boot.bin" | tr -d ' \n')" = "5d1c9ea3" ] && wii=1
fi
name="${name:-$id}"
[ -f "$here/titles/$id/name.txt" ] && [ "$name" = "$id" ] && name="$(tr -d '\r' < "$here/titles/$id/name.txt")"
echo ">> juego $id ($([ $wii = 1 ] && echo Wii || echo GameCube))"
gen="$work/$id/recomp"
mkdir -p "$gen"

# ---- 2. Wii: funciones del SDK que hace el runtime ----
hooks_txt=""
if [ $runtime_only = 1 ]; then
    [ -d "$gen/dol" ] || { echo "error: --solo-runtime necesita una compilación previa en $gen"; exit 1; }
    # el C generado tiene que venir de ESTE main.dol
    if [ -f "$gen/source.dol.sha256" ]; then
        [ "$(sha256sum < "$disc/sys/main.dol" | cut -c1-64)" = "$(cat "$gen/source.dol.sha256")" ] || {
            echo "error: el main.dol cambió desde la última compilación; compila sin --solo-runtime"; exit 1; }
    else
        echo "   (compilación anterior a 0.2.5: no se puede comprobar que el main.dol sea el mismo)"
    fi
    echo ">> solo runtime: se reutiliza el C generado en $gen"
elif [ $wii = 1 ]; then
    db="$here/third_party/totaldb.dsy"
    [ -f "$db" ] || { echo "error: falta $db (firmas de Dolphin): corre kit/fetch-deps.sh"; exit 1; }
    us=""
    for f in "$here"/titles/"$id"/*_symbols.txt; do [ -f "$f" ] && us="$f"; done
    # se genera en una carpeta nueva y los dos archivos se publican juntos:
    # si el escáner falla, no se reutilizan los resultados de una pasada vieja
    rm -rf "$gen/hooks.new" && mkdir -p "$gen/hooks.new"
    args=(sigscan "$disc/sys/main.dol" "$db" --conf "$gen/hooks.new/hooks.conf" --hooks "$gen/hooks.new/hooks.txt")
    [ -n "$us" ] && args+=(--us-symbols "$us")
    [ -n "$dmap" ] && args+=(--dolphin-map "$dmap")
    echo ">> buscando funciones del SDK en el DOL"
    rc=0
    $py "${args[@]}" || rc=$?
    case $rc in
        0) ;;
        3) echo "   (faltan funciones opcionales; mira arriba)" ;;
        *) echo "error: el escáner de funciones falló (código $rc). ¿Base de firmas dañada? Vuelve a correr kit/fetch-deps.sh"
           exit 1 ;;
    esac
    [ -f "$gen/hooks.new/hooks.conf" ] && [ -f "$gen/hooks.new/hooks.txt" ] || { echo "error: sigscan no dejó sus dos archivos"; exit 1; }
    # sin OSLink no carga ningún REL y sin KPADRead no hay mando: no tiene
    # sentido pasar horas compilando. PN_ALLOW_MISSING_HOOKS=1 lo permite igual.
    # Se comprueba ANTES de publicar: si falla, quedan los ganchos de la última
    # pasada buena (antes se publicaban primero y un --solo-runtime posterior
    # empaquetaba el juego sin mando).
    missing=""
    grep -qE '^OSLink(Fixed)? ' "$gen/hooks.new/hooks.conf" || missing="$missing OSLink"
    grep -qE '^KPADRead(Ex)? ' "$gen/hooks.new/hooks.conf" || missing="$missing KPADRead"
    if [ -n "$missing" ] && [ "${PN_ALLOW_MISSING_HOOKS:-0}" != 1 ]; then
        echo "error: faltan ganchos imprescindibles:$missing (se conservan los de la última compilación buena)"
        echo "       (PN_ALLOW_MISSING_HOOKS=1 para seguir de todos modos)"
        rm -rf "$gen/hooks.new"
        exit 1
    fi
    hooks_txt="$gen/hooks.new/hooks.txt"
fi
# CPU explícita: si DolRecomp no tiene la base de títulos, cae a Gekko aunque sea Wii
cpu=$([ $wii = 1 ] && echo broadway || echo gekko)

# ---- 3. recompilar el DOL ----
[ $runtime_only = 1 ] || dolfp="$(fp "$disc/sys/main.dol" ${hooks_txt:+"$hooks_txt"} "cpu=$cpu" "kit=$kitfp" \
           "$here/titles/$id/patches.toml")"
if [ $runtime_only = 1 ]; then
    if [ $wii = 1 ]; then $py checkhooks "$gen" "$gen/dol"; fi
elif [ "$(cat "$gen/dol.stamp" 2>/dev/null)" != "$dolfp" ] || [ ! -d "$gen/dol" ] ||
     { [ $wii = 1 ] && ! $py checkhooks "$gen/hooks.new" "$gen/dol"; }; then
    rm -rf "$gen/dol.new"
    doljobs="$jobs"
    # Una instalación anterior puede tener todavía el emisor con la carrera.
    # Solo el DOL lleva ganchos. RELs y compilación ARM64 siguen en paralelo.
    if [ $wii = 1 ] && ! LC_ALL=C grep -aFq 'host hooks: %u (preloaded)' "$dolrecomp"; then
        doljobs=1
        echo ">> DolRecomp anterior: DOL en serie. Ejecuta kit/fetch-deps.sh para actualizarlo."
    fi
    args=(-j"$doljobs" --cpu "$cpu")
    [ $wii = 1 ] || args+=(--gamecube)
    [ -f "$here/titles/$id/patches.toml" ] && args+=(--config "$here/titles/$id/patches.toml")
    echo ">> DolRecomp: main.dol"
    if [ $wii = 1 ]; then
        DOLRECOMP_HOST_HOOKS="$hooks_txt" DOLRECOMP_DISPATCH_LOOKUP=indexed "$dolrecomp" "${args[@]}" "$disc/sys/main.dol" "$id" "$gen/dol.new"
    else
        DOLRECOMP_DISPATCH_LOOKUP=indexed "$dolrecomp" "${args[@]}" "$disc/sys/main.dol" "$gen/dol.new"
    fi
    check_cpu "$gen/dol.new" >/dev/null
    if [ $wii = 1 ]; then $py checkhooks "$gen/hooks.new" "$gen/dol.new"; fi
    sync_tree "$gen/dol.new" "$gen/dol"
    sha256sum < "$disc/sys/main.dol" | cut -c1-64 > "$gen/source.dol.sha256"
    echo "$dolfp" > "$gen/dol.stamp"
else
    echo ">> main.dol sin cambios (misma huella): no se recompila"
fi
if [ $wii = 1 ] && [ $runtime_only = 0 ]; then
    mv -f "$gen/hooks.new/hooks.conf" "$gen/hooks.conf"
    mv -f "$gen/hooks.new/hooks.txt" "$gen/hooks.txt"
    rmdir "$gen/hooks.new"
fi
# la carpeta con chunks/ y el encabezado que incluyen
dolgen="$(dirname "$(first "$gen/dol" -type d -name chunks)")"
chunk1="$(first "$dolgen/chunks" -name '*.c')"
[ -n "$chunk1" ] || { echo "error: no hay código generado en $gen/dol"; exit 1; }
header="$(sed -n 's/#include "\.\.\/\(.*\)"/\1/p' "$chunk1" | sed -n 1p)"

# ---- 4. RELs (Wii y algunos de GC) ----
relargs=""
rels_src=""
for c in "$disc/files/rels.arc" "$disc/files/RELS.arc"; do [ -f "$c" ] && rels_src="$c"; done
if [ -n "$rels_src" ] || [ -d "$disc/files/rels" ]; then
    [ $runtime_only = 1 ] || relfp="$(fp "${rels_src:-$disc/files/rels}" "$disc/sys/main.dol" "cpu=$cpu" "kit=$kitfp")"
    # rels.bin tiene que ser el que se generó (un rels.bin truncado o tocado a
    # mano se daba por bueno con "sin cambios"): si no coincide, se rehace
    if [ $runtime_only = 0 ] && [ -f "$gen/rels.bin" ] && [ -n "$(manifest_get rels.bin)" ] &&
       [ "$(sha_of "$gen/rels.bin")" != "$(manifest_get rels.bin)" ]; then
        echo ">> rels.bin no coincide con el manifiesto: se regenera"
        rm -f "$gen/rels.stamp"
    fi
    if [ $runtime_only = 1 ]; then
        [ -f "$gen/rels.bin" ] || { echo "error: falta $gen/rels.bin; compila sin --solo-runtime"; exit 1; }
    elif [ "$(cat "$gen/rels.stamp" 2>/dev/null)" != "$relfp" ] || [ ! -f "$gen/rels.bin" ]; then
        rm -rf "$gen/rels_raw" "$gen/rels_out.new" "$gen/relglue.new"
        if [ -n "$rels_src" ]; then
            echo ">> extrayendo $(basename "$rels_src")"
            $py u8 "$rels_src" "$gen/rels_raw"
        else
            cp -r "$disc/files/rels" "$gen/rels_raw"
        fi
        reldir="$(dirname "$(first "$gen/rels_raw" -name '*.rel')")"
        n_in=$(find "$reldir" -maxdepth 1 -name '*.rel' | wc -l)
        n_all=$(find "$gen/rels_raw" -name '*.rel' | wc -l)
        [ "$n_in" -gt 0 ] || { echo "error: no hay RELs en $gen/rels_raw"; exit 1; }
        # todos en una carpeta: si no, se procesaba solo la del primer .rel y los
        # recuentos (de esa carpeta) coincidían aunque faltaran módulos
        if [ "$n_all" != "$n_in" ]; then
            echo "error: hay $n_all RELs repartidos en varias carpetas de $gen/rels_raw (solo $n_in en $reldir)."
            echo "       Estructura no admitida: avísame con la lista de carpetas."
            exit 1
        fi
        # todos los RELs a menos de 32 MiB del código del DOL (alcance de un bl)
        relbase="$($py relbase "$disc/sys/main.dol" "$reldir" --align 0x100)"
        echo ">> DolRecomp: $n_in RELs en dirección fija desde $relbase"
        DOLRECOMP_REL_ALIGN=0x100 DOLRECOMP_DISPATCH_LOOKUP=indexed "$dolrecomp" -j"$jobs" --cpu "$cpu" --rel-base "$relbase" \
            $([ $wii = 1 ] || echo --gamecube) "$reldir" $([ $wii = 1 ] && echo "$id") "$gen/rels_out.new" | tee "$gen/rels.log"
        n_hdr=$(check_cpu "$gen/rels_out.new")
        rp="$($py relpack "$gen/rels.log" "$gen/rels.bin.new")"; echo "$rp"
        rg="$($py relglue "$(dirname "$(first "$gen/rels_out.new" -type d -name chunks)")/.." "$gen/relglue.new")"; echo "$rg"
        # los cuatro recuentos tienen que coincidir antes de gastar horas en ARM64
        n_pack=$(echo "$rp" | sed -n 's/^relpack: \([0-9]*\) RELs.*/\1/p')
        n_glue=$(echo "$rg" | sed -n 's/^relglue: \([0-9]*\) RELs.*/\1/p')
        echo ">> RELs: $n_in de entrada, $n_hdr generados, $n_pack en rels.bin, $n_glue enlazados"
        if [ "$n_hdr" != "$n_in" ] || [ "$n_pack" != "$n_in" ] || [ "$n_glue" != "$n_in" ]; then
            echo "error: los recuentos de RELs no coinciden; revisa $gen/rels.log"
            exit 1
        fi
        # y los MISMOS módulos: el conjunto de IDs de la entrada y el de rels.bin
        if [ "$($py relids "$reldir" | sha256sum)" != "$($py relids "$gen/rels.bin.new" | sha256sum)" ]; then
            echo "error: los IDs de rels.bin no son los de los RELs de entrada"
            exit 1
        fi
        mv -f "$gen/rels.bin.new" "$gen/rels.bin"
        sync_tree "$gen/rels_out.new" "$gen/rels_out"
        sync_tree "$gen/relglue.new" "$gen/relglue"
        echo "$relfp" > "$gen/rels.stamp"
    else
        echo ">> RELs sin cambios (misma huella): no se recompilan"
    fi
    reldirs="$(dirname "$(dirname "$(first "$gen/rels_out" -type d -name chunks)")")"
    relargs="-DPN_REL_DIR=/gen/${reldirs#$gen/} -DPN_REL_GLUE=/gen/relglue"
elif [ $runtime_only = 0 ]; then
    # el disco ya no tiene RELs: lo generado antes no puede colarse en el paquete
    rm -rf "$gen/rels.bin" "$gen/rels.stamp" "$gen/rels_out" "$gen/relglue" "$gen/rels_raw"
fi

# ---- manifiesto del conjunto generado ----
# Tras una generación completa y válida se anota qué entró y qué salió. Con
# --solo-runtime todo tiene que coincidir (antes solo se miraba el DOL: un
# cambio en los RELs o un rels.bin truncado pasaban).
rels_src_fp="$( { [ -n "$rels_src" ] || [ -d "$disc/files/rels" ]; } && fp "${rels_src:-$disc/files/rels}" || echo none)"
manifest_now() {
    echo "cpu=$cpu"
    echo "main.dol=$(sha_of "$disc/sys/main.dol")"
    echo "rels_src=$rels_src_fp"
    for f in hooks.conf hooks.txt rels.bin; do echo "$f=$(sha_of "$gen/$f")"; done
}
if [ $runtime_only = 1 ]; then
    if [ -f "$gen/manifest.txt" ]; then
        if ! diff <(manifest_now) "$gen/manifest.txt" > "$gen/manifest.diff"; then
            echo "error: lo generado no corresponde al disco y a la última compilación buena:"
            sed -n 's/^[<>] \([^=]*\)=.*/   cambió: \1/p' "$gen/manifest.diff" | sort -u
            echo "       compila sin --solo-runtime"
            exit 1
        fi
        echo ">> manifiesto: disco, ganchos y rels.bin coinciden con la última compilación buena"
    else
        echo "   (compilación anterior a 0.2.6: sin manifiesto para comprobar ganchos y RELs)"
    fi
else
    manifest_now > "$gen/manifest.txt"
fi

# ---- 5. compilar para la consola ----
echo ">> compilando para ARM64 (Docker). Con cientos de RELs bajo qemu esto tarda horas."
docker image inspect pn-gcw-arm64 >/dev/null 2>&1 ||
    docker build --platform linux/arm64 -t pn-gcw-arm64 -f "$here/kit/docker/Dockerfile.arm64" "$here/kit/docker"
fast=ON
[ -f "$here/titles/$id/profile.conf" ] && grep -q '^float_exact *= *1' "$here/titles/$id/profile.conf" && fast=OFF
# Lista exacta de fuentes generadas (rutas dentro de Docker). CMake la lee en
# vez de buscar con GLOB sobre el montaje de C:, que una vez volvió vacío.
{
    find "$dolgen/chunks" -name '*.c'
    if [ -n "$relargs" ]; then
        find "$reldirs" -path '*/chunks/*.c'
        find "$gen/relglue" -maxdepth 1 -name '*.c'
    fi
} | LC_ALL=C sort | sed "s|^$gen/|/gen/|" > "$gen/sources.txt"
n_src_dol=$(grep -c "^/gen/${dolgen#$gen/}/chunks/" "$gen/sources.txt" || true)
n_src_rel=$(grep -c '/chunks/' "$gen/sources.txt" || true); n_src_rel=$((n_src_rel - n_src_dol))
echo ">> fuentes generadas: $n_src_dol del DOL, $n_src_rel de RELs"
# perfil (PGO): la misma carpeta de compilación en las dos pasadas, para que
# los nombres de los .gcda coincidan
pgodir="$here/pgo/$id"
mkdir -p "$pgodir"
if [ "$pgo" = usar ]; then
    n_gcda=$(find "$pgodir" -name '*.gcda' | wc -l)
    [ "$n_gcda" -gt 0 ] || { echo "error: --pgo-usar sin perfil: copia data/$id/perfil/*.gcda de la consola a pgo/$id/"; exit 1; }
    echo ">> perfil: $n_gcda archivos .gcda en pgo/$id"
elif [ "$pgo" = generar ]; then
    echo ">> perfil: binario con contadores (más lento). Juega, sal con Select + Start y trae data/$id/perfil/"
fi
docker run --rm --init --platform linux/arm64 -v "$here:/src" -v "$gen:/gen" -v "$pgodir:/pgo" pn-gcw-arm64 bash -c "
    cmake -S /src -B /src/build-$id -G Ninja -DPN_TARGET=h700 -DPN_GAME_DIR=/gen/${dolgen#$gen/} \
          -DPN_GAME_HEADER=$header $relargs -DPN_SOURCE_LIST=/gen/sources.txt \
          -DPN_PGO=$pgo -DPN_PGO_DIR=/pgo \
          -DPN_FAST_FLOAT=$fast -DPN_BUILD_TESTS=OFF -DCMAKE_BUILD_TYPE=Release &&
    cmake --build /src/build-$id -j$jobs && strip /src/build-$id/pocket-native-gcw"

# ---- 6. PortMaster ----
out="$here/out/ports"
pm="$out/pocketnative-gcw"
mkdir -p "$pm/bin/$id" "$pm/games/$id" "$pm/data/$id"
cp "$here/build-$id/pocket-native-gcw" "$pm/bin/$id/"
cp "$here/scripts/device/power.sh" "$here/scripts/device/run.sh" "$pm/"
cp "$here/packaging/portmaster/README.md" "$here/packaging/portmaster/port.json" "$pm/" 2>/dev/null || true
# sin \r: un clon de git en Windows deja los .conf/.txt con CRLF
[ -f "$here/titles/$id/profile.conf" ] && tr -d '\r' < "$here/titles/$id/profile.conf" > "$pm/data/$id/profile.conf"
# lo generado se reemplaza entero (partidas y ajustes del usuario no se tocan:
# viven en la tarjeta, en data/$id/nand)
rm -f "$pm/data/$id/hooks.conf" "$pm/data/$id/rels.bin"
[ $wii = 1 ] && [ -f "$gen/hooks.conf" ] && cp "$gen/hooks.conf" "$pm/data/$id/"
[ -n "$relargs" ] && cp "$gen/rels.bin" "$pm/data/$id/"
echo "Copia aquí tu disco de $id: la ISO de GameCube o la carpeta extraída (sys/ y files/)." > "$pm/games/$id/LEEME.txt"
# lanzadores viejos de este juego con otro nombre (p. ej. uno con \r al final)
for old in "$out"/*.sh; do
    [ -f "$old" ] && grep -qF "./run.sh \"$id\"" "$old" && rm -f "$old"
done
sed -e "s/@ID@/$id/g" -e "s/@NAME@/$name/g" -e "s/@SCALE@/$scale/g" -e "s/@WII@/$wii/g" \
    "$here/packaging/portmaster/launcher.sh.in" > "$out/$name.sh"
chmod +x "$out/$name.sh" "$pm/power.sh" "$pm/run.sh" "$pm/bin/$id/pocket-native-gcw"
echo ">> listo: $out"
echo "   copia out/ports/* a la carpeta ports de la tarjeta y tu disco a ports/pocketnative-gcw/games/$id/"
