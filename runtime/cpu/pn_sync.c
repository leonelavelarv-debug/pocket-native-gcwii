/* pn_sync.c — sync/eieio del código generado.
 *
 * El juego (y las pruebas) se enlazan con -Wl,--wrap=ppc_memory_fence (lo
 * pone pn_core en su interfaz): cada sync recompilado llega aquí, publica el
 * gather pipe y después hace la barrera original de DolRecomp. Así se
 * corrige sin tocar ni recompilar el C generado. Este archivo va solo para
 * que el enlazador lo tome únicamente cuando se pide el envoltorio.
 * Pocket Native GC/Wii — GPL-3.0-or-later. */
#include "pn_gp.h"

void __real_ppc_memory_fence(void);
void __wrap_ppc_memory_fence(void);

void __wrap_ppc_memory_fence(void) {
    if (pn_gp_pending()) {
        pn_gp_stats.sync++;
        pn_gp_flush();
    }
    __real_ppc_memory_fence();
}
