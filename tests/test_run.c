/* Prueba del despachador: caché de búsqueda, alias de código copiado y
 * registro de direcciones sin código. Pocket Native GC/Wii — GPL-3.0+. */
#define DOLRECOMP_CPU_HEADER "pn_cpu.h"
#include "fixture_generated.c" /* código de prueba de DolRecomp */
#include "pn_run.h"
#include "pn_run_ext.h"

#include <stdio.h>

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FALLA %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* rebanadas cortas: el bucle vuelve seguido al anfitrión */
s64 pn_events_slice(void) { return 64; }

static PnFunction fixture_find(u32 a) { return dolrecomp_find_original(a); }

/* "DOL" sintético para el alias: 64 bytes de instrucciones */
static u8 text[64];
static u32 calls_original;
static void original_fn(CPUState* ctx) {
    calls_original++;
    CHECK(ctx->pc == 0x80300010u); /* entra con la dirección original */
    ctx->pc = 0x81234564u;          /* y "vuelve" a un sitio sin código */
}
static PnFunction duplicate(u32 a) {
    return a == 0x80300000u || a == 0x80300020u ? original_fn : NULL;
}
static PnFunction alias_find_fn(u32 a) { return a == 0x80300010u ? original_fn : NULL; }

int main(void) {
    if (pn_mem_init(PN_CONSOLE_GAMECUBE)) return 2;
    CPUState cpu;
    pn_cpu_attach(&cpu);
    volatile int quit = 0;

    /* 1. el bucle entero del fixture corre hasta volver a lr (sin código) */
    PnGame g = {.find = fixture_find, .entry_point = 0x80004020u};
    cpu.pc = 0x80004020u;
    cpu.lr = 0x81234564u;
    cpu.gpr[3] = 1000;
    pn_run_set_miss_log("/tmp/pn_misses.txt");
    PnRunResult r = pn_run(&cpu, &g, &quit);
    CHECK(r == PN_RUN_MISS);
    CHECK(cpu.pc == 0x81234564u && cpu.gpr[3] == 0);
    CHECK(pn_run_stats.cache_hits > 0); /* el bucle vuelve al anfitrión y acierta */

    /* 2. código copiado del DOL a 0x80000500 (vector) se ejecuta como el original */
    for (int i = 0; i < 64; i++) text[i] = (u8)(i * 7 + 1);
    PnGame g2 = {.find = alias_find_fn, .text = text, .text_size = sizeof(text), .text_base = 0x80300000u};
    memcpy(pn_host(0x80000500u), text + 0x10, 32);
    pn_lookup_flush();
    cpu.pc = 0x00000500u; /* física, como deja pc una excepción */
    r = pn_run(&cpu, &g2, &quit);
    CHECK(r == PN_RUN_MISS && calls_original == 1);
    CHECK(pn_run_stats.alias_hits == 1);
    /* segunda vez: ya en la caché */
    cpu.pc = 0x00000500u;
    pn_run(&cpu, &g2, &quit);
    CHECK(calls_original == 2 && pn_run_stats.alias_hits == 1);

    /* Dos candidatos idénticos hasta el retorno. No elegir el primero ni
     * intentar distinguirlos leyendo fuera de la sección de código. */
    memset(text, 0, sizeof text);
    for (int k = 0; k < 64; k += 32) {
        text[k] = 0x4E; text[k + 1] = 0x80; text[k + 3] = 0x20;
    }
    g2.find = duplicate;
    pn_run_set_text_sections(NULL, 0);
    cpu.pc = 0x80500000u;
    memcpy(pn_host(cpu.pc), text, 32);
    CHECK(pn_run(&cpu, &g2, &quit) == PN_RUN_MISS && calls_original == 2);

    /* Una dirección baja sin función no implica una excepción. */
    cpu.pc = 0;
    CHECK(pn_run(&cpu, &g2, &quit) == PN_RUN_MISS && !cpu.exception);
    ppc_program_exception(&cpu, PPC_PROGRAM_ILLEGAL, 0x80004020u);
    CHECK(pn_run(&cpu, &g2, &quit) == PN_RUN_MISS && cpu.exception == PPC_EXC_PROGRAM);
    CHECK(cpu.pc == 0x700u && cpu.srr0 == 0x80004020u);
    pn_run_set_miss_log(NULL);
    pn_mem_shutdown();
    if (failures) return 1;
    printf("despacho: %llu despachos, %llu aciertos de caché, %llu alias, %llu sin código\n",
           (unsigned long long)pn_run_stats.dispatches, (unsigned long long)pn_run_stats.cache_hits,
           (unsigned long long)pn_run_stats.alias_hits, (unsigned long long)pn_run_stats.misses);
    return 0;
}
