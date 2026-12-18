/* pn_run_ext.h — extensiones del despachador que solo usa el runtime.
 *
 * Van aparte de pn_run.h a propósito: pn_run.h lo incluye cada archivo de
 * enlace de RELs generado (cientos en SOUP01) y cambiarlo obliga a
 * recompilarlos. Pocket Native GC/Wii — GPL-3.0-or-later. */
#ifndef PN_RUN_EXT_H
#define PN_RUN_EXT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Olvida lo que el despachador recuerda de [ea, ea+len): icbi, código
 * copiado de nuevo, carga o descarga de un REL. */
void pn_lookup_invalidate(uint32_t ea, uint32_t len);

/* Secciones de código del DOL (copias de su contenido original) para el
 * índice de alias de código copiado. Una por sección: no se indexa el hueco
 * entre secciones (con código en MEM1 y MEM2 eran 256 MiB de ceros). */
typedef struct PnTextSection { uint32_t addr, size; const uint8_t* data; } PnTextSection;
void pn_run_set_text_sections(const PnTextSection* s, unsigned n);

/* Contadores de las instrucciones de caché que hace el runtime */
typedef struct PnCacheOpStats { uint64_t dcbst, dcbf, dcbi, icbi, unknown; } PnCacheOpStats;
extern PnCacheOpStats pn_cacheop_stats;

#ifdef __cplusplus
}
#endif
#endif
