# Plan por fases

Estado real de la versión 0.1.0: la base de CPU, memoria, GPU y disco está
escrita y probada en la PC; **todavía no se ha arrancado un juego comercial**.
Las fases siguientes están ordenadas por lo que más bloquea.

## Fase 1 — base (0.1.0, esta entrega)

- [x] DolRecomp + parche (helpers de float, perfil cortex-a53)
- [x] memoria plana con vista física, psq y float en línea, gather pipe en línea
- [x] despachador con caché, alias de código copiado y `misses.txt`
- [x] MMIO de GameCube: PI, VI, PE, CP, SI, DI, DSP (saludo), AI (tiempos), EXI
- [x] disco: ISO de GC y carpeta extraída (GC/Wii) vía FST; arranque directo del DOL
- [x] GX: FIFO, vértices, texturas (todos los formatos), shaders TEV/XF, backend GLES 3.0
- [x] frontend SDL2 (KMSDRM), hilos CPU/GPU, mando de la RG35XX H, ritmo de 60 Hz
- [x] kit: DolRecomp → Docker ARM64 → carpeta de PortMaster
- [x] pruebas: 6 conjuntos en ctest, 1500 shaders validados con glslang

## Fase 2 — primer juego de GameCube en pantalla

- [ ] probar en la consola con un juego sencillo de GC y corregir lo que salga en `log.txt`
- [ ] saltar bucles ociosos (`OSIdle`/espera de VI): ahorra CPU y batería
- [ ] mipmaps y LOD; TEV indirecto (agua, distorsión); logic ops aproximadas
- [ ] copias del EFB a RAM bajo demanda (`efb_copy_to_ram` en el perfil)
- [ ] UBO en anillo con `glBindBufferRange` en vez de `glBufferData` por cambio
- [ ] carga de REL (muchos juegos de GC y casi todos los de Wii los usan)

## Fase 3 — audio

- [ ] HLE del microcódigo AX (mezcla de voces, ADPCM, resampleo) con NEON
- [ ] streaming de audio del disco (DTK) para juegos que lo usan

## Fase 4 — Wii

- [ ] HLE de IOS por IPC: /dev/di, /dev/fs (NAND virtual), /dev/es, /dev/stm
- [ ] Wiimote + Nunchuk por WPAD mapeado al mando (stick = Nunchuk, gatillos)
- [ ] MEM2, Hollywood GPIO, interrupciones IPC

## Fase 5 — más velocidad

- [ ] backend LLVM de DolRecomp con `--targets aarch64-a53 --semantics fast`
- [ ] PGO: perfil grabado en la consola, recompilación en la PC (como DriftDroid)
- [ ] precompilar shaders en la PC con la lista de cada juego
- [ ] texturas CMPR transcodificadas a ETC2 (la Mali-G31 la decodifica en hardware)
