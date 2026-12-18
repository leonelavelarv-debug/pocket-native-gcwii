#!/bin/sh
# Genera 1500 configuraciones de TEV/XF al azar y valida cada shader como
# GLSL ES 3.00 con glslang. Uso: validate_shaders.sh <test_gx> <glslang>
set -e
dir=$(mktemp -d)
"$1" "$dir" 1500 >/dev/null
bad=0
for f in "$dir"/*; do "$2" "$f" >/dev/null 2>&1 || { bad=$((bad+1)); echo "inválido: $f"; }; done
total=$(ls "$dir" | wc -l)
echo "shaders GLSL ES válidos: $((total-bad)) de $total"
rm -rf "$dir"
[ "$bad" -eq 0 ]
