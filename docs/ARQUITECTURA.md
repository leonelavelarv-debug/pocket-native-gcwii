# Arquitectura

```
 PC (WSL/Linux)                                   RG35XX H (Knulli + PortMaster)
 ───────────────                                  ──────────────────────────────
 tu disco ─► extraer ─► main.dol                   bin/<ID>/pocket-native-gcw
                │                                   │
                ▼                                   ├─ hilo CPU: código recompilado
         DolRecomp (C, indexado)                    │     memoria plana, psq en línea
                │                                   │     MMIO de GC (PI/VI/SI/DI/...)
                ▼                                   │     gather pipe ──► anillo 16 MiB
       generated/*.c + pn_cpu.h                     │                        │
                │                                   ├─ hilo GPU (principal) ◄┘
                ▼                                   │     CP/FIFO ► BP/CP/XF ► vértices
   Docker ARM64 (-mcpu=cortex-a53)                  │     ► lotes ► GLES 3.0 (Mali-G31)
                │                                   │     EFB en FBO, copias en la GPU
                ▼                                   └─ audio: SDL
       out/ports/  ───────── copiar ───────────►  ports/pocketnative-gcw/
```

## CPU (runtime/cpu)

**Memoria plana** (`pn_mem.h`): 1 GiB reservado en una base fija
(0x10_0000_0000, alcanzable con VA de 39 bits). Dirección del anfitrión =
base + (ea & 0x3FFFFFFF). Lo que se mapea: MEM1 (24 MiB), MEM2 (64 MiB, Wii),
caché L2 bloqueada. Lo demás da una página de ceros al primer toque.

Un `lwz` del juego, en el A53 (salida real de clang -mcpu=cortex-a53):

```
lsr  w8, w19, #25        ; ¿registro de hardware 0xCC/0xCD?
cmp  w8, #102
b.eq ruta_lenta          ; casi nunca
mov  x8, #0x1000000000   ; base
bfxil x8, x19, #0, #30   ; base | (ea & 0x3FFFFFFF)
ldr  w8, [x8]
rev  w8, w8              ; big-endian
```

**Gather pipe**: las escrituras a 0xCC008000 se copian en línea a un búfer;
solo al llenarse (64 KiB) se llama a una función. Es el camino de toda la
geometría.

**psq_l / psq_st**: en línea, con tabla de escalas; idéntico a DolRecomp
(200 000 casos al azar comparados).

**Float**: con `PN_FAST_FLOAT` (por defecto) `lfs/stfs` usan `fcvt`. Única
diferencia con el Gekko: NaN señalizadores salen silenciados y `stfs` sin
`frsp` previo redondea en vez de truncar. `float_exact = 1` en el perfil lo
desactiva.

**Despacho** (`pn_run.c`): caché de 16384 entradas → búsqueda indexada de
DolRecomp → alias de código copiado (ventanas de 32 bytes con hash contra el
DOL; así funcionan los vectores de excepción que el SO copia a 0x80000x00) →
`misses.txt`.

## Hardware (runtime/hw)

Se emulan los registros, no las funciones del SDK: el SO de Nintendo va
dentro del DOL ya recompilado. Implementado en la fase 1:

| Bloque | Qué hace |
|---|---|
| PI | causas/máscara de interrupción, punteros virtuales del FIFO, tipo de consola |
| VI | interrupción de pantalla por cuadro (59.94/50 Hz), línea actual |
| PE | finish y token (los avisa la GPU desde su hilo) |
| CP | siempre "FIFO vacío" (la GPU consume aparte) |
| SI | mandos de GC: ID, origen, sondeo; 4 puertos |
| DI | lecturas de disco (GameCube), inquiry, error |
| DSP/AI | saludo de arranque del DSP, tiempos e interrupción del DMA de audio |
| EXI | transferencias que terminan al instante (sin tarjeta de memoria) |
| Reloj | timebase = ciclos/12, decrementador, interrupciones externas |

Disco: ISO/GCM de GC directa, o carpeta extraída (GC o partición de Wii)
traducida por la FST.

## GPU (runtime/gx)

1. **FIFO** (`gx_fifo.c`): comandos CP/XF/BP, índices XF, listas de pantalla,
   primitivas; los comandos partidos entre entregas se completan después.
2. **Vértices** (`gx_vtx.c`): un plan por VCD+VAT (se rehace solo si cambian),
   formato fijo de anfitrión (float/RGBA8) con solo los atributos presentes.
3. **Shaders** (`gx_shader.c`): uno por configuración de TEV/XF, sin ramas,
   fragmento en `mediump` (fp16 al doble de ritmo en Bifrost), `discard` solo
   si la prueba de alfa puede fallar, iluminación y texgen por vértice.
   Validado: 4000 configuraciones al azar compilan como GLSL ES 3.00.
4. **Backend GLES** (`gx_gles.c`):
   - EFB en FBO a escala ajustable (1.0 = 640×528; 0.75 y 0.5 para juegos
     pesados) con la fila 0 arriba, como el hardware;
   - **lotes**: dibujos seguidos con el mismo estado = un `glDrawElements`;
   - buffers de streaming con `GL_MAP_UNSYNCHRONIZED_BIT` (sin esperas);
   - caché de programas en disco (`glProgramBinary`) + `precache.keys` por
     juego, que se compila antes de empezar a jugar;
   - texturas: RGB565 como `GL_RGB565` e I/IA como `GL_LUMINANCE_ALPHA`
     (2 bytes/píxel en vez de 4), hash a lo más una vez por cuadro, LRU con
     tope de 96 MiB;
   - copias del EFB quedan como texturas de GL con la dirección de destino;
     las copias a XFB se presentan directamente (encajadas a 4:3);
   - `glInvalidateFramebuffer` en la pantalla antes de presentar.

## Wii (runtime/wii, runtime/hle)

**IOS por IPC** (`ios.c`): el juego escribe la dirección de una petición en
HW_IPC_PPCMSG y pone X1; se acusa al momento (Y2) y la respuesta llega en el
siguiente tick (Y1), con la interrupción de IPC por Hollywood y PI.
`/dev/di` lee la partición ya extraída (sin AES), `/dev/fs` y las rutas de
NAND van a `data/<ID>/nand/`, que trae SYSCONF y setting.txt por defecto;
`/dev/es` da el ID del título; el Bluetooth se abre y nunca responde.

**Ganchos** (parche 0002 de DolRecomp): en las direcciones de
`hooks.txt`, el código generado pregunta primero a `dolrecomp_host_hook`;
si el runtime hace la función, pone `pc = lr` y vuelve.

**RELs en dirección fija** (`hle.c`, `kit/pnwii.py`):

```
 rels.arc ─u8─► *.rel ─relbase─► DolRecomp --rel-base B ─► C compilado en B..B+tamaño
     │                                   │ (bases en el registro)
     └───────── pnwii.py relpack ◄───────┘ imágenes reubicadas -> rels.bin
 juego: carga el REL en su montón y llama a OSLink(info, bss)
 HLE:   copia la imagen a su base fija, borra el BSS, deja el encabezado del
        juego con direcciones fijas y lo encadena a la lista de módulos
```

B se elige para que todo REL quede a menos de 32 MiB del código del DOL,
que es lo que alcanza un `bl` (REL24): justo encima de MEM1 (0x81800000) o,
si no caben (Skyward Sword tiene 636), justo debajo de 0x80000000, con 256
bytes entre RELs en vez de 64 KiB (parche 0003). Esa zona no existe en la
Wii: se mapea sin reservar memoria y solo ocupa RAM lo que está cargado.
Riesgo conocido: un juego que compruebe "puntero >= 0x80000000" vería mal
los datos de un REL colocado debajo de 0x80000000.

**Mando**: `KPADReadEx`/`KPADRead`/`WPADProbe`/`KPADGetMplsStatus` devuelven
un Wiimote + MotionPlus + Nunchuk hechos con el mando: la pose del Wiimote
sigue al stick derecho con suavizado, y su derivada es la velocidad angular
de la MotionPlus (un movimiento rápido = un tajo).

## Presupuesto en la H700

| Recurso | Uso |
|---|---|
| RAM | 88 MiB de RAM del invitado + ≤96 MiB de texturas + 16 MiB de anillo + binario. Cabe en 1 GiB con Knulli |
| Núcleos | CPU del juego, GPU, audio y sistema: uno cada uno (`taskset 2,3` para los dos hilos pesados) |
| GPU | EFB a 0.75 = 480×396 ≈ 190 mil píxeles, menos que el panel de 640×480 |

## Lo que NO hace todavía (honesto)

Ver ROADMAP.md: HLE de AX (audio), TEV indirecto, mipmaps, logic ops,
copias del EFB a RAM, saltar bucles ociosos. Y, sobre todo, la primera
prueba en la consola.
