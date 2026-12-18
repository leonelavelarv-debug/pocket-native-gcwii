#!/bin/sh
# power.sh saver|balanced|performance|normal — velocidades de CPU, GPU y
# memoria para el juego; normal devuelve lo que tenía el sistema.
#
# Adaptado de scripts/device/power.sh de Pocket Native (MIT,
# Copyright (c) 2026 fearkov, whovian). En la H700 con Knulli el
# gobernador de la GPU se queda en 240 MHz si no se le sube el mínimo:
# eso solo ya duplica los cuadros en juegos 3D.
cpu=/sys/devices/system/cpu/cpufreq/policy0
gpu=$(ls -d /sys/class/devfreq/*gpu* 2>/dev/null | head -1)
dmc=/sys/devices/platform/dmc/devfreq/dmc
set_to() { if [ "$(id -u)" = 0 ]; then echo "$2" > "$1"; else echo "$2" | sudo -n tee "$1" >/dev/null; fi 2>/dev/null; }
saved=/tmp/pn-gcw-governors
governor() { cat "$1/$2" 2>/dev/null || echo -; }
[ "$1" = normal ] || [ -f "$saved" ] || echo "$(governor "$cpu" scaling_governor) $(governor "$gpu" governor) $(governor "$dmc" governor) $(governor "$gpu" min_freq)" > "$saved"
case "$1" in
    performance) governors="performance performance performance" ;;
    balanced) governors="schedutil performance performance" ;;
    saver) governors="schedutil simple_ondemand -" ;;
    *) [ -f "$saved" ] || exit 0; governors=$(cat "$saved"); rm -f "$saved" ;;
esac
set -- "$1" $governors
set_to "$cpu/scaling_max_freq" "$(cat "$cpu/cpuinfo_max_freq")"
[ "$2" = - ] || set_to "$cpu/scaling_governor" "$2"
[ -n "$gpu" ] && [ "$3" != - ] && set_to "$gpu/governor" "$3"
case "$1" in
    performance|balanced) [ -n "$gpu" ] && set_to "$gpu/min_freq" "$(cat "$gpu/max_freq" 2>/dev/null)" ;;
    *) [ -n "$gpu" ] && [ "${5:--}" != - ] && set_to "$gpu/min_freq" "$5" ;;
esac
[ "$4" = - ] || [ ! -d "$dmc" ] || set_to "$dmc/governor" "$4"
echo "energía $1: cpu $(governor "$cpu" scaling_governor) $(governor "$cpu" scaling_cur_freq) kHz, gpu $(governor "$gpu" governor) $(governor "$gpu" cur_freq) Hz"
exit 0
