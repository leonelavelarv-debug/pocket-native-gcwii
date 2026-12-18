/* Instrucciones de caché y código copiado (tercera auditoría, 18-12-2026).
 *  - Ocho rutinas (sync, eieio, isync, dcbz, dcbst, dcbf, dcbi, icbi) vuelven
 *    con r4 = 42 por el despachador real. Antes dcbst/dcbf/dcbi/icbi caían en
 *    el vector 0x700 (DolRecomp las delega y no había manejador).
 *  - Código copiado a RAM: A -> B -> A da 1, 2, 1 (antes 1, 1, ...).
 * Se compila contra el C que genera DolRecomp de make_cpu_ops_dol.py, una vez
 * para Broadway y otra para Gekko. Pocket Native GC/Wii — GPL-3.0-or-later. */
#include "generated.h"
#include "pn_run.h"
#include "pn_run_ext.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FALLA %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static PnFunction find(u32 a) { return (PnFunction)dolrecomp_find_original(a); }

#define SENTINEL 0x80F00000u /* sin código: pn_run vuelve con MISS aquí */

static u32 run_at(CPUState* c, const PnGame* g, u32 pc) {
    volatile int quit = 0;
    c->pc = pc;
    c->lr = SENTINEL;
    c->gpr[4] = 0;
    c->gpr[3] = 0x80100000u;
    c->msr = 0x2032u;
    PnRunResult r = pn_run(c, g, &quit);
    CHECK(r == PN_RUN_MISS);
    return c->pc;
}

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    int wii = argv[2][0] == 'w';
    if (pn_mem_init(wii ? PN_CONSOLE_WII : PN_CONSOLE_GAMECUBE)) return 2;
    FILE* f = fopen(argv[1], "rb");
    if (!f) return 2;
    static u8 dol[0x1000];
    size_t n = fread(dol, 1, sizeof dol, f);
    fclose(f);
    u32 size = ((u32)dol[0x90] << 24) | ((u32)dol[0x91] << 16) | ((u32)dol[0x92] << 8) | dol[0x93];
    if (n < 0x100 + size) return 2;
    memcpy(pn_host(0x80003100u), dol + 0x100, size);

    PnTextSection sec = {0x80003100u, size, dol + 0x100};
    pn_run_set_text_sections(&sec, 1);
    PnGame g = {.find = find, .entry_point = 0x80003100u, .text = dol + 0x100, .text_size = size, .text_base = 0x80003100u};
    CPUState c;
    pn_cpu_attach(&c);

    static const char* names[8] = {"sync", "eieio", "isync", "dcbz", "dcbst", "dcbf", "dcbi", "icbi"};
    int ok = 0;
    for (u32 i = 0; i < 8; i++) {
        memset(pn_host(0x80100000u), 0x5A, 32);
        u32 end = run_at(&c, &g, 0x80003100u + 32u * i);
        int good = end == SENTINEL && c.gpr[4] == 42;
        if (!good) fprintf(stderr, "  %s: pc %08X r4 %u srr0 %08X\n", names[i], end, c.gpr[4], c.srr0);
        ok += good;
        if (i == 3) { /* dcbz pone a cero el bloque */
            u8 z[32] = {0};
            CHECK(memcmp(pn_host(0x80100000u), z, 32) == 0);
        }
    }
    printf("%s: %d/8 rutinas vuelven con r4=42\n", wii ? "broadway" : "gekko", ok);
    CHECK(ok == 8);
    CHECK(pn_cacheop_stats.dcbst == 1 && pn_cacheop_stats.dcbf == 1 && pn_cacheop_stats.dcbi == 1 &&
          pn_cacheop_stats.icbi == 1 && pn_cacheop_stats.unknown == 0);

    /* código copiado a RAM: A -> B -> A, sin vaciar nada a mano */
    const u32 A = 0x80003200u, B = 0x80003220u, RAM = 0x80500000u;
    u32 seq[3];
    memcpy(pn_host(RAM), pn_host(A), 32); run_at(&c, &g, RAM); seq[0] = c.gpr[4];
    memcpy(pn_host(RAM), pn_host(B), 32); run_at(&c, &g, RAM); seq[1] = c.gpr[4];
    memcpy(pn_host(RAM), pn_host(A), 32); run_at(&c, &g, RAM); seq[2] = c.gpr[4];
    printf("código copiado: %u, %u, %u\n", seq[0], seq[1], seq[2]);
    CHECK(seq[0] == 1 && seq[1] == 2 && seq[2] == 1);

    pn_mem_shutdown();
    if (failures) return 1;
    puts("cpu_ops: instrucciones de caché y código copiado OK");
    return 0;
}
