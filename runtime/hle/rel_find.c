/* rel_find.c — busca el código recompilado de un REL por dirección.
 * La tabla la escribe el kit (pnwii.py relglue); sin RELs queda vacía.
 * Pocket Native GC/Wii — GPL-3.0-or-later. */
#include "cpu/pn_run.h"

typedef struct { u32 start; PnFunction (*find)(u32); } PnRelFind;
extern const PnRelFind pn_rel_table[] __attribute__((weak));
extern const unsigned pn_rel_count __attribute__((weak));

PnFunction pn_rel_lookup(u32 a) {
    if (!&pn_rel_count || !pn_rel_count || a < pn_rel_table[0].start) return 0;
    unsigned lo = 0, hi = pn_rel_count;
    while (lo < hi) { unsigned mid = (lo + hi) / 2; if (pn_rel_table[mid].start <= a) lo = mid + 1; else hi = mid; }
    return lo ? pn_rel_table[lo - 1].find(a) : 0;
}
