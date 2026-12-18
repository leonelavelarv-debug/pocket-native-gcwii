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
trap '[ -n "${KEEP:-}" ] || rm -rf "$t"' EXIT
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
grep -q ">> fuentes generadas: [1-9][0-9]* del DOL, 636 de RELs" "$t/1.log" || { grep ">> fuentes" "$t/1.log"; fail "lista de fuentes"; }
[ "$(grep -c '^/gen/relglue/' "$t/repo/work/PNTW01/recomp/sources.txt")" = 637 ] || fail "enlaces de RELs en la lista"
grep -q -- "-DPN_SOURCE_LIST=/gen/sources.txt" "$t/docker.log" || fail "CMake no recibe la lista"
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
grep -q "manifiesto: disco, ganchos y rels.bin coinciden" "$t/4.log" || fail "no comprobó el manifiesto"
echo "4: --solo-runtime con manifiesto"

# ---- casos de la tercera auditoría ----
pkg="$t/repo/out/ports/pocketnative-gcw/data/PNTW01"
unset PN_ALLOW_MISSING_HOOKS
# 5. ganchos: una pasada buena (mapa con OSLink y KPADRead), otra sin KPADRead
#    que falla, y luego --solo-runtime: el paquete conserva los DOS ganchos
printf '80003100 00000004 80003100 0 OSLink\n80003104 00000004 80003104 0 KPADRead\n' > "$t/good.map"
printf '80003100 00000004 80003100 0 OSLink\n' > "$t/bad.map"
"$kit" "$t/disc" -j 2 --dolphin-map "$t/good.map" > "$t/5a.log" 2>&1 || { tail -5 "$t/5a.log"; fail "pasada con mapa bueno"; }
if "$kit" "$t/disc" -j 2 --dolphin-map "$t/bad.map" > "$t/5b.log" 2>&1; then fail "siguió sin KPADRead"; fi
grep -q "faltan ganchos imprescindibles: KPADRead" "$t/5b.log" || fail "mensaje de ganchos"
"$kit" "$t/disc" -j 2 --solo-runtime > "$t/5c.log" 2>&1 || { tail -5 "$t/5c.log"; fail "--solo-runtime tras fallo de ganchos"; }
[ "$(grep -c . "$pkg/hooks.conf")" = 2 ] || { cat "$pkg/hooks.conf"; fail "el paquete perdió un gancho"; }
echo "5: un fallo de ganchos no deja el paquete sin mando"

# 6. rels.bin truncado en la caché: la pasada normal lo rehace
full=$(stat -c %s "$t/repo/work/PNTW01/recomp/rels.bin")
head -c 8 "$t/repo/work/PNTW01/recomp/rels.bin" > "$t/r8" && mv "$t/r8" "$t/repo/work/PNTW01/recomp/rels.bin"
if "$kit" "$t/disc" -j 2 --solo-runtime > "$t/6a.log" 2>&1; then fail "--solo-runtime aceptó un rels.bin truncado"; fi
grep -q "cambió: rels.bin" "$t/6a.log" || { cat "$t/6a.log" | tail -5; fail "no dijo qué cambió"; }
"$kit" "$t/disc" -j 2 --dolphin-map "$t/good.map" > "$t/6b.log" 2>&1 || fail "pasada normal tras truncar"
grep -q "rels.bin no coincide con el manifiesto" "$t/6b.log" || fail "no detectó el truncado"
[ "$(stat -c %s "$pkg/rels.bin")" = "$full" ] || fail "empaquetó un rels.bin de otro tamaño"
echo "6: rels.bin truncado se detecta y se rehace"

# 7. cambia un REL (no el DOL): --solo-runtime se niega
python3 -I - "$t/disc/files/rels/m0300.rel" <<'P'
import sys
p = sys.argv[1]; d = bytearray(open(p, "rb").read()); d[-1] ^= 0xFF; open(p, "wb").write(d)
P
if "$kit" "$t/disc" -j 2 --solo-runtime > "$t/7.log" 2>&1; then fail "--solo-runtime con un REL cambiado"; fi
grep -q "cambió: rels_src" "$t/7.log" || fail "no detectó el REL cambiado"
"$kit" "$t/disc" -j 2 --dolphin-map "$t/good.map" > "$t/7b.log" 2>&1 || fail "pasada normal tras cambiar un REL"
echo "7: un REL cambiado obliga a la pasada normal"

# 8. módulos repartidos en dos carpetas: error claro, no un paquete a medias
mkdir -p "$t/disc/files/rels/sub"
mv "$t/disc/files/rels/m0500.rel" "$t/disc/files/rels/sub/"
if "$kit" "$t/disc" -j 2 --dolphin-map "$t/good.map" > "$t/8.log" 2>&1; then fail "aceptó RELs en dos carpetas"; fi
grep -q "repartidos en varias carpetas" "$t/8.log" || { tail -5 "$t/8.log"; fail "mensaje de carpetas"; }
mv "$t/disc/files/rels/sub/m0500.rel" "$t/disc/files/rels/" && rmdir "$t/disc/files/rels/sub"
echo "8: RELs en dos carpetas se rechazan"

# 9. el disco ya no trae RELs: el paquete no arrastra el rels.bin viejo
mv "$t/disc/files/rels" "$t/rels.aparte"
"$kit" "$t/disc" -j 2 --dolphin-map "$t/good.map" > "$t/9.log" 2>&1 || { tail -5 "$t/9.log"; fail "pasada sin RELs"; }
[ ! -e "$pkg/rels.bin" ] || fail "quedó el rels.bin de antes en el paquete"
echo "9: sin RELs no queda un rels.bin viejo"
# El manifiesto y hooks.txt son válidos, pero el emisor omitió KPADRead.
gen="$t/repo/work/PNTW01/recomp"
chunk=$(find "$gen/dol" -name 'chunk*.c' -print -quit)
sed -i '/if (dolrecomp_host_hook(ctx, 0x80003104u))/d' "$chunk"
if "$kit" "$t/disc" -j 2 --solo-runtime > "$t/10a.log" 2>&1; then fail "aceptó C sin KPADRead"; fi
grep -q "KPADRead llamadas=0" "$t/10a.log" || fail "no identificó el gancho perdido"
"$kit" "$t/disc" -j 8 --dolphin-map "$t/good.map" > "$t/10b.log" 2>&1 || fail "no reparó el C incompleto"
grep -q 'if (dolrecomp_host_hook(ctx, 0x80003104u))' "$chunk" || fail "no repuso la llamada"
echo "10: la verificación de llamadas detecta y repara el C incompleto"
echo "kit_wii: OK"
