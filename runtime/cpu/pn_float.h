/* pn_float.h — conversiones de float del invitado.
 *
 * Pocket Native GC/Wii — GPL-3.0-or-later.
 *
 * DolRecomp reproduce bit a bit cómo el Gekko pasa un single a double
 * (lfs) y de vuelta (stfs), con ramas para denormales. Con PN_FAST_FLOAT
 * se usan las instrucciones del ARM64 (fcvt), que dan exactamente lo mismo
 * salvo en dos casos que los juegos casi nunca tocan:
 *   - un NaN señalizador sale silenciado (bit 51 puesto);
 *   - stfs de un double con precisión de más (sin frsp antes) redondea en
 *     vez de truncar: diferencia de 1 ulp.
 * Un perfil de juego puede pedir float_exact = true y se compila sin esto.
 */
#ifndef PN_FLOAT_H
#define PN_FLOAT_H

/* pn_f32_ext: lfs/psq_l tipo 0. Exacta: la misma extensión de bits que
 * extend_f32_bits de cpu.c (DolRecomp). Rápida: fcvt. */
#ifdef PN_FAST_FLOAT
static inline f64 pn_f32_ext(u32 bits) {
    f32 f;
    memcpy(&f, &bits, 4);
    return (f64)f;
}
#else
static inline f64 pn_f32_ext(u32 bits) {
    u64 x = bits, exp = (x >> 23) & 0xFFu, frac = x & 0x007FFFFFu, r;
    if (PN_LIKELY(exp > 0 && exp < 255)) {
        u64 y = !(exp >> 7);
        r = ((x & 0xC0000000u) << 32) | (y << 61) | (y << 60) | (y << 59) | ((x & 0x3FFFFFFFu) << 29);
    } else if (exp == 0 && frac != 0) {
        exp = 1023 - 126;
        do { frac <<= 1; exp -= 1; } while ((frac & 0x00800000u) == 0);
        r = ((x & 0x80000000u) << 32) | (exp << 52) | ((frac & 0x007FFFFFu) << 29);
    } else {
        u64 y = exp >> 7;
        r = ((x & 0xC0000000u) << 32) | (y << 61) | (y << 60) | (y << 59) | ((x & 0x3FFFFFFFu) << 29);
    }
    f64 v;
    memcpy(&v, &r, 8);
    return v;
}
#endif

#ifdef PN_FAST_FLOAT
#define DOLRECOMP_HOST_FLOAT_HELPERS 1

static inline f64 dolrecomp_f32_from_bits(u32 bits) { return pn_f32_ext(bits); }
static inline u32 dolrecomp_f32_to_bits(f64 value) {
    f32 f = (f32)value;
    u32 bits;
    memcpy(&bits, &f, 4);
    return bits;
}
static inline f64 dolrecomp_ps_from_bits(u32 bits) { return dolrecomp_f32_from_bits(bits); }
static inline u32 dolrecomp_ps_to_bits(f64 value) { return dolrecomp_f32_to_bits(value); }
#endif

#endif
