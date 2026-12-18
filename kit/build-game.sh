#!/usr/bin/env bash
# build-game.sh — de tu disco a un port de PortMaster para la RG35XX H.
#
# Pocket Native GC/Wii — GPL-3.0-or-later.
#
# Uso (en WSL/Linux, en la raíz del repo):
#   kit/build-game.sh <juego.iso | carpeta extraída> [--wii] [--scale 0.75] [--name "Nombre"]
#
# Pasos:
#   1. ubicar main.dol (ISO de GC: DolRecomp la extrae; Wii: carpeta extraída
#      con Dolphin, "Extraer disco completo", o con DolphinTool)
#   2. recompilar main.dol a C con DolRecomp (búsqueda indexada)
#   3. compilar para ARM64 (Cortex-A53) dentro de Docker
#   4. armar la carpeta de PortMaster en out/ports/
# Ningún archivo del juego entra al port: el disco lo copias tú a la consola.
set -euo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
src="${1:?falta el juego (ISO de GameCube o carpeta extraída)}"; shift
wii=0; scale=1.0; name=""; jobs="$(nproc)"
while [ $# -gt 0 ]; do
    case "$1" in
        --wii) wii=1 ;;
        --scale) scale="$2"; shift ;;
        --name) name="$2"; shift ;;
        -j) jobs="$2"; shift ;;
        *) echo "opción desconocida: $1"; exit 1 ;;
    esac
    shift
done
dolrecomp="$here/third_party/DolRecomp/build/dolrecomp"
[ -x "$dolrecomp" ] || "$here/kit/fetch-deps.sh"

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
echo ">> juego $id ($([ $wii = 1 ] && echo Wii || echo GameCube))"

# ---- 2. recompilar ----
gen="$work/$id/recomp"
if [ ! -f "$gen/generated/generated.h" ] || [ "$disc/sys/main.dol" -nt "$gen/generated/generated.h" ]; then
    rm -rf "$gen"
    mkdir -p "$gen"
    args=(-j"$jobs")
    [ $wii = 1 ] || args+=(--gamecube)
    # el backend C de DolRecomp pone una etiqueta en cada instrucción: se
    # puede entrar en cualquier punto del DOL. Lo que el runtime anota en
    # misses.txt es código fuera del DOL (RELs, código copiado sin alias).
    [ -f "$here/titles/$id/patches.toml" ] && args+=(--config "$here/titles/$id/patches.toml")
    echo ">> DolRecomp"
    if [ $wii = 1 ]; then
        DOLRECOMP_DISPATCH_LOOKUP=indexed "$dolrecomp" "${args[@]}" "$disc/sys/main.dol" "$id" "$gen"
        mv "$gen/${id}_generated" "$gen/generated" 2>/dev/null || true
    else
        DOLRECOMP_DISPATCH_LOOKUP=indexed "$dolrecomp" "${args[@]}" "$disc/sys/main.dol" "$gen"
    fi
fi

# ---- 3. compilar para la consola ----
echo ">> compilando para ARM64 (Docker)"
docker image inspect pn-gcw-arm64 >/dev/null 2>&1 ||
    docker build --platform linux/arm64 -t pn-gcw-arm64 -f "$here/kit/docker/Dockerfile.arm64" "$here/kit/docker"
fast=ON
[ -f "$here/titles/$id/profile.conf" ] && grep -q '^float_exact *= *1' "$here/titles/$id/profile.conf" && fast=OFF
docker run --rm --platform linux/arm64 -v "$here:/src" -v "$gen:/gen" pn-gcw-arm64 bash -c "
    cmake -S /src -B /src/build-$id -G Ninja -DPN_TARGET=h700 -DPN_GAME_DIR=/gen/generated \
          -DPN_FAST_FLOAT=$fast -DPN_BUILD_TESTS=OFF -DCMAKE_BUILD_TYPE=Release &&
    cmake --build /src/build-$id -j$jobs && strip /src/build-$id/pocket-native-gcw"

# ---- 4. PortMaster ----
out="$here/out/ports"
pm="$out/pocketnative-gcw"
mkdir -p "$pm/bin/$id" "$pm/games/$id" "$pm/data/$id"
cp "$here/build-$id/pocket-native-gcw" "$pm/bin/$id/"
cp "$here/scripts/device/power.sh" "$here/scripts/device/run.sh" "$pm/"
cp "$here/packaging/portmaster/README.md" "$here/packaging/portmaster/port.json" "$pm/" 2>/dev/null || true
[ -f "$here/titles/$id/profile.conf" ] && cp "$here/titles/$id/profile.conf" "$pm/data/$id/"
echo "Copia aquí tu disco de $id: la ISO de GameCube o la carpeta extraída (sys/ y files/)." > "$pm/games/$id/LEEME.txt"
sed -e "s/@ID@/$id/g" -e "s/@NAME@/$name/g" -e "s/@SCALE@/$scale/g" -e "s/@WII@/$wii/g" \
    "$here/packaging/portmaster/launcher.sh.in" > "$out/$name.sh"
chmod +x "$out/$name.sh" "$pm/power.sh" "$pm/run.sh" "$pm/bin/$id/pocket-native-gcw"
echo ">> listo: $out"
echo "   copia out/ports/* a la carpeta ports de la tarjeta y tu disco a ports/pocketnative-gcw/games/$id/"
