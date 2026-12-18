# Compilar, probar y subir

## Requisitos (PC con Windows 11)

- WSL2 con Ubuntu: `sudo apt install build-essential cmake ninja-build git rsync`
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

### Volver a compilar

Para la [actualización de la cuarta auditoría](CORRECCIONES-AUDITORIA-4.md),
ejecuta una vez `kit/fetch-deps.sh` y una compilación normal. El kit comprueba
que el C contenga las llamadas de `hooks.txt` antes de reutilizar el DOL.

El kit guarda una huella del contenido (disco, ganchos, DolRecomp, parches y
kit). Si nada cambió, no regenera el C; si algo cambió, solo reemplaza los
archivos distintos y ninja recompila únicamente esos.

Para actualizar Pocket Native sin rehacer el juego (lo normal al pasar de una
versión a otra), usa `--solo-runtime`: reutiliza `work/<ID>` y solo compila
el runtime y enlaza. Bajo qemu son minutos, no horas:

```bash
kit/build-game.sh /mnt/c/juegos/SOUP01 --wii --solo-runtime
```

En Wii, el kit se detiene si no encuentra `OSLink` o `KPADRead` (sin ellos no
cargan los módulos o no hay mando). `PN_ALLOW_MISSING_HOOKS=1` lo deja seguir.

## 4. En la consola

1. Copia `out/ports/*` a `ports/` de la tarjeta (SD2 en Knulli si usas dos).
2. Copia tu disco a `ports/pocketnative-gcw/games/<ID>/` (la ISO, o la
   carpeta con `sys/` y `files/`).
3. Arranca "Mi Juego" desde Ports.
4. Si algo falla, el registro está en `ports/pocketnative-gcw/data/<ID>/log.txt`
   y las direcciones sin código en `misses.txt`. La cabecera del registro dice
   la escala efectiva, la energía, la afinidad de núcleos y las variables `PN_*`;
   al final aparece el código de salida: 3 = dirección sin código o retorno inválido,
   5 = `rels.bin` inservible, 6 = excepción del procesador (con SRR0 y la instrucción).

## 5. Subirlo a GitHub desde Termux

Ver los comandos en el mensaje de entrega; en resumen: descomprimir el zip
en `~`, `git init`, `git add .`, `git commit`, `git push` al repositorio
`pocket-native-gcwii`.
