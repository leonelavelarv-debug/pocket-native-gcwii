#!/bin/bash
# run.sh <ID> <escala> <wii> — arranca un juego con su binario y su disco.
# Pocket Native GC/Wii — GPL-3.0-or-later.
dir="$(cd "$(dirname "$0")" && pwd)"
id="$1"; scale="${2:-1.0}"; wii="${3:-0}"
data="$dir/data/$id"
mkdir -p "$data/shaders"
# el disco: la carpeta extraída o la primera ISO/GCM que haya
disc="$dir/games/$id"
iso=$(ls "$disc"/*.iso "$disc"/*.gcm 2>/dev/null | head -1)
[ -n "$iso" ] && disc="$iso"
# ajustes del juego (profile.conf: scale=, power=)
power=performance
if [ -f "$data/profile.conf" ]; then
    s=$(sed -n 's/^scale *= *//p' "$data/profile.conf"); [ -n "$s" ] && scale="$s"
    p=$(sed -n 's/^power *= *//p' "$data/profile.conf"); [ -n "$p" ] && power="$p"
    # líneas PN_ALGO=valor: ajustes del runtime (idioma, MotionPlus...)
    while IFS='=' read -r k v; do
        case "$k" in PN_*) export "$k=$v" ;; esac
    done < <(grep -E '^PN_[A-Z_]+=' "$data/profile.conf" | tr -d ' \r')
fi
args=(--scale "$scale" --data "$data")
[ "$wii" = 1 ] && args+=(--wii)
[ -f "$data/fps" ] && args+=(--fps)
"$dir/power.sh" "$power"
# un núcleo menos ocupado por el sistema: el hilo del CPU va al 3, la GPU al 2
command -v taskset >/dev/null && pin="taskset -c 2,3" || pin=""
$pin "$dir/bin/$id/pocket-native-gcw" "$disc" "${args[@]}" > "$data/log.txt" 2>&1
status=$?
[ $status -ne 0 ] && { echo "salida $status"; dmesg | grep -iE "segv|fault|killed" | tail -5; } >> "$data/log.txt"
"$dir/power.sh" normal
exit 0
