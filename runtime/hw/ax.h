/* Mezcla AX de Wii en HLE: ver ax.c.
 * Pocket Native GC/Wii — GPL-3.0-or-later. */
#ifndef PN_AX_H
#define PN_AX_H
#include <stdint.h>

typedef struct AxStats {
    uint64_t lists, voices, voice_ms, samples, loops, ended, outputs, bad_addr, unknown;
    uint64_t shifted, implausible, dumps, bad_chain; /* PB con la variante sin actualizaciones; que no cuadran; copiados al registro */
    int32_t peak; /* pico absoluto de la salida, 0..32767 */
} AxStats;

/* Ejecuta una lista de órdenes del ucode AXWii en `addr` (física), de `words`
 * palabras de 16 bits. 1 si llegó a END. */
int ax_run_list(uint32_t addr, uint32_t words);
void ax_reset(void);
const AxStats* ax_stats(void);

#endif
