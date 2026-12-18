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
if git apply --check "$here/patches/dolrecomp/0001-host-float-helpers-and-cortex-a53.patch" 2>/dev/null; then
    git apply "$here/patches/dolrecomp/0001-host-float-helpers-and-cortex-a53.patch"
    echo "parche aplicado"
else
    echo "parche ya aplicado (o DolRecomp cambió: revisa patches/dolrecomp)"
fi
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build build -j"$(nproc)" --target dolrecomp
echo "DolRecomp listo: $dr/build/dolrecomp"
