#!/usr/bin/env bash
# build-game.sh — de tu disco a un port de PortMaster para la RG35XX H.
#
# Pocket Native GC/Wii — GPL-3.0-or-later.
#
# Uso (en WSL/Linux, en la raíz del repo):
#   kit/build-game.sh <juego.iso | carpeta extraída> [--wii] [--scale 0.75] [--name "Nombre"]
#                     [--dolphin-map archivo.map] [-j N]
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
wii=0; scale=1.0; name=""; jobs="$(nproc)"; dmap=""
while [ $# -gt 0 ]; do
    case "$1" in
        --wii) wii=1 ;;
        --scale) scale="$2"; shift ;;
        --name) name="$2"; shift ;;
        --dolphin-map) dmap="$(realpath "$2")"; shift ;;
        -j) jobs="$2"; shift ;;
        *) echo "opción desconocida: $1"; exit 1 ;;
    esac
    shift
done
dolrecomp="$here/third_party/DolRecomp/build/dolrecomp"
[ -x "$dolrecomp" ] || "$here/kit/fetch-deps.sh"
py="python3 -I $here/kit/pnwii.py"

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
    [ "$(xxd -s 0x18 -l 4 -p "$disc/sys/boot.bin")" = "5d1c9ea3" ] && wii=1
fi
name="${name:-$id}"
[ -f "$here/titles/$id/name.txt" ] && [ "$name" = "$id" ] && name="$(cat "$here/titles/$id/name.txt")"
echo ">> juego $id ($([ $wii = 1 ] && echo Wii || echo GameCube))"
gen="$work/$id/recomp"
mkdir -p "$gen"

# ---- 2. Wii: funciones del SDK que hace el runtime ----
hooks_txt=""
if [ $wii = 1 ]; then
    db="$here/third_party/totaldb.dsy"
    us=""
    for f in "$here"/titles/"$id"/*_symbols.txt; do [ -f "$f" ] && us="$f"; done
    args=(sigscan "$disc/sys/main.dol" "$db" --conf "$gen/hooks.conf" --hooks "$gen/hooks.txt")
    [ -n "$us" ] && args+=(--us-symbols "$us")
    [ -n "$dmap" ] && args+=(--dolphin-map "$dmap")
    echo ">> buscando funciones del SDK en el DOL"
    $py "${args[@]}" || echo "   (seguimos: lo que falte no tendrá gancho; mira el aviso de arriba)"
    hooks_txt="$gen/hooks.txt"
fi

# ---- 3. recompilar el DOL ----
if [ ! -f "$gen/dol.stamp" ] || [ "$disc/sys/main.dol" -nt "$gen/dol.stamp" ] || { [ -n "$hooks_txt" ] && [ "$hooks_txt" -nt "$gen/dol.stamp" ]; }; then
    rm -rf "$gen/dol"
    args=(-j"$jobs")
    [ $wii = 1 ] || args+=(--gamecube)
    [ -f "$here/titles/$id/patches.toml" ] && args+=(--config "$here/titles/$id/patches.toml")
    echo ">> DolRecomp: main.dol"
    if [ $wii = 1 ]; then
        DOLRECOMP_HOST_HOOKS="$hooks_txt" DOLRECOMP_DISPATCH_LOOKUP=indexed "$dolrecomp" "${args[@]}" "$disc/sys/main.dol" "$id" "$gen/dol"
    else
        DOLRECOMP_DISPATCH_LOOKUP=indexed "$dolrecomp" "${args[@]}" "$disc/sys/main.dol" "$gen/dol"
    fi
    touch "$gen/dol.stamp"
fi
# la carpeta con chunks/ y el encabezado que incluyen
dolgen="$(dirname "$(find "$gen/dol" -type d -name chunks | head -1)")"
header="$(sed -n 's/#include "\.\.\/\(.*\)"/\1/p' "$(ls "$dolgen"/chunks/*.c | head -1)" | head -1)"

# ---- 4. RELs (Wii y algunos de GC) ----
relargs=""
rels_src=""
for c in "$disc/files/rels.arc" "$disc/files/RELS.arc"; do [ -f "$c" ] && rels_src="$c"; done
if [ -n "$rels_src" ] || [ -d "$disc/files/rels" ]; then
    if [ ! -f "$gen/rels.stamp" ]; then
        rm -rf "$gen/rels_raw" "$gen/rels_out" "$gen/relglue"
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
        DOLRECOMP_REL_ALIGN=0x100 DOLRECOMP_DISPATCH_LOOKUP=indexed "$dolrecomp" -j"$jobs" --rel-base "$relbase" \
            $([ $wii = 1 ] || echo --gamecube) "$reldir" $([ $wii = 1 ] && echo "$id") "$gen/rels_out" | tee "$gen/rels.log"
        $py relpack "$gen/rels.log" "$gen/rels.bin"
        $py relglue "$(dirname "$(find "$gen/rels_out" -type d -name chunks | head -1)")/.." "$gen/relglue"
        touch "$gen/rels.stamp"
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
