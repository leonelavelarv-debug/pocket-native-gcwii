# Respuesta a la tercera auditoría (versión 0.2.6)

La tercera auditoría revisó la 0.2.5 (`67774fc`). Cada hallazgo se reprodujo antes de
corregirlo. Las pruebas nuevas **fallan con la 0.2.5 y pasan con la 0.2.6**: se compilaron
contra los archivos de la 0.2.5 para comprobarlo.

Siguen idénticos:
- las cabeceras que incluye el código generado (`pn_cpu.h`, `pn_mem.h`, `pn_float.h`,
  `pn_psq.h`) y `pn_run.h`, que incluye cada archivo de enlace de RELs;
- los parches de DolRecomp;
- la parte de CMake que compila el juego.

Por eso `--solo-runtime` reutiliza el C ya generado sin recompilarlo. Las APIs nuevas del
despachador van en `pn_run_ext.h`.

## Corregido

| Hallazgo | Qué pasaba | Qué hace ahora | Prueba |
|---|---|---|---|
| **dcbst, dcbf, dcbi, icbi** | DolRecomp las delega en `instruction_fallback`, que nadie instalaba: excepción de programa y salto a 0x700 antes del primer cuadro | `pn_cpu_attach` instala un manejador. dcbst y dcbf hacen una barrera (la GPU lee la RAM desde otro hilo). dcbi no hace nada, porque la memoria es coherente. icbi invalida ese bloque en el despachador. El PC avanza 4. Cualquier otra instrucción sigue siendo ilegal | `cpu_ops`: 8/8 rutinas con DolRecomp real, Broadway y Gekko (con la 0.2.5: 4/8 y 0x700) |
| Despachador con código reescrito | Un alias se resolvía por dirección y no volvía a mirar el contenido: A → B daba 1, 1 | Las entradas de alias guardan la huella de sus 32 bytes y se comprueban en cada acierto; las entradas directas no pagan nada. `pn_lookup_invalidate` para icbi y para OSLink/OSUnlink | `cpu_ops`: A → B → A = 1, 2, 1 |
| Diagnóstico de excepciones | Un salto a 0x700 se confundía con "código sin recompilar" (salida 3) | El registro da SRR0, SRR1 y la instrucción. Salida **6** | inspección |
| Kit · ganchos | Se publicaban antes de comprobarlos: un fallo dejaba `hooks.conf` sin KPADRead y un `--solo-runtime` posterior empaquetaba el juego sin mando | Se comprueban en la carpeta nueva; si faltan, se conservan los de la última pasada buena | `kit_wii` 5 |
| Kit · manifiesto | `--solo-runtime` solo miraba el DOL. Un `rels.bin` truncado pasaba con "sin cambios" | `manifest.txt` con las huellas de CPU, DOL, origen de los RELs, ganchos y `rels.bin`. La pasada normal rehace un `rels.bin` que no coincide; `--solo-runtime` se niega y dice qué cambió | `kit_wii` 6 y 7 |
| Kit · RELs en varias carpetas | Se procesaba solo la carpeta del primer `.rel` y los recuentos coincidían igual | Se rechaza con un error claro. Además, los IDs de `rels.bin` deben ser los mismos que los de la entrada (`pnwii.py relids`) | `kit_wii` 8 |
| Kit · artefactos viejos | Sin RELs en el disco, el paquete conservaba el `rels.bin` anterior | Se borran los generados y el paquete solo lleva lo de esta compilación | `kit_wii` 9 |
| Kit · Ctrl+C | `docker run` sin `--init`: el `bash` del contenedor ignoraba la señal | `--init` | — |
| Alias de 256 MiB | Con código en MEM1 y en MEM2 se copiaba e indexaba el hueco entre las secciones | Cada sección de código se guarda por separado y el índice no cruza secciones (tope de 64 MiB) | `disc_boot`, `cpu_ops` |
| DOL truncado | Una sección más allá del final de `main.dol` se completaba con ceros | Cada sección tiene que caber en el archivo; también se comprueban el FST frente a `fst.bin` y el BSS frente a la RAM | inspección + `disc_extent` |
| GX y datos en un REL | La GPU solo podía leer MEM1 y MEM2 | También las zonas de RELs mapeadas, ni una dirección más (`gx_guest.c`) | `rels_pipeline` en las dos ventanas |
| Reenlace en la ventana baja | Se distinguía "desplazamiento o absoluto" con 0x80000000; en 0x7F... OSLink → OSUnlink → OSLink volvía a desplazar | Los desplazamientos salen siempre de la cabecera original del REL (en `rels.bin`): reenlazar es idempotente | `rels_pipeline`: 3 ciclos en las dos ventanas |
| `rels.bin` dañado | Avisaba y seguía | Se detiene con salida **5** | inspección |
| NAND · reintento parcial | Cerrar tras escribir 1 byte borraba la marca y la partida quedaba en 2 bytes | La marca recuerda el tramo fallido y solo se borra cuando escrituras correctas lo cubren entero, o al crear o borrar el archivo. Vive en `<archivo>.pnbad`, así que sobrevive a un reinicio y no tiene límite de entradas. Si con la SD llena tampoco cabe la marca, hay que rehacer el archivo completo. `ReadDir` no la enseña | `ios`: fallo, reintento parcial, reinicio de IOS y reintento completo |
| Paleta C14X2 | Se vigilaban 512 bytes y una vez por cuadro: la entrada 300 se quedaba congelada | Cada carga de TLUT sube una generación y las texturas con paleta se recomprueban en el mismo cuadro, con el tamaño del formato (32 B, 512 B o 32 KiB) | `gles_batch` 6 |
| Tabla de programas llena | Al 75 % devolvía NULL para siempre y se dibujaba con el programa anterior | Se vacía y se recarga (la caché de binarios lo abarata). Un programa que no compila se recuerda y su dibujo se omite. Contadores separados de cargados, compilados, fallidos y vaciados | `gles_batch` 7 (capacidad 16 en la prueba) |
| Precarga | Solo contaba si había función de progreso | Cuenta siempre (`precache_keys`) | `gles_batch` 8 |
| Audio | Cada DMA se recortaba a 8192 cuadros | Se procesa en tramos de 4096. Lo que se descarta por cola llena se cuenta y sale en el registro | compila sin avisos; sin SDL en el entorno de pruebas |
| Concurrencia | Salida `volatile` sin atómicas, mando con seqlock y `memcpy`, registros PE escritos desde el hilo de la GPU | Salida con atómicas, mando con mutex, y PE por eventos atómicos que el hilo de la CPU aplica en orden | ThreadSanitizer sin avisos en un ensayo de dos hilos |

## Sigue pendiente

- **Huella de las copias del EFB**: muestrea 32 bytes cada 512. Una escritura de la CPU que caiga
  entera entre dos muestras no se detecta (la auditoría lo confirmó a +8256). Ver cada byte en
  cada cuadro cuesta demasiado en la H700 sin medirlo antes.
- Exceso de memoria con muchas copias en uso en el mismo cuadro: se tolera y se registra.
- SD real (FAT/exFAT), corte de corriente y SD llena física.
- El DOL europeo y los 636 módulos reales de SOUP01: el kit los comprueba, pero falta la prueba en la consola.
- Medición de FPS en la RG35XX H.
