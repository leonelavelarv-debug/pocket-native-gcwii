# Análisis de los repositorios

Revisión del código (no solo de los README) de los siete repositorios pedidos y
de tres complementos encontrados en la red, con lo que cada uno aporta a un
"Pocket Native" de GameCube/Wii para la Anbernic RG35XX H (Allwinner H700:
4× Cortex-A53 a 1.5 GHz en orden, Mali-G31 MP2, 1 GiB de RAM, sin Vulkan en
Knulli).

## Resumen

| Repo | Qué es | Licencia | Qué tomamos |
|---|---|---|---|
| whovian64/pocket-native | 3DS recompilado para portátiles baratas (fork de Zakuro + 3dsrecomp) | MIT | **La filosofía y el producto**: recompilar en la PC, runtime mínimo en la consola, perfiles por juego, lista de shaders precompilados, `power.sh`, ciclo de "lo que faltó se anota" |
| fearkov/zakuro | Emulador HLE de 3DS en Rust que corre código AOT | MIT | El modelo híbrido (código recompilado + respaldo), *fastmem* con páginas de ceros bajo demanda |
| fearkov/3dsrecomp | Recompilador ARM→C de 3DS | (sin archivo de licencia) | Ideas: interfaz estable entre código generado y anfitrión, verificación contra intérprete, overrides en C. **No se copia código** (sin licencia = todos los derechos reservados) |
| patchzyy/wiicompiled | Mario Kart Wii estático (traductor C# + runtime C++ + Aurora) | GPL-3.0 | Ideas del traductor: ráfagas del gather pipe, base fija de memoria para VA de 39 bits, PGO. Su runtime es específico de MKWii |
| chrissotraidis/wiicompiled | Fork de WiiCompiled para KartPad (iOS/Android/tvOS) | GPL-3.0 | Cómo se separa por plataforma; recorte de CPU en display lists y mezcla AX |
| BlackLineInteractive/NWiiRecomp | Recompilador + runtime genérico con rasterizador propio | **Licencia propia no comercial** | Solo como referencia de arquitectura (MMIO genérico, intérprete de respaldo). **Incompatible con GPL-3**: no se enlaza ni se copia |
| ExpansionPak/DolRecomp | Recompilador PPC (GC/Wii/Wii U) a C o LLVM, solo CPU | GPL-3.0 | **El recompilador del proyecto** (submódulo + parche) |

Complementos encontrados:

| Repo | Para qué sirve aquí |
|---|---|
| ExpansionPak/ModernGekko-Template | Muestra cómo se usa DolRecomp de punta a punta. Su runtime (ModernGekko) es un núcleo de Dolphin: demasiado pesado para la H700, no se usa |
| dorPXP/driftdroid | Port de WiiCompiled a Android con respaldo GLES, notas de rendimiento ("el hilo del juego es el límite", PGO, escalado térmico). Confirma que en ARM el cuello es la CPU |
| sp00nznet/gcrecomp | Toolkit de recompilación de GC (MIT) con ports de Ikaruga/Wind Waker: referencia de cobertura de desensamblado |

## 1. Pocket Native (whovian64) — el modelo a seguir

Lo que hace que 3DS corra en una R36S (A35 + Mali-G31, más débil que la H700):

- **Todo el trabajo pesado en la PC**: el kit recompila y además *precompila
  la lista de shaders* (`recompiler/src/precache`, `titles/*/shaders.txt`).
- **ARM64 escrito a mano por el recompilador** (`codegen/a64.rs`, 3168 líneas):
  registros del invitado fijos en registros del A53 (`w0-w14` = r0-r14,
  `x19` contexto, `x20` base de memoria, `w21` presupuesto). Es la razón de
  su velocidad; para PowerPC (32 GPR + 32 FPR pareados) esa asignación fija
  no cabe en los 31 registros de ARM64, así que aquí se usa el backend C de
  DolRecomp más un encabezado en línea (ver ARQUITECTURA.md) y, como paso
  siguiente, el backend LLVM con el perfil `cortex-a53` que añade nuestro parche.
- **Frontend sin escritorio**: KMS, evdev, ALSA. Aquí SDL2 con KMSDRM, que es
  lo que Knulli trae y usa PortMaster; se puede bajar a KMS directo después.
- **`power.sh`**: en la H700 con Knulli el gobernador deja la GPU en 240 MHz
  sin carga aparente; subir `min_freq` al máximo duplica los cuadros. Se adaptó.
- **Perfiles por juego** (`titles/<id>/profile.toml`) y **modo sonda**.
- **Ciclo de retroalimentación**: el juego anota dónde tuvo que interpretar y
  la siguiente compilación lo incluye. Aquí `misses.txt`.

## 2. Zakuro y 3dsrecomp

- `engine/core/src/memory/fastmem.rs`: reserva todo el espacio del invitado y
  pone páginas de ceros cuando el juego toca memoria sin mapear. Lo adoptamos.
- 3dsrecomp verifica cada función recompilada contra el intérprete desde el
  mismo estado. Aquí hicimos lo mismo a menor escala: las pruebas comparan la
  ruta rápida de memoria y `psq_l/psq_st` contra la ruta de referencia de
  DolRecomp con 200 000 casos al azar.
- 3dsrecomp no tiene archivo de licencia: se usan las ideas, no el código.

## 3. WiiCompiled (patchzyy) y su fork KartPad (chrissotraidis)

- Traductor en C# muy optimizado (`CodeGen/`: elisión de banderas, caché de
  registros en hojas, *GQR hoisting*, ráfagas del gather pipe), pero el
  **runtime está hecho para Mario Kart Wii** (`boot_race.cpp`,
  `motion_trick.cpp`, `egg_decomp.cpp`, HLE de funciones del SDK por
  dirección). No es un recompilador general.
- Gráficos con **Aurora sobre WebGPU/Dawn** (D3D12/Vulkan/Metal). Sus mínimos
  (GTX 1650) los fija la API, no el juego. Sin Vulkan en Knulli, Dawn por
  GLES es otra capa encima de GLES: por eso aquí el backend es GLES directo.
- `guest_flat_memory.h`: base fija en 64 GiB en AArch64 porque los núcleos
  con VA de 39 bits ignoran pistas más altas. Adoptado.
- KartPad confirma que el trabajo por plataforma es en el runtime, no en el
  traductor, y que la mezcla AX y las display lists son los puntos calientes.

## 4. NWiiRecomp

- Arquitectura interesante y la más "universal": MMIO a nivel de registros
  (VI, DI, SI, EXI, DSP, AI, IPC), intérprete PPC para código que no está en
  el DOL, IOS HLE, rasterizador propio con un **uber-shader de TEV** en
  GLSL 3.30 de escritorio.
- Para la Mali-G31 un uber-shader es mala idea (bucles y ramas por píxel);
  aquí se generan shaders especializados.
- **Licencia**: "MIT modificada" no comercial que obliga a distribuir las
  obras derivadas con las mismas restricciones. Eso choca con la GPL-3 de
  DolRecomp y WiiCompiled (la GPL prohíbe restricciones añadidas). No se
  copió ni una línea; el diseño del MMIO genérico se escribió desde la
  documentación pública (YAGCD, WiiBrew).

## 5. DolRecomp — por qué es la base

- General (GC, Wii, Wii U), en C11, GPL-3, con pruebas (20 de ctest pasan).
- Solo CPU: el runtime es nuestro, que es justo lo que se quiere optimizar.
- Backend C portátil y backend LLVM con objetivos `aarch64`/`aarch64-a57`.

Hallazgos al leer el código generado:

1. **Cada acceso a memoria es una llamada a función** (`mem_read32(ctx, ea)`
   fuera de línea, con comparación de rangos y callbacks). En un A53 en orden
   es lo más caro del código generado. → `pn_cpu.h` lo vuelve en línea:
   2.4× más rápido en una PC en el bucle de prueba de DolRecomp (1.40× de mediana en la auditoría independiente; no predice FPS en la H700).
2. **`psq_l/psq_st` llama a `ldexp` por elemento**. → tabla de escalas.
3. **La búsqueda de funciones es lineal por defecto** (`if` encadenados).
   Tiene un modo indexado escondido (`DOLRECOMP_DISPATCH_LOOKUP=indexed`) que
   el kit activa, y delante pusimos una caché de 16384 entradas.
4. Las conversiones de float bit a bit tienen ramas; el parche permite al
   anfitrión dar las suyas (`fcvt`).
5. No hay perfil LLVM para núcleos en orden; el parche añade `aarch64-a53`.
6. Si la dirección de entrada no es etiqueta, la función vuelve sin avanzar
   (bucle infinito en el despachador). → detección en `pn_run`.

## 6. Un problema que encontramos y que afecta a cualquier "fastmem" con espejos

Mapear la misma RAM en 0x00…, 0x80… y 0xC0… (como hace la mayoría) deja al
compilador ver dos punteros distintos para la misma memoria. Con GCC -O2 una
escritura a `0x80001000` y una lectura de `0xC0001000` se reordenaron en
nuestras pruebas y la lectura devolvió el valor viejo. La solución: una sola
vista física (`ea & 0x3FFFFFFF`), una instrucción `and` por acceso.

## Fuentes

- https://github.com/whovian64/pocket-native
- https://github.com/fearkov/zakuro
- https://github.com/fearkov/3dsrecomp
- https://github.com/patchzyy/wiicompiled
- https://github.com/chrissotraidis/wiicompiled
- https://github.com/BlackLineInteractive/NWiiRecomp
- https://github.com/ExpansionPak/DolRecomp
- https://github.com/ExpansionPak/ModernGekko-Template
- https://github.com/dorPXP/driftdroid
- https://github.com/sp00nznet/gcrecomp
- YAGCD (Yet Another GameCube Documentation) y WiiBrew
