# Correcciones de la cuarta auditoría

Base de la rama en `2a8f40e` (0.2.6). La prueba de arranque utiliza programas PowerPC pequeños y originales. Quedan por validar el arranque del juego comercial y el rendimiento en la RG35XX H.

## Actualizar desde WSL

En la raíz del proyecto, con la carpeta extraída de Wii en la ruta del ejemplo, ejecutar una pasada normal para actualizar el generador y comprobar las llamadas nativas.

```bash
kit/fetch-deps.sh
kit/build-game.sh /mnt/c/juegos/SOUP01 --wii --scale 0.75
```

Si tu compilación utiliza un mapa de Dolphin, conserva la misma opción `--dolphin-map` y su ruta. El kit reutiliza los archivos C idénticos. El generador de la versión anterior queda limitado a un proceso durante la generación del DOL de Wii hasta que se actualice. El resto de la compilación sigue en paralelo.

Para verificar solamente los ganchos de una compilación previa se puede ejecutar esta orden de lectura.

```bash
python3 -I kit/pnwii.py checkhooks work/SOUP01/recomp work/SOUP01/recomp/dol
```

Si detecta una diferencia, la pasada normal vuelve a generar el DOL. La opción `--solo-runtime` rechaza la reutilización de una generación incompleta. La comprobación cuenta llamadas por dirección. La correspondencia entre cada firma y la función del juego requiere validación por separado.

## Cambios y pruebas

| Área | Cambio | Prueba de regresión |
|---|---|---|
| CPU | Los accesos SPR delegados por el emisor pasan por los manejadores de DolRecomp. Se respetan los errores de privilegio y los registros desconocidos. | `cpu_ops` para Broadway y Gekko |
| Temporizador | Se programa el cruce de DEC de 0 a −1 teniendo en cuenta los ciclos ya consumidos. Se inicializan los registros al reiniciar y PVR identifica cada consola. | `hw_wii` con DEC de 0, 1 y 2 y rearme dentro del intervalo |
| Despacho | Para prefijos repetidos se comparan palabras adicionales dentro de la sección, hasta 256 bytes. Si persiste la ambigüedad se registra la dirección sin ejecutar un candidato arbitrario. | `cpu_ops` y `run`, con y sin limpieza de caché |
| Excepciones | Se conserva la marca hasta que hay código para el vector. Una vuelta a dirección cero sin excepción devuelve 3 y una excepción sin atender devuelve 6. | `run` y `cpu_ops` |
| NAND | Se reserva una marca persistente antes de escribir y se impide que un descriptor anterior al fallo la borre. | `ios` simula datos y marcas truncadas, segunda apertura y fallo de creación de la marca |
| Kit | El parche 0004 carga los ganchos antes de los hilos. También se verifica el C generado al reutilizarlo y antes de publicarlo. | `kit_wii` retira la llamada a KPADRead y comprueba el rechazo y la regeneración |
| GX | BP 0x66 fuerza la comprobación en el siguiente uso. La huella de las copias EFB cubre todo el destino válido. | `gles_batch` prueba RGB565 en el mismo cuadro y escrituras a +8192 y +8256 |

## Límites prácticos

- Si una marca `.pnbad` quedó ilegible, el juego debe recrear el temporal. Se conserva la partida anterior. Evita quitar la marca a mano, ya que el tamaño del temporal truncado no demuestra que el contenido esté completo.
- La comprobación de copias EFB completas incrementa la lectura de RAM. Medir su coste en Mali-G31 con una escena repetible. La textura solo vuelve a subirse si cambia su contenido o formato.
- El acceso correcto a un registro no implica emulación completa de todos sus efectos. Las pruebas cubren el despacho, la temporización ensayada y los valores de identificación. No cubren traducción completa de direcciones por BAT.
- Probar con una copia de los datos de guardado. Quedan pendientes las pruebas sobre FAT/exFAT físico y una compilación ARM64 con el disco real.
