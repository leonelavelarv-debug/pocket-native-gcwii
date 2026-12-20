#!/bin/sh
# test_rel_pipeline.sh <dolrecomp> <raíz del repo> <dir de DolRecomp/src> — prueba de RELs de punta a punta
set -e
dr="$1"; root="$2"; drsrc="$3"

run_case() {
pad="$1"; want="$2"
t=$(mktemp -d)
python3 -I "$root/tests/make_test_rel.py" "$t/rels" "$pad" >/dev/null
# la base vieja (0x84000000) deja el b al DOL fuera de alcance: DolRecomp debe negarse
if "$dr" --rel-base 0x84000000 "$t/rels" SOUP01 "$t/viejo" > "$t/viejo.txt" 2>&1; then
    echo "FALLA: 0x84000000 debió quedar fuera de alcance"; exit 1
fi
grep -q "out of range" "$t/viejo.txt"
base=$(python3 -I "$root/kit/pnwii.py" relbase "$t/main.dol" "$t/rels" --align 0x100)
echo "caso $want: base $base"
case "$want" in
    high) [ "$((base))" -eq "$((0x81800000))" ] || { echo "FALLA: se esperaba 0x81800000"; exit 1; } ;;
    low)  [ "$((base))" -lt "$((0x80000000))" ] && [ "$((base & 0xFFF))" -ne 0 ] || { echo "FALLA: se esperaba base baja no alineada"; exit 1; } ;;
esac
DOLRECOMP_REL_ALIGN=0x100 "$dr" --rel-base "$base" "$t/rels" SOUP01 "$t/out" > "$t/log.txt" 2>&1
python3 -I "$root/kit/pnwii.py" relpack "$t/log.txt" "$t/rels.bin"
python3 -I "$root/kit/pnwii.py" relglue "$t/out/generated/rels" "$t/glue"
R="$root/runtime"
cc -O1 -std=gnu11 -w -ffp-contract=off -DDOLRECOMP_CPU_HEADER='"pn_cpu.h"' -I"$t/out/generated/rels" -I"$drsrc" -I"$R" -I"$R/cpu" -I"$R/hle" \
   "$root/tests/test_rel_hle.c" "$R/hle/hle.c" "$R/hle/hle_native.c" "$R/hle/rel_find.c" "$R/cpu/pn_mem.c" "$R/cpu/pn_run.c" "$R/gx/gx_guest.c" "$drsrc/cpu/cpu.c" \
   "$t"/out/generated/rels/*/chunks/*.c "$t"/glue/*.c -lm -o "$t/test_rel_hle"
"$t/test_rel_hle" "$t/rels.bin" "$t/rels/a_first.rel" "$t/rels/b_second.rel" "$base"
rm -rf "$t"
}

# 1) RELs pequeños: ventana alta, 0x81800000
run_case 0 high
# 2) RELs grandes (9 MiB): ventana baja con base no alineada a página (auditoría P1)
run_case 0x900104 low
echo "rels_pipeline: ventana alta y baja OK"
