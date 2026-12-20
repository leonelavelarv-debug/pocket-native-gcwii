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
/* bucles dcbX/addi/bdnz hechos de una vez (0.2.43) y líneas que se saltaron */
typedef struct PnCacheLoopStats { uint64_t loops, lines; } PnCacheLoopStats;
extern PnCacheLoopStats pn_cacheloop_stats;
extern PnCacheOpStats pn_cacheop_stats;

/* Bucles de espera: cuando el código se agota la rebanada dando vueltas
 * a un bucle que solo lee y compara (esperar una interrupción, un registro
 * del hardware), el despachador llama a pn_events_idle y el reloj salta al
 * siguiente evento. Sin esto, en el bucle ocioso del planificador del SO
 * (SelectThread) el tiempo del juego avanzaba a un tercio de lo normal. */
struct CPUState;
void pn_events_idle(struct CPUState* ctx);
extern uint64_t pn_idle_skips;
int pn_is_idle_loop(uint32_t pc); /* para las pruebas */

/* Rastreo de diagnóstico: cada vez que el despachador entra en una dirección
 * dentro de alguno de los tramos [ini, fin), escribe pc, lr, r3-r6 y el hilo
 * actual (hasta max líneas). Las llamadas directas entre funciones no pasan
 * por el despachador; las retrollamadas por puntero (bctrl) y los regresos sí. */
void pn_trace_add_range(uint32_t start, uint32_t end);
void pn_trace_set_max(unsigned max);
/* Ejecuta la función del juego en addr(r3=a0, r4=a1) y vuelve; el estado del
 * CPU se restaura (solo quedan los efectos en memoria). 1 si volvió. */
int pn_call_guest(struct CPUState* c, uint32_t addr, uint32_t a0, uint32_t a1);
/* Rastreo en espera: los tramos solo se activan al llamar pn_trace_arm()
 * (p. ej. en la primera escritura en la NAND). */
void pn_trace_wait_arm(void);
void pn_trace_arm(void);

#ifdef __cplusplus
}
#endif
#endif
