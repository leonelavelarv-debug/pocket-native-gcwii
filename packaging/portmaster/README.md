# Pocket Native GC/Wii

Juegos de GameCube/Wii recompilados a ARM64, no emulados.

- `bin/<ID>/pocket-native-gcw`: el juego recompilado (uno por juego).
- `games/<ID>/`: **tu** disco (ISO/GCM de GameCube o carpeta extraída con Dolphin).
- `data/<ID>/`: `log.txt`, `misses.txt`, caché de shaders y `profile.conf`.
- Crear `data/<ID>/fps` (archivo vacío) muestra fps y estadísticas en `log.txt`.

Controles (RG35XX H): A/B/X/Y como en el mando de GameCube por etiqueta,
L2/R2 = gatillos L/R, R1 = Z, stick derecho = stick C, Select+Start = salir.

`profile.conf` por juego:

```
scale = 0.75      # resolución interna: 1.0 = 640x528, 0.5 para juegos pesados
power = performance
float_exact = 0   # 1 = conversiones de float exactas (se lee al compilar)
```
