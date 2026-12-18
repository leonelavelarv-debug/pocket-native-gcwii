/* pn_psq.h — psq_l / psq_st (paired singles cuantizados) en línea.
 *
 * Pocket Native GC/Wii — GPL-3.0-or-later.
 *
 * Es la instrucción con que los juegos de GC/Wii leen vértices, matrices y
 * animaciones comprimidas (u8/s8/u16/s16 con una escala 2^-n). La ruta de
 * DolRecomp llama a ldexp() por cada elemento; aquí la escala sale de una
 * tabla de 64 floats y el caso más común (tipo 0, float sin cuantizar) es
 * una carga de 8 bytes y dos fcvt.
 *
 * Resultado idéntico a cpu.c: un entero de hasta 16 bits es exacto en
 * float y multiplicar por una potencia de dos entre 2^-32 y 2^31 también.
 * Cualquier caso raro (PSE/LSQE apagados, tipo inválido, float desalineado,
 * registros de hardware) va a la ruta lenta de DolRecomp, que lanza la
 * excepción correcta.
 */
#ifndef PN_PSQ_H
#define PN_PSQ_H

#include <math.h>

extern const f32 pn_dequant[64]; /* 2^-scale, scale con signo de 6 bits */
extern const f32 pn_quant[64];   /* 2^+scale */

PN_INLINE f64 pn_psq_elem_load(u32 ea, u32 type, f32 scale) {
    const uint8_t* p = pn_host(ea);
    switch (type) {
    case 4: return (f64)((f32)p[0] * scale);
    case 6: return (f64)((f32)(int8_t)p[0] * scale);
    case 5: { u16 v; memcpy(&v, p, 2); return (f64)((f32)__builtin_bswap16(v) * scale); }
    case 7: { u16 v; memcpy(&v, p, 2); return (f64)((f32)(int16_t)__builtin_bswap16(v) * scale); }
    default: return 0.0;
    }
}

static inline bool pn_psq_load_inline(CPUState* cpu, u8 frD, u32 ea, bool w,
                                      u8 gqr_index, bool indexed, u32 cia) {
    const u32 hid2 = cpu->hid2;
    const u32 gqr = cpu->gqr[gqr_index & 7u];
    const u32 type = (gqr >> 16) & 7u;
    /* Ruta rápida solo si: PSE (y LSQE si no es indexada) activos, tipo
     * válido, y los 8 bytes caen fuera del hardware. */
    if (PN_UNLIKELY(!(hid2 & PPC_HID2_PSE) || (!indexed && !(hid2 & PPC_HID2_LSQE)) ||
                    (type >= 1 && type <= 3) || PN_IS_MMIO(ea) || PN_IS_MMIO(ea + 7u)))
        return ppc_psq_load(cpu, frD, ea, w, gqr_index, indexed, cia);

    if (PN_LIKELY(type == 0)) {
        if (PN_UNLIKELY(ea & 3u)) return ppc_psq_load(cpu, frD, ea, w, gqr_index, indexed, cia);
        u32 a;
        memcpy(&a, pn_host(ea), 4);
        cpu->fpr[frD] = pn_f32_ext(__builtin_bswap32(a));
        if (w) {
            cpu->ps1[frD] = 1.0;
        } else {
            u32 b;
            memcpy(&b, pn_host(ea + 4u), 4);
            cpu->ps1[frD] = pn_f32_ext(__builtin_bswap32(b));
        }
        return true;
    }
    const f32 scale = pn_dequant[(gqr >> 24) & 0x3Fu];
    const u32 size = (type & 1u) ? 2u : 1u;
    cpu->fpr[frD] = pn_psq_elem_load(ea, type, scale);
    cpu->ps1[frD] = w ? 1.0 : pn_psq_elem_load(ea + size, type, scale);
    return true;
}

/* Cuantiza igual que psq_quantize_int de cpu.c: NaN -> máximo,
 * infinito -> extremo, truncado hacia cero y saturado. */
PN_INLINE int32_t pn_quantize(f64 v, f32 scale, int32_t lo, int32_t hi) {
    if (PN_UNLIKELY(v != v)) return hi;
    f64 s = trunc(v * (f64)scale);
    if (s <= (f64)lo) return lo;
    if (s >= (f64)hi) return hi;
    return (int32_t)s;
}

PN_INLINE void pn_psq_elem_store(u32 ea, u32 type, f32 scale, f64 v) {
    uint8_t* p = pn_host(ea);
    switch (type) {
    case 4: p[0] = (uint8_t)pn_quantize(v, scale, 0, 255); break;
    case 6: p[0] = (uint8_t)(int8_t)pn_quantize(v, scale, -128, 127); break;
    case 5: { u16 q = __builtin_bswap16((u16)pn_quantize(v, scale, 0, 65535)); memcpy(p, &q, 2); break; }
    case 7: { u16 q = __builtin_bswap16((u16)(int16_t)pn_quantize(v, scale, -32768, 32767)); memcpy(p, &q, 2); break; }
    }
}

PN_INLINE u32 pn_single_store_bits(f64 v) {
    f32 s = (f32)v;
    u32 bits;
    memcpy(&bits, &s, 4);
    /* cpu.c guarda un denormal como cero */
    if ((bits & 0x7F800000u) == 0 && (bits & 0x007FFFFFu) != 0) bits = 0;
    return bits;
}

static inline bool pn_psq_store_inline(CPUState* cpu, u8 frS, u32 ea, bool w,
                                       u8 gqr_index, bool indexed, u32 cia) {
    const u32 hid2 = cpu->hid2;
    const u32 gqr = cpu->gqr[gqr_index & 7u];
    const u32 type = gqr & 7u;
    if (PN_UNLIKELY(!(hid2 & PPC_HID2_PSE) || (!indexed && !(hid2 & PPC_HID2_LSQE)) ||
                    (type >= 1 && type <= 3) || PN_IS_MMIO(ea) || PN_IS_MMIO(ea + 7u) ||
                    cpu->reserve_valid))
        return ppc_psq_store(cpu, frS, ea, w, gqr_index, indexed, cia);

    if (PN_LIKELY(type == 0)) {
        if (PN_UNLIKELY(ea & 3u)) return ppc_psq_store(cpu, frS, ea, w, gqr_index, indexed, cia);
        u32 a = __builtin_bswap32(pn_single_store_bits(cpu->fpr[frS]));
        memcpy(pn_host(ea), &a, 4);
        if (!w) {
            u32 b = __builtin_bswap32(pn_single_store_bits(cpu->ps1[frS]));
            memcpy(pn_host(ea + 4u), &b, 4);
        }
        return true;
    }
    const f32 scale = pn_quant[(gqr >> 8) & 0x3Fu];
    const u32 size = (type & 1u) ? 2u : 1u;
    pn_psq_elem_store(ea, type, scale, cpu->fpr[frS]);
    if (!w) pn_psq_elem_store(ea + size, type, scale, cpu->ps1[frS]);
    return true;
}

#endif
