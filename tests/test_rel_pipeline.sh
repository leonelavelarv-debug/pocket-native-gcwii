#!/bin/sh
# test_rel_pipeline.sh <dolrecomp> <raíz del repo> <dir de DolRecomp/src> — prueba de RELs de punta a punta
set -e
dr="$1"; root="$2"; drsrc="$3"
t=$(mktemp -d)
python3 -I "$root/tests/make_test_rel.py" "$t/rels" >/dev/null
"$dr" --rel-base 0x84000000 "$t/rels" SOUP01 "$t/out" > "$t/log.txt" 2>&1
python3 -I "$root/kit/pnwii.py" relpack "$t/log.txt" "$t/rels.bin"
python3 -I "$root/kit/pnwii.py" relglue "$t/out/generated/rels" "$t/glue"
R="$root/runtime"
cc -O1 -std=gnu11 -w -ffp-contract=off -DDOLRECOMP_CPU_HEADER='"pn_cpu.h"' -I"$t/out/generated/rels" -I"$drsrc" -I"$R" -I"$R/cpu" -I"$R/hle" \
   "$root/tests/test_rel_hle.c" "$R/hle/hle.c" "$R/hle/rel_find.c" "$R/cpu/pn_mem.c" "$R/cpu/pn_run.c" "$drsrc/cpu/cpu.c" \
   "$t"/out/generated/rels/*/chunks/*.c "$t"/glue/*.c -lm -o "$t/test_rel_hle"
"$t/test_rel_hle" "$t/rels.bin" "$t/rels/a_first.rel" "$t/rels/b_second.rel"
rm -rf "$t"
