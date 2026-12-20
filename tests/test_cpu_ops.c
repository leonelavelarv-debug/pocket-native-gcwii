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

/* el reloj del hardware: aquí cuenta los saltos y libera el bucle */
static int idle_calls;
void pn_events_idle(CPUState* ctx) {
    (void)ctx;
    if (++idle_calls == 3) pn_host(0x80100000u)[3] = 1;
}
static u32 read32(const u8* p) { return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3]; }
static u32 regs[1024];
static u32 test_spr_read(CPUState* cpu, u16 spr, u32 pc) {
    (void)cpu; (void)pc;
    return spr == 287 ? 0xAABBCCDDu : regs[spr];
}
static void test_spr_write(CPUState* cpu, u16 spr, u32 v, u32 pc) {
    (void)cpu; (void)pc;
    regs[spr] = v;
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

    /* La novena palabra cambia incluso sin icbi. Probar en frío y en caliente. */
    for (int flush = 0; flush <= 1; flush++) {
        for (int i = 0; i < 3; i++) {
            if (flush) pn_lookup_flush();
            memcpy(pn_host(RAM), pn_host(0x80003240u + 64u * (i & 1)), 64);
            CHECK(run_at(&c, &g, RAM) == SENTINEL);
            CHECK(c.gpr[4] == 10u * (1u + (i & 1)));
        }
    }
    /* Ninguna rutina coincide con la nueva instrucción. */
    pn_host(RAM)[35] = 3;
    CHECK(run_at(&c, &g, RAM) == RAM && !c.exception);

    /* La versión sin hw.c de esta prueba usa registros de prueba. Los
     * efectos de DEC y el valor por consola se comprueban en hw_wii. */
    c.spr_write = test_spr_write;
    c.spr_read = test_spr_read;
    for (u32 i = 0; i < 9; i++) {
        CHECK(run_at(&c, &g, 0x800032C0u + 32u * i) == SENTINEL);
        CHECK(c.gpr[4] == 0x80100000u && !c.exception);
    }
    CHECK(run_at(&c, &g, 0x800033E0u) == SENTINEL && c.gpr[4] == 0xAABBCCDDu);
    CHECK(run_at(&c, &g, 0x80003400u) == SENTINEL && (u32)c.timebase == 0x80100000u);
    CHECK(run_at(&c, &g, 0x80003420u) == SENTINEL && (c.timebase >> 32) == 0x80100000u);

    /* Un SPR desconocido conserva su excepción y la dirección de origen. */
    CHECK(run_at(&c, &g, 0x80003440u) == 0x700u);
    CHECK(c.exception == PPC_EXC_PROGRAM && c.srr0 == 0x80003440u && (c.srr1 & PPC_PROGRAM_ILLEGAL));
    c.exception = 0;
    /* HID4 (1011), IBAT4U (560), DBAT7L (575): sólo existen en Broadway */
    for (u32 i = 0; i < 3; i++) {
        u32 at = 0x80003460u + 32u * i;
        c.exception = 0;
        u32 end = run_at(&c, &g, at);
        if (wii) {
            CHECK(end == SENTINEL && c.gpr[4] == 0x80100000u && !c.exception);
        } else {
            CHECK(end == 0x700u && c.srr0 == at && (c.srr1 & PPC_PROGRAM_ILLEGAL));
        }
    }
    CHECK(!wii || regs[1011] == 0x80100000u);
    c.exception = 0;
    /* Vector copiado por OSExceptionInit: igual al original salvo `li r3, 7`.
     * Debe llegar al manejador 7 de la tabla, no al 0 del original. */
    {
        const u32 ORIG = 0x800034C0u, VEC = 0x80000800u, CTX = 0x00004000u;
        memcpy(pn_host(VEC), pn_host(ORIG), 40u * 4u);
        pn_host(VEC + 26u * 4u)[3] = 7; /* li r3, 7 */
        memset(pn_host(CTX), 0, 0x200);
        u8* p = pn_host(0xC0); p[0] = 0; p[1] = 0; p[2] = 0x40; p[3] = 0;
        p = pn_host(0xD4); p[0] = 0x80; p[1] = 0; p[2] = 0x40; p[3] = 0;
        const u32 handlers[2][2] = {{0, 0x80003560u}, {7, 0x80003580u}};
        for (int i = 0; i < 2; i++) {
            u8* t = pn_host(0x3000u + 4u * handlers[i][0]);
            u32 h = handlers[i][1];
            t[0] = (u8)(h >> 24); t[1] = (u8)(h >> 16); t[2] = (u8)(h >> 8); t[3] = (u8)h;
        }
        c.exception = PPC_EXC_FP_UNAVAILABLE;
        c.srr0 = 0x80004584u;
        c.srr1 = 0x32u; /* RI: recuperable -> tabla */
        c.msr = 0x2u;
        c.pc = 0x800u;
        c.lr = SENTINEL;
        c.gpr[3] = 0x1234u;
        c.gpr[4] = 0;
        volatile int quit = 0;
        PnRunResult r = pn_run(&c, &g, &quit);
        printf("vector 0x800: r3 %u r4 %u\n", c.gpr[3], c.gpr[4]);
        CHECK(r == PN_RUN_MISS && c.pc == SENTINEL);
        CHECK(c.gpr[3] == 7 && c.gpr[4] == 77);
        CHECK(read32(pn_host(CTX + 12)) == 0x1234u && read32(pn_host(CTX + 0x198)) == 0x80004584u &&
              read32(pn_host(CTX + 0x19C)) == 0x32u && read32(pn_host(CTX + 0x84)) == SENTINEL);
        CHECK((pn_host(CTX + 0x1A3)[0] & 2u) && (c.msr & 0x30u) == 0x30u);
        c.exception = 0;
        if (wii) {
            /* contexto en MEM2, como los hilos de Skyward Sword: antes el
             * tramo se paraba en el primer stw (0x808) para siempre */
            const u32 CTX2 = 0x10004000u;
            memset(pn_host(CTX2), 0, 0x200);
            p = pn_host(0xC0); p[0] = 0x10; p[1] = 0; p[2] = 0x40; p[3] = 0;
            p = pn_host(0xD4); p[0] = 0x90; p[1] = 0; p[2] = 0x40; p[3] = 0;
            c.exception = PPC_EXC_FP_UNAVAILABLE;
            c.srr0 = 0x80004584u; c.srr1 = 0x32u; c.msr = 0x2u; c.pc = 0x800u; c.lr = SENTINEL;
            c.gpr[3] = 0x5678u; c.gpr[4] = 0;
            PnRunResult r2 = pn_run(&c, &g, &quit);
            CHECK(r2 == PN_RUN_MISS && c.pc == SENTINEL && c.gpr[4] == 77);
            CHECK(read32(pn_host(CTX2 + 12)) == 0x5678u && read32(pn_host(CTX2 + 0x198)) == 0x80004584u);
            c.exception = 0;
        }
    }
    /* Bucle que solo lee y compara: al agotar la rebanada el despachador
     * avisa a pn_events_idle (el reloj salta al siguiente evento). Un bucle
     * con escrituras no cuenta. */
    {
        memset(pn_host(0x80100000u), 0, 4);
        CHECK(pn_is_idle_loop(0x800035C0u));
        u32 at = run_at(&c, &g, 0x800035C0u);
        printf("bucle de espera: %d saltos de reloj, r4 %u\n", idle_calls, c.gpr[4]);
        CHECK(at == SENTINEL && c.gpr[4] == 99 && idle_calls == 3 && pn_idle_skips == 3);
        u8 saved[16];
        memcpy(saved, pn_host(0x80500000u), 16);
        const u32 with_store[] = {0x90A30004u /* stw r5,4(r3) */, 0x2C050000u, 0x4182FFF8u};
        for (int i = 0; i < 3; i++) {
            u8* q = pn_host(0x80500000u + 4u * (u32)i);
            q[0] = (u8)(with_store[i] >> 24); q[1] = (u8)(with_store[i] >> 16); q[2] = (u8)(with_store[i] >> 8); q[3] = (u8)with_store[i];
        }
        CHECK(!pn_is_idle_loop(0x80500000u));
        memcpy(pn_host(0x80500000u), saved, 16);
        c.exception = 0;
    }
    c.msr = 0x6032u; /* MSR[PR]: usuario */
    c.gpr[5] = 123;
    ppc_fallback_instruction(&c, 0x7CB602A6u, 0x80003500u); /* mfdec r5 */
    CHECK(c.pc == 0x700 && c.srr0 == 0x80003500u && (c.srr1 & PPC_PROGRAM_PRIV));
    CHECK(c.gpr[5] == 123);

    /* bucle de caché del SDK (0.2.43): dcbf 0,r3 ; addi r3,r3,32 ; bdnz -8 */
    {
        const u32 L = 0x80600000u, words[3] = {0x7C0018ACu, 0x38630020u, 0x4200FFF8u};
        for (int i = 0; i < 3; i++) {
            u8* q = pn_host(L + 4u * (u32)i);
            q[0] = (u8)(words[i] >> 24); q[1] = (u8)(words[i] >> 16); q[2] = (u8)(words[i] >> 8); q[3] = (u8)words[i];
        }
        c.msr = 0x2032u;
        c.exception = 0;
        c.gpr[3] = 0x80100000u;
        c.ctr = 10;
        c.downcount = 1000;
        ppc_fallback_instruction(&c, words[0], L);
        CHECK(c.pc == L + 4u && c.ctr == 1u && c.gpr[3] == 0x80100000u + 32u * 9u && c.downcount == 1000 - 27);
        CHECK(pn_cacheloop_stats.loops == 1 && pn_cacheloop_stats.lines == 9);
        /* sin la forma del bucle: una sola línea, como antes */
        u8* q = pn_host(L + 8u);
        q[0] = 0x4E; q[1] = 0x80; q[2] = 0x00; q[3] = 0x20; /* blr */
        c.gpr[3] = 0x80100000u;
        c.ctr = 10;
        ppc_fallback_instruction(&c, words[0], L);
        CHECK(c.pc == L + 4u && c.ctr == 10u && c.gpr[3] == 0x80100000u && pn_cacheloop_stats.loops == 1);
    }

    pn_mem_shutdown();
    if (failures) return 1;
    puts("cpu_ops: instrucciones de caché y código copiado OK");
    return 0;
}
