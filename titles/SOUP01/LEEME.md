# The Legend of Zelda: Skyward Sword (Wii, Europa — SOUP01)

## Qué hace el kit con este juego

1. **Funciones del SDK** en tu `main.dol` europeo: la decompilación
   (zeldaret/ss) solo trae direcciones de la versión de EE. UU. (SOUE01).
   `pnwii.py sigscan` encuentra las europeas con las firmas de Dolphin y,
   para las que no tienen firma (KPADReadEx, KPADGetMplsStatus), con el
   desplazamiento de funciones vecinas entre ambas versiones, comprobando el
   tamaño. Si alguna no aparece, Dolphin la encuentra:
   *Símbolos → Generar símbolos desde → Base de datos de firmas*, luego
   *Guardar mapa de símbolos*, y `--dolphin-map ese.map`.
2. **636 RELs** (`files/rels.arc`): se extraen, `pnwii.py relbase` elige
   una base a menos de 32 MiB del código del DOL (lo que alcanza un `bl`),
   DolRecomp los compila ahí y `rels.bin` guarda sus imágenes ya reubicadas. El juego los
   sigue cargando con `OSLink`, que el runtime hace él mismo.
3. **IOS**: el disco se lee de la carpeta extraída; las partidas van a
   `data/SOUP01/nand/title/00010000/534f5550/data/`.

## Compilar

```bash
kit/build-game.sh /mnt/c/juegos/SOUP01 --wii
```

(`C:\juegos\SOUP01` extraído con Dolphin; el kit encuentra `DATA/` solo.)
En Docker ARM64 bajo qemu, compilar el DOL más 636 RELs tarda **horas**.

## Controles en la RG35XX H

| Consola | Wii | En el juego |
|---|---|---|
| Stick izquierdo | Stick del Nunchuk | Caminar |
| Stick derecho | Wiimote (pose) | Espada: moverlo rápido = tajo en esa dirección |
| A | A | Acción, hablar, correr (con el stick) |
| B | B | Objetos |
| X | Sacudir Nunchuk | Escudo |
| Y | Sacudir Wiimote | Ataque giratorio y acciones de sacudir |
| L1 | Z | Fijar blanco |
| R1 | C | Cámara / primera persona |
| L2 mantenido | Puntero | El stick derecho mueve el puntero (menús, apuntar) |
| R2 | 1 | |
| L3 | 2 | |
| R3 | HOME | |
| Select / Start | − / + | Bolsa / inventario |
| Cruceta | Cruceta | Fi, mapa... |
| Select + Start (1 s) | — | Salir |

La MotionPlus es sintética: los ejes y la fuerza del tajo se ajustan en
`data/SOUP01/profile.conf` (`PN_MPLS_*`). Lo más probable es que haya que
cambiar algún signo (`PN_MPLS_SX/SY/SZ = -1`) tras la primera prueba.

## Qué esperar (honesto)

- Es el primer juego de Wii del proyecto: falta probarlo en la consola, y lo
  primero será leer `log.txt` y `misses.txt` y corregir.
- **Sin sonido** hasta la fase 3 (HLE del microcódigo AX).
- Es un juego pesado: la meta realista con la H700 es 20–30 cuadros con
  `scale = 0.5`, y para llegar hará falta el backend LLVM de DolRecomp
  (`aarch64-a53`) y saltar bucles ociosos.
