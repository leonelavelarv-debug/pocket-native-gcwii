/* pn_run.h — el bucle que ejecuta el código recompilado.
 * Pocket Native GC/Wii — GPL-3.0-or-later. */
#ifndef PN_RUN_H
#define PN_RUN_H

#include "cpu/cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*PnFunction)(CPUState* ctx);

/* Lo que el juego recompilado aporta (lo genera kit/ en glue.c). */
typedef struct PnGame {
    PnFunction (*find)(u32 address); /* dolrecomp_find_original */
    u32 entry_point;
    const u8* text; /* copia de las secciones de código del DOL */
    u32 text_size;
    u32 text_base; /* dirección de la primera sección de código */
} PnGame;

/* Ganchos del hardware (runtime/hw). Las versiones débiles no hacen nada. */
void pn_events_advance(CPUState* ctx); /* reloj, decrementador, interrupciones */
s64 pn_events_slice(void);             /* ciclos hasta el próximo evento */

void pn_cpu_attach(CPUState* cpu);
void pn_lookup_flush(void); /* tras icbi, carga de REL o código copiado */

typedef enum {
    PN_RUN_QUIT = 0,
    PN_RUN_MISS = 1, /* dirección sin código recompilado ni alias */
    PN_RUN_RESET = 2,
} PnRunResult;

PnRunResult pn_run(CPUState* ctx, const PnGame* game, volatile int* quit);

/* Las direcciones que faltaron se anotan en este archivo; kit/ las pasa a
 * DolRecomp en la próxima compilación (como el ciclo de Pocket Native). */
void pn_run_set_miss_log(const char* path);

/* Estadísticas para el perfilador del menú. */
typedef struct PnRunStats {
    u64 dispatches, cache_hits, alias_hits, misses;
} PnRunStats;
extern PnRunStats pn_run_stats;

#ifdef __cplusplus
}
#endif
#endif
