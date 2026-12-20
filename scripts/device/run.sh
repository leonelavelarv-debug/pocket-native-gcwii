#!/bin/bash
# run.sh <ID> <escala> <wii> — arranca un juego con su binario y su disco.
# Pocket Native GC/Wii — GPL-3.0-or-later.
dir="$(cd "$(dirname "$0")" && pwd)"
id="$1"; scale="${2:-1.0}"; wii="${3:-0}"
data="$dir/data/$id"
mkdir -p "$data/shaders"
# el disco: la carpeta extraída o la primera ISO/GCM que haya
disc="$dir/games/$id"
shopt -s nullglob nocaseglob
images=("$disc"/*.iso "$disc"/*.gcm)
shopt -u nullglob nocaseglob
[ ${#images[@]} -gt 0 ] && disc="${images[0]}"
# ajustes del juego (profile.conf: scale=, power=)
power=performance
if [ -f "$data/profile.conf" ]; then
    s=$(sed -n 's/^scale *= *//p' "$data/profile.conf" | tr -d ' \r'); [ -n "$s" ] && scale="$s"
    p=$(sed -n 's/^power *= *//p' "$data/profile.conf" | tr -d ' \r'); [ -n "$p" ] && power="$p"
    # líneas PN_ALGO=valor: ajustes del runtime (idioma, MotionPlus...)
    while IFS='=' read -r k v; do
        case "$k" in PN_*) export "$k=$v" ;; esac
    done < <(grep -E '^PN_[A-Z_]+=' "$data/profile.conf" | tr -d ' \r')
fi
args=(--scale "$scale" --data "$data")
# binario con contadores (kit --pgo-generar): el perfil se escribe al salir en data/<ID>/perfil
export GCOV_PREFIX="$data/perfil" GCOV_PREFIX_STRIP=1
[ "$wii" = 1 ] && args+=(--wii)
[ -f "$data/fps" ] && args+=(--fps)
"$dir/power.sh" "$power"
# un núcleo menos ocupado por el sistema: el hilo del CPU va al 3, la GPU al 2
command -v taskset >/dev/null && pin="taskset -c 2,3" || pin=""
{
    echo "pocket-native-gcw $id | disco: $disc"
    echo "escala efectiva: $scale (perfil > lanzador) | energía: $power | afinidad: ${pin:-ninguna}"
    env | grep -E '^PN_' | sort
    echo "----"
} > "$data/log.txt"
$pin "$dir/bin/$id/pocket-native-gcw" "$disc" "${args[@]}" >> "$data/log.txt" 2>&1
status=$?
case $status in
    0) ;;
    3) echo "salida 3: dirección sin código o retorno inválido (ver misses.txt)" >> "$data/log.txt" ;;
    5) echo "salida 5: rels.bin dañado o sin sitio en memoria; vuelve a compilar con el kit" >> "$data/log.txt" ;;
    6) echo "salida 6: excepción del procesador sin manejar (SRR0 e instrucción arriba)" >> "$data/log.txt" ;;
    *) { echo "salida $status"; dmesg 2>/dev/null | grep -iE "segv|fault|killed" | tail -5; } >> "$data/log.txt" ;;
esac
"$dir/power.sh" normal
exit $status
