# Plan por fases

Estado real de la versión 0.2.0: la base de CPU, memoria, GPU y disco está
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

## Fase 1.5 — Wii y Skyward Sword (0.2.0, esta entrega)

- [x] IOS por IPC: acuse y respuesta, /dev/di, /dev/fs + NAND, /dev/es, /dev/stm, SYSCONF y setting.txt
- [x] ganchos de DolRecomp (parche 0002) para funciones del SDK hechas por el runtime
- [x] RELs en dirección fija: rels.arc (U8/Yaz0) -> DolRecomp -> rels.bin reubicado -> OSLink/OSUnlink en HLE
- [x] 0.2.46: los arreglos gráficos de Tuna Skyward, hechos en el renderizador de aquí:
  - color y profundidad del EFB como texturas (antes renderbuffers) para leerlos en shaders;
  - copias del EFB a textura con formato: cada formato de destino guarda lo que el juego lee al
    muestrearla (GB8 como IA8 = G,G,G,B; R8 = R,R,R,R; RGB565, RGB5A3, A8...), intensidad YUV,
    y copias de la profundidad (Z24) en tres bytes. RGBA8 de color sigue con el blit;
  - reinterpretar el EFB al cambiar entre RGB8_Z24 y RGBA6_Z24 (BP 0x43);
  - operaciones lógicas del PE (OR, AND, XOR...) en el shader: con framebuffer fetch (EXT o ARM)
    o, sin él, leyendo una copia del EFB hecha antes de cada dibujo (un dibujo por lote);
  - textura Z (BP 0xF4/0xF5: u8/u16/u24, sumar o reemplazar) con gl_FragDepth;
  - el rastro de cuadros dice el formato real y el pf de cada copia; precache2.keys (la clave
    del shader creció).
  Audio: la capa de Tuna Kart (cola SDL de 120 ms que descarta si se llena) no tiene nada que
  falte aquí; los cortes vienen de la velocidad (en el título salen ~300 listas AX de 1667 cada
  5 s).
- [x] 0.2.45:
  - lectura de vértices por columnas: cada atributo se lee para todos los vértices del dibujo
    con el formato y el número de componentes ya decididos (bucle recto, que el compilador puede
    vectorizar con NEON). Comparada byte a byte con la de siempre en 20 000 formatos al azar;
    en PC, la mitad de tiempo por dibujo. NBT con tres índices sigue por la de siempre.
  - optimización guiada por perfil: kit/build-game.sh --pgo-generar y --pgo-usar (ver README).
- [x] 0.2.44: con 0.2.43 las salidas por instrucciones de caché bajaron de ~47 millones a ~340 mil y
  el título subió de ~5,2 a ~6 cuadros/s. Medido por fin dentro del hilo de la GPU: leer vértices
  ~41 %, solo glDraw ~19 %, copias 12 %, uniformes 1 %. En la CPU, el punto más caliente de todas
  las escenas (4-8 %) era AXFXReverbStdExpCallback: la reverberación por CPU, que este runtime no
  mezcla nunca (ax.c no sube ni mezcla los buses AUX). Funciones del SDK hechas en nativo
  (runtime/hle/hle_native.c), con ganchos nuevos que **exigen compilar sin --solo-runtime**:
  - memcpy y memset (solo en RAM normal; si no, la del juego);
  - 18 de PSMTX y 10 de PSVEC (mismas fórmulas que las C_MTX del SDK, en float);
  - AXFXReverb*/Chorus*/Delay* Callback: vuelven sin hacer nada (el sonido no cambia);
  - el escáner exige el tamaño exacto para estas funciones y el runtime comprueba el código
    (paired singles en las de matrices, .init en memcpy/memset) antes de instalar el gancho;
  - búsqueda de ganchos con tabla hash y línea "nativas:" en el latido con los más llamados.
  Pendiente: el decodificador de THP (__THPHuffDecodeDCTComp*, __THPInverseDCT*) necesita un
  JPEG propio comprobado contra el del juego, y CXReadUncompLZ para las cargas.
- [x] 0.2.43: con 0.2.42 los búferes persistentes se activaron (0 esperas) pero el título siguió
  igual (~5 cuadros/s: gpu 85 %, lotes GL 21 %, vértices 40 %). Y la CPU también va al límite
  (dormida 10 %, VI a ~12/s de 50). Encontrado en el registro: 47 millones de dcbf/dcbi, casi 1 de
  cada 4 despachos; cada uno salía de la función recompilada. Cambios:
  - bucles de caché del SDK (dcbX/addi/bdnz) hechos de una vez en el manejador;
  - registros de CP/XF/BP que se reescriben con el mismo valor ya no marcan estado sucio (menos
    cortes de lote y menos subidas de uniformes);
  - sombra del estado GL: solo se manda a GL lo que cambia (PE, viewport, tijera, programa,
    texturas, parámetros de muestreo, atributos);
  - uniformes en un anillo persistente con glBindBufferRange y sin subir si son iguales;
  - dibujo con vértice base (GLES 3.2): los punteros de atributos solo cambian con el formato;
  - corregido: el anillo podía escribir en el octavo siguiente sin esperar su valla si la
    posición caía justo en el borde;
  - nuevas líneas "caché:" y "gpu detalle en %:" en el latido.
- [x] 0.2.42: el reparto de 0.2.41 en el título dio leer FIFO y vértices 34 %, estado 10 %,
  lotes GL 23 %, copias del EFB 13 % (~28 000 dibujos, ~640 cambios de estado y ~34 copias por
  cuadro). Dos optimizaciones: búferes de vértices e índices mapeados una sola vez
  (GL_EXT_buffer_storage, con vallas por octavo; sin la extensión, como antes) en lugar de dos
  mapeos por lote, y lectura de vértices indexados con caché de la base de cada arreglo y un
  switch por atributo en vez de por componente. Nuevo dato "esperas del búfer" en "gpu en %:".
- [x] 0.2.41: con 0.2.40 ¡el vídeo de la intro se ve (los trazos del pergamino avanzan) y el
  audio mezcla sin errores (cadena rota 0, no cuadran 0, pico hasta 24830)! Pero todo va lento:
  VI a 9-11 por segundo (de 50) en el vídeo y el título. En el vídeo manda la CPU (decodificar
  el THP: cpu dormida 8 %); en el título manda el hilo de la GPU (80 %, ~28 000 dibujos por
  cuadro: la isla de Skyloft en 3D detrás del menú). Nueva línea "gpu en %:" que reparte ese
  tiempo (leer FIFO y vértices, estado, lotes GL, copias del EFB, pantalla) para saber qué
  optimizar; el rastro de cuadros también en el 1500 y el 2500.
- [x] 0.2.40: la prueba de 0.2.39 dio:
  - ¡calibración de MotionPlus terminada! (m_ex encontrado por el byte que cambia la retrollamada)
  - audio: todas las voces activas cuadraban solo con la variante B (sin actualizaciones) y
    sonaban (pico 16369), pero con la A se leían "actualizaciones" de la envolvente y la
    dirección de la muestra: miles de escrituras basura dentro de los PB, la cadena terminaba
    en el código del juego (PB en 0000D9A0 con instrucciones PowerPC). Ahora: B por defecto (gana
    la que más voces hace cuadrar), las actualizaciones nunca tocan los punteros, un PB con
    "running" distinto de 0/1 corta la cadena y los PB parados no se reescriben.
  - rectángulo negro: el rastro del cuadro 1000 muestra que el juego guarda la zona 336,224
    (272x232) en una textura, la usa de borrador para el resplandor y la devuelve dibujando esa
    textura. Con el EFB sin alfa (RGB8_Z24) el hardware lee alfa = 255, pero nuestra copia
    llevaba el alfa viejo (0): la devolución no pintaba nada. Ahora las copias fuerzan alfa = 1.
  - vídeo: los planos Y quedan en 0 y U/V en 128 (negro) aunque hay DMA de la caché bloqueada;
    nueva información: DMA con origen todo a cero y destinos por MiB.
- [x] 0.2.39: la prueba de 0.2.38 dio: calibración que sigue fallando ("no se encontró
  dPad::ex_c::m_ex"), silencio (unas 17 voces activas pero 0 muestras leídas) y vídeo con los
  planos Y/U/V en RAM sin cambios (subidas 0).
  - AX: las actualizaciones por milisegundo van después de dpop (palabras 53-57), no antes.
    Si una voz activa no cuadra (formato, dirección o tasa), se prueba la variante sin
    actualizaciones (todo 5 palabras antes); si tampoco, la voz no se toca y se copia al
    registro ("ax: PB ...") para ver su forma real. Línea "audio:" con "sin act." y "no cuadran".
  - Calibración, plan B: se fotografía la zona de datos del DOL antes de la primera llamada a la
    retrollamada de MotionPlus; el byte que pasa de 0 a 1 es m_ex[0].field_0x57. Líneas "dpad:"
    con el estado de dPad::ex_c (sonda, tipo, calibrando, trabajo...) cuando cambia.
  - Vídeo: la línea "vídeo:" da mínimo, máximo y huella del contenido de cada plano.
  - Rectángulo negro: rastro de los cuadros 1000-4000 ("gx: cuadro N: ... copia ... usa ...").
- [x] 0.2.38: en 0.2.37 la calibración de MotionPlus siempre fallaba ("No se ha podido realizar
  la calibración"), no había sonido y el vídeo de introducción no avanzaba.
  - Calibración: el KPAD real calibra con las lecturas crudas del giroscopio, que no existen
    (KPADReadEx es nuestro). Se encuentra dPad::ex_c::m_ex leyendo el código de la retrollamada
    de MotionPlus y, tras 1,5 s, la calibración se marca como terminada (prueba en test_wiimote).
  - Sonido: el DSP solo contestaba a las listas AX. Ahora runtime/hw/ax.c ejecuta la lista del
    ucode AXWii: voces ADPCM/PCM8/PCM16 con cambio de tasa, envolvente, actualizaciones por
    milisegundo, bucles y fin de voz, mezcla principal L/R y salida para el DMA de audio (prueba
    en test_hw_wii). Sin AUX (reverberación), filtros ni altavoz del mando.
  - Vídeo: con el AX las voces de streaming avanzan; nueva línea "vídeo:" en el registro (DMA de
    la caché bloqueada y texturas I8 grandes) para ver si los planos Y/U/V cambian.
  - Línea "audio:" en el registro: listas, voces, pico y lo que llega a SDL.
- [x] 0.2.37: ¡SOUP01 llega a la calibración de MotionPlus, el título, el vídeo de introducción,
  la selección de archivo y el teclado para el nombre! El vídeo (THP) salía como un rectángulo
  verde: el decodificador deja cada cuadro en la caché bloqueada y lo copia a la RAM con el DMA de
  DMA_U/DMA_L (SPR 922/923), que no se hacía; ahora sí (carga y guardado, prueba en test_hw_wii)
- [x] 0.2.36: con 0.2.35 el arranque tarda ~10 s, la copia de rels.arc termina y el juego carga
  Main2D, ObjectPack... pero se queda en negro con la máquina de estados de dPad en "activando
  MotionPlus": KPADEnableMpls nunca llama a la retrollamada de configuración (no hay Wiimote real).
  El KPADReadEx propio ahora la llama (canal 0, código 1 = configurada). La ranura del puntero se
  obtiene leyendo el código de KPADSetControlMplsCallback (tras KPADGetMplsStatus) y la llamada se
  hace con pn_call_guest (despacho anidado con LR centinela y registros restaurados). Prueba del
  decodificador en test_wiimote
- [x] 0.2.35: el arreglo del AI de 0.2.34 no bastaba (y frenaba el reloj): el contador de
  muestras era ciclos×frecuencia y saltaba al cambiar AISFR, así que __AI_SRC_INIT medía ~0 en vez
  de ~31.5 us y repetía. Ahora es un contador con incrementos discretos: SCRESET lo pone a cero,
  PSTAT lo arranca, y un cambio de frecuencia vale desde el incremento ya previsto (prueba de la
  secuencia de libogc en test_hw_wii). El rastreo de dDyl mostró que en la tercera vuelta
  DVDReadAsync devuelve 1 pero la biblioteca DVD no manda nada al IOS: rastreo en espera con
  1500 líneas para seguir también la biblioteca DVD
- [x] 0.2.34: el arranque pasaba ~35 s sin cuadros en __AI_SRC_INIT (AIInit): espera a que cambie
  el contador de muestras del AI y mide con OSGetTime; el salto de reloj del bucle ocioso llegaba
  hasta el siguiente VI y las medidas nunca cuadraban. Con AICR.PSTAT, el siguiente incremento
  del contador es un evento (prueba en test_hw_wii). Rastreo en espera: "tras-nand" en
  rastreo.txt activa los tramos en la primera escritura en la NAND (el de 0.2.33 gastó sus 400
  líneas en el arranque)
- [x] 0.2.33: el IPC está limpio (151 órdenes, 148 entregas: las 3 que faltan son las retenidas
  de siempre) y tras la segunda escritura de rels.arc (11.9 MB, debería ir en ~46 trozos) el PPC
  no vuelve a pedir nada. Rastreo del despachador por tramos de direcciones (data/<id>/rastreo.txt,
  "INICIO FIN" en hexadecimal): pc, lr, r3-r6 e hilo en cada entrada, hasta 400 líneas, para
  seguir las retrollamadas de dDyl (nandCallback/dvdCallback)
- [x] 0.2.32: con 0.2.31 la copia de rels.arc sigue parándose tras dos escrituras (secuenciales:
  lectura de disco, escritura, lectura, escritura) y el juego bajó a ~6 cuadros/s. Entrega de
  respuestas como Dolphin (IsReady): solo con Y1, Y2 y la bandera de IPC limpios. Latido con el
  estado de IPC (ctrl, bandera, cola, órdenes, entregas, interrupciones) y los saltos de reloj
  impedidos; registro detallado de los registros de IPC desde la primera escritura en la NAND
- [x] 0.2.31: la copia de rels.arc a la NAND se paraba tras dos escrituras asíncronas de 256 KiB
  (ambas correctas). La interrupción de IPC era de flanco: si la segunda respuesta llegaba entre el
  acuse de Y1 y el borrado de la bandera en el manejador del SDK, nadie la atendía y el hilo de
  dDyl dormía para siempre. Ahora es de nivel, como en Dolphin (Y1&IY1 o Y2&IY2 la mantienen);
  prueba en test_ios con dos peticiones seguidas. Aviso si la cola de respuestas se llena
- [x] 0.2.30: la asignación de botones es correcta (A impresa = SDL b = A de Wii). Tras la
  advertencia todos los hilos esperan y el disco no lee más; lo último fue abrir /tmp/rels.arc
  en la NAND y leer rels.arc del disco (dDyl copia los módulos a la NAND). Registro de cada
  operación de archivos de la NAND (lee/escribe/seek/cierra/crea/borra con su resultado, 400) y
  de toda respuesta del IOS con error
- [x] 0.2.29: tras la advertencia de la correa SOUP01 dibuja solo 2 primitivas por cuadro (el
  fundido a negro) y casi todo el CPU está en el hilo ocioso: la carga del título no termina.
  Diagnóstico: cada archivo del disco que se lee (`disco:`), cada archivo de la NAND que se abre
  (`nand:`), lecturas y KiB por latido, hilos del juego cuando casi no se dibuja, y los primeros
  botones pulsados con su nombre SDL y el botón de Wii que recibe el juego (`entrada:`)
- [x] 0.2.28: SOUP01 ya corre a velocidad completa (25 cuadros/s, 50 VI/s) pero tras el aviso de
  salud la pantalla queda negra. Diagnóstico de render: el latido añade dibujos, lotes,
  programas (nuevos/de caché/fallidos/sin programa), texturas subidas y copias por intervalo, y
  se guardan capturas BMP de lo presentado en los cuadros 30, 150, 500 y cada 1000 (hasta 12) en
  la carpeta de datos del juego
- [x] 0.2.27: el intérprete de los vectores de excepción acepta MEM2 (y L2 y zonas extra). El
  perfil de 0.2.26 dio pc 0x808 el 100 % del tiempo: el contexto del hilo de SOUP01 está en MEM2,
  el "stw r3, 12(r4)" del vector se rechazaba y el tramo volvía a empezar allí para siempre
  (5 cuadros y luego nada). Un acceso fuera de memoria se anota una vez. Prueba en cpu_ops
  (con el código anterior la prueba se cuelga)
- [x] 0.2.26: primera imagen de SOUP01 (aviso de salud y seguridad), pero 5 cuadros en 95 s. El
  latido mide dónde se va el tiempo: CPU dormida (va sobrada), GPU analizando/dibujando,
  intercambio de búferes, y las direcciones más frecuentes del CPU. Perfil de SOUP01 a
  resolución completa (scale 1.0), como pidió el usuario
- [x] 0.2.25: listas de dibujo (GXBeginDisplayList). Si el FIFO de la CPU (PI 0x0C) no es el de la
  GPU (CP 0x20), lo que sale del gather pipe se guarda en la RAM en el puntero de escritura de PI
  y no va a la GPU. Antes las listas de EGG::DrawGX se analizaban como si se dibujaran, con un
  formato de vértices ajeno (el SDK no escribe VCD/VAT dentro de una lista): la FIFO se
  desincronizaba (SOUP01: "dibujo" B3 de 24323 bytes, GXDrawDone tragado) y luego CALL_DL leía
  una lista vacía. Prueba en gp_flush
- [x] 0.2.24: el gather pipe recoge toda la página 0x0C008000-0x0C008FFF. Las escrituras de 8 bytes
  (stfd/psq_st, p. ej. GXLoadPosMtxImm) se parten en dos y la segunda mitad iba a 0xCC008004,
  donde se perdía: la FIFO se desincronizaba y el analizador esperaba 21387 bytes de un "dibujo"
  B3 inexistente, tragándose el BP 0x45 de GXDrawDone (SOUP01, 0.2.23). Prueba en gp_flush
- [x] 0.2.23: diagnóstico de GXDrawDone. La lista de hilos de 0.2.22 mostró el hilo principal
  dormido en GXDrawDone (dSys_c::execute -> EGG::AsyncDisplay::beginFrame) y el CPU ocioso: el
  PE finish nunca llega. Sin cuadros, el latido añade el estado de la GPU (bytes esperando y
  qué comando los pide, BP 0x45 vistos, PE finish aplicados, PE_SR, máscara y causa del PI) y
  cuántos saltos de reloj se impidieron. Caché del análisis de bucles de espera
- [x] 0.2.22: saltos de reloj en bucles de espera. Con 0.2.21 el audio AX corre (5545 listas) y
  SOUP01 queda con todos los hilos dormidos y el CPU en el bucle ocioso de SelectThread, pero
  el reloj del juego avanzaba a ~1/3 (15 VI/s). Un bucle que solo lee y compara y agota su
  rebanada (patrón de Dolphin) avisa a pn_events_idle y el reloj salta al siguiente evento
  (no con respuestas del IOS ni gather pipe pendientes). El log lista los hilos del SO
  (estado, prioridad, pc, pila) si no hay cuadros. Pruebas en cpu_ops y hw_wii
- [x] 0.2.21: arranque de tareas del DSP y ucode AX (protocolo del ROM: 0x80F3xxxx; DSP_INIT,
  DSP_YIELD tras cada lista 0xBABExxxx, DSP_RESUME a 0xCDD10000; como la HLE de Dolphin).
  Con 0.2.20 el Bluetooth arrancó y SOUP01 quedó en __AXOutInitDSP (AXInit desde
  dSndMgr_c::setup) esperando DSP_INIT. La lista de órdenes aún no se ejecuta: silencio.
  Prueba en hw_wii
- [x] 0.2.20: controlador HCI mínimo en /dev/usb/oh1/57e/305. SOUP01 pasó el vídeo de MotionPlus y
  se quedó girando en BTA_DmIsDeviceUp: la pila Bluetooth del SDK espera respuesta a cada orden
  HCI (Reset, Read Buffer Size, Read BD_ADDR...). Cada orden recibe su Command Complete (o
  Command Status) por la petición de interrupción, con valores como los de Dolphin; sin mandos
  Bluetooth (la entrada va por KPAD). El latido muestra la pila a los 15 y 45 s si no hay cuadros.
  Prueba en ios
- [x] 0.2.19: SYSCONF bien formado. Los arreglos llevaban un byte nulo de más y el SDK
  (ParseConfBuf) exige que cada entrada empiece donde acaba la anterior: rechazaba el archivo
  entero y SCGetMplsMoviePlay daba falso aunque MPLS.MOVIE estuviera (0.2.18 no cambió nada).
  ios_sysconf_valid hace el mismo recorrido; un SYSCONF que no lo pase se rehace. Prueba en ios
- [x] 0.2.18: SYSCONF con MPLS.MOVIE = 1 (bool). La pila mostró dPad::create -> Mpls::tryLaunchMovie
  -> OSExecl("/sys/mpls_movie/player.dol") -> __OSReturnToMenuForError -> __OSHotReset: sin esa
  entrada el juego cree que nunca se vio el vídeo de MotionPlus y lo lanza. Los SYSCONF de
  versiones anteriores se rehacen. Prueba en ios
- [x] 0.2.17: diagnóstico del reinicio de SOUP01 (bucle en __OSHotReset, 803AEB90): las 160 primeras
  peticiones al IOS van al log (open/ioctl/ioctlv y su resultado) y, si el CPU se queda quieto
  sin cuadros, la cadena de llamadas de la pila. OpenPartition devuelve el TMD de DATA/tmd.bin
  en vez de ceros
- [x] 0.2.16: "ERROR #002" de SOUP01. El SDK de IOS55+ compara el IOS en marcha (0x80003140) con el
  que pide el disco (0x80003188); el arranque ponía IOS36 y dejaba 0x3188 a 0. Ahora los dos llevan
  el IOS del TMD de la partición (DATA/tmd.bin de Dolphin) o, sin él, IOS56 v5661. Prueba en
  disc_boot (con y sin tmd.bin)
- [x] 0.2.15: si el CPU queda quieto sin ningún cuadro, el log copia el mensaje de OSFatal (el SDK lo
  deja en 0x81400000 antes de PPCHalt). Con 0.2.14 SOUP01 pasó __OSInitAudioSystem y terminó en
  PPCHalt desde Halt (OSFatal, 803A85D8): el juego mostró un error que no se veía
- [x] 0.2.14: DMA de ARAM (0xCC005020-2A) con ARINT, y el correo 0x80544348 del código de arranque
  del DSP al quitar HALT. __OSInitAudioSystem esperaba ARINT para siempre (SOUP01 en 803A4958,
  __OSInitAudioSystem+0xC4). Prueba en hw_wii con la secuencia del SDK
- [x] 0.2.13: vectores de excepción del SO. OSExceptionInit copia OSExceptionVector a cada vector
  cambiando `li r3, 0` por el número de la excepción; el alias (32 bytes iguales) ejecutaba el
  original y todas llegaban como la 0 -> __OSUnhandledException + PPCHalt (SOUP01: 0x800 desde
  80004584). pn_run interpreta esos tramos (repertorio fijo, se recorren enteros antes de
  ejecutar). Prueba en cpu_ops con el tramo del SDK (antes r3=0 y el manejador 0)
- [x] 0.2.12: las excepciones que el juego atiende van al log (las 4 primeras de cada tipo, con
  SRR0/SRR1/instrucción/DAR/DSISR/LR). Con 0.2.11 SOUP01 quedaba en 803A2314 (PPCHalt) llamado desde
  803A6104 (__OSUnhandledException; +0x5F4 respecto de SOUE01): el SO del juego recibió una
  excepción que no sabe tratar y se detuvo
- [x] 0.2.11: latido en log.txt cada 5 s (luego cada 30 s): pc/lr del CPU, despachos, VI, bytes
  de FIFO, cuadros y copias del EFB. Con 0.2.10 el log quedaba mudo tras cargar los RELs y no
  se sabía si el juego avanzaba, esperaba o se había colgado
- [x] 0.2.10: primer arranque en la consola. SOUP01 llegó a 803A247C (`mtspr HID4, r3`) y caía en
  0x700: la tabla de SPR de DolRecomp es la de Gekko. En Wii el runtime acepta HID4 (1011) y los
  BAT 4-7 de Broadway (560-575); HID4 empieza en 0x82000000. Prueba en cpu_ops
- [x] 0.2.9: en un clon de Windows `name.txt` y `profile.conf` llegan con CRLF y el lanzador se
  llamaba "Zelda Skyward Sword\r.sh". El kit y run.sh quitan el `\r`, el kit borra lanzadores
  viejos del mismo juego y `.gitattributes` fija LF para .txt/.conf
- [x] 0.2.8: el runtime se compila con `-fno-reorder-functions -fno-reorder-blocks-and-partition`.
  Con Skyward Sword el código generado pasa de 128 MiB y queda entre `main()` (en `.text.startup`)
  y las funciones static de main.c (en `.text`); GNU ld no pone puentes para esas llamadas y el
  enlace fallaba con `R_AARCH64_CALL26`. El código generado no cambia ni se recompila
- [x] 0.2.7: el kit pasa a CMake la lista exacta de fuentes generadas (`sources.txt`) y CMake
  se detiene si falta código del DOL o de los RELs. Un `file(GLOB)` sobre C: dentro de Docker
  Desktop volvió vacío y la compilación solo falló al enlazar. Incluye las correcciones de la
  cuarta auditoría (rama `fix/auditoria-026`)
- [x] 0.2.6: tercera auditoría (docs/AUDITORIA-0.2.6.md): dcbst/dcbf/dcbi/icbi ya no caen en
  0x700, despachador con código reescrito, manifiesto del kit, reenlace idempotente, GX en
  RELs, NAND con reintento parcial, paleta C14X2, tabla de programas, audio y concurrencia
- [x] 0.2.5: segunda auditoría (docs/AUDITORIA-0.2.5.md): temporales truncados no publican,
  kit probado con 636 RELs, escáner fallido detiene, AI/IPC separados en Wii, DMA desde
  MEM2, VI DI0-DI3, timebase, borrado acotado, huella y tabla de texturas, errores de disco
- [x] 0.2.4: correcciones de la auditoría del 18-12-2026 (ver docs/AUDITORIA-0.2.4.md):
  guardados NAND seguros, gather pipe entregado en sync/esperas, RELs con base no
  alineada a página, formato propio por lote, presupuesto común con copias del EFB,
  kit con CPU explícita, huellas de contenido y `--solo-runtime`
- [x] 0.2.3: GLES por pkg-config o libGLESv2.so.2 (Debian 12)
- [x] 0.2.2: imagen Docker en Debian 12 (bullseye ya no se descarga)
- [x] 0.2.1: RELs a menos de 32 MiB del DOL (relbase + parche 0003), arregla "REL24 relocation target is out of range"
- [x] Wiimote + Nunchuk + MotionPlus sintéticos con el mando de la RG35XX H (KPADReadEx, WPADProbe)
- [x] buscador de funciones para DOLs sin símbolos (firmas de Dolphin + desplazamiento contra SOUE01)
- [x] perfil y controles de SOUP01
- [ ] **primera prueba en la consola** con tu SOUP01

## Fase 2 — primer juego en pantalla

- [ ] probar en la consola con un juego sencillo de GC y corregir lo que salga en `log.txt`
- [ ] saltar bucles ociosos (`OSIdle`/espera de VI): ahorra CPU y batería
- [ ] mipmaps y LOD; TEV indirecto (agua, distorsión); logic ops aproximadas
- [ ] copias del EFB a RAM bajo demanda (`efb_copy_to_ram` en el perfil)
- [ ] UBO en anillo con `glBindBufferRange` en vez de `glBufferData` por cambio
- [ ] subir solo las matrices que cambian (hoy cada cambio sube el bloque entero)
- [ ] VI: tomar 50/60 Hz de los registros que programa el juego, no de la letra del ID
- [ ] contar cuadros distintos y avances de lógica, no solo presentaciones XFB
- [ ] índice de alias de código: construirlo en la PC (hoy ~16 MiB en el primer fallo)
- [ ] alfa de destino exacto con mezcla de origen (requiere dos pasadas sin doble origen)
- [ ] medir el conjunto vivo de texturas en SOUP01 antes de cambiar el presupuesto
- [ ] invalidar copias del EFB por escrituras de CPU (rangos), si el muestreo se queda corto

## Fase 3 — audio

- [ ] HLE del microcódigo AX (mezcla de voces, ADPCM, resampleo) con NEON
- [ ] streaming de audio del disco (DTK) para juegos que lo usan

## Fase 4 — Wii completo

- [ ] puntero con giroscopio de la consola (si el CFW lo expone) en vez del stick
- [ ] Classic Controller para juegos que lo admiten
- [ ] WPAD a nivel de Bluetooth HCI (sin ganchos por juego)

## Fase 5 — más velocidad

- [ ] backend LLVM de DolRecomp con `--targets aarch64-a53 --semantics fast`
- [ ] PGO: perfil grabado en la consola, recompilación en la PC (como DriftDroid)
- [ ] precompilar shaders en la PC con la lista de cada juego
- [ ] texturas CMPR transcodificadas a ETC2 (la Mali-G31 la decodifica en hardware)
