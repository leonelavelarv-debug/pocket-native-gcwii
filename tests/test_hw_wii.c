/* Hardware: casos de la segunda auditoría (18-12-2026).
 *  - Wii: AI_CR en 0xCD006C00 no pisa el buzón de IPC (0xCD000000).
 *  - Wii: DMA de audio desde MEM2 (antes se recortaba con la máscara de GC).
 *  - VI: DI1 solo también interrumpe; cada comparador una vez por cuadro.
 *  - Timebase: una escritura (mttbl) no se pierde en el siguiente evento.
 *  - GameCube: un archivo ausente da error de DI (DEINT y 0xE0), no "terminado".
 *  - Extracción sin main.dol: el disco no abre.
 * Pocket Native GC/Wii — GPL-3.0-or-later. */
#include "hw.h"
#include "pn_run_ext.h"
#include "pn_cpu.h"
#include "hw/ax.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void pn_cpu_attach(CPUState* cpu);
s64 pn_events_slice(void);
void pn_events_advance(CPUState* ctx);
void ios_init(const char* nand_dir, const char* game_id, int lang);

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FALLA %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static CPUState cpu;
static void step(int n) {
    for (int i = 0; i < n; i++) {
        cpu.downcount = 0;
        (void)pn_events_slice();
        cpu.downcount = 0;
        pn_events_advance(&cpu);
    }
}

static const int16_t* sink_ptr;
static unsigned sink_rate;
static void sink(const int16_t* p, unsigned frames, unsigned rate) { (void)frames; sink_ptr = p; sink_rate = rate; }

static void p32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void wfile(const char* path, const void* d, size_t n) { FILE* f = fopen(path, "wb"); fwrite(d, 1, n, f); fclose(f); }

static const char* make_gc_disc(int with_dol) {
    const char* r = "/tmp/pn_hw_disc";
    if (system("rm -rf /tmp/pn_hw_disc && mkdir -p /tmp/pn_hw_disc/sys /tmp/pn_hw_disc/files") != 0) return NULL;
    uint8_t boot[0x440] = {0};
    memcpy(boot, "PNTE01", 6);
    p32(boot + 0x420, 0x10000); p32(boot + 0x424, 0x20000); p32(boot + 0x428, 0x30); p32(boot + 0x42C, 0x30);
    char path[256];
    snprintf(path, sizeof path, "%s/sys/boot.bin", r); wfile(path, boot, sizeof boot);
    uint8_t bi2[0x2000] = {0};
    snprintf(path, sizeof path, "%s/sys/bi2.bin", r); wfile(path, bi2, sizeof bi2);
    if (with_dol) {
        uint8_t dol[0x108] = {0};
        p32(dol + 0x00, 0x100); p32(dol + 0x48, 0x80003100u); p32(dol + 0x90, 8); p32(dol + 0xE0, 0x80003100u);
        p32(dol + 0x100, 0x38600001u); p32(dol + 0x104, 0x4E800020u);
        snprintf(path, sizeof path, "%s/sys/main.dol", r); wfile(path, dol, sizeof dol);
    }
    /* FST: raíz + "a.bin" (5 bytes en 0x40000) que NO se copia: extracción rota */
    uint8_t fst[0x30] = {0};
    fst[0] = 1; p32(fst + 8, 2);
    p32(fst + 12, 0); p32(fst + 16, 0x40000); p32(fst + 20, 5);
    memcpy(fst + 24, "a.bin\0", 6);
    snprintf(path, sizeof path, "%s/sys/fst.bin", r); wfile(path, fst, sizeof fst);
    return r;
}

static void test_decrementer(const PnHwConfig* config) {
    for (u32 d = 0; d <= 2; d++) {
        pn_cpu_attach(&cpu);
        hw_init(config, &cpu);
        cpu.pc = 0x80004000u;
        cpu.msr = 0xA032u;
        CHECK(ppc_mfspr(&cpu, 287, cpu.pc) == (config->wii ? 0x00087102u : PPC_GEKKO_PVR));
        ppc_mtspr(&cpu, 22, d, cpu.pc);
        s64 deadline = (s64)(d + 1) * 12;
        CHECK(pn_events_slice() == deadline);
        cpu.downcount = 1;
        pn_events_advance(&cpu);
        CHECK(!cpu.exception && ppc_mfspr(&cpu, 22, cpu.pc) == 0);
        CHECK(pn_events_slice() == 1);
        cpu.downcount = 0;
        pn_events_advance(&cpu);
        CHECK(cpu.pc == 0x900 && cpu.srr0 == 0x80004000 && cpu.exception);
        cpu.exception = 0;
        cpu.msr |= 0x8000;
        step(1);
        CHECK(!cpu.exception);
        /* DEC se rearma dentro de una rebanada de 4000 ciclos. */
        cpu.downcount = pn_events_slice() - 50;
        ppc_mtspr(&cpu, 22, 1, cpu.pc);
        CHECK(cpu.downcount == 24 && ppc_mfspr(&cpu, 22, cpu.pc) == 1);
        cpu.downcount = 0;
        pn_events_advance(&cpu);
        CHECK(cpu.pc == 0x900 && cpu.exception && ppc_mfspr(&cpu, 22, cpu.pc) == UINT32_MAX);
    }
    pn_cpu_attach(&cpu);
}

/* AX en HLE (0.2.38): una voz PCM16 1:1 sin bucle, mezcla principal L/R y salida R, L */
static void w16p(uint32_t a, uint16_t v) { uint8_t* p = pn_host(a); p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static uint16_t r16p(uint32_t a) { const uint8_t* p = pn_host(a); return (uint16_t)(p[0] << 8 | p[1]); }
static void test_ax(void) {
    const uint32_t pb = 0x00200000u, smp = 0x00300000u, list = 0x00210000u, sur = 0x00220000u, lr = 0x00230000u;
    for (uint32_t i = 0; i < 0x140; i += 2) w16p(pb + i, 0);
    for (uint32_t i = 0; i < 400; i++) w16p(smp + 2 * i, 1000);
    uint32_t cur = smp / 2, end = cur + 199;
    w16p(pb + 2 * 4, 1);           /* src_type lineal */
    w16p(pb + 2 * 7, 3);           /* mixer_control: L y R */
    w16p(pb + 2 * 8, 1);           /* running */
    w16p(pb + 2 * 10, 0x8000);     /* main_left */
    w16p(pb + 2 * 12, 0x4000);     /* main_right */
    w16p(pb + 2 * 58, 0x7FFF);     /* envolvente */
    w16p(pb + 2 * 61, 0x0A);       /* PCM16 */
    w16p(pb + 2 * 64, (uint16_t)(end >> 16)); w16p(pb + 2 * 65, (uint16_t)end);
    w16p(pb + 2 * 66, (uint16_t)(cur >> 16)); w16p(pb + 2 * 67, (uint16_t)cur);
    w16p(pb + 2 * 88, 1);          /* ratio 1.0 */
    static const uint16_t cmds[] = {0x0000, 0, 0, 0x0004, 0x0020, 0x0000, 0x000B, 0x8000, 0x0022, 0x0000, 0x0023, 0x0000, 0x000E};
    for (unsigned i = 0; i < sizeof cmds / 2; i++) w16p(list + 2 * i, cmds[i]);
    CHECK(ax_run_list(list, sizeof cmds / 2) == 1);
    CHECK((int16_t)r16p(lr + 4 * 10) == 499);     /* R primero */
    CHECK((int16_t)r16p(lr + 4 * 10 + 2) == 999); /* L */
    CHECK(r16p(lr) == 0);                         /* la historia empieza en cero */
    uint32_t c2 = (uint32_t)r16p(pb + 2 * 66) << 16 | r16p(pb + 2 * 67);
    CHECK(c2 == cur + 96);
    CHECK(r16p(pb + 2 * 8) == 1);
    CHECK(ax_run_list(list, sizeof cmds / 2) == 1);
    CHECK(ax_run_list(list, sizeof cmds / 2) == 1); /* 288 > 200 muestras: la voz termina */
    CHECK(r16p(pb + 2 * 8) == 0);
    CHECK(ax_stats()->ended == 1);
    CHECK((int16_t)r16p(lr + 4 * 95 + 2) == 0); /* tras el final, silencio */
    /* variante sin actualizaciones: desde la envolvente, 5 palabras antes */
    for (uint32_t i = 0; i < 0x140; i += 2) w16p(pb + i, 0);
    w16p(pb + 2 * 4, 1); w16p(pb + 2 * 7, 3); w16p(pb + 2 * 8, 1);
    w16p(pb + 2 * 10, 0x8000); w16p(pb + 2 * 12, 0x4000);
    w16p(pb + 2 * 53, 0x7FFF); w16p(pb + 2 * 56, 0x0A);
    w16p(pb + 2 * 59, (uint16_t)(end >> 16)); w16p(pb + 2 * 60, (uint16_t)end);
    w16p(pb + 2 * 61, (uint16_t)(cur >> 16)); w16p(pb + 2 * 62, (uint16_t)cur);
    w16p(pb + 2 * 83, 1);
    CHECK(ax_run_list(list, sizeof cmds / 2) == 1);
    uint32_t c3 = (uint32_t)r16p(pb + 2 * 61) << 16 | r16p(pb + 2 * 62);
    CHECK(c3 == cur + 96);
    CHECK((int16_t)r16p(lr + 4 * 10 + 2) == 999);
    CHECK(ax_stats()->shifted >= 1);
    (void)sur;
}

int main(void) {
    /* ---------------- Wii ---------------- */
    if (pn_mem_init(PN_CONSOLE_WII)) return 2;
    pn_cpu_attach(&cpu);
    PnHwConfig cfg = {.wii = 1};
    test_decrementer(&cfg);
    hw_init(&cfg, &cpu);
    if (system("rm -rf /tmp/pn_hw_nand && mkdir -p /tmp/pn_hw_nand") != 0) return 2;
    ios_init("/tmp/pn_hw_nand", "PNTW01", 4);
    hw_set_audio_sink(sink);
    test_ax();

    pn_w32(&cpu, 0xCD000000u, 0x10004000u);         /* PPCMSG: petición en MEM2 */
    pn_w32(&cpu, 0xCD006C00u, 0x00000040u);         /* AI_CR por el espejo de Wii: DMA a 32 kHz */
    CHECK(pn_r32(&cpu, 0xCD000000u) == 0x10004000u); /* antes: 0x40 */
    CHECK(pn_r32(&cpu, 0xCC006C00u) == 0x40u);       /* antes: 0 */

    /* DMA de audio desde MEM2: 0x10001000 */
    pn_w16(&cpu, 0xCC005030u, 0x1000);
    pn_w16(&cpu, 0xCC005032u, 0x1000);
    pn_w16(&cpu, 0xCC005036u, 0x8001);
    for (int i = 0; i < 2000 && !sink_ptr; i++) step(1);
    CHECK(sink_ptr == (const int16_t*)pn_host(0x10001000u)); /* antes: 0x00001000 */
    CHECK(sink_rate == 32000);                                 /* antes: 48000 */

    /* Timebase: el juego escribe TBL (OSSetTime) y el reloj sigue desde ahí */
    cpu.timebase = 0x10000000u;
    step(1);
    uint64_t t1 = cpu.timebase;
    step(10);
    CHECK(t1 >= 0x10000000u && cpu.timebase > t1); /* antes: volvía a ~0 */

    /* Bucle de espera: el siguiente avance salta hasta el próximo evento (un
     * VI a 59.94 Hz son ~12 M ciclos, ~1 M de timebase), no 4000 ciclos */
    {
        uint64_t tb0 = cpu.timebase;
        cpu.downcount = 0;
        (void)pn_events_slice();
        cpu.downcount = 0;
        pn_events_idle(&cpu);
        pn_events_advance(&cpu);
        CHECK(cpu.timebase - tb0 > 4000u / 12u + 1u);
        uint64_t tb1 = cpu.timebase;
        step(1);                                   /* sin aviso: lo normal */
        CHECK(cpu.timebase - tb1 <= 4000u / 12u + 1u);
    }

    /* __AI_SRC_INIT (libogc/SDK): SCRESET + 32 kHz + PSTAT, esperar un
     * incremento, pasar a 48 kHz y medir hasta el siguiente. Debe salir
     * ~31.5 us (bound_32KHz +- 3 us), no ~0: el cambio de frecuencia vale
     * desde el incremento siguiente. Y el bucle de espera solo salta hasta
     * ese incremento, no hasta el VI. */
    {
        u32 aicr = pn_r32(&cpu, 0xCD006C00u);
        pn_w32(&cpu, 0xCD006C00u, aicr | 0x20);                      /* SCRESET */
        pn_w32(&cpu, 0xCD006C00u, pn_r32(&cpu, 0xCD006C00u) & ~0x02u); /* 32 kHz */
        pn_w32(&cpu, 0xCD006C00u, pn_r32(&cpu, 0xCD006C00u) | 0x01u);  /* PSTAT */
        u32 s0 = pn_r32(&cpu, 0xCD006C08u);
        int spins = 0;
        while (pn_r32(&cpu, 0xCD006C08u) == s0 && spins++ < 100) {
            cpu.downcount = 0;
            (void)pn_events_slice();
            cpu.downcount = 0;
            pn_events_idle(&cpu);
            pn_events_advance(&cpu);
        }
        CHECK(spins <= 2);
        uint64_t t1 = cpu.timebase;
        pn_w32(&cpu, 0xCD006C00u, pn_r32(&cpu, 0xCD006C00u) | 0x02u);  /* 48 kHz */
        pn_w32(&cpu, 0xCD006C00u, pn_r32(&cpu, 0xCD006C00u) | 0x01u);
        u32 s1 = pn_r32(&cpu, 0xCD006C08u);
        spins = 0;
        while (pn_r32(&cpu, 0xCD006C08u) == s1 && spins++ < 100) {
            cpu.downcount = 0;
            (void)pn_events_slice();
            cpu.downcount = 0;
            pn_events_idle(&cpu);
            pn_events_advance(&cpu);
        }
        uint64_t us = (cpu.timebase - t1) * 1000000u / (729000000u / 12u);
        CHECK(spins <= 2);
        CHECK(us >= 29u && us <= 34u);
        pn_w32(&cpu, 0xCD006C00u, aicr & ~0x01u);
    }

    /* DMA de la caché bloqueada: 2 bloques de la RAM a 0xE0000100 y vuelta */
    {
        for (int i = 0; i < 64; i++) pn_host(0x80300000u)[i] = (uint8_t)(i + 3);
        memset(pn_host(0xE0000100u), 0, 64);
        cpu.spr_write(&cpu, 922, 0x80300000u | 0u, 0);                 /* DMA_U: RAM, LEN_U 0 */
        cpu.spr_write(&cpu, 923, 0xE0000100u | 0x10u | (2u << 2) | 2u, 0); /* LD, 2 bloques, T */
        CHECK(memcmp(pn_host(0xE0000100u), pn_host(0x80300000u), 64) == 0);
        CHECK(!(cpu.spr_read(&cpu, 923, 0) & 2u));                      /* T a cero */
        memset(pn_host(0x80310000u), 0, 64);
        cpu.spr_write(&cpu, 922, 0x80310000u, 0);
        cpu.spr_write(&cpu, 923, 0xE0000100u | (2u << 2) | 2u, 0);      /* store */
        CHECK(memcmp(pn_host(0x80310000u), pn_host(0xE0000100u), 64) == 0);
    }

    /* __OSInitAudioSystem (SDK de Wii): reset, dos DMA de ARAM esperando ARINT
     * y un correo al quitar HALT. Antes ARINT no llegaba: bucle infinito
     * (SOUP01 en 803A4958). */
    pn_w16(&cpu, 0xCC00500Au, 0x08AC);                      /* HALT | ints | RES */
    pn_w16(&cpu, 0xCC00500Au, (u16)(pn_r16(&cpu, 0xCC00500Au) | 1));
    CHECK(!(pn_r16(&cpu, 0xCC00500Au) & 1));
    CHECK(pn_r16(&cpu, 0xCC005004u) == 0x8071 && pn_r16(&cpu, 0xCC005006u) == 0xFEED);
    CHECK(!(pn_r16(&cpu, 0xCC005004u) & 0x8000));
    for (int i = 0; i < 32; i++) pn_host(0x01000000u)[i] = (uint8_t)(i * 7 + 1);
    pn_w32(&cpu, 0xCC005020u, 0x01000000u);
    pn_w32(&cpu, 0xCC005024u, 0);
    pn_w32(&cpu, 0xCC005028u, 32);
    u16 csr = pn_r16(&cpu, 0xCC00500Au);
    CHECK(csr & 0x20);                                       /* ARINT */
    pn_w16(&cpu, 0xCC00500Au, csr);                          /* reconocer */
    CHECK(!(pn_r16(&cpu, 0xCC00500Au) & 0x20));
    pn_w32(&cpu, 0xCC005020u, 0x01000100u);                  /* de vuelta, de ARAM a RAM */
    pn_w32(&cpu, 0xCC005024u, 0);
    pn_w16(&cpu, 0xCC005028u, 0x8000);
    pn_w16(&cpu, 0xCC00502Au, 32);                           /* dos escrituras de 16 bits */
    CHECK(pn_r16(&cpu, 0xCC00500Au) & 0x20);
    CHECK(memcmp(pn_host(0x01000000u), pn_host(0x01000100u), 32) == 0);
    pn_w16(&cpu, 0xCC00500Au, (u16)(pn_r16(&cpu, 0xCC00500Au) & ~0x4));   /* quitar HALT */
    CHECK(pn_r16(&cpu, 0xCC005004u) & 0x8000);
    (void)pn_r16(&cpu, 0xCC005006u);

    /* DSPAddTask (gestor de tareas del SDK) arranca el ucode AX con el
     * protocolo del ROM; el ucode responde DSP_INIT con interrupción. Luego
     * una lista de órdenes recibe DSP_YIELD y 0xCDD10000, DSP_RESUME. Antes:
     * nada, y AXInit esperaba para siempre (SOUP01, __AXOutInitDSP). */
    pn_w16(&cpu, 0xCC00500Au, 0x08AC | 0x100);                 /* reset + DSPINTMSK */
    pn_w16(&cpu, 0xCC00500Au, (u16)(pn_r16(&cpu, 0xCC00500Au) | 1));
    CHECK(pn_r16(&cpu, 0xCC005004u) == 0x8071); (void)pn_r16(&cpu, 0xCC005006u);
    pn_w32(&cpu, 0xCC003000u, PI_INT_DSP); hw_lower(PI_INT_DSP);
    const uint32_t boot[] = {0x80F3A001u, 0x01234560u, 0x80F3C002u, 0, 0x80F3A002u, 0x2000,
                             0x80F3B002u, 0, 0x80F3D001u, 0x10};
    for (unsigned i = 0; i < sizeof boot / sizeof boot[0]; i++) {
        CHECK(!(pn_r16(&cpu, 0xCC005004u) & 0x8000) || i == 9);  /* nada antes del final */
        pn_w16(&cpu, 0xCC005000u, (u16)(boot[i] >> 16));
        pn_w16(&cpu, 0xCC005002u, (u16)boot[i]);
        CHECK(!(pn_r16(&cpu, 0xCC005000u) & 0x8000));           /* el DSP lo leyó */
    }
    CHECK(pn_r16(&cpu, 0xCC005004u) == 0xDCD1 && pn_r16(&cpu, 0xCC005006u) == 0x0000);
    CHECK((pn_r16(&cpu, 0xCC00500Au) & 0x80) && (pn_r32(&cpu, 0xCC003000u) & PI_INT_DSP));
    pn_w16(&cpu, 0xCC00500Au, pn_r16(&cpu, 0xCC00500Au));      /* reconocer DSPINT */
    CHECK(!(pn_r16(&cpu, 0xCC00500Au) & 0x80));
    pn_w32(&cpu, 0xCC005000u, 0xBABE0040u);                    /* lista de 0x40 bytes */
    pn_w32(&cpu, 0xCC005000u, 0x00500000u);                    /* en 0x00500000 */
    CHECK(pn_r16(&cpu, 0xCC005004u) == 0xDCD1 && pn_r16(&cpu, 0xCC005006u) == 0x0002);
    pn_w32(&cpu, 0xCC005000u, 0xCDD10000u);
    CHECK(pn_r16(&cpu, 0xCC005004u) == 0xDCD1 && pn_r16(&cpu, 0xCC005006u) == 0x0001);
    pn_mem_shutdown();

    /* ---------------- GameCube ---------------- */
    if (pn_mem_init(PN_CONSOLE_GAMECUBE)) return 2;
    memset(&cpu, 0, sizeof cpu);
    pn_cpu_attach(&cpu);
    PnHwConfig gc = {0};
    test_decrementer(&gc);
    hw_init(&gc, &cpu);

    /* VI: solo DI1 en la línea 263 (segundo campo). Antes no saltaba nunca. */
    pn_w32(&cpu, 0xCC002034u, (1u << 28) | (263u << 16));
    int fires = 0;
    uint64_t cycles_frame = (uint64_t)(486000000.0 / 59.94) * 2;
    for (int i = 0; i < (int)(2 * cycles_frame / 4000) + 50; i++) { /* dos cuadros */
        step(1);
        uint32_t d1 = pn_r32(&cpu, 0xCC002034u);
        if (d1 & 0x80000000u) {
            fires++;
            CHECK(pn_r32(&cpu, 0xCC003000u) & PI_INT_VI);
            pn_w32(&cpu, 0xCC002034u, d1 & ~0x80000000u); /* reconocer */
        }
    }
    CHECK(fires == 2);                                     /* una vez por cuadro */
    CHECK(!(pn_r32(&cpu, 0xCC002030u) & 0x80000000u));     /* DI0 no habilitado: nada */

    /* extracción sin main.dol: no abre */
    CHECK(make_gc_disc(0) != NULL);
    CHECK(disc_open("/tmp/pn_hw_disc") != 0);
    /* con DOL pero con un archivo del FST ausente: error de DI */
    CHECK(make_gc_disc(1) != NULL);
    CHECK(disc_open("/tmp/pn_hw_disc") == 0);
    pn_w32(&cpu, 0xCC006000u, 0x0000000Au);              /* DISR: máscaras de error y de fin */
    pn_w32(&cpu, 0xCC006008u, 0xA8000000u);
    pn_w32(&cpu, 0xCC00600Cu, 0x40000u >> 2);
    pn_w32(&cpu, 0xCC006010u, 32);
    pn_w32(&cpu, 0xCC006014u, 0x00100000u);
    pn_w32(&cpu, 0xCC006018u, 32);
    pn_w32(&cpu, 0xCC00601Cu, 1);
    uint32_t disr = pn_r32(&cpu, 0xCC006000u);
    CHECK(disr & 0x04u);                                   /* DEINT */
    CHECK(!(disr & 0x10u));                                /* antes: TCINT, "terminado" */
    CHECK(pn_r32(&cpu, 0xCC003000u) & PI_INT_DI);
    pn_w32(&cpu, 0xCC006000u, 0x0000000Eu);              /* reconocer */
    pn_w32(&cpu, 0xCC006008u, 0xE0000000u);              /* ¿qué error? */
    pn_w32(&cpu, 0xCC00601Cu, 1);
    CHECK(pn_r32(&cpu, 0xCC006020u) == 0x00031100u);
    disc_close();
    pn_mem_shutdown();

    if (failures) return 1;
    puts("hardware: ARAM/DSP al arrancar, tareas del DSP y AX, AI/IPC en Wii, DMA desde MEM2, VI DI1, timebase y errores de disco OK");
    return 0;
}
