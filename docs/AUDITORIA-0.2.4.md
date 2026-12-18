# Respuesta a la auditoría del 18 de diciembre de 2026 (versión 0.2.4)

La auditoría revisó la revisión `2a5d4ac` (0.2.3). Cada hallazgo se comprobó contra el
código antes de tocarlo. Donde fue posible, la prueba nueva **falla con la 0.2.3 y pasa
con la 0.2.4**.

## Corregido

| Hallazgo | Qué pasaba | Qué hace ahora | Prueba |
|---|---|---|---|
| P0 · renombrado en NAND | `Rename` borraba el destino antes de mover el origen: con el temporal ausente, se perdía la partida | `rename()` directo (atómico en ext4, vfat y exfat). Si el sistema de archivos se niega, aparta el destino como `.pnbak` y lo restaura al fallar. `close` hace `fsync`. Las escrituras cortas devuelven error. `GetFileStats` da el tamaño real después de escribir | `ios`: origen ausente conserva el guardado, reemplazo deja el nuevo completo, tamaño tras escribir |
| P0 · último bloque GX retenido | El gather pipe solo se entregaba al llenarse 64 KiB, así que un `GXDrawDone` corto nunca llegaba al PE | Se entrega en `sync` (el enlazador envuelve `ppc_memory_fence`, sin tocar el C generado), al leer CP/PE/PI/VI y tras ~100 µs emulados con bytes pendientes. CP ya no dice "ocioso" con trabajo en el anillo | `gp_flush`: las tres vías, con el analizador GX real y la interrupción PE |
| P1 · REL con base no alineada | `pn_mem_map_extra` pasaba a `mmap` una base alineada a 0x100 | Mapea desde el inicio de la página hasta el final redondeado. Rechaza solapes con MEM1, MEM2 y L2C. `rels.bin` solo se publica si todo cargó. El frontend distingue "falta", "dañado" y "sin sitio" | `rels_pipeline`: ventana alta (0x81800000) y baja con base 0x7F6EFC00 |
| P1 · formato del lote | El lote guardaba un puntero al plan del VAT, que se reconstruye en el mismo sitio | El lote guarda una copia del formato y compara el formato completo al unir. Además, los vértices se acumulan en RAM: un mapeo de VBO y uno de IBO por lote, no dos por dibujo | `gles_batch` (Mesa llvmpipe): 12 → 16 → 12 bytes, paso consultado a GL |
| P1 · copias del EFB fuera del presupuesto | Las copias a textura sumaban memoria sin expulsar nada | Presupuesto común. Se expulsan primero texturas normales; luego copias sin uso en 120 cuadros; por encima de 1.5× el presupuesto, cualquier copia vieja. Una copia cuya RAM de destino reescribe la CPU deja de usarse | `gles_batch`: 340 destinos con presupuesto de 8 MiB → pico 11.9 MiB (antes 41 MiB) |
| P1 · CPU Gekko en Wii | Sin `titles.txt`, DolRecomp elegía GameCube | `--cpu broadway` (Wii) o `gekko` (GC) explícito para DOL y RELs; el kit comprueba `generated.h`. En el backend C solo cambian dos macros sin uso; importa para el backend LLVM (tamaño de MEM2) | kit simulado de punta a punta |
| P1 · lanzador con una sola ISO | `ls *.iso *.gcm` devolvía 2 si faltaba uno de los dos patrones | Matriz con `nullglob` y `nocaseglob`. Avisa si hay varias imágenes. Lo mismo en `run.sh` | `.ISO` en mayúsculas, sola |

## Riesgos de la tabla 4 que se atendieron

- **Recompilaciones**: huellas de contenido (disco, `hooks.txt`, binario de DolRecomp, parches, kit) en
  lugar de fechas. Una pasada sin cambios no regenera nada. Una con cambios regenera en una
  carpeta temporal y solo reemplaza los archivos distintos, así ninja no recompila de más.
  `--solo-runtime` reutiliza el C generado.
- **Ganchos imprescindibles**: sin OSLink o KPADRead el kit se detiene antes de horas de
  compilación (`PN_ALLOW_MISSING_HOOKS=1` para seguir igual).
- **Control de Wii**:
  - `KPADRead` con cantidad 0 no escribe nada.
  - La pose avanza con el tiempo emulado, no por lectura: dos lecturas en el mismo cuadro dan la misma muestra, y la trayectoria a 30 y a 60 lecturas por segundo coincide.
  - La entrada pasa entre hilos con un seqlock.
- **Disco**: un archivo corto o ausente en una extracción se avisa con ruta y desplazamiento, y la
  lectura falla. Los huecos entre archivos y el redondeo a 32 bytes siguen siendo ceros legítimos.
  `boot_game` comprueba cada lectura.
- **Diagnóstico**:
  - El proceso devuelve 3 si llega a código sin recompilar, e indica el PC.
  - `run.sh` propaga el código de salida y anota al principio de `log.txt` la escala efectiva, la energía, la afinidad y las variables `PN_*`.
  - Al salir se registran las entregas del gather pipe por causa.
- **Audio**: los bits de tasa de AI_CR estaban invertidos (DMAFR 1 = 32 kHz, AISFR 1 = 48 kHz).
  El frontend convierte con `SDL_AudioStream` cuando la tasa del juego no coincide con la del
  dispositivo.
- **Alfa de destino**: si la mezcla lee el alfa de origen, se conserva el alfa real (color correcto).
  El alfa guardado en el EFB queda aproximado en ese caso.

## Pendiente (en docs/ROADMAP.md)

- Prueba en la consola y medición de la meta de 30 FPS (no se deduce de pruebas en PC).
- VI: tomar 50/60 Hz de los registros del juego y contar cuadros distintos, no presentaciones.
- Subir solo las matrices que cambian; construir el índice de alias en la PC.
- Mezcla AX, TEV indirecto, mipmaps y copias del EFB a RAM.
