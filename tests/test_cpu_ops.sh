#!/bin/sh
# Recompila el DOL de prueba con DolRecomp real para Broadway y para Gekko y
# corre test_cpu_ops contra cada uno. Uso: test_cpu_ops.sh <dolrecomp> <repo> <src de DolRecomp>
set -eu
dr="$1"; root="$2"; drsrc="$3"
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
python3 -I "$root/tests/make_cpu_ops_dol.py" "$t/ops.dol"
R="$root/runtime"
for cpu in broadway gekko; do
    if [ $cpu = gekko ]; then set -- --gamecube "$t/ops.dol"; else set -- "$t/ops.dol" PNTW01; fi
    DOLRECOMP_DISPATCH_LOOKUP=indexed "$dr" --cpu "$cpu" "$@" "$t/$cpu" > "$t/$cpu.log" 2>&1
    gen=$(dirname "$(find "$t/$cpu" -name generated.h -print -quit)")
    cc -O2 -std=gnu11 -w -ffp-contract=off -DPN_FAST_FLOAT=1 -DDOLRECOMP_CPU_HEADER='"pn_cpu.h"' \
       -I"$gen" -I"$drsrc" -I"$R" -I"$R/cpu" \
       "$root/tests/test_cpu_ops.c" "$R/cpu/pn_mem.c" "$R/cpu/pn_run.c" "$drsrc/cpu/cpu.c" "$gen"/chunks/*.c \
       -lm -o "$t/test_$cpu"
    "$t/test_$cpu" "$t/ops.dol" "$( [ $cpu = broadway ] && echo wii || echo gc )"
done
