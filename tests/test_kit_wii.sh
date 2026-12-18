#!/bin/bash
# Prueba del kit de punta a punta (segunda auditoría, 18-12-2026), sin Docker:
#   1. disco Wii sintético con 636 RELs (como SOUP01): llega a Docker con los
#      cuatro recuentos iguales (en 0.2.4 moría con SIGPIPE tras generarlos);
#   2. segunda pasada sin cambios: no regenera nada;
#   3. base de firmas dañada: se detiene, no reutiliza los ganchos viejos;
#   4. --solo-runtime: reutiliza el C generado.
# Uso: test_kit_wii.sh <repo> <carpeta de DolRecomp con build/dolrecomp>
# Pocket Native GC/Wii — GPL-3.0-or-later.
set -u
root="$1"; drdir="$2"
t="$(mktemp -d)"
trap 'rm -rf "$t"' EXIT
fail() { echo "FALLA: $*"; exit 1; }

# copia mínima del repo (el kit escribe en work/ y out/ junto a sí mismo)
mkdir -p "$t/repo/third_party"
cp -r "$root/kit" "$root/titles" "$root/patches" "$root/scripts" "$root/packaging" "$t/repo/"
ln -s "$drdir" "$t/repo/third_party/DolRecomp"
printf '\0\0\0\0' > "$t/repo/third_party/totaldb.dsy"   # base de firmas válida y vacía

# Docker de mentira: registra la orden y deja el binario donde lo dejaría cmake
mkdir -p "$t/bin"
cat > "$t/bin/docker" <<'D'
#!/bin/bash
echo "docker $*" >> "$DOCKER_LOG"
[ "$1" = image ] && exit 0
src=""; prev=""
for a in "$@"; do [ "$prev" = -v ] && case "$a" in *:/src) src="${a%:/src}";; esac; prev="$a"; done
id=$(echo "$*" | sed -n 's/.*build-\([A-Z0-9]*\) -G.*/\1/p')
mkdir -p "$src/build-$id" && echo bin > "$src/build-$id/pocket-native-gcw"
D
chmod +x "$t/bin/docker"
export PATH="$t/bin:$PATH" DOCKER_LOG="$t/docker.log" PN_ALLOW_MISSING_HOOKS=1

# disco Wii extraído: boot.bin con el número mágico, un DOL mínimo y 636 RELs
python3 -I - "$t/disc" <<'P'
import struct, sys, os
d = sys.argv[1]; os.makedirs(d + "/sys"); os.makedirs(d + "/files")
boot = bytearray(0x440); boot[0:6] = b"PNTW01"; struct.pack_into(">I", boot, 0x18, 0x5D1C9EA3)
open(d + "/sys/boot.bin", "wb").write(boot)
dol = bytearray(0x100)
struct.pack_into(">I", dol, 0, 0x100); struct.pack_into(">I", dol, 0x48, 0x80003100)
struct.pack_into(">I", dol, 0x90, 0x20); struct.pack_into(">I", dol, 0xE0, 0x80003100)
open(d + "/sys/main.dol", "wb").write(bytes(dol) + struct.pack(">8I", 0x38600001, 0x7C0004AC, 0x4E800020, 0, 0, 0, 0, 0))
P
python3 -I "$root/tests/make_test_rel.py" "$t/disc/files/rels" 0 636 > /dev/null
rm -f "$t/disc/files/main.dol"

kit="$t/repo/kit/build-game.sh"

# 1
"$kit" "$t/disc" -j 2 > "$t/1.log" 2>&1 || { tail -20 "$t/1.log"; fail "primera pasada (salida $?)"; }
grep -q ">> RELs: 636 de entrada, 636 generados, 636 en rels.bin, 636 enlazados" "$t/1.log" || { grep ">> RELs" "$t/1.log"; fail "recuentos"; }
grep -q "^docker run" "$t/docker.log" || fail "no llegó a Docker"
[ -f "$t/repo/out/ports/pocketnative-gcw/data/PNTW01/rels.bin" ] || fail "rels.bin sin empaquetar"
echo "1: 636 RELs generados, empaquetados y en Docker"

# 2
"$kit" "$t/disc" -j 2 > "$t/2.log" 2>&1 || fail "segunda pasada"
grep -q "main.dol sin cambios" "$t/2.log" || fail "regeneró el DOL sin cambios"
grep -q "RELs sin cambios" "$t/2.log" || fail "regeneró los RELs sin cambios"
echo "2: segunda pasada sin regenerar"

# 3
cp "$t/repo/work/PNTW01/recomp/hooks.conf" "$t/hooks.before"
printf '\1' > "$t/repo/third_party/totaldb.dsy"
runs=$(grep -c "^docker run" "$t/docker.log")
if "$kit" "$t/disc" -j 2 > "$t/3.log" 2>&1; then fail "siguió con la base de firmas dañada"; fi
grep -q "el escáner de funciones falló" "$t/3.log" || { tail -5 "$t/3.log"; fail "mensaje del escáner"; }
[ "$(grep -c "^docker run" "$t/docker.log")" = "$runs" ] || fail "llegó a Docker con el escáner roto"
cmp -s "$t/hooks.before" "$t/repo/work/PNTW01/recomp/hooks.conf" || fail "tocó hooks.conf"
printf '\0\0\0\0' > "$t/repo/third_party/totaldb.dsy"
echo "3: base dañada detiene el kit"

# 4
"$kit" "$t/disc" -j 2 --solo-runtime > "$t/4.log" 2>&1 || fail "--solo-runtime"
grep -q "solo runtime" "$t/4.log" || fail "no reutilizó"
echo "kit_wii: OK"
