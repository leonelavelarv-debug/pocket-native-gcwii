/* Regresión de la auditoría del 18-12-2026: un GXDrawDone corto (menos de
 * 64 KiB en el gather pipe) tiene que llegar a la GPU y producir la
 * interrupción PE finish sin que nadie vacíe el búfer a mano.
 * Se prueban las tres vías: sync, lectura de registros y latencia.
 * Pocket Native GC/Wii — GPL-3.0-or-later. */
#include "hw.h"
#include "pn_cpu.h"
#include "pn_gp.h"
#include "gx/gx.h"

#include <stdio.h>
#include <string.h>

void pn_gp_set_sink(void (*sink)(const uint8_t*, size_t));
void pn_cpu_attach(CPUState* cpu);
s64 pn_events_slice(void);
void pn_events_advance(CPUState* ctx);

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FALLA %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* el hilo GPU, en línea: el sink alimenta el analizador GX real */
static size_t delivered;
static void sink(const uint8_t* p, size_t n) {
    if (hw_fifo_route(p, n)) return; /* como el frontal: las listas de dibujo van a la RAM */
    delivered += n;
    gx_fifo_feed(p, n);
}
static void sync_point(void) {
    if (gx.draw_done) { gx.draw_done = 0; hw_pe_finish(); }
    if (gx.token_hit) { gx.token_hit = 0; if (gx.token_irq) hw_pe_token((uint16_t)gx.pe_token); else hw_pe_set_token((uint16_t)gx.pe_token); }
}
static CPUState cpu;
const uint8_t* gx_guest_ptr(uint32_t a) { return pn_host(a & 0x3FFFFFFFu); }
static uint32_t pi_cause(void) { return pn_r32(&cpu, 0xCC003000u); }

/* GXSetDrawDone + GXFlush: BP 0x45, relleno de NOPs hasta 32 bytes */
static void draw_done_burst(CPUState* c, uint32_t bp) {
    pn_w8(c, 0xCC008000u, 0x61);
    pn_w32(c, 0xCC008000u, bp);
    for (int i = 0; i < 27; i++) pn_w8(c, 0xCC008000u, 0x00);
}
static void clear_pe(CPUState* c) { pn_w16(c, 0xCC00100Au, 0x000F); } /* escribir 1 borra; habilita token y finish */

int main(void) {
    if (pn_mem_init(PN_CONSOLE_GAMECUBE)) return 2;
    pn_cpu_attach(&cpu);
    PnHwConfig cfg = {0};
    hw_init(&cfg, &cpu);
    static GxBackend be;
    be.sync_point = sync_point;
    gx_init(&be);
    pn_gp_set_sink(sink);
    clear_pe(&cpu);

    /* 1) sync (GXFlush termina en PPCSync) */
    draw_done_burst(&cpu, 0x45000002u);
    CHECK(delivered == 0);                 /* sigue acumulado: es lo eficiente */
    ppc_memory_fence();                    /* lo que emite DolRecomp para sync (envuelto al enlazar) */
    CHECK(delivered == 32);
    CHECK(!pn_gp_pending());
    CHECK(pn_r16(&cpu, 0xCC00100Au) & 0x8); /* PE_INTSR: finish */
    CHECK(pi_cause() & PI_INT_PE_FINISH);
    clear_pe(&cpu);
    CHECK(!(pi_cause() & PI_INT_PE_FINISH));

    /* 2) el juego espera leyendo PE_INTSR en un bucle, sin sync */
    delivered = 0;
    draw_done_burst(&cpu, 0x45000002u);
    CHECK(pn_r16(&cpu, 0xCC00100Au) & 0x8);
    CHECK(delivered == 32);
    clear_pe(&cpu);

    /* 3) el juego espera en OSSleepThread: solo corre el reloj de eventos */
    delivered = 0;
    pn_w8(&cpu, 0xCC008000u, 0x61);
    pn_w32(&cpu, 0xCC008000u, 0x48001234u); /* token con interrupción */
    CHECK(delivered == 0);
    for (int i = 0; i < 200 && !delivered; i++) {
        cpu.downcount = 0;
        (void)pn_events_slice();
        cpu.downcount = 0;
        pn_events_advance(&cpu);
    }
    CHECK(delivered == 5);
    CHECK(pn_r16(&cpu, 0xCC00100Eu) == 0x1234); /* PE_TOKEN */

    /* 4) BP 0x47 (PE_TOKEN) solo actualiza el valor; 0x48 además interrumpe */
    clear_pe(&cpu);
    pn_w8(&cpu, 0xCC008000u, 0x61);
    pn_w32(&cpu, 0xCC008000u, 0x47005678u);
    ppc_memory_fence();
    CHECK(pn_r16(&cpu, 0xCC00100Eu) == 0x5678);
    CHECK(!(pn_r16(&cpu, 0xCC00100Au) & 0x4));            /* antes: token "recibido" */
    CHECK(!(pi_cause() & PI_INT_PE_TOKEN));
    pn_w8(&cpu, 0xCC008000u, 0x61);
    pn_w32(&cpu, 0xCC008000u, 0x48009ABCu);
    ppc_memory_fence();
    CHECK(pn_r16(&cpu, 0xCC00100Eu) == 0x9ABC && (pi_cause() & PI_INT_PE_TOKEN));

    printf("gather pipe: sync %llu, mmio %llu, latencia %llu, entregas %llu\n",
           (unsigned long long)pn_gp_stats.sync, (unsigned long long)pn_gp_stats.mmio,
           (unsigned long long)pn_gp_stats.latency, (unsigned long long)pn_gp_stats.flushes);
    CHECK(pn_gp_stats.sync >= 1 && pn_gp_stats.mmio >= 1 && pn_gp_stats.latency >= 1);
    /* 4b) escrituras de 8 bytes (stfd/psq_st: GXLoadPosMtxImm) enteras. Antes
     * la segunda mitad iba a 0xCC008004 y se perdía: la FIFO se desincronizaba */
    {
        size_t before = delivered;
        pn_w8(&cpu, 0xCC008000u, 0x10);                         /* LOAD_XF_REG */
        pn_w32(&cpu, 0xCC008000u, (1u << 16) | 0x1000u);        /* 2 palabras */
        pn_w64(&cpu, 0xCC008000u, 0x3F8000003F800000ull);        /* 1.0, 1.0 */
        pn_w8(&cpu, 0xCC008000u, 0x61);
        pn_w32(&cpu, 0xCC008000u, 0x45000002u);                 /* GXSetDrawDone */
        for (int i = 0; i < 14; i++) pn_w8(&cpu, 0xCC008000u, 0x00);
        ppc_memory_fence();
        CHECK(delivered - before == 32);
        CHECK(pi_cause() & PI_INT_PE_FINISH);                   /* el BP 0x45 no se perdió */
        clear_pe(&cpu);
    }

    /* 5) GXBeginDisplayList: el FIFO de la CPU apunta a un búfer en RAM y el
     * de la GPU sigue en el suyo. Lo escrito queda en la lista (RAM) y la GPU
     * no ve nada; al volver al FIFO normal todo sigue igual. Antes la lista
     * iba a la GPU y la desincronizaba. */
    {
        const uint32_t GP = 0x00200000u, DL = 0x00300000u;
        pn_w16(&cpu, 0xCC000020u, (uint16_t)GP); pn_w16(&cpu, 0xCC000022u, (uint16_t)(GP >> 16)); /* CP: base */
        pn_w32(&cpu, 0xCC00300Cu, DL);          /* PI: base, final y escritura de la lista */
        pn_w32(&cpu, 0xCC003010u, DL + 0x1000u);
        pn_w32(&cpu, 0xCC003014u, DL);
        size_t before = delivered;
        pn_w8(&cpu, 0xCC008000u, 0xB3);         /* un "dibujo" con otro formato de vértices */
        pn_w16(&cpu, 0xCC008000u, 0x5555);
        for (int i = 0; i < 29; i++) pn_w8(&cpu, 0xCC008000u, (uint8_t)i);
        ppc_memory_fence();
        CHECK(delivered == before);                              /* la GPU no lo ve */
        CHECK(pn_r32(&cpu, 0xCC003014u) == DL + 32u);            /* tamaño de la lista */
        CHECK(pn_host(DL)[0] == 0xB3 && pn_host(DL)[1] == 0x55 && pn_host(DL)[31] == 28);
        pn_w32(&cpu, 0xCC00300Cu, GP);          /* GXEndDisplayList: vuelve el FIFO normal */
        pn_w32(&cpu, 0xCC003010u, GP + 0x10000u);
        pn_w32(&cpu, 0xCC003014u, GP);
        draw_done_burst(&cpu, 0x45000002u);
        ppc_memory_fence();
        CHECK(delivered == before + 32);
        CHECK(pi_cause() & PI_INT_PE_FINISH);                    /* la GPU sigue en sincronía */
        clear_pe(&cpu);
    }

    pn_mem_shutdown();
    if (failures) return 1;
    puts("gather pipe: sync, lectura de PE y latencia entregan el último bloque OK");
    return 0;
}
