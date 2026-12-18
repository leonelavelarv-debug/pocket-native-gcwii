#!/usr/bin/env bash
# fetch-deps.sh — baja DolRecomp en la versión probada y le aplica el parche
# de Pocket Native (helpers de float sobreescribibles y objetivo cortex-a53).
# Pocket Native GC/Wii — GPL-3.0-or-later.
set -euo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
dr="$here/third_party/DolRecomp"
commit=02e27aca1c408cfcb2a4079a3a5b5ab3ae39d340

if [ ! -d "$dr/.git" ]; then
    mkdir -p "$here/third_party"
    git clone https://github.com/ExpansionPak/DolRecomp "$dr"
fi
cd "$dr"
git fetch --quiet origin || true
git checkout --quiet "$commit"
git submodule update --init --depth 1
for p in "$here"/patches/dolrecomp/*.patch; do
    if git apply --check "$p" 2>/dev/null; then
        git apply "$p" && echo "parche aplicado: $(basename "$p")"
    elif git apply -R --check "$p" 2>/dev/null; then
        echo "parche ya aplicado: $(basename "$p")"
    elif [[ $(basename "$p") == 0002-* ]] && git apply -R --check "$here"/patches/dolrecomp/0004-*.patch 2>/dev/null; then
        # 0004 modifica la tabla introducida por 0002.
        grep -q 'if (is_host_hook(insts' src/backend/emitter.c || exit 1
    else
        echo "error: revisa el parche $(basename "$p") y el estado de DolRecomp" >&2
        exit 1
    fi
done
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build build -j"$(nproc)" --target dolrecomp
echo "DolRecomp listo: $dr/build/dolrecomp"

# base de firmas del SDK de Dolphin (GPL-2.0+), para encontrar funciones en
# DOLs sin símbolos (juegos de Wii)
db="$here/third_party/totaldb.dsy"
if [ ! -s "$db" ]; then
    curl -fsSL -o "$db" https://raw.githubusercontent.com/dolphin-emu/dolphin/master/Data/Sys/totaldb.dsy ||
        git -C "$here/third_party" clone --depth 1 --filter=blob:none --sparse https://github.com/dolphin-emu/dolphin dolphin-sys &&
        { [ -s "$db" ] || { git -C "$here/third_party/dolphin-sys" sparse-checkout set Data/Sys && cp "$here/third_party/dolphin-sys/Data/Sys/totaldb.dsy" "$db"; }; }
    [ -s "$db" ] && echo "firmas de Dolphin: $db"
fi
