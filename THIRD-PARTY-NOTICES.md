# Avisos de terceros

## DolRecomp — GPL-3.0-or-later
Copyright (C) 2026 ExpansionPak. https://github.com/ExpansionPak/DolRecomp
Se usa como submódulo (`third_party/DolRecomp`) con el parche de
`patches/dolrecomp/`. `tests/fixture_generated.c` y `tests/test_cpu_generated.c`
salen de sus pruebas (`tests/test_c_execute.c` y su salida generada).

## Pocket Native / Zakuro — MIT
Copyright (c) 2026 fearkov, Copyright (c) 2026 whovian.
https://github.com/whovian64/pocket-native
`scripts/device/power.sh` está adaptado de su `scripts/device/power.sh`.
La idea de las páginas de ceros bajo demanda viene de
`engine/core/src/memory/fastmem.rs` (reescrita en C).

    Permission is hereby granted, free of charge, to any person obtaining a copy
    of this software and associated documentation files (the "Software"), to deal
    in the Software without restriction, including without limitation the rights
    to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
    copies of the Software, and to permit persons to whom the Software is
    furnished to do so, subject to the following conditions:

    The above copyright notice and this permission notice shall be included in all
    copies or substantial portions of the Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
    IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
    FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
    AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
    LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
    OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
    SOFTWARE.

## WiiCompiled — GPL-3.0
https://github.com/patchzyy/wiicompiled — referencia de diseño (base fija de
memoria para VA de 39 bits); no se copió código.

## zeldaret/ss — CC0 1.0
https://github.com/zeldaret/ss. `titles/SOUP01/soue01_symbols.txt` son
direcciones y tamaños de funciones de su `config/SOUE01/symbols.txt`;
las estructuras KPADStatus y OSModuleHeader siguen sus encabezados.

## Dolphin — GPL-2.0-or-later
https://github.com/dolphin-emu/dolphin. `kit/fetch-deps.sh` baja
`Data/Sys/totaldb.dsy` (base de firmas del SDK) a `third_party/`; no viene en
este repositorio. `pnwii.py` reimplementa su suma de firmas para leerla.
`runtime/hw/ax.c` sigue la distribución de los bloques de parámetros y de las
listas de órdenes del ucode AXWii de su HLE del DSP (AXWii.cpp, AXVoice.h,
AXStructs.h), reescrita en C.
`runtime/gx/gx_gles.c` (0.2.46) sigue la conversión de las copias del EFB a
textura de TextureConverterShaderGen.cpp (canales por formato, constantes de
intensidad YUV, profundidad en tres bytes) y la textura Z de
PixelShaderManager.cpp (pesos por tipo), reescritas en GLSL.

## Tuna Skyward / Tuna Kart (tuna_gx) — GPL-3.0
https://github.com/leonelavelarv-debug/tuna-skyward. De sus arreglos de
`tuna_gx` para Skyward Sword salieron las ideas de 0.2.46 (alfa del EFB en
RGB8, reinterpretar RGB8 <-> RGBA6, OR de RGB8 leyendo una copia del EFB,
copias de Z24 por canal); el código de aquí está escrito en C para el
renderizador de este proyecto, no se copió el suyo (C++).

## NWiiRecomp — no usado
Su licencia (no comercial, con restricciones heredables) es incompatible con
la GPL-3: no se copió ni se enlaza ningún archivo suyo.

## Documentación
Formatos de registros, texturas y comandos: YAGCD, WiiBrew y libogc
(documentación pública).
