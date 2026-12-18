#!/usr/bin/env bash
# build-game.sh — de tu disco a un port de PortMaster para la RG35XX H.
#
# Pocket Native GC/Wii — GPL-3.0-or-later.
#
# Uso (en WSL/Linux, en la raíz del repo):
#   kit/build-game.sh <juego.iso | carpeta extraída> [--wii] [--scale 0.75] [--name "Nombre"]
#                     [--dolphin-map archivo.map] [-j N] [--solo-runtime]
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
wii=0; scale=1.0; name=""; jobs="$(nproc)"; dmap=""; runtime_only=0
while [ $# -gt 0 ]; do
    case "$1" in
        --wii) wii=1 ;;
        --scale) scale="$2"; shift ;;
        --name) name="$2"; shift ;;
        --dolphin-map) dmap="$(realpath "$2")"; shift ;;
        -j) jobs="$2"; shift ;;
        --solo-runtime) runtime_only=1 ;;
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
# el encabezado generado tiene que llevar la CPU pedida (Broadway en Wii)
check_cpu() {
    local h; h="$(find "$1" -name generated.h | head -1)"
    local want; want="DOLRECOMP_CPU_$(echo "$cpu" | tr a-z A-Z) 1"
    if [ -n "$h" ] && ! grep -q "$want" "$h"; then
        echo "error: $h no dice $want"; exit 1
    fi
}
kitfp="$(fp "$dolrecomp" "$here/patches/dolrecomp" "$here/kit/pnwii.py" "$here/kit/build-game.sh")"

work="$here/work"
mkdir -p "$work"

# ---- 1. main.dol ----
if [ -f "$src" ]; then
    id="$(head -c 6 "$src")"
    disc="$work/$id/disc"
    if [ ! -f "$disc/sys/main.dol" ]; then
        echo ">> extrayendo $src"
        "$dolrecomp" extract "$src" "$disc"
    fi
else
    disc="$src"
    [ -f "$disc/sys/boot.bin" ] || disc="$src/DATA"
    id="$(head -c 6 "$disc/sys/boot.bin")"
    # número mágico de Wii en 0x18 (od viene con coreutils; xxd no siempre está)
    [ "$(od -An -tx1 -j24 -N4 "$disc/sys/boot.bin" | tr -d ' \n')" = "5d1c9ea3" ] && wii=1
fi
name="${name:-$id}"
[ -f "$here/titles/$id/name.txt" ] && [ "$name" = "$id" ] && name="$(cat "$here/titles/$id/name.txt")"
echo ">> juego $id ($([ $wii = 1 ] && echo Wii || echo GameCube))"
gen="$work/$id/recomp"
mkdir -p "$gen"

# ---- 2. Wii: funciones del SDK que hace el runtime ----
hooks_txt=""
if [ $runtime_only = 1 ]; then
    [ -d "$gen/dol" ] || { echo "error: --solo-runtime necesita una compilación previa en $gen"; exit 1; }
    echo ">> solo runtime: se reutiliza el C generado en $gen"
elif [ $wii = 1 ]; then
    db="$here/third_party/totaldb.dsy"
    [ -f "$db" ] || { echo "error: falta $db (firmas de Dolphin): corre kit/fetch-deps.sh"; exit 1; }
    us=""
    for f in "$here"/titles/"$id"/*_symbols.txt; do [ -f "$f" ] && us="$f"; done
    args=(sigscan "$disc/sys/main.dol" "$db" --conf "$gen/hooks.conf" --hooks "$gen/hooks.txt")
    [ -n "$us" ] && args+=(--us-symbols "$us")
    [ -n "$dmap" ] && args+=(--dolphin-map "$dmap")
    echo ">> buscando funciones del SDK en el DOL"
    $py "${args[@]}" || echo "   (sigscan avisó de funciones sin encontrar; mira arriba)"
    hooks_txt="$gen/hooks.txt"
    # sin OSLink no carga ningún REL y sin KPADRead no hay mando: no tiene
    # sentido pasar horas compilando. PN_ALLOW_MISSING_HOOKS=1 lo permite igual.
    missing=""
    grep -qE '^OSLink(Fixed)? ' "$gen/hooks.conf" 2>/dev/null || missing="$missing OSLink"
    grep -qE '^KPADRead(Ex)? ' "$gen/hooks.conf" 2>/dev/null || missing="$missing KPADRead"
    if [ -n "$missing" ] && [ "${PN_ALLOW_MISSING_HOOKS:-0}" != 1 ]; then
        echo "error: faltan ganchos imprescindibles:$missing"
        echo "       (PN_ALLOW_MISSING_HOOKS=1 para seguir de todos modos)"
        exit 1
    fi
fi
# CPU explícita: si DolRecomp no tiene la base de títulos, cae a Gekko aunque sea Wii
cpu=$([ $wii = 1 ] && echo broadway || echo gekko)

# ---- 3. recompilar el DOL ----
[ $runtime_only = 1 ] || dolfp="$(fp "$disc/sys/main.dol" ${hooks_txt:+"$hooks_txt"} "cpu=$cpu" "kit=$kitfp" \
           "$here/titles/$id/patches.toml")"
if [ $runtime_only = 1 ]; then
    :
elif [ "$(cat "$gen/dol.stamp" 2>/dev/null)" != "$dolfp" ] || [ ! -d "$gen/dol" ]; then
    rm -rf "$gen/dol.new"
    args=(-j"$jobs" --cpu "$cpu")
    [ $wii = 1 ] || args+=(--gamecube)
    [ -f "$here/titles/$id/patches.toml" ] && args+=(--config "$here/titles/$id/patches.toml")
    echo ">> DolRecomp: main.dol"
    if [ $wii = 1 ]; then
        DOLRECOMP_HOST_HOOKS="$hooks_txt" DOLRECOMP_DISPATCH_LOOKUP=indexed "$dolrecomp" "${args[@]}" "$disc/sys/main.dol" "$id" "$gen/dol.new"
    else
        DOLRECOMP_DISPATCH_LOOKUP=indexed "$dolrecomp" "${args[@]}" "$disc/sys/main.dol" "$gen/dol.new"
    fi
    check_cpu "$gen/dol.new"
    sync_tree "$gen/dol.new" "$gen/dol"
    echo "$dolfp" > "$gen/dol.stamp"
else
    echo ">> main.dol sin cambios (misma huella): no se recompila"
fi
# la carpeta con chunks/ y el encabezado que incluyen
dolgen="$(dirname "$(find "$gen/dol" -type d -name chunks | head -1)")"
header="$(sed -n 's/#include "\.\.\/\(.*\)"/\1/p' "$(ls "$dolgen"/chunks/*.c | head -1)" | head -1)"

# ---- 4. RELs (Wii y algunos de GC) ----
relargs=""
rels_src=""
for c in "$disc/files/rels.arc" "$disc/files/RELS.arc"; do [ -f "$c" ] && rels_src="$c"; done
if [ -n "$rels_src" ] || [ -d "$disc/files/rels" ]; then
    [ $runtime_only = 1 ] || relfp="$(fp "${rels_src:-$disc/files/rels}" "$disc/sys/main.dol" "cpu=$cpu" "kit=$kitfp")"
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
        reldir="$(dirname "$(find "$gen/rels_raw" -name '*.rel' | head -1)")"
        # todos los RELs a menos de 32 MiB del código del DOL (alcance de un bl)
        relbase="$($py relbase "$disc/sys/main.dol" "$reldir" --align 0x100)"
        echo ">> DolRecomp: $(find "$reldir" -name '*.rel' | wc -l) RELs en dirección fija desde $relbase"
        DOLRECOMP_REL_ALIGN=0x100 DOLRECOMP_DISPATCH_LOOKUP=indexed "$dolrecomp" -j"$jobs" --cpu "$cpu" --rel-base "$relbase" \
            $([ $wii = 1 ] || echo --gamecube) "$reldir" $([ $wii = 1 ] && echo "$id") "$gen/rels_out.new" | tee "$gen/rels.log"
        check_cpu "$gen/rels_out.new"
        $py relpack "$gen/rels.log" "$gen/rels.bin"
        $py relglue "$(dirname "$(find "$gen/rels_out.new" -type d -name chunks | head -1)")/.." "$gen/relglue.new"
        sync_tree "$gen/rels_out.new" "$gen/rels_out"
        sync_tree "$gen/relglue.new" "$gen/relglue"
        echo "$relfp" > "$gen/rels.stamp"
    else
        echo ">> RELs sin cambios (misma huella): no se recompilan"
    fi
    reldirs="$(dirname "$(dirname "$(find "$gen/rels_out" -type d -name chunks | head -1)")")"
    relargs="-DPN_REL_DIR=/gen/${reldirs#$gen/} -DPN_REL_GLUE=/gen/relglue"
fi

# ---- 5. compilar para la consola ----
echo ">> compilando para ARM64 (Docker). Con cientos de RELs bajo qemu esto tarda horas."
docker image inspect pn-gcw-arm64 >/dev/null 2>&1 ||
    docker build --platform linux/arm64 -t pn-gcw-arm64 -f "$here/kit/docker/Dockerfile.arm64" "$here/kit/docker"
fast=ON
[ -f "$here/titles/$id/profile.conf" ] && grep -q '^float_exact *= *1' "$here/titles/$id/profile.conf" && fast=OFF
docker run --rm --platform linux/arm64 -v "$here:/src" -v "$gen:/gen" pn-gcw-arm64 bash -c "
    cmake -S /src -B /src/build-$id -G Ninja -DPN_TARGET=h700 -DPN_GAME_DIR=/gen/${dolgen#$gen/} \
          -DPN_GAME_HEADER=$header $relargs \
          -DPN_FAST_FLOAT=$fast -DPN_BUILD_TESTS=OFF -DCMAKE_BUILD_TYPE=Release &&
    cmake --build /src/build-$id -j$jobs && strip /src/build-$id/pocket-native-gcw"

# ---- 6. PortMaster ----
out="$here/out/ports"
pm="$out/pocketnative-gcw"
mkdir -p "$pm/bin/$id" "$pm/games/$id" "$pm/data/$id"
cp "$here/build-$id/pocket-native-gcw" "$pm/bin/$id/"
cp "$here/scripts/device/power.sh" "$here/scripts/device/run.sh" "$pm/"
cp "$here/packaging/portmaster/README.md" "$here/packaging/portmaster/port.json" "$pm/" 2>/dev/null || true
[ -f "$here/titles/$id/profile.conf" ] && cp "$here/titles/$id/profile.conf" "$pm/data/$id/"
[ -f "$gen/hooks.conf" ] && cp "$gen/hooks.conf" "$pm/data/$id/"
[ -f "$gen/rels.bin" ] && cp "$gen/rels.bin" "$pm/data/$id/"
echo "Copia aquí tu disco de $id: la ISO de GameCube o la carpeta extraída (sys/ y files/)." > "$pm/games/$id/LEEME.txt"
sed -e "s/@ID@/$id/g" -e "s/@NAME@/$name/g" -e "s/@SCALE@/$scale/g" -e "s/@WII@/$wii/g" \
    "$here/packaging/portmaster/launcher.sh.in" > "$out/$name.sh"
chmod +x "$out/$name.sh" "$pm/power.sh" "$pm/run.sh" "$pm/bin/$id/pocket-native-gcw"
echo ">> listo: $out"
echo "   copia out/ports/* a la carpeta ports de la tarjeta y tu disco a ports/pocketnative-gcw/games/$id/"
