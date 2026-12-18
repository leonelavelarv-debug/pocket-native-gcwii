# Respuesta a la segunda auditoría (versión 0.2.5)

La segunda auditoría revisó la 0.2.4 (`e549aab`). Cada hallazgo se reprodujo antes de
corregirlo. Las pruebas nuevas **fallan con la 0.2.4 y pasan con la 0.2.5**: se compilaron
contra los archivos de la 0.2.4 para comprobarlo.

Las cabeceras que incluye el código generado (`pn_cpu.h`, `pn_mem.h`, `pn_float.h`,
`pn_psq.h`, `pn_run.h`), los parches de DolRecomp y la parte de CMake que compila el juego
siguen idénticos. Por eso `--solo-runtime` reutiliza el C ya generado sin recompilarlo.

## Corregido

| Hallazgo | Qué pasaba | Qué hace ahora | Prueba |
|---|---|---|---|
| P0 · temporal truncado | Si `fflush` fallaba, Write devolvía los bytes aceptados, borraba el error y Close daba 0. El Rename publicaba un temporal de 2 bytes sobre la partida | El error queda en el descriptor hasta cerrar. Write y Close devuelven −108. El archivo queda marcado y su Rename se niega, así que la partida anterior sigue íntegra. Al reintentar bien, la marca se borra | `ios`: límite de tamaño del proceso (como la auditoría), destino intacto y luego reintento correcto |
| P0 · 636 REL | `find \| head -1` con `pipefail` moría por SIGPIPE después de generar los módulos (reproducido: salida 141). `ls chunks/*.c \| head -1` tenía el mismo riesgo | Sin tuberías con `head`. Se revisan **todos** los `generated.h`. Antes de Docker se exige que coincidan los RELs de entrada, los generados, los de `rels.bin` y los enlazados | `kit_wii`: disco Wii sintético con 636 RELs |
| P1 · escáner fallido | Una base de firmas dañada lanzaba una excepción y el kit seguía con los ganchos viejos | `sigscan` sale con 3 si faltan funciones y con 1 si falla. El kit se detiene con 1. Los ganchos se generan en una carpeta nueva y se publican juntos. Se descartan direcciones fuera del código del DOL | `kit_wii` paso 3 |
| Riesgo · otra ISO con el mismo ID | Se reutilizaba la extracción si existía `main.dol` | Manifiesto de la imagen (tamaño, fecha, huella del principio y del final). `--solo-runtime` comprueba que el `main.dol` sea el del C generado | inspección + `kit_wii` |
| P1 · AI pisaba IPC en Wii | Todo 0xCD iba a IPC con 10 bits: AI_CR (0xCD006C00) caía sobre PPCMSG | 0xCD006xxx es el espejo de DI/SI/EXI/AI; el resto de 0xCD es Hollywood. El DMA de audio usa 13 bits altos en Wii (MEM2) y DI acepta MEM2 | `hw_wii` |
| P1 · token GX | BP 0x47 y 0x48 interrumpían los dos | 0x47 solo actualiza el valor; 0x48 además interrumpe si está habilitado | `gp_flush` paso 4 |
| P1 · comparadores VI | Solo se miraba DI0 y siempre al principio del cuadro | DI0 a DI3 con su línea (VCT). Cuadro de dos campos (525/625 líneas) o de uno sin entrelazar. Un disparo por cuadro y comparador. La línea actual sale del mismo modelo | `hw_wii`: DI1 solo, dos cuadros, dos disparos |
| P1 · timebase | Una escritura de TBL/TBU se perdía en el siguiente evento | Desfase: el reloj sigue desde el valor que puso el juego | `hw_wii` |
| P2 · MotionPlus | Cada lectura descartada (< 0.5 ms) reiniciaba el reloj, así que muchas lecturas seguidas no movían la espada | La marca solo avanza al integrar | `wiimote`: 100 lecturas a 0.1 ms |
| P1 · borrado tras copiar | Se borraba toda la imagen con todas las máscaras abiertas | Solo el rectángulo copiado y escalado, con los permisos de color, alfa y profundidad del PE. Sin alfa en el formato, el alfa queda a 1 | `gles_batch` paso 3 (interior, exterior, sin permiso de color) |
| P1 · copia obsoleta | La huella cubría 4 KiB | Tamaño real según el formato de la copia y bloques del GX. Huella de los primeros 4 KiB y 32 bytes cada 512 del resto, una vez por cuadro | `gles_batch` paso 4 (RGBA8 128×128, escritura en +8 KiB) |
| P1 · textura que se expulsaba a sí misma | Se expulsaba antes de marcar el uso | Se marca antes. Al reciclar un hueco se evitan las texturas del cuadro actual | `gles_batch` paso 5 (4 × 4 MiB con presupuesto de 8) |
| **Nuevo, no estaba en la auditoría** | `tex_slot` paraba en el primer hueco. Al expulsar una entrada intermedia, perdía de vista texturas que seguían en la cadena y las duplicaba. Además, los destinos alineados a 64 KiB caían en el mismo sondeo | Busca la dirección en toda la cadena antes de usar un hueco, con hash de Fibonacci | apareció con el paso 4 de `gles_batch` |
| P1 · extracción sin main.dol | Un hueco de ceros y "arranque" en PC 0 | El disco no abre sin `sys/main.dol`. `boot_game` valida que las secciones estén en la RAM, que haya código y que la entrada esté dentro de él | `hw_wii` |
| P1 · error de DI ignorado (GC) | Un archivo ausente daba TCINT, "terminado" | DEINT con su máscara, y el comando 0xE0 devuelve 0x00031100 | `hw_wii` |
| P2 · salida del lanzador | `pm_finish` dejaba la salida en 0 | Se guarda la salida de `run.sh` y se devuelve después de `pm_finish` | inspección |

## Sigue pendiente

- Exceso de memoria con muchas copias **en uso en el mismo cuadro**: se tolera para no romper
  el dibujo, pero ahora se registra en `log.txt` (`budget_overflows`). Antes de cambiar el
  límite hace falta medir el conjunto vivo en el juego real.
- La huella de las copias muestrea: una escritura de la CPU que caiga entera entre dos
  muestras de 32 bytes no se detecta. Ver cada byte cuesta demasiado en la H700 sin un perfil.
- FAT/exFAT reales y SD llena física: probado con el límite de tamaño del proceso, no en la tarjeta.
- Validar los 636 módulos de la extracción real de SOUP01 (el kit ya comprueba los recuentos).
- Primera prueba en la consola y mediciones (ver ROADMAP).
