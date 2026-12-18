# Compilar, probar y subir

## Requisitos (PC con Windows 11)

- WSL2 con Ubuntu: `sudo apt install build-essential cmake ninja-build git xxd`
- Docker Desktop con integración de WSL (trae qemu para ARM64)
- Opcional para validar shaders: `sudo apt install glslang-tools`

## 1. Dependencias

```bash
cd ~/pocket-native-gcwii
kit/fetch-deps.sh
```

Baja DolRecomp en el commit probado, aplica `patches/dolrecomp/` y lo compila.

## 2. Pruebas (no hace falta la consola)

```bash
cmake -S . -B build -G Ninja && cmake --build build && ctest --test-dir build
build/bench_cpu_dolrecomp; build/bench_cpu_pn   # comparativa de memoria
```

Deben pasar 10 conjuntos (9 si no tienes glslang).

## 3. Un juego

GameCube (ISO o GCM sin comprimir; RVZ/CISO conviértelas con Dolphin a ISO):

```bash
kit/build-game.sh /mnt/c/juegos/GALE01.iso --name "Mi Juego"
```

Wii: extrae la partición de juego con Dolphin (clic derecho → Propiedades →
Sistema de archivos → Partición de datos → Extraer disco completo) y pasa la
carpeta:

```bash
kit/build-game.sh /mnt/c/juegos/SOUP01 --wii --scale 0.75
```

Para Skyward Sword y otros juegos de Wii, ver también
[titles/SOUP01/LEEME.md](../titles/SOUP01/LEEME.md). Si al kit le falta
alguna función del SDK, expórtala desde Dolphin y pásala con
`--dolphin-map archivo.map`.

Sale todo en `out/ports/`. Un perfil en `titles/<ID>/profile.conf` (copia
`titles/_ejemplo`) ajusta escala, energía y precisión de float.

## 4. En la consola

1. Copia `out/ports/*` a `ports/` de la tarjeta (SD2 en Knulli si usas dos).
2. Copia tu disco a `ports/pocketnative-gcw/games/<ID>/` (la ISO, o la
   carpeta con `sys/` y `files/`).
3. Arranca "Mi Juego" desde Ports.
4. Si algo falla, el registro está en `ports/pocketnative-gcw/data/<ID>/log.txt`
   y las direcciones sin código en `misses.txt`.

## 5. Subirlo a GitHub desde Termux

Ver los comandos en el mensaje de entrega; en resumen: descomprimir el zip
en `~`, `git init`, `git add .`, `git commit`, `git push` al repositorio
`pocket-native-gcwii`.
