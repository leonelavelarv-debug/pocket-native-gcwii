/* hw.c — registros de hardware de GameCube, reloj de eventos y excepciones.
 *
 * Pocket Native GC/Wii — GPL-3.0-or-later.
 * Mapa de registros según YAGCD y WiiBrew (documentación pública).
 *
 * El SO de Nintendo viaja dentro de cada DOL y ya está recompilado: no se
 * reemplaza ninguna función del SDK. Aquí solo se responde como el hardware
 * a lo que ese SO lee y escribe. Por eso sirve para cualquier juego, no
 * para uno solo (WiiCompiled, en cambio, reemplaza funciones de Mario Kart).
 *
 * Cada bloque guarda sus registros como bytes big-endian (los juegos los
 * leen con lhz, lwz o lbz indistintamente) y una escritura llama al
 * manejador del bloque con el desplazamiento alineado.
 */
#include "hw.h"
#include "../cpu/pn_mem.h"
#include "../cpu/pn_gp.h"
#include "../cpu/pn_run.h"
#include "../wii/ios.h"
#include "ax.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

static PnHwConfig cfg;
static CPUState* cpu;

enum { B_CP, B_PE, B_VI, B_PI, B_MI, B_DSP, B_DI, B_SI, B_EXI, B_AI, B_HW, B_COUNT };
static uint8_t regs[B_COUNT][0x400];

static uint32_t rd32(int b, unsigned off) {
    const uint8_t* p = regs[b] + off;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static uint16_t rd16(int b, unsigned off) { return (uint16_t)((regs[b][off] << 8) | regs[b][off + 1]); }
static void wr32(int b, unsigned off, uint32_t v) {
    uint8_t* p = regs[b] + off;
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static void wr16(int b, unsigned off, uint16_t v) { regs[b][off] = (uint8_t)(v >> 8); regs[b][off + 1] = (uint8_t)v; }

/* ---- interrupciones de PI ---------------------------------------------------- */
static _Atomic uint32_t pi_cause; /* la GPU (otro hilo) también levanta causas */
void hw_raise(uint32_t c) { atomic_fetch_or(&pi_cause, c); }
void hw_lower(uint32_t c) { atomic_fetch_and(&pi_cause, ~c); }

/* ---- reloj ---------------------------------------------------------------------- */
static uint64_t cycles;          /* ciclos del CPU invitado desde el arranque */
static s64 last_slice;
static uint64_t next_vi, vi_period;
static uint64_t next_ai;         /* fin del DMA de audio en curso */
static uint64_t ai_period;
static uint32_t dec_value;
static int dec_armed;
static uint64_t dec_set_at;
static uint32_t spr_store[1024];
#define TB_DIV 12u /* timebase = bus/4: 486/12 = 40.5 MHz, 729/12 = 60.75 MHz */

/* Contar también el tramo ya consumido en la rebanada en curso. Usar
 * aritmética sin signo para el paso por 0 y el desbordamiento del DEC. */
static uint64_t current_cycles(const CPUState* c) {
    return last_slice > 0 && c->downcount < last_slice ?
        cycles + (uint64_t)(last_slice - c->downcount) : cycles;
}
static uint32_t dec_at(uint64_t when) {
    return dec_value - (uint32_t)((when - dec_set_at) / TB_DIV);
}
static uint64_t dec_deadline(void) {
    return dec_set_at + ((uint64_t)dec_value + 1u) * TB_DIV;
}

static int main_ram_ok(uint32_t a, uint32_t n);
unsigned long long pn_lc_dma_count;
unsigned long long pn_lc_dma_in, pn_lc_dma_out_n; /* por dirección; out_n y lo/hi se ponen a 0 desde fuera */
uint32_t pn_lc_dma_lo, pn_lc_dma_hi;
unsigned long long pn_lc_dma_zero;  /* caché->RAM con el bloque de origen todo a cero */
uint32_t pn_lc_dma_mb[0x140];      /* caché->RAM por MiB físico de destino */
static u32 spr_read(CPUState* c, u16 spr, u32 cia) {
    (void)cia;
    if (spr == 22) return dec_at(current_cycles(c));
    if (spr == 287) return cfg.wii ? 0x00087102u : PPC_GEKKO_PVR;
    return spr_store[spr & 1023];
}
static void spr_write(CPUState* c, u16 spr, u32 v, u32 cia) {
    (void)cia;
    if (spr == 22) {
        dec_value = v;
        dec_set_at = current_cycles(c);
        dec_armed = 1;
        /* Acortar también la rebanada actual, conservando los ciclos usados. */
        s64 left = (v & 0x80000000u) ? 0 : (s64)(dec_deadline() - dec_set_at);
        if (last_slice > 0 && c->downcount > left) {
            last_slice -= c->downcount - left;
            c->downcount = left;
        }
    }
    if (spr == 923 && (v & 2u)) {
        /* DMA de la caché bloqueada (DMA_U/DMA_L): LCStoreData/LCLoadData. El
         * decodificador de THP (vídeos del juego) deja cada cuadro en la caché
         * bloqueada y lo pasa a la RAM así; sin esto las texturas del vídeo
         * quedaban a cero y se veía un rectángulo verde. */
        uint32_t dmau = spr_store[922];
        uint32_t lc = v & 0xFFFFFFE0u, mem = dmau & 0xFFFFFFE0u;
        uint32_t blocks = ((dmau & 0x1Fu) << 2) | ((v >> 2) & 3u);
        if (!blocks) blocks = 128;
        uint32_t n = blocks * 32u, lcc = lc & PN_CANON_MASK;
        if (lcc >= PN_L2C_BASE && lcc - PN_L2C_BASE + n <= PN_L2C_SIZE && main_ram_ok(mem, n)) {
            if (v & 0x10u) { memcpy(pn_host(lc), pn_host(mem), n); pn_lc_dma_in++; } /* LD: RAM -> caché */
            else {
                /* diagnóstico: ¿la caché bloqueada tenía datos (no todo ceros)? y a qué MiB va */
                const uint8_t* src = pn_host(lc);
                int nonzero = 0;
                for (uint32_t k = 0; k < n; k += 4) if (src[k] | src[k + 1] | src[k + 2] | src[k + 3]) { nonzero = 1; break; }
                if (!nonzero) pn_lc_dma_zero++;
                uint32_t mb = (mem & 0x3FFFFFFFu) >> 20;
                if (mb < 0x140u) pn_lc_dma_mb[mb]++;
                memcpy(pn_host(mem), pn_host(lc), n);
                uint32_t m = mem & 0x3FFFFFFFu;
                if (!pn_lc_dma_out_n++ || m < pn_lc_dma_lo) pn_lc_dma_lo = m;
                if (m + n > pn_lc_dma_hi) pn_lc_dma_hi = m + n;
            }
            pn_lc_dma_count++;
        }
        v &= ~2u; /* terminada al instante: DMA_T a cero */
    }
    spr_store[spr & 1023] = v;
}

s64 pn_events_slice(void) {
    uint64_t next = next_vi;
    if (next_ai && next_ai < next) next = next_ai;
    /* La alarma se activa al pasar de cero a -1. Con EE apagado no
     * girar de ciclo en ciclo mientras espera una interrupción pendiente. */
    if (dec_armed && !(dec_at(cycles) & 0x80000000u)) {
        uint64_t at = dec_deadline();
        if (at < next) next = at;
    }
    s64 s = next > cycles ? (s64)(next - cycles) : 1;
    if (s > 4000) s = 4000; /* granularidad del timebase y de las interrupciones */
    last_slice = s;
    return s;
}

static void ai_dma_done(void);

#define EXC_EXTERNAL 0x40000000u
#define EXC_DECREMENTER 0x20000000u

/* Latencia máxima de un comando GX en el gather pipe: ~100 µs de CPU
 * emulada. Agrupa ráfagas sin dejar colgado un flujo corto. */
#define GP_MAX_LATENCY_CYCLES 65536u
static uint64_t gp_pending_since;

/* ---- VI: los cuatro comparadores de pantalla (DI0-DI3) ------------------------------
 * Cada DIx (0x30..0x3C) tiene VCT (bits 16-25, línea 1..N del cuadro) y
 * habilitación (bit 28); al pasar el haz por esa línea se pone el bit 31 y
 * salta la interrupción de VI. Un cuadro entrelazado son dos campos
 * (525 líneas NTSC / 625 PAL); sin entrelazar (VI_DCR.NIN) es un campo.
 * El SDK pone DI0 y DI1 en campos distintos: así hay retrazado en cada campo.
 * Antes solo se miraba DI0 y siempre al principio. */
static uint64_t vi_frame_start;
static unsigned vi_fired;
static void vi_geometry(uint64_t* frame_len, unsigned* lines) {
    int nin = (rd16(B_VI, 0x02) >> 2) & 1;
    *frame_len = nin ? vi_period : 2 * vi_period;
    *lines = nin ? (cfg.pal ? 313u : 263u) : (cfg.pal ? 625u : 525u);
}
static unsigned vi_line(void) {
    uint64_t len; unsigned lines;
    vi_geometry(&len, &lines);
    if (!len) return 1;
    return 1u + (unsigned)((cycles - vi_frame_start) % len * lines / len);
}
static void vi_comparators(void) {
    uint64_t len; unsigned lines;
    vi_geometry(&len, &lines);
    if (!len) return;
    if (cycles - vi_frame_start >= len) {
        vi_frame_start += (cycles - vi_frame_start) / len * len;
        vi_fired = 0;
    }
    unsigned line = 1u + (unsigned)((cycles - vi_frame_start) * lines / len);
    for (unsigned i = 0; i < 4; i++) {
        uint32_t r = rd32(B_VI, 0x30 + 4 * i);
        if (!(r & (1u << 28)) || (vi_fired & (1u << i))) continue;
        if (line >= ((r >> 16) & 0x3FFu)) {
            vi_fired |= 1u << i;
            wr32(B_VI, 0x30 + 4 * i, r | 0x80000000u);
            hw_raise(PI_INT_VI);
        }
    }
}

static void pe_apply(void); /* más abajo, con el resto de PE */

/* Timebase = ciclos / 12 + desfase. Si el juego escribió TBL/TBU (mttbl,
 * mttbu: OSSetTime), ctx->timebase ya no es lo que dejamos: se toma como el
 * nuevo origen en vez de pisarlo con el reloj (antes la escritura se perdía). */
static uint64_t tb_offset, tb_last;

/* El CPU solo espera (bucle de espera, ver pn_run_ext.h): en el próximo
 * avance el reloj salta hasta el siguiente evento del hardware. */
static uint64_t fifo_dl_bytes; /* bytes de listas de dibujo guardados en RAM */
static int idle_pending;
static uint64_t pe_finishes, idle_blocked_count;
void pn_events_idle(CPUState* ctx) { (void)ctx; idle_pending = 1; }
/* Contador de muestras del AI (0x6C08): incrementos discretos. Un cambio de
 * frecuencia (AICR.AISFR) vale desde el incremento siguiente al ya previsto,
 * como en la consola: __AI_SRC_INIT cambia de 32 a 48 kHz justo tras un
 * incremento y espera que el siguiente llegue a los ~31.5 us (bound_32KHz).
 * Antes el contador era ciclos*frecuencia y saltaba al cambiar de
 * frecuencia: la medida salía ~0 y el SDK repetía ~30 s en cada arranque. */
static uint32_t scnt_base;
static uint64_t scnt_next, scnt_period = 1;
static void scnt_fold(int running) {
    if (!running || cycles < scnt_next) return;
    uint64_t k = (cycles - scnt_next) / scnt_period + 1u;
    scnt_base += (uint32_t)k;
    scnt_next += k * scnt_period;
}
static uint64_t next_event(void) {
    uint64_t next = next_vi;
    if (next_ai && next_ai < next) next = next_ai;
    if (dec_armed && !(dec_at(cycles) & 0x80000000u)) {
        uint64_t at = dec_deadline();
        if (at < next) next = at;
    }
    if (rd32(B_AI, 0x00) & 1) {
        /* Con el contador de muestras andando (AICR.PSTAT), su siguiente
         * incremento es un evento: __AI_SRC_INIT espera en un bucle a que el
         * contador cambie y mide el tiempo con OSGetTime. */
        if (scnt_next > cycles && scnt_next < next) next = scnt_next;
    }
    return next;
}

void pn_events_advance(CPUState* ctx) {
    s64 used = last_slice - ctx->downcount;
    last_slice = 0;
    uint64_t before = cycles;
    cycles += (uint64_t)(used > 0 ? used : 0);
    if (idle_pending) {
        idle_pending = 0;
        /* una respuesta del IOS o un correo del DSP pendientes también son
         * eventos: con esas colas no vacías no saltar */
        uint64_t next = next_event();
        if (next > cycles) {
            if (!(cfg.wii && ios_busy()) && !pn_gp_pending()) cycles = next;
            else idle_blocked_count++;
        }
    }
    if (ctx->timebase != tb_last) tb_offset = ctx->timebase - before / TB_DIV;
    ctx->timebase = tb_last = cycles / TB_DIV + tb_offset;
    pe_apply();

    if (pn_gp_pending()) {
        if (!gp_pending_since) gp_pending_since = cycles ? cycles : 1;
        else if (cycles - gp_pending_since >= GP_MAX_LATENCY_CYCLES) {
            pn_gp_stats.latency++;
            pn_gp_flush();
            gp_pending_since = 0;
        }
    } else gp_pending_since = 0;

    if (cycles >= next_vi) {
        next_vi += vi_period;
        if (cfg.vi_frame) cfg.vi_frame();
    }
    vi_comparators();
    if (next_ai && cycles >= next_ai) ai_dma_done();
    if (cfg.wii) ios_tick();

    if (!(ctx->msr & 0x8000u)) return; /* MSR[EE] apagado */
    uint32_t mask = rd32(B_PI, 0x04);
    if (atomic_load(&pi_cause) & mask) {
        ppc_take_exception(ctx, EXC_EXTERNAL, 0x500, ctx->pc, 0);
    } else if (dec_armed && (dec_at(cycles) & 0x80000000u)) {
        /* una sola vez por cruce: se rearma cuando el SO vuelva a escribir DEC */
        dec_armed = 0;
        ppc_take_exception(ctx, EXC_DECREMENTER, 0x900, ctx->pc, 0);
    }
}

/* ---- PE: la GPU avisa ----------------------------------------------------------- */
/* Estas tres las llama el hilo de la GPU. No tocan los registros (que son
 * del hilo de la CPU): dejan un evento atómico y la CPU lo aplica, en orden
 * (valor del token, luego token, luego finish), al leer CP/PE/PI o en el
 * siguiente evento del reloj (cada pocos microsegundos emulados). */
#define PE_EV_FINISH 1u
#define PE_EV_TOKEN_IRQ 2u
#define PE_EV_TOKEN_VAL 4u
static _Atomic uint32_t pe_ev;
static _Atomic uint32_t pe_ev_token;
void hw_pe_finish(void) { atomic_fetch_or_explicit(&pe_ev, PE_EV_FINISH, memory_order_release); }
void hw_pe_set_token(uint16_t t) {
    atomic_store_explicit(&pe_ev_token, t, memory_order_relaxed);
    atomic_fetch_or_explicit(&pe_ev, PE_EV_TOKEN_VAL, memory_order_release);
}
void hw_pe_token(uint16_t t) {
    atomic_store_explicit(&pe_ev_token, t, memory_order_relaxed);
    atomic_fetch_or_explicit(&pe_ev, PE_EV_TOKEN_VAL | PE_EV_TOKEN_IRQ, memory_order_release);
}
static void pe_apply(void) {
    uint32_t ev = atomic_exchange_explicit(&pe_ev, 0, memory_order_acquire);
    if (!ev) return;
    if (ev & PE_EV_TOKEN_VAL) wr16(B_PE, 0x0E, (uint16_t)atomic_load_explicit(&pe_ev_token, memory_order_relaxed));
    uint16_t sr = rd16(B_PE, 0x0A);
    if (ev & PE_EV_TOKEN_IRQ) { sr |= 0x4; if (sr & 0x1) hw_raise(PI_INT_PE_TOKEN); }
    if (ev & PE_EV_FINISH) { sr |= 0x8; pe_finishes++; if (sr & 0x2) hw_raise(PI_INT_PE_FINISH); }
    wr16(B_PE, 0x0A, sr);
}

/* ---- SI: mandos de GameCube -------------------------------------------------------- */
static PnPad pads[4];
void hw_set_pad(int port, const PnPad* p) { if (port >= 0 && port < 4) pads[port] = *p; }

static void si_pad_words(int ch, uint32_t* hi, uint32_t* lo) {
    const PnPad* p = &pads[ch];
    /* byte0: 0 0 0 Start Y X B A | byte1: 1 L R Z Arriba Abajo Der Izq */
    uint32_t b = p->buttons;
    uint32_t b0 = (b >> 8) & 0x1F, b1 = 0x80 | (b & 0x7F);
    *hi = (b0 << 24) | (b1 << 16) | ((uint32_t)p->sx << 8) | p->sy;
    *lo = ((uint32_t)p->cx << 24) | ((uint32_t)p->cy << 16) | ((uint32_t)p->l << 8) | p->r;
}

static void si_transfer(void) {
    uint32_t csr = rd32(B_SI, 0x34);
    int ch = (int)((csr >> 1) & 3);
    uint8_t* buf = regs[B_SI] + 0x80;
    uint8_t cmd = buf[0];
    int ok = pads[ch].connected;
    if (ok) {
        if (cmd == 0x00 || cmd == 0xFF) { buf[0] = 0x09; buf[1] = 0x00; buf[2] = 0x00; } /* mando estándar */
        else if (cmd == 0x41 || cmd == 0x42) {
            uint32_t hi, lo;
            PnPad centre = {0, 128, 128, 128, 128, 0, 0, 1};
            PnPad keep = pads[ch];
            pads[ch] = centre;
            si_pad_words(ch, &hi, &lo);
            pads[ch] = keep;
            buf[0] = 0x00; buf[1] = 0x80;
            buf[2] = 128; buf[3] = 128; buf[4] = 128; buf[5] = 128; buf[6] = 0; buf[7] = 0; buf[8] = 0; buf[9] = 0;
        }
    }
    csr &= ~1u;            /* TSTART listo */
    csr |= 0x80000000u;    /* TCINT */
    if (!ok) csr |= 0x20000000u; /* COMERR: sin respuesta */
    wr32(B_SI, 0x34, csr);
    if (csr & 0x40000000u) hw_raise(PI_INT_SI);
}

/* ---- DI de GameCube: lecturas del disco ------------------------------------------------ */
/* error de la unidad para el comando 0xE0 (se queda hasta una lectura buena) */
static uint32_t di_error;

static void di_command(void) {
    int failed = 0;
    uint32_t c0 = rd32(B_DI, 0x08), c1 = rd32(B_DI, 0x0C), c2 = rd32(B_DI, 0x10);
    uint32_t mar = rd32(B_DI, 0x14) & (cfg.wii ? 0x1FFFFFE0u : 0x03FFFFE0u), len = rd32(B_DI, 0x18);
    switch (c0 >> 24) {
    case 0xA8: /* leer */
        if (len && disc_read((uint64_t)c1 << 2, pn_host(mar), c2 < len ? c2 : len)) {
            failed = 1;
            di_error = 0x00031100u; /* lectura irrecuperable */
        } else {
            di_error = 0;
            wr32(B_DI, 0x18, 0);
        }
        break;
    case 0x12: /* inquiry */
        memset(pn_host(mar), 0, len > 0x20 ? 0x20 : len);
        wr32(B_DI, 0x18, 0);
        break;
    case 0xE0: wr32(B_DI, 0x20, di_error); break; /* estado de error de la unidad */
    default: break; /* buscar, parar motor, streaming de audio: no hace falta */
    }
    wr32(B_DI, 0x1C, rd32(B_DI, 0x1C) & ~1u);
    /* DISR: bit 4 TCINT (terminó) con máscara en bit 3; bit 2 DEINT (error)
     * con máscara en bit 1. Un fallo ya no se anuncia como transferencia hecha. */
    uint32_t sr = rd32(B_DI, 0x00) | (failed ? 0x04u : 0x10u);
    wr32(B_DI, 0x00, sr);
    if ((failed && (sr & 0x02)) || (!failed && (sr & 0x08))) hw_raise(PI_INT_DI);
}

/* ---- DSP y AI ---------------------------------------------------------------------- */
/* El DSP real corre un microcódigo (AX, Zelda, JAC) que mezcla el audio.
 * Fase 1: solo el saludo de arranque y los tiempos del DMA de audio, que
 * es lo que el SO necesita para no colgarse. La mezcla AX en HLE (con
 * NEON) es la fase 3 del plan. */
static uint32_t dsp_mail_out[16];
static int dsp_mail_head, dsp_mail_count;
static void dsp_send(uint32_t m) {
    if (dsp_mail_count < 16) dsp_mail_out[(dsp_mail_head + dsp_mail_count++) & 15] = m;
}
/* ARAM: 16 MiB del DSP (en Wii no existe, pero __OSInitAudioSystem hace dos
 * DMA de 32 bytes con ella y espera ARINT; sin esto, bucle infinito en el
 * arranque de todos los juegos). Se reserva al primer uso. Dirección del
 * contador: bit 31 = 1 lee de ARAM a la RAM principal. */
static uint8_t* aram;
#define ARAM_SIZE (16u << 20)
static int main_ram_ok(uint32_t a, uint32_t n) {
    a &= 0x3FFFFFFFu;
    if (a < 0x01800000u) return n <= 0x01800000u - a;
    if (cfg.wii && a >= 0x10000000u && a < 0x14000000u) return n <= 0x14000000u - a;
    return 0;
}
static void aram_dma(void) {
    uint32_t mm = rd32(B_DSP, 0x20) & 0x1FFFFFE0u, ar = rd32(B_DSP, 0x24) & (ARAM_SIZE - 32u);
    uint32_t cnt = rd32(B_DSP, 0x28), len = cnt & 0x7FFFFFE0u;
    if (len && !aram) aram = calloc(ARAM_SIZE, 1);
    if (len > ARAM_SIZE - ar) len = ARAM_SIZE - ar;
    if (aram && len && main_ram_ok(mm, len)) {
        if (cnt & 0x80000000u) memcpy(pn_host(mm), aram + ar, len);
        else memcpy(aram + ar, pn_host(mm), len);
    }
    wr32(B_DSP, 0x28, cnt & 0x80000000u); /* cuenta a cero: terminado */
    uint16_t cr = (uint16_t)(rd16(B_DSP, 0x0A) | 0x20); /* ARINT */
    wr16(B_DSP, 0x0A, cr);
    if (cr & 0x40) hw_raise(PI_INT_DSP);
}

/* ---- DSP: arranque de tareas y ucode AX ------------------------------------------
 * El gestor de tareas del SDK (DSPAddTask) arranca un microcódigo con el
 * protocolo del ROM del DSP: correos 0x80F3xxxx + valor, el último 0xD001 con
 * el vector de inicio. El ucode responde DSP_INIT (0xDCD10000) con
 * interrupción y AXInit (__AXOutInitDSP) espera a esa llamada. Sin esto
 * Skyward Sword giraba para siempre en __AXOutInitDSP. Después, en cada cuadro
 * de audio el SDK manda 0xBABExxxx (tamaño) y la dirección de la lista de
 * órdenes; el ucode contesta DSP_YIELD y luego DSP_RESUME a 0xCDD10000.
 * Mismo protocolo que la HLE de Dolphin (ROMUCode/AXUCode). En Wii la lista
 * se ejecuta en ax.c (0.2.38); en GameCube todavía no: silencio. */
enum { DSPS_ROM, DSPS_AX_SIZE, DSPS_AX_ADDR, DSPS_AX_TASK };
static int dsp_state;
static uint32_t dsp_rom_param;
static uint64_t dsp_cmdlists;
static uint32_t dsp_list_words;

uint64_t hw_dsp_lists(void) { return dsp_cmdlists; }
void hw_debug(uint32_t* pi_mask, uint32_t* pi_cause_now, uint32_t* pe_sr, uint64_t* finishes, uint64_t* idle_blocked) {
    *pi_mask = rd32(B_PI, 0x04);
    *pi_cause_now = atomic_load(&pi_cause);
    *pe_sr = rd16(B_PE, 0x0A);
    *finishes = pe_finishes;
    *idle_blocked = idle_blocked_count;
}

static void dsp_send_irq(uint32_t m) {
    dsp_send(m);
    uint16_t cr = (uint16_t)(rd16(B_DSP, 0x0A) | 0x80); /* DSPINT */
    wr16(B_DSP, 0x0A, cr);
    if (cr & 0x100) hw_raise(PI_INT_DSP);
}

static void dsp_task_mail(uint32_t m) {
    m = 0xCDD10000u | (m & 0xFFFFu); /* Dolphin también fuerza el prefijo */
    switch (m) {
    case 0xCDD10000u: dsp_send_irq(0xDCD10001u); dsp_state = DSPS_AX_SIZE; break; /* resume */
    case 0xCDD10001u: case 0xCDD10002u: dsp_state = DSPS_ROM; dsp_rom_param = 0; break; /* otro ucode / reset */
    default: dsp_state = DSPS_AX_SIZE; break; /* continue */
    }
}

static void dsp_cpu_mail(uint32_t m) {
    switch (dsp_state) {
    case DSPS_ROM:
        if (!dsp_rom_param) {
            if ((m & 0xFFFF0000u) == 0x80F30000u) dsp_rom_param = m & 0xFFFFu;
        } else {
            uint32_t p = dsp_rom_param;
            dsp_rom_param = 0;
            if (p == 0xD001u) { dsp_state = DSPS_AX_SIZE; dsp_send_irq(0xDCD10000u); } /* DSP_INIT */
        }
        break;
    case DSPS_AX_SIZE:
        if ((m & 0xFFFF0000u) == 0xBABE0000u) { dsp_state = DSPS_AX_ADDR; dsp_list_words = m & 0xFFFFu; }
        else dsp_task_mail(m);
        break;
    case DSPS_AX_ADDR:
        dsp_cmdlists++;
        if (cfg.wii) (void)ax_run_list(m, dsp_list_words); /* mezcla AX (0.2.38) */
        dsp_state = DSPS_AX_TASK;
        dsp_send_irq(0xDCD10002u); /* DSP_YIELD: lista terminada */
        break;
    default:
        dsp_task_mail(m);
        break;
    }
}

static void (*audio_sink)(const int16_t* be_stereo, unsigned frames, unsigned rate);
void hw_set_audio_sink(void (*sink)(const int16_t*, unsigned, unsigned)) { audio_sink = sink; }

/* AI_CR: bit 6 (AIDFR/DMAFR) = tasa del DMA de audio: 1 = 32 kHz, 0 = 48 kHz;
 * bit 1 (AISFR) = tasa del streaming del disco: 1 = 48 kHz, 0 = 32 kHz
 * (como Dolphin y libogc; en 0.2.3 estaban al revés). */
static unsigned ai_dma_rate(void) { return (rd32(B_AI, 0x00) & 0x40) ? 32000 : 48000; }

static void ai_dma_start(void) {
    uint32_t blocks = rd16(B_DSP, 0x36) & 0x7FFFu;
    unsigned rate = ai_dma_rate();
    uint64_t frames = (uint64_t)blocks * 32 / 4;
    ai_period = frames * (uint64_t)cfg.cpu_hz / rate;
    next_ai = cycles + (ai_period ? ai_period : 1000);
}
static void ai_dma_done(void) {
    /* parte alta: 10 bits en GameCube (24 MiB), 13 en Wii para llegar a MEM2 */
    uint32_t addr = ((uint32_t)(rd16(B_DSP, 0x30) & (cfg.wii ? 0x1FFFu : 0x3FFu)) << 16) | (rd16(B_DSP, 0x32) & 0xFFE0u);
    uint32_t blocks = rd16(B_DSP, 0x36) & 0x7FFFu;
    if (audio_sink && blocks) audio_sink((const int16_t*)pn_host(addr), blocks * 8, ai_dma_rate());
    uint16_t cr = rd16(B_DSP, 0x0A);
    wr16(B_DSP, 0x0A, cr | 0x08); /* AIDINT */
    if (cr & 0x10) hw_raise(PI_INT_DSP);
    if (rd16(B_DSP, 0x36) & 0x8000u) next_ai = cycles + (ai_period ? ai_period : 1000);
    else next_ai = 0;
}

/* ---- lecturas y escrituras ------------------------------------------------------------ */
static int block_of(uint32_t ea, unsigned* off) {
    uint32_t a = ea & 0x00FFFFFFu;
    /* 0xCD: en Wii, Hollywood (IPC y compañía) en 0xCD000000/0xCD800000, y un
     * espejo de DI/SI/EXI/AI en 0xCD006000-0xCD006FFF (mapa de Dolphin). Antes
     * todo 0xCD iba a IPC con 10 bits: AI_CR (0xCD006C00) pisaba el buzón. */
    if ((ea >> 24) == 0xCD && (a >> 12) != 0x6) { *off = a & 0x3FF; return B_HW; }
    switch (a >> 12) {
    case 0x0: *off = a & 0xFF; return B_CP;
    case 0x1: *off = a & 0xFF; return B_PE;
    case 0x2: *off = a & 0x3FF; return B_VI;
    case 0x3: *off = a & 0xFF; return B_PI;
    case 0x4: *off = a & 0xFF; return B_MI;
    case 0x5: *off = a & 0x3FF; return B_DSP;
    case 0x6:
        if ((a & 0xFFF) < 0x400) { *off = a & 0x3FF; return B_DI; }
        if ((a & 0xFFF) < 0x800) { *off = a & 0x3FF; return B_SI; }
        if ((a & 0xFFF) < 0xC00) { *off = a & 0x3FF; return B_EXI; }
        *off = a & 0x3FF; return B_AI;
    default: *off = 0; return -1;
    }
}

/* el frontend sabe si el hilo GPU tiene bytes sin procesar */
__attribute__((weak)) int pn_gpu_busy(void) { return 0; }

uint32_t pn_mmio_read(uint32_t ea, unsigned size) {
    unsigned off;
    int b = block_of(ea, &off);
    if (b < 0) return 0;
    /* quien lee CP/PE/PI/VI suele estar esperando a la GPU: que le llegue todo */
    if (pn_gp_pending() && (b == B_CP || b == B_PE || b == B_PI || b == B_VI)) {
        pn_gp_stats.mmio++;
        pn_gp_flush();
    }
    if (b == B_HW) return cfg.wii ? ios_hw_read(off, size) : 0;
    if (b == B_PE || b == B_PI || b == B_CP) pe_apply();
    /* registros que se calculan al leer */
    switch (b) {
    case B_PI:
        if (off == 0x00) wr32(B_PI, 0x00, atomic_load(&pi_cause) | (1u << 16) /* botón reset suelto */);
        if (off == 0x2C) wr32(B_PI, 0x2C, cfg.wii ? 0x20000000u : 0x246500B1u);
        break;
    case B_VI:
        if (off == 0x2C) { /* línea actual */
            wr16(B_VI, 0x2C, (uint16_t)vi_line());
        }
        break;
    case B_CP:
        if (off == 0x00) /* bits 2-3: GPU ociosa solo si de verdad no tiene trabajo */
            wr16(B_CP, 0x00, pn_gpu_busy() ? 0x0000 : 0x000C);
        break;
    case B_SI:
        if (off >= 0x04 && off < 0x30 && ((off - 4) % 12) < 8) {
            int ch = (int)(off - 4) / 12;
            uint32_t hi, lo;
            si_pad_words(ch, &hi, &lo);
            wr32(B_SI, 0x04 + 12 * (unsigned)ch, hi);
            wr32(B_SI, 0x08 + 12 * (unsigned)ch, lo);
        }
        if (off == 0x38) { /* SISR: datos nuevos en los puertos conectados */
            uint32_t sr = 0;
            for (int ch = 0; ch < 4; ch++) if (pads[ch].connected) sr |= 1u << (29 - 8 * ch);
            wr32(B_SI, 0x38, sr);
        }
        break;
    case B_DSP:
        if (off == 0x04) { /* buzón DSP->CPU, parte alta: bit 15 = hay correo */
            uint32_t m = dsp_mail_count ? dsp_mail_out[dsp_mail_head] : 0;
            wr16(B_DSP, 0x04, (uint16_t)(m >> 16));
            wr16(B_DSP, 0x06, (uint16_t)m);
        }
        if (off == 0x06 && dsp_mail_count) { dsp_mail_head = (dsp_mail_head + 1) & 15; dsp_mail_count--; }
        if (off == 0x00) wr16(B_DSP, 0x00, rd16(B_DSP, 0x00) & 0x7FFF); /* el DSP siempre leyó lo nuestro */
        break;
    case B_AI:
        if ((off & ~3u) == 0x08) { /* contador de muestras */
            scnt_fold(rd32(B_AI, 0x00) & 1);
            wr32(B_AI, 0x08, scnt_base);
        }
        break;
    default: break;
    }
    const uint8_t* p = regs[b] + off;
    if (size == 1) return p[0];
    if (size == 2) return (uint32_t)((p[0] << 8) | p[1]);
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

void pn_mmio_write(uint32_t ea, uint32_t v, unsigned size) {
    /* El gather pipe recoge toda la página 0x0C008000-0x0C008FFF (como en
     * Dolphin), no solo su primera dirección. Una escritura de 8 bytes
     * (stfd, psq_st: GXLoadPosMtxImm copia matrices así) llega aquí partida
     * en dos y la segunda mitad va a 0xCC008004: se perdía, el analizador
     * de la FIFO se desincronizaba y se tragaba el BP 0x45 de GXDrawDone
     * (SOUP01: esperando 21387 bytes de un "dibujo" B3 inexistente). */
    if ((ea & 0x0FFFF000u) == 0x0C008000u) {
        pn_gp_put(size == 1 ? v : size == 2 ? __builtin_bswap16((uint16_t)v) : __builtin_bswap32(v), size);
        return;
    }
    unsigned off;
    int b = block_of(ea, &off);
    if (b < 0) return;
    if (b == B_HW) { if (cfg.wii) ios_hw_write(off, v, size); return; }
    uint32_t aligned = off & ~3u;
    uint32_t before = rd32(b, aligned);
    for (unsigned i = 0; i < size; i++) regs[b][off + i] = (uint8_t)(v >> (8 * (size - 1 - i)));
    uint32_t now = rd32(b, aligned);

    switch (b) {
    case B_AI:
        if (aligned == 0x00) { /* AICR */
            int was = (int)(before & 1u), is = (int)(now & 1u);
            scnt_fold(was);
            uint64_t period = (uint64_t)cfg.cpu_hz / ((now & 0x02u) ? 48000u : 32000u);
            scnt_period = period ? period : 1u;
            if (now & 0x20u) { /* SCRESET: a cero, y el bit no se queda puesto */
                scnt_base = 0;
                scnt_next = cycles + scnt_period;
                wr32(B_AI, 0x00, now & ~0x20u);
            }
            if (!was && is) scnt_next = cycles + scnt_period; /* arranca */
        }
        break;
    case B_PI:
        if (aligned == 0x00) { /* escribir 1 borra RSW/ERROR */
            hw_lower(v & (PI_INT_RSW | PI_INT_ERROR));
            wr32(B_PI, 0x00, before);
        }
        break;
    case B_VI:
        if (aligned >= 0x30 && aligned <= 0x3C && !(now & 0x80000000u)) {
            uint32_t any = 0;
            for (unsigned d = 0x30; d <= 0x3C; d += 4) any |= rd32(B_VI, d) & 0x80000000u;
            if (!any) hw_lower(PI_INT_VI);
        }
        break;
    case B_PE:
        if (aligned == 0x08) { /* 0x0A: PE_INTSR, escribir 1 borra */
            uint16_t sr = rd16(B_PE, 0x0A), old = (uint16_t)before;
            uint16_t keep = (uint16_t)((old & 0xC) & ~(sr & 0xC));
            wr16(B_PE, 0x0A, (uint16_t)((sr & 0x3) | keep));
            if (sr & 0x4) hw_lower(PI_INT_PE_TOKEN);
            if (sr & 0x8) hw_lower(PI_INT_PE_FINISH);
        }
        break;
    case B_SI:
        if (aligned == 0x34) {
            uint32_t csr = now;
            if (csr & 0x80000000u) { csr &= ~0x80000000u; hw_lower(PI_INT_SI); }
            wr32(B_SI, 0x34, csr);
            if (csr & 1u) si_transfer();
        }
        break;
    case B_DI:
        if (aligned == 0x00) {
            /* DISR: los bits de interrupción (0x54) se borran escribiendo 1;
             * las máscaras (0x2A) se guardan tal cual */
            uint32_t sr = (before & 0x54u & ~now) | (now & 0x2Au);
            wr32(B_DI, 0x00, sr);
            if (!(sr & 0x54u)) hw_lower(PI_INT_DI);
        }
        if (aligned == 0x1C && (now & 1u)) di_command();
        break;
    case B_DSP:
        if (aligned == 0x08) { /* DSPCR en 0x0A */
            uint16_t cr = rd16(B_DSP, 0x0A), old = (uint16_t)before;
            /* bits de interrupción: escribir 1 borra */
            uint16_t ints = (uint16_t)(old & 0xA8 & ~(cr & 0xA8));
            cr = (uint16_t)((cr & ~0xA8) | ints);
            if (cr & 1) { /* reset: el ROM del DSP saluda al salir del reset */
                cr &= (uint16_t)~1;
                dsp_mail_count = 0;
                dsp_state = DSPS_ROM;
                dsp_rom_param = 0;
                dsp_send(0x8071FEEDu);
            }
            /* Al quitar HALT corre el código de arranque que el SO copió (el
             * DSPInitCode de __OSInitAudioSystem): responde con un correo.
             * Dolphin (INITUCode) manda 0x80544348. */
            else if ((old & 0x4) && !(cr & 0x4) && !dsp_mail_count) dsp_send(0x80544348u);
            wr16(B_DSP, 0x0A, cr);
            if (!(cr & 0xA8)) hw_lower(PI_INT_DSP);
        }
        if (aligned == 0x34 && (rd16(B_DSP, 0x36) & 0x8000u) && !next_ai) ai_dma_start();
        if (off <= 0x2A && off + size >= 0x2C) aram_dma(); /* se dispara al escribir la cuenta baja */
        if (off <= 0x02 && off + size >= 0x04) dsp_cpu_mail(rd32(B_DSP, 0x00)); /* correo al DSP completo */
        break;
    case B_EXI:
        if ((aligned % 0x14) == 0x0C && (now & 1u)) { /* transferencia: sin dispositivos, lista ya */
            wr32(B_EXI, aligned, now & ~1u);
            uint32_t csr = rd32(B_EXI, aligned - 0x0C) | 0x8; /* TCINT */
            wr32(B_EXI, aligned - 0x0C, csr);
            if (csr & 0x4) hw_raise(PI_INT_EXI);
        }
        break;
    default: break;
    }
}

/* ---- gather pipe: puntero de escritura virtual del FIFO de PI ------------------------- */
void hw_fifo_advance(size_t bytes) {
    uint32_t base = rd32(B_PI, 0x0C), end = rd32(B_PI, 0x10), wp = rd32(B_PI, 0x14) & 0x03FFFFFFu;
    if (end <= base) return;
    wp += (uint32_t)bytes;
    while (wp >= end) wp = base + (wp - end);
    wr32(B_PI, 0x14, wp);
}

/* ¿Adónde va lo que sale del gather pipe? Normalmente el FIFO de la CPU
 * (PI 0x0C-0x14) es el mismo que lee la GPU (CP 0x20-0x26) y los datos van
 * a la GPU. Entre GXBeginDisplayList y GXEndDisplayList el SDK apunta el FIFO
 * de la CPU a un búfer en RAM (la lista de dibujo) y la GPU no ve nada:
 * esos bytes se guardan en la RAM en el puntero de escritura de PI y se
 * devuelve 1. Antes iban a la GPU, que los analizaba con un formato de
 * vértices que no era el suyo (el SDK no escribe VCD/VAT dentro de una lista)
 * y se desincronizaba: SOUP01, EGG::DrawGX crea listas al arrancar y el
 * analizador se quedaba esperando un "dibujo" B3 que se tragaba GXDrawDone. */
int hw_fifo_route(const uint8_t* p, size_t n) {
    uint32_t pi_base = rd32(B_PI, 0x0C) & 0x1FFFFFE0u, pi_end = rd32(B_PI, 0x10) & 0x1FFFFFE0u;
    uint32_t cp_base = (((uint32_t)rd16(B_CP, 0x22) << 16) | rd16(B_CP, 0x20)) & 0x1FFFFFE0u;
    /* bits bajos: por si el registro alto del CP guarda menos bits que el de PI */
    if (!pi_base || !cp_base || ((pi_base ^ cp_base) & 0x03FFFFE0u) == 0 || pi_end <= pi_base) {
        hw_fifo_advance(n);
        return 0;
    }
    uint32_t wp = rd32(B_PI, 0x14) & 0x1FFFFFFFu;
    if (wp < pi_base || wp > pi_end) wp = pi_base;
    uint32_t room = pi_end - wp, k = n < room ? (uint32_t)n : room;
    if (k && main_ram_ok(wp, k)) memcpy(pn_host(wp), p, k);
    fifo_dl_bytes += k;
    wr32(B_PI, 0x14, wp + k); /* lleno: se queda en el final, como el desbordamiento del SDK */
    return 1;
}
uint64_t hw_fifo_dl_bytes(void) { return fifo_dl_bytes; }

void hw_init(const PnHwConfig* c, CPUState* ctx) {
    cfg = *c;
    ax_reset();
    if (cfg.cpu_hz <= 0) cfg.cpu_hz = cfg.wii ? 729000000.0 : 486000000.0;
    cpu = ctx;
    memset(regs, 0, sizeof regs);
    cycles = 0;
    tb_offset = tb_last = 0;
    atomic_store(&pe_ev, 0);
    vi_period = (uint64_t)(cfg.cpu_hz / (cfg.pal ? 50.0 : 59.94));
    scnt_base = 0;
    scnt_next = 0;
    scnt_period = 1;
    next_vi = vi_period;
    vi_frame_start = 0;
    vi_fired = 0;
    next_ai = 0;
    dsp_mail_head = dsp_mail_count = 0;
    dsp_state = DSPS_ROM;
    dsp_rom_param = 0;
    dsp_cmdlists = 0;
    fifo_dl_bytes = 0;
    memset(spr_store, 0, sizeof spr_store);
    last_slice = 0;
    dec_armed = 0;
    dec_value = 0x7FFFFFFF;
    dec_set_at = 0;
    atomic_store(&pi_cause, 0);
    wr32(B_DI, 0x04, 0); /* tapa cerrada */
    ctx->spr_read = spr_read;
    ctx->spr_write = spr_write;
    /* HID4 de Broadway como lo deja el arranque de Wii (bit SBE: BAT 4-7) */
    if (cfg.wii && !spr_store[1011]) spr_store[1011] = 0x82000000u;
    pads[0].connected = 1;
    pads[0].sx = pads[0].sy = pads[0].cx = pads[0].cy = 128;
}
