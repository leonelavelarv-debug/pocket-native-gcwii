/* pn_run.c — despacho del código recompilado.
 *
 * Pocket Native GC/Wii — GPL-3.0-or-later.
 *
 * El código de DolRecomp vuelve al anfitrión en cada salto indirecto
 * (blr, bctr, bctrl), en cada excepción y cuando se le acaba el
 * presupuesto de ciclos en un bucle. Ahí hay que encontrar la función de
 * la siguiente dirección. DolRecomp lo hace recorriendo rangos; aquí va
 * primero una caché de 16384 entradas (mapeo directo, una comparación),
 * que en un juego típico acierta casi siempre, y solo al fallar se usa la
 * búsqueda de DolRecomp.
 *
 * Código copiado: el SO del juego copia trozos del DOL a otras direcciones
 * (vectores de excepción en 0x80000x00, trampolines). No tienen función
 * recompilada propia, pero sus instrucciones son idénticas a las de su
 * sitio original en el DOL; se busca ese sitio por contenido y se ejecuta
 * su versión recompilada. Si tampoco se encuentra, se anota para la
 * próxima compilación.
 */
#include "pn_run.h"
#include "pn_mem.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

PnRunStats pn_run_stats;

#define CACHE_BITS 14u
#define CACHE_SIZE (1u << CACHE_BITS)
typedef struct {
    u32 pc;  /* dirección pedida */
    u32 run; /* dirección con la que se entra a fn (otra si es alias) */
    PnFunction fn;
} Slot;
static Slot cache[CACHE_SIZE];

void pn_lookup_flush(void) { memset(cache, 0, sizeof(cache)); }

/* ---- ganchos débiles --------------------------------------------------- */
__attribute__((weak)) void pn_events_advance(CPUState* ctx) { (void)ctx; }
__attribute__((weak)) s64 pn_events_slice(void) { return 20000; }

/* ---- registro de fallos ------------------------------------------------ */
static FILE* miss_log;
void pn_run_set_miss_log(const char* path) {
    if (miss_log) fclose(miss_log);
    miss_log = path ? fopen(path, "a") : NULL;
}

/* ---- alias de código copiado ------------------------------------------- */
#define ALIAS_WORDS 8u /* 32 bytes deben coincidir */

static u32 read_be(const u8* p) { return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3]; }

static u64 window_hash(const u8* p) {
    u64 h = 1469598103934665603ull; /* FNV-1a de 64 bits */
    for (u32 i = 0; i < ALIAS_WORDS * 4u; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

typedef struct { u64 hash; u32 offset; } AliasEntry;
static AliasEntry* alias_index;
static u32 alias_count;

static int alias_cmp(const void* a, const void* b) {
    const AliasEntry* x = a;
    const AliasEntry* y = b;
    return x->hash < y->hash ? -1 : x->hash > y->hash ? 1 : (x->offset < y->offset ? -1 : x->offset > y->offset);
}

/* Se construye la primera vez que hace falta: un hash por cada ventana de
 * 32 bytes alineada a instrucción. ~1M entradas para 4 MiB de código. */
static void alias_build(const PnGame* game) {
    if (alias_index || !game->text || game->text_size < ALIAS_WORDS * 4u) return;
    u32 n = (game->text_size - ALIAS_WORDS * 4u) / 4u + 1u;
    alias_index = malloc((size_t)n * sizeof(*alias_index));
    if (!alias_index) return;
    for (u32 i = 0; i < n; i++) {
        alias_index[i].hash = window_hash(game->text + i * 4u);
        alias_index[i].offset = i * 4u;
    }
    qsort(alias_index, n, sizeof(*alias_index), alias_cmp);
    alias_count = n;
}

static int alias_find(const PnGame* game, u32 pc, u32* original) {
    alias_build(game);
    if (!alias_index || PN_IS_MMIO(pc)) return 0;
    const u8* here = pn_host(pc);
    u64 h = window_hash(here);
    u32 lo = 0, hi = alias_count;
    while (lo < hi) {
        u32 mid = (lo + hi) / 2u;
        if (alias_index[mid].hash < h) lo = mid + 1u; else hi = mid;
    }
    for (; lo < alias_count && alias_index[lo].hash == h; lo++) {
        u32 off = alias_index[lo].offset;
        if (memcmp(game->text + off, here, ALIAS_WORDS * 4u) != 0) continue;
        u32 addr = game->text_base + off;
        if (addr == pc) continue;
        if (game->find(addr)) {
            *original = addr;
            return 1;
        }
    }
    return 0;
}

/* ---- búsqueda ---------------------------------------------------------- */
static inline u32 cached_pc(u32 pc) {
    /* MEM1 física -> vista con caché, como dolrecomp_physical_pc_alias */
    return pc < PN_MEM1_SIZE ? (pc | 0x80000000u) : pc;
}

static PnFunction resolve(const PnGame* game, u32 pc, u32* run_pc) {
    Slot* s = &cache[(pc >> 2) & (CACHE_SIZE - 1u)];
    if (__builtin_expect(s->pc == pc && s->fn, 1)) {
        pn_run_stats.cache_hits++;
        *run_pc = s->run;
        return s->fn;
    }
    u32 target = cached_pc(pc);
    PnFunction fn = game->find(target);
    if (!fn) {
        u32 original;
        if (alias_find(game, target, &original)) {
            fn = game->find(original);
            target = original;
            pn_run_stats.alias_hits++;
        }
    }
    if (fn) {
        s->pc = pc;
        s->run = target;
        s->fn = fn;
    }
    *run_pc = target;
    return fn;
}

PnRunResult pn_run(CPUState* ctx, const PnGame* game, volatile int* quit) {
    ctx->downcount = pn_events_slice();
    while (!*quit) {
        if (ctx->downcount <= 0) {
            pn_events_advance(ctx); /* puede poner una interrupción */
            ctx->downcount = pn_events_slice();
        }
        /* una excepción ya dejó pc en su vector; solo se limpia la marca */
        ctx->exception = 0;

        u32 run_pc;
        PnFunction fn = resolve(game, ctx->pc, &run_pc);
        pn_run_stats.dispatches++;
        if (__builtin_expect(!fn, 0)) {
            pn_run_stats.misses++;
            u32 w[4] = {0};
            if (!PN_IS_MMIO(ctx->pc))
                for (int i = 0; i < 4; i++) w[i] = read_be(pn_host(ctx->pc + 4u * (u32)i));
            fprintf(stderr, "pn_run: sin código en %08X (lr %08X) [%08X %08X %08X %08X]\n",
                    ctx->pc, ctx->lr, w[0], w[1], w[2], w[3]);
            if (miss_log) {
                fprintf(miss_log, "%08X\n", ctx->pc);
                fflush(miss_log);
            }
            return PN_RUN_MISS;
        }
        ctx->pc = run_pc;
        s64 before = ctx->downcount;
        fn(ctx);
        /* DolRecomp vuelve sin hacer nada si la dirección no es una etiqueta
         * de la función (entrada a mitad de bloque): sin esto, el bucle
         * despacharía la misma dirección para siempre */
        if (__builtin_expect(ctx->pc == run_pc && ctx->downcount == before && !ctx->exception, 0)) {
            fprintf(stderr, "pn_run: %08X no es una entrada del código recompilado\n", run_pc);
            if (miss_log) { fprintf(miss_log, "%08X\n", run_pc); fflush(miss_log); }
            pn_run_stats.misses++;
            return PN_RUN_MISS;
        }
    }
    return PN_RUN_QUIT;
}
