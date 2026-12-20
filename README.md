# Pocket Native GC/Wii

Juegos de GameCube y Wii **recompilados a ARM64** para la Anbernic
RG35XX H con Knulli (y otras H700/RK3566 con PortMaster). No es un emulador:
el código PowerPC del juego se traduce una sola vez en tu PC con
[DolRecomp](https://github.com/ExpansionPak/DolRecomp) y en la consola corre
como un programa nativo, con un runtime pequeño hecho para Cortex-A53 y
Mali-G31.

La idea es la de [Pocket Native](https://github.com/whovian64/pocket-native)
para 3DS: todo lo pesado en la PC, solo lo indispensable en la consola.

> No trae código, datos ni shaders de Nintendo. Necesitas tu propio disco.

## Estado (0.2.46)

Base completa y probada en la PC; **todavía sin juego comercial arrancado**.
Ver [docs/ROADMAP.md](docs/ROADMAP.md).

| Parte | Estado |
|---|---|
| CPU: memoria plana, psq/float en línea, despacho con caché | ✅ probado contra DolRecomp |
| Hardware de GameCube (PI, VI, PE, SI, DI, AI, DSP, EXI) | ✅ fase 1 |
| GPU: FIFO, vértices, texturas, TEV→GLSL ES, GLES 3.0 | ✅ fase 1 (sin TEV indirecto ni mipmaps) |
| Disco: ISO de GC, carpeta extraída de GC/Wii | ✅ |
| Wii: IOS (disco, NAND, SYSCONF), RELs en dirección fija, Wiimote/Nunchuk/MotionPlus sintéticos | ✅ 0.2.0 |
| Correcciones de la auditoría del 18-12-2026 (guardados, gather pipe, RELs, lotes, EFB) | ✅ 0.2.4 ([detalle](docs/AUDITORIA-0.2.4.md)) |
| Segunda auditoría (guardados truncados, kit con 636 RELs, AI/IPC, VI, borrado EFB, texturas) | ✅ 0.2.5 ([detalle](docs/AUDITORIA-0.2.5.md)) |
| Tercera auditoría (instrucciones de caché, integridad del kit, RELs, NAND, paletas, concurrencia) | ✅ 0.2.6 ([detalle](docs/AUDITORIA-0.2.6.md)) |
| Cuarta auditoría (registros, temporizador, guardados, despacho, ganchos y texturas) | [Correcciones y actualización](docs/CORRECCIONES-AUDITORIA-4.md) |
| Zelda Skyward Sword (SOUP01): perfil, controles, búsqueda de funciones | ✅ listo para la primera prueba |
| Audio (AX de Wii en HLE: voces ADPCM/PCM, mezcla principal; sin reverberación) | ✅ 0.2.38 (primera versión) |

## Por qué es rápido en la H700

- Cada `lwz` del juego es un `ldr` + `rev` en línea (DolRecomp llama a una
  función por acceso). En el microbenchmark de cargas: 2.4× en una PC y
  **1.40× (mediana de 7)** en la auditoría independiente. Es un bucle pequeño
  y repetido: indica la dirección, no predice FPS en la Cortex-A53.
- Una sola vista física de la RAM: sin los errores de alias de los espejos.
- Shaders especializados por configuración de TEV, en fp16 (`mediump`).
- Dibujos agrupados en lotes, buffers sin sincronización, texturas de 16 bits.
- CPU y GPU en hilos separados; la GPU nunca espera al CPU ni al revés
  salvo cuando el juego lo pide (PE finish/token).
- `power.sh` sube el reloj mínimo de la GPU (Knulli la deja en 240 MHz).

## Uso rápido

En WSL (Ubuntu) con Docker Desktop:

```bash
kit/fetch-deps.sh                                   # DolRecomp + parche
kit/build-game.sh "/mnt/c/juegos/MiJuego.iso"       # GameCube
kit/build-game.sh /mnt/c/juegos/SOUP01 --wii        # Skyward Sword (carpeta extraída)
```

Copia `out/ports/*` a la carpeta `ports` de la tarjeta y tu disco a
`ports/pocketnative-gcw/games/<ID>/`. Detalles en
[docs/COMPILAR.md](docs/COMPILAR.md).

### Optimización guiada por perfil (PGO)

Dos compilaciones completas y una partida en medio:

1. `kit/build-game.sh /mnt/c/juegos/SOUP01 --wii --pgo-generar` y copia el port a la consola.
   Ese binario lleva contadores y va más lento.
2. Juega 10-15 minutos por lo que quieras que vaya rápido (intro, título, menús, juego) y sal
   con Select + Start. Si el juego se cuelga o se mata el proceso, no se escribe el perfil.
3. Copia `ports/pocketnative-gcw/data/<ID>/perfil/*.gcda` de la consola a `pgo/<ID>/` en el repo
   (la carpeta no se sube a git).
4. `kit/build-game.sh /mnt/c/juegos/SOUP01 --wii --pgo-usar` y copia el port.

El perfil vale mientras no cambie el C generado del juego. Después de una compilación sin
perfil, la siguiente con `--pgo-usar` vuelve a compilar todo.

## Documentos

- [docs/ANALISIS.md](docs/ANALISIS.md): qué se tomó de cada repositorio y por qué
- [docs/ARQUITECTURA.md](docs/ARQUITECTURA.md): cómo funciona
- [docs/ROADMAP.md](docs/ROADMAP.md): qué falta
- [docs/COMPILAR.md](docs/COMPILAR.md): compilar, probar y subir
- [titles/SOUP01/LEEME.md](titles/SOUP01/LEEME.md): Skyward Sword, controles y qué esperar

## Licencia

GPL-3.0-or-later (por DolRecomp). Partes adaptadas de Pocket Native (MIT):
ver [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
