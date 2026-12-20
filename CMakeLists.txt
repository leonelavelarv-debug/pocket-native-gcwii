# Pocket Native GC/Wii — GPL-3.0-or-later
#
#   Pruebas (cualquier Linux, sin SDL ni GPU):
#     cmake -S . -B build -DPN_DOLRECOMP_DIR=third_party/DolRecomp && cmake --build build && ctest --test-dir build
#
#   Un juego (lo hace kit/build-game.sh dentro de Docker ARM64):
#     cmake -S . -B build-<ID> -DPN_GAME_DIR=<salida de DolRecomp>/generated -DPN_TARGET=h700
cmake_minimum_required(VERSION 3.16)
project(pocket_native_gcwii C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(PN_DOLRECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/DolRecomp" CACHE PATH "DolRecomp parcheado")
set(PN_GAME_DIR "" CACHE PATH "Carpeta generated/ de DolRecomp para un juego")
set(PN_GAME_HEADER "generated.h" CACHE STRING "Encabezado que incluyen los chunks del DOL")
set(PN_REL_DIR "" CACHE PATH "Carpeta generated/rels/ de DolRecomp (juegos con RELs)")
set(PN_REL_GLUE "" CACHE PATH "Salida de kit/pnwii.py relglue")
set(PN_TARGET "native" CACHE STRING "native | h700 (Cortex-A53 de la RG35XX H)")
option(PN_FAST_FLOAT "Conversiones de float con fcvt (ver runtime/cpu/pn_float.h)" ON)
option(PN_BUILD_TESTS "Pruebas" ON)

if(NOT EXISTS "${PN_DOLRECOMP_DIR}/src/cpu/cpu.c")
  message(FATAL_ERROR "No encuentro DolRecomp en ${PN_DOLRECOMP_DIR}. Ejecuta kit/fetch-deps.sh")
endif()

# ---- banderas -----------------------------------------------------------
# -ffp-contract=off: sin fusionar multiplicación y suma (el Gekko redondea
# cada una), como pide DolRecomp. -fno-strict-aliasing: el código generado
# reinterpreta bits de registros.
set(PN_FLAGS -ffp-contract=off -fno-strict-aliasing -fno-plt)
if(PN_TARGET STREQUAL "h700")
  list(APPEND PN_FLAGS -mcpu=cortex-a53 -mtune=cortex-a53)
endif()
add_compile_options(-Wall ${PN_FLAGS})

# ---- optimización guiada por perfil (0.2.45, kit/build-game.sh --pgo-generar / --pgo-usar)
# generar: binario con contadores; al salir del juego escribe los .gcda donde
#   diga GCOV_PREFIX (run.sh: data/<ID>/perfil). Más lento: solo para medir.
# usar: compila con ese perfil. Sin partir funciones ni reordenarlas entre
#   secciones (.text.hot/.text.unlikely): el código del juego pasa de 128 MiB y
#   un bl entre secciones lejanas no llega (ver PN_RUNTIME_NOSPLIT abajo). Queda
#   lo demás: orden de bloques dentro de cada función, saltos, inlining y
#   registros según lo que de verdad se ejecuta.
set(PN_PGO "" CACHE STRING "vacío | generar | usar")
set(PN_PGO_DIR "/pgo" CACHE PATH "carpeta de los .gcda")
if(PN_PGO STREQUAL "generar")
  add_compile_options(-fprofile-generate=${PN_PGO_DIR} -fprofile-update=single)
  add_link_options(-fprofile-generate=${PN_PGO_DIR})
  add_compile_definitions(PN_PGO_GENERATE=1)
elseif(PN_PGO STREQUAL "usar")
  add_compile_options(-fprofile-use=${PN_PGO_DIR} -fprofile-partial-training -fprofile-correction
                      -Wno-missing-profile -Wno-coverage-mismatch
                      -fno-reorder-functions -fno-reorder-blocks-and-partition)
elseif(NOT PN_PGO STREQUAL "")
  message(FATAL_ERROR "PN_PGO: '${PN_PGO}' no vale (vacío, generar o usar)")
endif()

# El código del juego pasa de 128 MiB y en el enlace queda ENTRE las secciones
# .text.startup/.text.unlikely y el .text del runtime. Un "bl" de AArch64 sólo
# llega a +-128 MiB y GNU ld no pone puentes (veneers) para las llamadas a
# funciones static, así que main() no alcanzaba sus propias funciones
# ("relocation truncated to fit: R_AARCH64_CALL26 against `.text'").
# Con esto cada función del runtime se queda en .text junto a las demás de su
# archivo. Sólo para el runtime: el código generado no cambia (no se recompila).
set(PN_RUNTIME_NOSPLIT -fno-reorder-functions -fno-reorder-blocks-and-partition)

# ---- núcleo (sin SDL ni GL) --------------------------------------------------
add_library(pn_core STATIC
  runtime/cpu/pn_mem.c
  runtime/cpu/pn_sync.c
  runtime/cpu/pn_run.c
  runtime/gx/gx_fifo.c
  runtime/gx/gx_guest.c
  runtime/gx/gx_vtx.c
  runtime/gx/gx_tex.c
  runtime/gx/gx_shader.c
  runtime/hw/disc.c
  runtime/hw/boot.c
  runtime/hle/hle.c
  runtime/hle/hle_native.c
  runtime/hle/rel_find.c
  ${PN_DOLRECOMP_DIR}/src/cpu/cpu.c)
target_compile_options(pn_core PRIVATE ${PN_RUNTIME_NOSPLIT})
target_include_directories(pn_core PUBLIC runtime runtime/cpu runtime/gx runtime/hw runtime/hle runtime/wii ${PN_DOLRECOMP_DIR}/src)
find_package(Threads REQUIRED)
target_link_libraries(pn_core PUBLIC m)
# PRIVATE a propósito: nada de opciones de compilación nuevas para el código
# generado del juego (si cambian, ninja recompila todos los chunks)
target_link_libraries(pn_core PRIVATE Threads::Threads)
# sync del código generado -> publica el gather pipe (runtime/cpu/pn_sync.c).
# Es una opción de ENLACE: no cambia cómo se compila el C generado.
target_link_options(pn_core INTERFACE "-Wl,--wrap=ppc_memory_fence")
if(PN_FAST_FLOAT)
  target_compile_definitions(pn_core PUBLIC PN_FAST_FLOAT=1)
endif()

# hw.c define pn_mmio_* y los eventos: va aparte para que las pruebas puedan
# usar sus propios registros falsos
add_library(pn_hw STATIC runtime/hw/hw.c runtime/hw/ax.c runtime/wii/ios.c)
target_compile_options(pn_hw PRIVATE ${PN_RUNTIME_NOSPLIT})
target_link_libraries(pn_hw PUBLIC pn_core)

# ---- el juego ----------------------------------------------------------------------
if(PN_GAME_DIR)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(SDL2 REQUIRED sdl2)
  # GLES: por pkg-config (Debian 12 / libglvnd) o, si no, por nombre;
  # en la consola lo da el controlador Mali de Knulli
  pkg_check_modules(GLES QUIET glesv2)
  if(GLES_FOUND)
    set(GLESV2 ${GLES_LINK_LIBRARIES})
    if(NOT GLESV2)
      set(GLESV2 ${GLES_LIBRARIES})
    endif()
  else()
    find_library(GLESV2 NAMES GLESv2 libGLESv2.so.2 libGLESv2.so
                 PATHS /usr/lib/aarch64-linux-gnu /usr/lib64 /usr/lib REQUIRED)
  endif()
  message(STATUS "GLES: ${GLESV2}")
  # Fuentes generadas. El kit pasa la lista exacta (PN_SOURCE_LIST): dentro
  # de Docker Desktop, sobre C:, un file(GLOB) volvió vacío una vez sin avisar
  # y la compilación siguió horas hasta fallar al enlazar. Sin lista se usa
  # GLOB, pero en ambos casos se exige que haya código del DOL y de los RELs.
  set(PN_SOURCE_LIST "" CACHE FILEPATH "Lista de fuentes generadas (la escribe kit/build-game.sh)")
  if(PN_SOURCE_LIST)
    file(STRINGS "${PN_SOURCE_LIST}" pn_listed)
    set(PN_CHUNKS "")
    set(PN_REL_CHUNKS "")
    set(PN_REL_GLUE_SRC "")
    foreach(f IN LISTS pn_listed)
      if(NOT EXISTS "${f}")
        message(FATAL_ERROR "falta ${f} (de ${PN_SOURCE_LIST}): vuelve a lanzar el kit")
      endif()
      if(PN_REL_GLUE AND f MATCHES "^${PN_REL_GLUE}/")
        list(APPEND PN_REL_GLUE_SRC "${f}")
      elseif(PN_REL_DIR AND f MATCHES "^${PN_REL_DIR}/")
        list(APPEND PN_REL_CHUNKS "${f}")
      else()
        list(APPEND PN_CHUNKS "${f}")
      endif()
    endforeach()
  else()
    file(GLOB PN_CHUNKS "${PN_GAME_DIR}/chunks/*.c")
    if(PN_REL_DIR AND PN_REL_GLUE)
      file(GLOB PN_REL_CHUNKS "${PN_REL_DIR}/*/chunks/*.c")
      file(GLOB PN_REL_GLUE_SRC "${PN_REL_GLUE}/*.c")
    endif()
  endif()
  list(LENGTH PN_CHUNKS pn_n_dol)
  list(LENGTH PN_REL_CHUNKS pn_n_rel)
  list(LENGTH PN_REL_GLUE_SRC pn_n_glue)
  message(STATUS "fuentes generadas: ${pn_n_dol} del DOL, ${pn_n_rel} de RELs, ${pn_n_glue} de enlace de RELs")
  if(pn_n_dol EQUAL 0)
    message(FATAL_ERROR "no hay código del DOL en ${PN_GAME_DIR}/chunks")
  endif()
  if(PN_REL_DIR AND PN_REL_GLUE AND (pn_n_rel EQUAL 0 OR pn_n_glue EQUAL 0))
    message(FATAL_ERROR "no se encontró el código de los RELs en ${PN_REL_DIR} (o su enlace en ${PN_REL_GLUE})")
  endif()
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/glue.c"
    "/* generado: une el código de DolRecomp con el runtime */\n"
    "#include \"${PN_GAME_HEADER}\"\n#include \"pn_run.h\"\n"
    "PnFunction pn_rel_lookup(u32 a);\n"
    "PnFunction pn_game_find(u32 a) {\n"
    "    PnFunction f = (PnFunction)dolrecomp_find_original(a);\n"
    "    return f ? f : pn_rel_lookup(a);\n}\n")
  set(PN_REL_SOURCES ${PN_REL_CHUNKS} ${PN_REL_GLUE_SRC})
  add_library(pn_game OBJECT ${PN_CHUNKS} ${PN_REL_SOURCES} "${CMAKE_CURRENT_BINARY_DIR}/glue.c")
  target_include_directories(pn_game PRIVATE ${PN_GAME_DIR} runtime runtime/cpu ${PN_DOLRECOMP_DIR}/src)
  if(PN_REL_DIR)
    target_include_directories(pn_game PRIVATE ${PN_REL_DIR})
  endif()
  target_compile_definitions(pn_game PRIVATE "DOLRECOMP_CPU_HEADER=\"pn_cpu.h\"")
  if(PN_FAST_FLOAT)
    target_compile_definitions(pn_game PRIVATE PN_FAST_FLOAT=1)
  endif()
  # el código generado es enorme y lineal: -O2 sin desenrollar rinde más en
  # un núcleo en orden con 32 KiB de caché de instrucciones que -O3
  target_compile_options(pn_game PRIVATE -O2 -fno-unroll-loops -Wno-unused -Wno-unused-label)

  add_executable(pocket-native-gcw runtime/frontend/main.c runtime/gx/gx_gles.c $<TARGET_OBJECTS:pn_game>)
  target_include_directories(pocket-native-gcw PRIVATE runtime ${SDL2_INCLUDE_DIRS})
  target_compile_options(pocket-native-gcw PRIVATE ${PN_RUNTIME_NOSPLIT})
  target_link_libraries(pocket-native-gcw PRIVATE pn_hw ${SDL2_LIBRARIES} ${GLESV2} pthread)
endif()

# ---- pruebas -------------------------------------------------------------------------------
if(PN_BUILD_TESTS)
  enable_testing()
  set(T ${CMAKE_CURRENT_SOURCE_DIR}/tests)

  add_executable(test_fastmem_psq tests/test_fastmem_psq.c)
  target_link_libraries(test_fastmem_psq PRIVATE pn_core)
  add_test(NAME fastmem_psq COMMAND test_fastmem_psq)

  add_executable(test_cpu_generated tests/test_cpu_generated.c tests/fixture_pn.c)
  target_compile_options(test_cpu_generated PRIVATE -Wno-unused)
  target_link_libraries(test_cpu_generated PRIVATE pn_core)
  add_test(NAME cpu_generated COMMAND test_cpu_generated)

  add_executable(test_run tests/test_run.c)
  target_include_directories(test_run PRIVATE tests)
  target_compile_options(test_run PRIVATE -Wno-unused)
  target_link_libraries(test_run PRIVATE pn_core)
  add_test(NAME run COMMAND test_run)

  add_executable(test_vtx_fast tests/test_vtx_fast.c)
  target_link_libraries(test_vtx_fast PRIVATE pn_core)
  add_test(NAME vtx_fast COMMAND test_vtx_fast)

  add_executable(test_gx tests/test_gx.c)
  target_link_libraries(test_gx PRIVATE pn_core)
  add_test(NAME gx COMMAND test_gx)

  add_executable(test_ios tests/test_ios.c runtime/wii/ios.c)
  target_link_libraries(test_ios PRIVATE pn_core)
  add_test(NAME ios COMMAND test_ios)

  add_executable(test_gp_flush tests/test_gp_flush.c)
  target_include_directories(test_gp_flush PRIVATE runtime)
  target_link_libraries(test_gp_flush PRIVATE pn_hw pn_core)
  add_test(NAME gp_flush COMMAND test_gp_flush)

  add_executable(test_hw_wii tests/test_hw_wii.c)
  target_include_directories(test_hw_wii PRIVATE runtime)
  target_link_libraries(test_hw_wii PRIVATE pn_hw pn_core)
  add_test(NAME hw_wii COMMAND test_hw_wii)

  add_executable(test_hle_native tests/test_hle_native.c)
  target_link_libraries(test_hle_native PRIVATE pn_core)
  add_test(NAME hle_native COMMAND test_hle_native)

  add_executable(test_wiimote tests/test_wiimote.c)
  target_link_libraries(test_wiimote PRIVATE pn_core)
  add_test(NAME wiimote COMMAND test_wiimote)

  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_FOUND)
    add_test(NAME sigscan COMMAND ${Python3_EXECUTABLE} -I ${T}/test_sigscan.py)
    if(EXISTS "${PN_DOLRECOMP_DIR}/build/dolrecomp")
      add_test(NAME rels_pipeline COMMAND sh ${T}/test_rel_pipeline.sh "${PN_DOLRECOMP_DIR}/build/dolrecomp"
               ${CMAKE_CURRENT_SOURCE_DIR} "${PN_DOLRECOMP_DIR}/src")
      add_test(NAME kit_wii COMMAND bash ${T}/test_kit_wii.sh ${CMAKE_CURRENT_SOURCE_DIR} "${PN_DOLRECOMP_DIR}")
      add_test(NAME cpu_ops COMMAND sh ${T}/test_cpu_ops.sh "${PN_DOLRECOMP_DIR}/build/dolrecomp"
               ${CMAKE_CURRENT_SOURCE_DIR} "${PN_DOLRECOMP_DIR}/src")
    endif()
  endif()

  add_executable(test_disc_boot tests/test_disc_boot.c)
  target_link_libraries(test_disc_boot PRIVATE pn_core)
  add_test(NAME disc_boot COMMAND test_disc_boot)

  # comparativa contra la memoria de DolRecomp (no es prueba, se corre a mano)
  add_executable(bench_cpu_dolrecomp tests/bench_cpu.c tests/fixture_generated.c ${PN_DOLRECOMP_DIR}/src/cpu/cpu.c)
  target_include_directories(bench_cpu_dolrecomp PRIVATE ${PN_DOLRECOMP_DIR}/src)
  target_compile_options(bench_cpu_dolrecomp PRIVATE -Wno-unused)
  target_link_libraries(bench_cpu_dolrecomp PRIVATE m)
  add_executable(bench_cpu_pn tests/bench_cpu.c tests/fixture_pn.c)
  target_compile_definitions(bench_cpu_pn PRIVATE PN=1)
  target_compile_options(bench_cpu_pn PRIVATE -Wno-unused)
  target_link_libraries(bench_cpu_pn PRIVATE pn_core)

  # validar los shaders generados con glslangValidator si está instalado
  find_program(GLSLANG NAMES glslangValidator glslang)
  if(GLSLANG)
    add_test(NAME shaders_glsl_es COMMAND sh ${T}/validate_shaders.sh $<TARGET_FILE:test_gx> ${GLSLANG})
  endif()

  # backend GLES de verdad (Mesa llvmpipe, sin pantalla), solo si el anfitrión
  # tiene EGL + GLES 3 y no es una compilación cruzada
  if(NOT CMAKE_CROSSCOMPILING)
    find_path(PN_TEST_GLES_INC GLES3/gl3.h)
    find_path(PN_TEST_EGL_INC EGL/egl.h)
    find_library(PN_TEST_EGL NAMES EGL libEGL.so.1)
    find_library(PN_TEST_GLES NAMES GLESv2 libGLESv2.so.2)
    if(PN_TEST_GLES_INC AND PN_TEST_EGL_INC AND PN_TEST_EGL AND PN_TEST_GLES)
      add_executable(test_gles_batch tests/test_gles_batch.c runtime/gx/gx_gles.c)
      target_include_directories(test_gles_batch PRIVATE runtime ${PN_TEST_GLES_INC} ${PN_TEST_EGL_INC})
      target_link_libraries(test_gles_batch PRIVATE pn_core ${PN_TEST_EGL} ${PN_TEST_GLES} m)
      target_compile_definitions(test_gles_batch PRIVATE PN_PROG_CAP=16)
      add_test(NAME gles_batch COMMAND test_gles_batch)
      set_tests_properties(gles_batch PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1" SKIP_RETURN_CODE 77)
    endif()
  endif()
endif()
