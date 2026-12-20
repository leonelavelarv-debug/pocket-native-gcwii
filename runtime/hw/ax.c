/* Mezcla AX de Wii en HLE (microcódigo AXWii "nuevo", el de 2009 en adelante).
 *
 * Hasta 0.2.37 el DSP solo contestaba a las listas de órdenes: silencio, y
 * las voces nunca avanzaban (la dirección actual de cada voz se quedaba
 * quieta, así que la música en streaming y el audio de los vídeos THP no
 * progresaban). Aquí se ejecuta la lista como el ucode:
 *   SETUP      limpia los búferes de mezcla (3 ms = 96 muestras a 32 kHz)
 *   PROCESS    recorre la cadena de bloques de parámetros (PB) de las voces:
 *              lee muestras (ADPCM, PCM8, PCM16) desde MEM1/MEM2, convierte la
 *              tasa, aplica la envolvente y suma a la mezcla principal L/R;
 *              escribe el PB de vuelta (dirección actual, historia ADPCM,
 *              running = 0 al terminar una voz sin bucle)
 *   OUTPUT     volumen global, recorte a 16 bits y escritura del búfer que
 *              luego lee el DMA de audio (orden R, L como el hardware)
 *   el resto (AUX, compresor, altavoz del mando) se salta con sus argumentos.
 * Sin efectos AUX (reverberación) ni filtros: la mezcla seca.
 *
 * La distribución de los PB y de la lista es la de la HLE de Dolphin
 * (Source/Core/Core/HW/DSPHLE/UCodes/AXWii.cpp, AXVoice.h, AXStructs.h;
 * GPL-2.0-or-later), reescrita en C.
 * Pocket Native GC/Wii — GPL-3.0-or-later. */
#include "ax.h"
#include "../cpu/pn_mem.h"

#include <stdio.h>
#include <string.h>

/* ---- memoria física ---------------------------------------------------------------- */
static uint8_t* phys(uint32_t a, uint32_t n) {
    a &= 0x3FFFFFFFu;
    if (a < 0x01800000u && n <= 0x01800000u - a) return pn_host(a);
    if (a >= 0x10000000u && a < 0x14000000u && n <= 0x14000000u - a) return pn_host(a);
    return NULL;
}
static uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void put16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

/* ---- bloque de parámetros (palabras de 16 bits) -------------------------------------- */
enum {
    PB_WORDS = 0x140 / 2,
    PB_NEXT_HI = 0, PB_NEXT_LO = 1, PB_MIXCTL_HI = 6, PB_MIXCTL_LO = 7, PB_RUNNING = 8, PB_IS_STREAM = 9,
    PB_SRC_TYPE = 4,
    PB_MAIN_L = 10, PB_MAIN_R = 12, /* volumen, delta */
    /* dpop (41..52) va ANTES que las actualizaciones (53..57), como en AXPBWii
     * de Dolphin; en 0.2.38 estaban al revés y se leían basura como actualizaciones */
    PB_UPD_NUM = 53, PB_UPD_HI = 56, PB_UPD_LO = 57,
    PB_VE_VOL = 58, PB_VE_DELTA = 59,
    PB_LOOPING = 60, PB_FORMAT = 61, PB_LOOP_HI = 62, PB_LOOP_LO = 63, PB_END_HI = 64, PB_END_LO = 65,
    PB_CUR_HI = 66, PB_CUR_LO = 67,
    PB_COEFS = 68, PB_PRED_SCALE = 85, PB_YN1 = 86, PB_YN2 = 87,
    PB_RATIO_HI = 88, PB_RATIO_LO = 89, PB_FRAC = 90, PB_LAST = 91,
    PB_LOOP_PS = 95, PB_LOOP_YN1 = 96, PB_LOOP_YN2 = 97,
};
enum { FMT_ADPCM = 0x00, FMT_PCM16 = 0x0A, FMT_PCM8 = 0x19 };
enum { SUB = 32, FRAME = 96 };

static int32_t mix_l[FRAME], mix_r[FRAME];
static uint16_t last_main_volume = 0x8000;
static AxStats st;

const AxStats* ax_stats(void) { return &st; }

static int16_t clamp16(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v; }

/* Una muestra del "acelerador" del DSP; avanza la dirección y gestiona el final. */
static int16_t acc_sample(uint16_t* pb, uint32_t* cur, int* stopped) {
    uint32_t end = (uint32_t)pb[PB_END_HI] << 16 | pb[PB_END_LO];
    int32_t v = 0;
    switch (pb[PB_FORMAT]) {
    case FMT_ADPCM: {
        if ((*cur & 15) == 0) {
            const uint8_t* h = phys(*cur >> 1, 1);
            if (!h) { *stopped = 1; return 0; }
            pb[PB_PRED_SCALE] = *h;
            *cur += 2;
        }
        const uint8_t* p = phys(*cur >> 1, 1);
        if (!p) { *stopped = 1; return 0; }
        int nib = (*cur & 1) ? (*p & 15) : (*p >> 4);
        if (nib >= 8) nib -= 16;
        unsigned ps = pb[PB_PRED_SCALE];
        int32_t c1 = (int16_t)pb[PB_COEFS + ((ps >> 4) & 7) * 2], c2 = (int16_t)pb[PB_COEFS + ((ps >> 4) & 7) * 2 + 1];
        int32_t y1 = (int16_t)pb[PB_YN1], y2 = (int16_t)pb[PB_YN2];
        v = (int32_t)(1 << (ps & 15)) * nib + ((0x400 + c1 * y1 + c2 * y2) >> 11);
        v = v > 32767 ? 32767 : v < -32767 ? -32767 : v;
        pb[PB_YN2] = pb[PB_YN1];
        pb[PB_YN1] = (uint16_t)(int16_t)v;
        break;
    }
    case FMT_PCM16: {
        const uint8_t* p = phys(*cur * 2u, 2);
        if (!p) { *stopped = 1; return 0; }
        v = (int16_t)be16(p);
        break;
    }
    case FMT_PCM8: {
        const uint8_t* p = phys(*cur, 1);
        if (!p) { *stopped = 1; return 0; }
        v = (int8_t)*p * 256;
        break;
    }
    default:
        *stopped = 1;
        return 0;
    }
    (*cur)++;
    if (*cur == end + 1u) { /* fin de la muestra: lo que hace la interrupción del acelerador */
        if (pb[PB_LOOPING]) {
            pb[PB_PRED_SCALE] = pb[PB_LOOP_PS];
            if (!pb[PB_IS_STREAM]) { pb[PB_YN1] = pb[PB_LOOP_YN1]; pb[PB_YN2] = pb[PB_LOOP_YN2]; }
            *cur = (uint32_t)pb[PB_LOOP_HI] << 16 | pb[PB_LOOP_LO];
            st.loops++;
        } else {
            *stopped = 1;
        }
    }
    return (int16_t)v;
}

static void mix_into(int32_t* out, const int16_t* in, uint16_t* pb, int vol_idx, int ramp) {
    uint16_t vol = pb[vol_idx];
    int16_t delta = ramp ? (int16_t)pb[vol_idx + 1] : 0;
    if (!vol && !delta) return;
    for (int i = 0; i < SUB; i++) {
        int32_t s = (int32_t)(((int64_t)in[i] * vol) >> 15);
        out[i] += clamp16(s);
        vol = (uint16_t)(vol + delta);
    }
    pb[vol_idx] = vol;
}

/* 32 muestras de una voz (un milisegundo) */
static void process_voice(uint16_t* pb, int sub) {
    if (!pb[PB_RUNNING]) return;
    uint32_t ratio = (uint32_t)pb[PB_RATIO_HI] << 16 | pb[PB_RATIO_LO];
    if (ratio > (64u << 16)) ratio = 64u << 16; /* defensa: 64x de sobremuestreo como mucho */
    uint32_t pos = pb[PB_FRAC];
    uint32_t need = (uint32_t)(((uint64_t)pos + (uint64_t)ratio * SUB) >> 16);
    int16_t tmp[4 + 64 * SUB];
    for (int k = 0; k < 4; k++) tmp[k] = (int16_t)pb[PB_LAST + k];
    uint32_t cur = (uint32_t)pb[PB_CUR_HI] << 16 | pb[PB_CUR_LO];
    int stopped = 0;
    uint32_t got = 0;
    for (; got < need && !stopped; got++) tmp[4 + got] = acc_sample(pb, &cur, &stopped);
    for (uint32_t k = got; k < need; k++) tmp[4 + k] = 0; /* la voz terminó a mitad: silencio */
    st.samples += got;

    int16_t out[SUB];
    unsigned type = pb[PB_SRC_TYPE];
    for (int i = 0; i < SUB; i++) {
        /* entre tmp[k-1] y tmp[k] (una muestra de retraso): k <= 3+need siempre,
         * así nunca hace falta una muestra que aún no se leyó */
        uint32_t k = 3 + (pos >> 16), f = pos & 0xFFFF;
        int32_t a = tmp[k - 1], b = tmp[k];
        if (type == 2) out[i] = (int16_t)b;
        else out[i] = (int16_t)(a + (((b - a) * (int32_t)f) >> 16));
        pos += ratio;
    }
    for (int k = 0; k < 4; k++) pb[PB_LAST + k] = (uint16_t)tmp[need + k];
    pb[PB_FRAC] = (uint16_t)(pos & 0xFFFF);
    pb[PB_CUR_HI] = (uint16_t)(cur >> 16);
    pb[PB_CUR_LO] = (uint16_t)cur;

    /* envolvente de volumen (1.15) */
    int16_t ve = (int16_t)pb[PB_VE_VOL], ved = (int16_t)pb[PB_VE_DELTA];
    for (int i = 0; i < SUB; i++) {
        out[i] = clamp16((int32_t)out[i] * ve >> 15);
        ve = (int16_t)(ve + ved);
    }
    pb[PB_VE_VOL] = (uint16_t)ve;

    uint32_t mc = (uint32_t)pb[PB_MIXCTL_HI] << 16 | pb[PB_MIXCTL_LO];
    int ramp = (mc & 0x4) != 0;
    mix_into(mix_l + sub * SUB, out, pb, PB_MAIN_L, ramp);
    mix_into(mix_r + sub * SUB, out, pb, PB_MAIN_R, ramp);
    st.voice_ms++;
    if (stopped) { pb[PB_RUNNING] = 0; st.ended++; }
}

/* ¿Tiene sentido este PB con las palabras desde la envolvente (58) en su
 * sitio? Formato conocido, dirección actual dentro de MEM1/MEM2 y tasa > 0. */
static int pb_plausible(const uint16_t* pb) {
    unsigned fmt = pb[PB_FORMAT];
    uint32_t cur = (uint32_t)pb[PB_CUR_HI] << 16 | pb[PB_CUR_LO];
    uint32_t ratio = (uint32_t)pb[PB_RATIO_HI] << 16 | pb[PB_RATIO_LO];
    uint32_t bytes = fmt == FMT_ADPCM ? cur >> 1 : fmt == FMT_PCM16 ? cur * 2u : cur;
    if (fmt != FMT_ADPCM && fmt != FMT_PCM16 && fmt != FMT_PCM8) return 0;
    if (!ratio || ratio > (16u << 16)) return 0;
    return phys(bytes, 1) != NULL;
}

/* Copia de un PB en el registro (diagnóstico), con su propio cupo por tipo */
static void dump_pb(uint32_t addr, const uint16_t* pb, const char* why, unsigned* quota) {
    if (*quota >= 2) return;
    (*quota)++;
    st.dumps++;
    fprintf(stderr, "ax: PB %08X (%s):", addr, why);
    for (int i = 0; i < PB_WORDS; i++) fprintf(stderr, "%s%04X", i % 16 ? " " : "\n  ", pb[i]);
    fprintf(stderr, "\n");
}

/* Variante B (sin actualizaciones): desde la envolvente, todo 5 palabras antes.
 * La prueba de 0.2.39 en Skyward Sword: TODAS las voces activas cuadraban solo
 * así (y sonaban: pico 16369). Con la A, las "actualizaciones" se leían de la
 * envolvente y la dirección de la muestra: miles de escrituras basura dentro del
 * PB (puntero al siguiente incluido) y la cadena acababa en el código del juego. */
static void to_b(uint16_t* pb, const uint16_t* raw) {
    memcpy(pb, raw, PB_WORDS * 2);
    for (int i = PB_WORDS - 1; i >= 58; i--) pb[i] = raw[i - 5];
    for (int i = 53; i < 58; i++) pb[i] = 0;
}
static void from_b(uint16_t* out, const uint16_t* pb, const uint16_t* raw) {
    memcpy(out, raw, PB_WORDS * 2);
    for (int i = 0; i < 53; i++) out[i] = pb[i];
    for (int i = 58; i < PB_WORDS; i++) out[i - 5] = pb[i];
}
static int layout_votes_a, layout_votes_b;

static void process_pb_list(uint32_t addr) {
    static unsigned q_ok, q_bad, q_chain;
    uint16_t pb[PB_WORDS], raw[PB_WORDS], alt[PB_WORDS];
    for (unsigned guard = 0; addr && guard < 256; guard++) {
        uint8_t* p = phys(addr, 0x140);
        if (!p) { st.bad_addr++; return; }
        for (int i = 0; i < PB_WORDS; i++) raw[i] = be16(p + 2 * i);
        st.voices++;
        uint32_t next = (uint32_t)raw[PB_NEXT_HI] << 16 | raw[PB_NEXT_LO];
        /* "running" solo vale 0 o 1: otra cosa no es un PB (cadena rota) */
        if (raw[PB_RUNNING] > 1) {
            st.bad_chain++;
            dump_pb(addr, raw, "fuera de la cadena: no parece un PB", &q_chain);
            return;
        }
        if (!raw[PB_RUNNING]) { addr = next; continue; } /* parada: nada que hacer ni escribir */
        /* distribución: la que más voces ha hecho cuadrar (B al empezar) */
        int use_b = layout_votes_b >= layout_votes_a;
        int ok;
        if (use_b) { to_b(pb, raw); ok = pb_plausible(pb); if (!ok) { memcpy(alt, raw, sizeof alt); if (pb_plausible(alt)) { memcpy(pb, alt, sizeof pb); use_b = 0; ok = 1; } } }
        else { memcpy(pb, raw, sizeof pb); ok = pb_plausible(pb); if (!ok) { to_b(alt, raw); if (pb_plausible(alt)) { memcpy(pb, alt, sizeof pb); use_b = 1; ok = 1; } } }
        if (!ok) {
            st.implausible++;
            dump_pb(addr, raw, "voz activa que no cuadra", &q_bad);
            addr = next;
            continue; /* no se toca */
        }
        if (use_b) { layout_votes_b++; st.shifted++; } else layout_votes_a++;
        dump_pb(addr, raw, use_b ? "voz activa, variante B" : "voz activa, variante A", &q_ok);
        if (!use_b) {
            uint32_t upd_addr = (uint32_t)pb[PB_UPD_HI] << 16 | pb[PB_UPD_LO];
            uint16_t nupd[3] = {pb[PB_UPD_NUM], pb[PB_UPD_NUM + 1], pb[PB_UPD_NUM + 2]};
            unsigned upd_i = 0;
            for (int ms = 0; ms < 3; ms++) {
                const uint8_t* u = nupd[ms] && nupd[ms] < 64 ? phys(upd_addr + upd_i * 4u, nupd[ms] * 4u) : NULL;
                if (u)
                    for (unsigned k = 0; k < nupd[ms]; k++) {
                        uint16_t off = be16(u + 4 * k), val = be16(u + 4 * k + 2);
                        if (off >= 4 && off < PB_WORDS) pb[off] = val; /* nunca los punteros */
                    }
                upd_i += nupd[ms];
                process_voice(pb, ms);
            }
            for (int i = 0; i < PB_WORDS; i++) put16(p + 2 * i, pb[i]);
        } else {
            for (int ms = 0; ms < 3; ms++) process_voice(pb, ms);
            from_b(alt, pb, raw);
            for (int i = 0; i < PB_WORDS; i++) put16(p + 2 * i, alt[i]);
        }
        addr = next;
    }
}

static void output(uint32_t lr_addr, uint32_t surround_addr, uint16_t volume) {
    uint8_t* s = phys(surround_addr, FRAME * 4);
    if (s) memset(s, 0, FRAME * 4);
    uint8_t* o = phys(lr_addr, FRAME * 4);
    int32_t peak = 0;
    for (int i = 0; i < FRAME; i++) {
        /* rampa lineal del volumen global entre la lista anterior y esta */
        int32_t v = last_main_volume + (int32_t)(((int64_t)((int32_t)volume - last_main_volume) * i) / FRAME);
        int16_t l = clamp16((int32_t)(((int64_t)mix_l[i] * v) >> 15));
        int16_t r = clamp16((int32_t)(((int64_t)mix_r[i] * v) >> 15));
        if (o) { put16(o + 4 * i, (uint16_t)r); put16(o + 4 * i + 2, (uint16_t)l); }
        int32_t m = l < 0 ? -l : l;
        if (m > peak) peak = m;
    }
    last_main_volume = volume;
    if (peak > st.peak) st.peak = peak;
    if (o) st.outputs++;
    else st.bad_addr++;
}

static uint32_t w32(const uint8_t* p) { return (uint32_t)be16(p) << 16 | be16(p + 2); }

int ax_run_list(uint32_t addr, uint32_t words) {
    if (!words || words > 0x4000) words = 0x4000;
    const uint8_t* l = phys(addr, 2);
    if (!l) { st.bad_addr++; return 0; }
    uint32_t max = words;
    const uint8_t* lim = phys(addr, max * 2u);
    if (!lim) max = 64; /* tamaño raro: no leer más allá de lo seguro */
    if (!phys(addr, max * 2u)) return 0;
    st.lists++;
    if (st.lists == 1) {
        fprintf(stderr, "ax: primera lista %08X (%u palabras):", addr, max);
        for (uint32_t k = 0; k < max && k < 40; k++) fprintf(stderr, " %04X", be16(l + 2 * k));
        fprintf(stderr, "\n");
    }
    uint32_t i = 0;
#define ARG(n) (i + (n) <= max ? 1 : 0)
    while (i < max) {
        uint16_t cmd = be16(l + 2 * i++);
        switch (cmd) {
        case 0x00: /* SETUP */
            if (!ARG(2)) return 0;
            i += 2;
            memset(mix_l, 0, sizeof mix_l);
            memset(mix_r, 0, sizeof mix_r);
            break;
        case 0x01: case 0x02: case 0x03: /* ADD/SUB a L/R: sin efectos */
            i += 2;
            break;
        case 0x04: /* PROCESS */
            if (!ARG(2)) return 0;
            process_pb_list(w32(l + 2 * i));
            i += 2;
            break;
        case 0x05: case 0x06: case 0x07: /* MIX_AUXA/B/C: volumen + 2 direcciones */
            i += 5;
            break;
        case 0x08: case 0x09: /* UPL_AUX*_MIX_LRSC: volumen + 6 direcciones */
            i += 13;
            break;
        case 0x0A: /* COMPRESSOR */
            i += 4;
            break;
        case 0x0B: case 0x0C: /* OUTPUT / OUTPUT_DPL2: volumen, surround, L/R */
            if (!ARG(5)) return 0;
            output(w32(l + 2 * i + 6), w32(l + 2 * i + 2), be16(l + 2 * i));
            i += 5;
            break;
        case 0x0D: /* WM_OUTPUT: 4 direcciones */
            i += 8;
            break;
        case 0x0E: /* END */
            return 1;
        default:
            if (st.unknown++ < 4) {
                fprintf(stderr, "ax: orden desconocida %04X en la palabra %u de la lista %08X:", cmd, i - 1, addr);
                for (uint32_t k = 0; k < 16 && k < max; k++) fprintf(stderr, " %04X", be16(l + 2 * k));
                fprintf(stderr, "\n");
            }
            return 0;
        }
    }
#undef ARG
    return 0;
}

void ax_reset(void) {
    layout_votes_a = layout_votes_b = 0;
    memset(mix_l, 0, sizeof mix_l);
    memset(mix_r, 0, sizeof mix_r);
    last_main_volume = 0x8000;
}
