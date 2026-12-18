/* pn_gp.h — publicación del gather pipe y errores de mapeo extra.
 *
 * Va aparte de pn_mem.h a propósito: pn_mem.h y pn_cpu.h los incluye cada
 * archivo de código generado, y cambiarlos obliga a recompilar el juego
 * entero (horas bajo qemu). Lo que sigue solo lo usa el runtime.
 * Pocket Native GC/Wii — GPL-3.0-or-later. */
#ifndef PN_GP_H
#define PN_GP_H

#include <stdint.h>
#include "pn_mem.h"

#ifdef __cplusplus
extern "C" {
#endif

/* El gather pipe acumula para ahorrar llamadas (el Gekko real lo vacía en
 * ráfagas de 32 bytes), así que hay que publicarlo donde el juego puede
 * estar esperando a la GPU:
 *   - sync: GXFlush termina en PPCSync. El código generado llama a
 *     ppc_memory_fence(); el enlace la redirige (-Wl,--wrap) a una versión
 *     que primero publica, sin tocar el C generado;
 *   - lecturas de CP/PE/PI/VI (bucles de espera);
 *   - un límite de latencia en el reloj de eventos (espera en OSSleepThread).
 * Sin esto, un GXDrawDone corto se quedaba en el búfer y el PE nunca avisaba. */
typedef struct PnGpStats { uint64_t sync, mmio, latency, flushes; } PnGpStats;
extern PnGpStats pn_gp_stats;
static inline int pn_gp_pending(void) { return pn_gp.wp != pn_gp.start; }

/* ¿[phys, phys+len) cae entero en una zona extra mapeada (RELs)? */
int pn_mem_extra_contains(uint32_t phys, uint32_t len);

/* errores de pn_mem_map_extra (0 = bien) */
enum { PN_MAP_EINVAL = -1, PN_MAP_ERANGE = -2, PN_MAP_EOVERLAP = -3, PN_MAP_EMMAP = -4 };

#ifdef __cplusplus
}
#endif
#endif
