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
#include "pn_run_ext.h"
#include "pn_mem.h"
#include "pn_gp.h"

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
    u64 ahash; /* alias: huella de los 32 bytes en pc cuando se resolvió */
} Slot;
static Slot cache[CACHE_SIZE];

static void idle_cache_clear(void);
void pn_lookup_flush(void) { memset(cache, 0, sizeof(cache)); idle_cache_clear(); }

void pn_lookup_invalidate(uint32_t ea, uint32_t len) {
    idle_cache_clear(); /* código reescrito: el análisis de bucles ya no vale */
    for (uint32_t a = ea & ~3u; a - (ea & ~3u) < len; a += 4u) {
        uint32_t keys[2] = {a, a < PN_MEM1_SIZE ? (a | 0x80000000u) : (a & 0x3FFFFFFFu)};
        for (int k = 0; k < 2; k++) {
            Slot* s = &cache[(keys[k] >> 2) & (CACHE_SIZE - 1u)];
            if (s->pc == keys[k]) memset(s, 0, sizeof *s);
        }
    }
}

/* ---- ganchos débiles --------------------------------------------------- */
__attribute__((weak)) void pn_events_advance(CPUState* ctx) { (void)ctx; }
__attribute__((weak)) void pn_events_idle(CPUState* ctx) { (void)ctx; }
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

typedef struct { u64 hash; u32 addr, section; } AliasEntry;
static AliasEntry* alias_index;
static u32 alias_count;

static int alias_cmp(const void* a, const void* b) {
    const AliasEntry* x = a;
    const AliasEntry* y = b;
    return x->hash < y->hash ? -1 : x->hash > y->hash ? 1 : (x->addr < y->addr ? -1 : x->addr > y->addr);
}

/* Secciones de código del DOL. Si boot las da, el índice se hace por
 * sección: antes se indexaba el intervalo de la primera a la última, y con
 * código en MEM1 y en MEM2 eso eran 256 MiB (y ~1 GiB de índice). */
static PnTextSection text_secs[8];
static unsigned text_nsecs;
void pn_run_set_text_sections(const PnTextSection* sec, unsigned n) {
    pn_lookup_flush();
    text_nsecs = 0;
    for (unsigned i = 0; i < n && text_nsecs < 8; i++)
        if (sec[i].data && sec[i].size >= ALIAS_WORDS * 4u) text_secs[text_nsecs++] = sec[i];
    free(alias_index);
    alias_index = NULL;
    alias_count = 0;
}

/* Se construye la primera vez que hace falta: un hash por cada ventana de
 * 32 bytes alineada a instrucción, sin cruzar el final de una sección.
 * ~1M entradas para 4 MiB de código. */
static void alias_build(const PnGame* game) {
    if (alias_index) return;
    PnTextSection legacy = {game->text_base, game->text_size, game->text};
    const PnTextSection* secs = text_nsecs ? text_secs : &legacy;
    unsigned ns = text_nsecs ? text_nsecs : (game->text ? 1u : 0u);
    u64 n = 0;
    for (unsigned k = 0; k < ns; k++)
        if (secs[k].size >= ALIAS_WORDS * 4u) n += secs[k].size / 4u - ALIAS_WORDS + 1u;
    if (!n || n > (64u << 20) / sizeof(AliasEntry)) return; /* más de 64 MiB de índice: no */
    alias_index = malloc((size_t)n * sizeof(*alias_index));
    if (!alias_index) return;
    u32 j = 0;
    for (unsigned k = 0; k < ns; k++) {
        if (secs[k].size < ALIAS_WORDS * 4u) continue;
        u32 m = secs[k].size / 4u - ALIAS_WORDS + 1u;
        for (u32 i = 0; i < m; i++) {
            alias_index[j].hash = window_hash(secs[k].data + i * 4u);
            alias_index[j].section = k;
            alias_index[j].addr = secs[k].addr + i * 4u;
            j++;
        }
    }
    qsort(alias_index, j, sizeof(*alias_index), alias_cmp);
    alias_count = j;
}

/* No leer fuera de la región invitada al distinguir prólogos repetidos. */
static int alias_readable(u32 pc, u32 len) {
    u32 a = pc & PN_CANON_MASK;
    if (a < PN_MEM1_SIZE) return len <= PN_MEM1_SIZE - a;
    if (pn_mem.mem2 && a - 0x10000000u < PN_MEM2_SIZE)
        return len <= PN_MEM2_SIZE - (a - 0x10000000u);
    if (a - PN_L2C_BASE < PN_L2C_SIZE) return len <= PN_L2C_SIZE - (a - PN_L2C_BASE);
    return pn_mem_extra_contains(a, len);
}

static int alias_find(const PnGame* game, u32 pc, u32* original, u64* key) {
    const u32 prefix = ALIAS_WORDS * 4u;
    if ((pc & 3u) || PN_IS_MMIO(pc) || !alias_readable(pc, prefix)) return 0;
    alias_build(game);
    if (!alias_index) return 0;
    const u8* copy = pn_host(pc);
    u64 h = window_hash(copy);
    u32 lo = 0, hi = alias_count;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2u;
        if (alias_index[mid].hash < h) lo = mid + 1u; else hi = mid;
    }
    PnTextSection legacy = {game->text_base, game->text_size, game->text};
    u32 first = lo, last = lo;
    while (last < alias_count && alias_index[last].hash == h) last++;
    /* Solo se cachea un prefijo único. Si se repite, la palabra decisiva
     * puede cambiar sin cambiar el hash de los primeros 32 bytes. */
    for (u32 len = prefix; len <= 256u && alias_readable(pc, len); len += 4u) {
        u32 matches = 0;
        for (u32 i = first; i < last; i++) {
            const AliasEntry* e = &alias_index[i];
            if (e->addr == pc || !game->find(e->addr)) continue;
            const PnTextSection* sec = text_nsecs ? &text_secs[e->section] : &legacy;
            u32 off = e->addr - sec->addr, left = sec->size - off;
            if (memcmp(sec->data + off, copy, left < len ? left : len)) continue;
            if (left < len) return 0; /* candidato truncado: no se puede descartar */
            *original = e->addr;
            if (++matches == 2) break;
        }
        if (!matches) return 0;
        if (matches == 1) {
            *key = len == prefix ? (h | 1u) : 0;
            return 1;
        }
        /* No decidir por los datos que siguen a un retorno. */
        for (u32 k = len == prefix ? 0 : len - 4u; k < len; k += 4u)
            if (read_be(copy + k) == 0x4E800020u) return 0;
    }
    return 0; /* ambigüedad: registrar el fallo en vez de elegir al azar */
}

/* ---- búsqueda ---------------------------------------------------------- */
static inline u32 cached_pc(u32 pc) {
    /* MEM1 física -> vista con caché, como dolrecomp_physical_pc_alias */
    return pc < PN_MEM1_SIZE ? (pc | 0x80000000u) : pc;
}

static PnFunction resolve(const PnGame* game, u32 pc, u32* run_pc) {
    Slot* s = &cache[(pc >> 2) & (CACHE_SIZE - 1u)];
    if (__builtin_expect(s->pc == pc && s->fn, 1)) {
        /* un alias se fía del CONTENIDO de pc: si ese código se reescribió
         * (A -> B), ya no vale. Las entradas directas no pagan esto. */
        if (__builtin_expect(!s->ahash, 1) || (window_hash(pn_host(pc)) | 1u) == s->ahash) {
            pn_run_stats.cache_hits++;
            *run_pc = s->run;
            return s->fn;
        }
        memset(s, 0, sizeof *s);
    }
    u32 target = cached_pc(pc);
    PnFunction fn = game->find(target);
    u64 ahash = 0;
    if (!fn) {
        u32 original;
        if (alias_find(game, target, &original, &ahash)) {
            fn = game->find(original);
            target = original;
            pn_run_stats.alias_hits++;
            if (!ahash) { *run_pc = target; return fn; }
        }
    }
    if (fn) {
        s->pc = pc;
        s->run = target;
        s->fn = fn;
        s->ahash = ahash;
    }
    *run_pc = target;
    return fn;
}

/* ---- vectores de excepción del SO ------------------------------------- */
/* OSExceptionInit copia OSExceptionVector a cada vector (0x100, 0x200...) y
 * en cada copia cambia una instrucción, `li r3, N`, por el número de la
 * excepción. Los primeros 32 bytes son iguales al original, así que el alias
 * ejecutaba la versión recompilada del ORIGINAL, que tiene `li r3, 0`: toda
 * excepción llegaba como la 0 y acababa en __OSUnhandledException + PPCHalt
 * (SOUP01: la 0x800 de FP no disponible en __OSInitAudioSystem).
 * Estos tramos son cortos y de un repertorio fijo (mtsprg/mfspr, lwz/stw,
 * lhz/sth, ori, mfcr, mfmsr, mr, li/lis/addi, rlwinm, bne, b, rfi): aquí se
 * interpretan tal como están en la RAM. Antes de tocar nada se recorre el
 * tramo entero; con una sola instrucción desconocida se usa el despacho
 * normal. */
#define VEC_MAX_INSNS 64u

static int alias_readable(u32 pc, u32 len);
/* MEM1, MEM2 (Wii), L2 bloqueada y zonas extra. Antes solo MEM1: los
 * contextos de los hilos de Skyward Sword están en MEM2, el tramo se
 * detenía en "stw r3, 12(r4)" (0x808) y volvía a empezar allí para siempre. */
static int vec_readable(u32 a) {
    return !(a & 3u) && alias_readable(a, 4u);
}
static void vec_bad_access(u32 pc, u32 ea) {
    static int told;
    if (!told++) fprintf(stderr, "vector: acceso fuera de la memoria en %08X (dirección %08X)\n", pc, ea);
}

static int vec_supported(u32 w) {
    u32 op = w >> 26, xo = (w >> 1) & 0x3FFu;
    switch (op) {
    case 14: case 15: case 24: case 32: case 36: case 40: case 44: return 1;
    case 21: return 1;                                  /* rlwinm(.) */
    case 18: return (w & 3u) == 0;                      /* b, sin AA/LK */
    case 16: {                                          /* bc 4/12/20, sin AA/LK */
        u32 bo = (w >> 21) & 31u;
        return (w & 3u) == 0 && (bo == 4u || bo == 12u || bo == 20u);
    }
    case 19: return xo == 50u || xo == 150u;            /* rfi, isync */
    case 31:
        if (w & 1u) return 0;
        return xo == 339u || xo == 467u || xo == 19u || xo == 83u || xo == 444u || xo == 598u;
    default: return 0;
    }
}

/* Recorre los caminos desde pc hasta rfi. 1 si todo es interpretable. */
static int vec_scan(u32 pc, unsigned depth) {
    for (u32 n = 0; n < VEC_MAX_INSNS; n++, pc += 4u) {
        if (!vec_readable(pc)) return 0;
        u32 w = read_be(pn_host(pc));
        if (!vec_supported(w)) return 0;
        u32 op = w >> 26;
        if (op == 19 && ((w >> 1) & 0x3FFu) == 50u) return 1; /* rfi */
        if (op == 18) {
            s32 d = (s32)(w << 6) >> 6 & ~3;
            return depth < 4u && vec_scan(pc + (u32)d, depth + 1u);
        }
        if (op == 16) {
            s32 d = (s32)(s16)(w & 0xFFFCu);
            if (((w >> 21) & 31u) == 20u) return depth < 4u && vec_scan(pc + (u32)d, depth + 1u);
            if (depth >= 4u || !vec_scan(pc + (u32)d, depth + 1u)) return 0;
        }
    }
    return 0;
}

static u32 vec_mask(u32 mb, u32 me) {
    u32 m = (mb <= me) ? ((0xFFFFFFFFu >> mb) & (0xFFFFFFFFu << (31u - me)))
                       : ((0xFFFFFFFFu >> mb) | (0xFFFFFFFFu << (31u - me)));
    return m;
}

static void vec_cr0(CPUState* c, u32 v) {
    u32 f = (s32)v < 0 ? 8u : v ? 4u : 2u;
    if (c->xer & 0x80000000u) f |= 1u;
    c->cr = (c->cr & 0x0FFFFFFFu) | (f << 28);
}

static int vector_stub_ok(u32 pc) {
    u32 a = pc & PN_CANON_MASK;
    return a >= 0x100u && a < 0x1800u && vec_scan(pc, 0);
}

/* Ejecuta el tramo hasta su rfi (o hasta una excepción, que deja pc en su
 * vector). Llamar solo si vector_stub_ok(pc). */
static void vector_stub_exec(CPUState* c) {
    u32 pc = c->pc;
    for (u32 n = 0; n < 4u * VEC_MAX_INSNS; n++) {
        u32 w = read_be(pn_host(pc));
        u32 op = w >> 26, rd = (w >> 21) & 31u, ra = (w >> 16) & 31u, rb = (w >> 11) & 31u;
        s32 simm = (s16)(w & 0xFFFFu);
        u32 uimm = w & 0xFFFFu, ea = (ra ? c->gpr[ra] : 0u) + (u32)simm;
        u32 next = pc + 4u;
        c->downcount--;
        switch (op) {
        case 14: c->gpr[rd] = (ra ? c->gpr[ra] : 0u) + (u32)simm; break;
        case 15: c->gpr[rd] = (ra ? c->gpr[ra] : 0u) + (uimm << 16); break;
        case 24: c->gpr[ra] = c->gpr[rd] | uimm; break;
        case 21: {
            u32 sh = rb, mb = (w >> 6) & 31u, me = (w >> 1) & 31u;
            u32 r = sh ? (c->gpr[rd] << sh) | (c->gpr[rd] >> (32u - sh)) : c->gpr[rd];
            c->gpr[ra] = r & vec_mask(mb, me);
            if (w & 1u) vec_cr0(c, c->gpr[ra]);
            break;
        }
        case 32: if (!vec_readable(ea)) { vec_bad_access(pc, ea); return; } c->gpr[rd] = read_be(pn_host(ea)); break;
        case 40: if (!vec_readable(ea & ~3u)) { vec_bad_access(pc, ea); return; }
                 { const u8* p = pn_host(ea); c->gpr[rd] = ((u32)p[0] << 8) | p[1]; } break;
        case 36: if (!vec_readable(ea)) { vec_bad_access(pc, ea); return; }
                 { u8* p = pn_host(ea); u32 v = c->gpr[rd];
                   p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v; } break;
        case 44: if (!vec_readable(ea & ~3u)) { vec_bad_access(pc, ea); return; }
                 { u8* p = pn_host(ea); p[0] = (u8)(c->gpr[rd] >> 8); p[1] = (u8)c->gpr[rd]; } break;
        case 18: next = pc + (u32)((s32)(w << 6) >> 6 & ~3); break;
        case 16: {
            u32 bo = rd, bit = (c->cr >> (31u - ra)) & 1u;
            if (bo == 20u || (bo == 12u && bit) || (bo == 4u && !bit)) next = pc + (u32)(s32)(s16)(w & 0xFFFCu);
            break;
        }
        case 19:
            if (((w >> 1) & 0x3FFu) == 50u) { ppc_rfi(c, pc); return; }
            break; /* isync */
        case 31: {
            u32 xo = (w >> 1) & 0x3FFu;
            u16 spr = (u16)(ra | (rb << 5));
            if (xo == 339u) { u32 v = ppc_mfspr(c, spr, pc); if (c->exception) return; c->gpr[rd] = v; }
            else if (xo == 467u) { ppc_mtspr(c, spr, c->gpr[rd], pc); if (c->exception) return; }
            else if (xo == 19u) c->gpr[rd] = c->cr;
            else if (xo == 83u) c->gpr[rd] = c->msr;
            else if (xo == 444u) c->gpr[ra] = c->gpr[rd] | c->gpr[rb];
            break; /* 598: sync */
        }
        }
        pc = next;
        c->pc = pc;
    }
    return;
}

/* ---- bucles de espera -------------------------------------------------- */
/* Un bucle corto que vuelve a pc y solo lee memoria, compara y calcula en
 * registros: lwz/lhz/lbz (también indexadas), cmp*, andi., rlwinm, ori,
 * addi/addis, or (mr), sync/isync y saltos condicionales sin enlace. Nada
 * que escriba memoria, llame o cambie registros especiales: dejar pasar el
 * tiempo es lo mismo que darle más vueltas. Patrón como el de Dolphin. */
uint64_t pn_idle_skips;
static int idle_insn_ok(u32 w) {
    u32 op = w >> 26, xo = (w >> 1) & 0x3FFu;
    switch (op) {
    case 10: case 11: case 14: case 15: case 21: case 24: case 28: case 29:
    case 32: case 34: case 40: case 42: return 1;
    case 31:
        return xo == 0 || xo == 32 || xo == 23 || xo == 87 || xo == 279 || xo == 444 || xo == 598;
    case 19: return xo == 150;
    default: return 0;
    }
}
static int idle_loop_scan(u32 pc);
/* resultado por dirección: el análisis se repite en cada vuelta del bucle */
#define IDLE_CACHE 64u
static struct { u32 pc; int idle; } idle_cache[IDLE_CACHE];
static void idle_cache_clear(void) { memset(idle_cache, 0, sizeof idle_cache); }
int pn_is_idle_loop(u32 pc) {
    unsigned k = (pc >> 2) & (IDLE_CACHE - 1u);
    if (idle_cache[k].pc == pc && pc) return idle_cache[k].idle;
    int r = idle_loop_scan(pc);
    idle_cache[k].pc = pc;
    idle_cache[k].idle = r;
    return r;
}
static int idle_loop_scan(u32 pc) {
    if ((pc & 3u) || PN_IS_MMIO(pc) || !alias_readable(pc, 32u)) return 0;
    for (u32 i = 0; i < 8u; i++) {
        u32 at = pc + 4u * i, w = read_be(pn_host(at));
        u32 op = w >> 26;
        if (op == 16 && !(w & 3u)) {                 /* bc sin AA ni LK */
            u32 target = at + (u32)(s32)(s16)(w & 0xFFFCu);
            if (target == pc) return i > 0;          /* vuelve al principio */
            u32 bo = (w >> 21) & 31u;
            if ((bo & 0x14u) == 0x14u) return 0;     /* salto siempre: fuera del patrón */
            if (!(bo & 4u)) return 0;                /* usa CTR */
            continue;                                /* salida del bucle */
        }
        if (op == 18 && !(w & 3u)) {                 /* b sin AA ni LK */
            u32 target = at + (u32)((s32)(w << 6) >> 6 & ~3);
            return target == pc && i > 0;
        }
        if (!idle_insn_ok(w)) return 0;
    }
    return 0;
}

/* Excepciones que el juego sí atiende (su vector tiene código). Las primeras
 * de cada tipo van al log: si el SO del juego no sabe tratarla, acaba en
 * __OSUnhandledException + PPCHalt y la pantalla queda en negro sin más pista.
 * FP no disponible (0x800) es normal: el SDK cambia el contexto FPU así. */
static void log_exception(const CPUState* ctx) {
    static unsigned seen[32];
    unsigned kind = (unsigned)__builtin_ctz(ctx->exception);
    if (kind >= 32 || seen[kind]++ >= 4u) return;
    u32 insn = PN_IS_MMIO(ctx->srr0) ? 0 : read_be(pn_host(ctx->srr0));
    fprintf(stderr, "excepción del juego %04X: SRR0 %08X SRR1 %08X instrucción %08X DAR %08X DSISR %08X LR %08X%s\n",
            ctx->pc, ctx->srr0, ctx->srr1, insn, ctx->dar, ctx->dsisr, ctx->lr,
            seen[kind] == 4u ? " (no se registran más de este tipo)" : "");
}

static struct { uint32_t a, b; } trace_ranges[16];
static unsigned trace_nranges, trace_left = 400;
void pn_trace_add_range(uint32_t start, uint32_t end) {
    if (trace_nranges < 16 && end > start) { trace_ranges[trace_nranges].a = start; trace_ranges[trace_nranges++].b = end; }
}
void pn_trace_set_max(unsigned max) { trace_left = max; }
static unsigned trace_pending; /* tramos guardados hasta pn_trace_arm */
void pn_trace_wait_arm(void) {
    if (trace_nranges) { trace_pending = trace_nranges; trace_nranges = 0; }
}
void pn_trace_arm(void) {
    if (trace_pending) {
        trace_nranges = trace_pending;
        trace_pending = 0;
        fprintf(stderr, "rastreo: activado\n");
    }
}
static void trace_hit(const CPUState* ctx) {
    u32 pc = ctx->pc & PN_CANON_MASK;
    for (unsigned i = 0; i < trace_nranges; i++)
        if (pc >= (trace_ranges[i].a & PN_CANON_MASK) && pc < (trace_ranges[i].b & PN_CANON_MASK)) {
            const u8* t = pn_host(0x800000E4u);
            u32 thr = ((u32)t[0] << 24) | ((u32)t[1] << 16) | ((u32)t[2] << 8) | t[3];
            fprintf(stderr, "rastreo: pc %08X lr %08X r3 %08X r4 %08X r5 %08X r6 %08X hilo %08X\n", ctx->pc, ctx->lr,
                    ctx->gpr[3], ctx->gpr[4], ctx->gpr[5], ctx->gpr[6], thr);
            if (--trace_left == 0) {
                trace_nranges = 0;
                fprintf(stderr, "rastreo: (límite de líneas)\n");
            }
            return;
        }
}

/* Llamar a una función del juego desde el runtime (p. ej. una retrollamada
 * que el SDK haría y aquí no ocurre): se guarda el estado del CPU, se entra
 * en addr con r3/r4 y LR apuntando a una dirección centinela, se despacha
 * hasta volver y se restaura todo. Sin eventos ni interrupciones dentro. */
static const PnGame* cur_game;
#define PN_CALL_SENTINEL 0xFFFFFFF0u
int pn_call_guest(CPUState* c, u32 addr, u32 a0, u32 a1) {
    if (!cur_game || !addr) return 0;
    CPUState saved = *c;
    c->gpr[3] = a0;
    c->gpr[4] = a1;
    c->lr = PN_CALL_SENTINEL;
    c->pc = addr;
    c->exception = 0;
    for (int n = 0; n < 200000 && c->pc != PN_CALL_SENTINEL && !c->exception; n++) {
        u32 run_pc;
        PnFunction fn = resolve(cur_game, c->pc, &run_pc);
        if (!fn) break;
        c->pc = run_pc;
        fn(c);
    }
    int ok = c->pc == PN_CALL_SENTINEL;
    *c = saved;
    return ok;
}

PnRunResult pn_run(CPUState* ctx, const PnGame* game, volatile int* quit) {
    cur_game = game;
    ctx->downcount = pn_events_slice();
    while (!__atomic_load_n(quit, __ATOMIC_ACQUIRE)) { /* la pone otro hilo */
        if (ctx->downcount <= 0) {
            pn_events_advance(ctx); /* puede poner una interrupción */
            ctx->downcount = pn_events_slice();
        }
        if (__builtin_expect((ctx->pc & PN_CANON_MASK) - 0x100u < 0x1700u, 0) && vector_stub_ok(ctx->pc)) {
            if (ctx->exception) log_exception(ctx);
            ctx->exception = 0;
            vector_stub_exec(ctx);
            pn_run_stats.dispatches++;
            continue;
        }
        if (__builtin_expect(trace_nranges != 0, 0)) trace_hit(ctx);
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
            if (ctx->exception) {
                /* un vector de excepción: lo útil es DÓNDE saltó y con qué instrucción */
                u32 insn = PN_IS_MMIO(ctx->srr0) ? 0 : read_be(pn_host(ctx->srr0));
                fprintf(stderr, "pn_run: excepción %04X: SRR0 %08X SRR1 %08X instrucción %08X\n",
                        ctx->pc, ctx->srr0, ctx->srr1, insn);
            }
            if (miss_log) {
                fprintf(miss_log, "%08X\n", ctx->pc);
                fflush(miss_log);
            }
            return PN_RUN_MISS;
        }
        /* Solo consumir la excepción si hay código para su vector.
         * Un MISS conserva la causa real para el diagnóstico del frontal. */
        if (__builtin_expect(ctx->exception != 0, 0)) log_exception(ctx);
        ctx->exception = 0;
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
        if (__builtin_expect(ctx->downcount <= 0, 0) && !ctx->exception && ctx->pc == run_pc &&
            pn_is_idle_loop(ctx->pc)) {
            pn_idle_skips++;
            pn_events_idle(ctx);
        }
    }
    return PN_RUN_QUIT;
}
