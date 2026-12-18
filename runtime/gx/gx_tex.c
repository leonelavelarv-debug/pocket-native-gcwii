/* gx_tex.c — decodificadores de texturas de GameCube/Wii.
 *
 * Pocket Native GC/Wii — GPL-3.0-or-later.
 * Formatos según YAGCD §17 y la documentación pública de libogc.
 *
 * Todas las texturas de GX vienen en bloques (tiles): 8x8 para 4 bits,
 * 8x4 para 8 bits, 4x4 para 16 y 32 bits; CMPR son bloques de 8x8 hechos
 * de cuatro sub-bloques DXT1 de 4x4. Se decodifica bloque a bloque, que es
 * como están en memoria: lecturas secuenciales, amigables con la caché del
 * A53, y escrituras de filas cortas en la salida.
 */
#include "gx_tex.h"

#include <string.h>

static unsigned block_w(unsigned fmt) {
    switch (fmt) {
    case GX_TF_I4: case GX_TF_C4: case GX_TF_I8: case GX_TF_IA4: case GX_TF_C8: case GX_TF_CMPR: return 8;
    default: return 4;
    }
}
static unsigned block_h(unsigned fmt) {
    switch (fmt) {
    case GX_TF_I4: case GX_TF_C4: case GX_TF_CMPR: return 8;
    default: return 4;
    }
}
static unsigned bits_pp(unsigned fmt) {
    switch (fmt) {
    case GX_TF_I4: case GX_TF_C4: case GX_TF_CMPR: return 4;
    case GX_TF_I8: case GX_TF_IA4: case GX_TF_C8: return 8;
    case GX_TF_RGBA8: return 32;
    default: return 16;
    }
}

size_t gx_tex_guest_size(unsigned fmt, unsigned w, unsigned h) {
    unsigned bw = block_w(fmt), bh = block_h(fmt);
    size_t bx = (w + bw - 1) / bw, by = (h + bh - 1) / bh;
    return bx * by * (bw * bh * bits_pp(fmt) / 8);
}

unsigned gx_tex_out_bpp(PnTexOut o) { return o == PN_TEX_RGBA8 ? 4 : 2; }

PnTexOut gx_tex_out_format(unsigned fmt, unsigned tlut_fmt) {
    switch (fmt) {
    case GX_TF_I4: case GX_TF_I8: case GX_TF_IA4: case GX_TF_IA8: return PN_TEX_LA8;
    case GX_TF_RGB565: return PN_TEX_RGB565;
    case GX_TF_C4: case GX_TF_C8: case GX_TF_C14X2:
        return tlut_fmt == GX_TL_IA8 ? PN_TEX_LA8 : tlut_fmt == GX_TL_RGB565 ? PN_TEX_RGB565 : PN_TEX_RGBA8;
    default: return PN_TEX_RGBA8;
    }
}

static inline uint16_t be16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }
static inline uint8_t x5(unsigned v) { return (uint8_t)((v << 3) | (v >> 2)); }
static inline uint8_t x6(unsigned v) { return (uint8_t)((v << 2) | (v >> 4)); }
static inline uint8_t x4(unsigned v) { return (uint8_t)(v * 17); }
static inline uint8_t x3(unsigned v) { return (uint8_t)((v << 5) | (v << 2) | (v >> 1)); }

static inline uint32_t rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}
static inline uint32_t from_rgb565(uint16_t v) { return rgba(x5(v >> 11), x6((v >> 5) & 63), x5(v & 31), 255); }
static inline uint32_t from_rgb5a3(uint16_t v) {
    if (v & 0x8000) return rgba(x5((v >> 10) & 31), x5((v >> 5) & 31), x5(v & 31), 255);
    return rgba(x4((v >> 8) & 15), x4((v >> 4) & 15), x4(v & 15), x3((v >> 12) & 7));
}
/* GL_RGB565 espera el valor en orden del anfitrión: solo se voltean bytes */
static inline uint16_t host565(uint16_t v) { return v; }
static inline uint16_t la(uint8_t l, uint8_t a) { return (uint16_t)(l | (a << 8)); }

static uint32_t tlut_rgba(const uint8_t* tlut, unsigned fmt, unsigned i) {
    uint16_t v = be16(tlut + 2 * i);
    switch (fmt) {
    case GX_TL_IA8: return rgba((uint8_t)v, (uint8_t)v, (uint8_t)v, (uint8_t)(v >> 8));
    case GX_TL_RGB565: return from_rgb565(v);
    default: return from_rgb5a3(v);
    }
}
static uint16_t tlut_16(const uint8_t* tlut, unsigned fmt, unsigned i) {
    uint16_t v = be16(tlut + 2 * i);
    return fmt == GX_TL_IA8 ? la((uint8_t)v, (uint8_t)(v >> 8)) : host565(v);
}

/* ---- CMPR (DXT1 en orden big-endian) ------------------------------------- */
static void dxt1_block(const uint8_t* b, uint32_t* out, unsigned stride, unsigned maxw, unsigned maxh) {
    uint16_t c0 = be16(b), c1 = be16(b + 2);
    uint32_t pal[4];
    unsigned r0 = x5(c0 >> 11), g0 = x6((c0 >> 5) & 63), b0 = x5(c0 & 31);
    unsigned r1 = x5(c1 >> 11), g1 = x6((c1 >> 5) & 63), b1 = x5(c1 & 31);
    pal[0] = rgba((uint8_t)r0, (uint8_t)g0, (uint8_t)b0, 255);
    pal[1] = rgba((uint8_t)r1, (uint8_t)g1, (uint8_t)b1, 255);
    if (c0 > c1) {
        /* el hardware de GC usa 3/8 + 5/8, no 1/3 + 2/3 (como Dolphin) */
        pal[2] = rgba((uint8_t)((r0 * 5 + r1 * 3) / 8), (uint8_t)((g0 * 5 + g1 * 3) / 8), (uint8_t)((b0 * 5 + b1 * 3) / 8), 255);
        pal[3] = rgba((uint8_t)((r0 * 3 + r1 * 5) / 8), (uint8_t)((g0 * 3 + g1 * 5) / 8), (uint8_t)((b0 * 3 + b1 * 5) / 8), 255);
    } else {
        pal[2] = rgba((uint8_t)((r0 + r1) / 2), (uint8_t)((g0 + g1) / 2), (uint8_t)((b0 + b1) / 2), 255);
        pal[3] = rgba((uint8_t)((r0 + r1) / 2), (uint8_t)((g0 + g1) / 2), (uint8_t)((b0 + b1) / 2), 0);
    }
    for (unsigned y = 0; y < 4 && y < maxh; y++) {
        uint8_t row = b[4 + y];
        for (unsigned x = 0; x < 4 && x < maxw; x++) out[y * stride + x] = pal[(row >> (6 - 2 * x)) & 3];
    }
}

PnTexOut gx_tex_decode(const uint8_t* src, unsigned fmt, unsigned w, unsigned h,
                       const uint8_t* tlut, unsigned tlut_fmt, void* out_v) {
    const PnTexOut of = gx_tex_out_format(fmt, tlut_fmt);
    const unsigned bw = block_w(fmt), bh = block_h(fmt);
    uint32_t* o32 = (uint32_t*)out_v;
    uint16_t* o16 = (uint16_t*)out_v;

    for (unsigned by = 0; by < h; by += bh) {
        for (unsigned bx = 0; bx < w; bx += bw) {
            /* píxeles válidos de este bloque (los bordes vienen rellenos) */
            const unsigned vw = w - bx < bw ? w - bx : bw, vh = h - by < bh ? h - by : bh;
            switch (fmt) {
            case GX_TF_I4:
                for (unsigned y = 0; y < 8; y++, src += 4)
                    for (unsigned x = 0; x < 8; x++) {
                        unsigned v = (src[x >> 1] >> ((x & 1) ? 0 : 4)) & 15;
                        if (y < vh && x < vw) o16[(by + y) * w + bx + x] = la(x4(v), x4(v));
                    }
                break;
            case GX_TF_I8:
                for (unsigned y = 0; y < 4; y++, src += 8)
                    for (unsigned x = 0; x < 8; x++)
                        if (y < vh && x < vw) o16[(by + y) * w + bx + x] = la(src[x], src[x]);
                break;
            case GX_TF_IA4:
                for (unsigned y = 0; y < 4; y++, src += 8)
                    for (unsigned x = 0; x < 8; x++)
                        if (y < vh && x < vw) o16[(by + y) * w + bx + x] = la(x4(src[x] & 15), x4(src[x] >> 4));
                break;
            case GX_TF_IA8:
                for (unsigned y = 0; y < 4; y++, src += 8)
                    for (unsigned x = 0; x < 4; x++)
                        if (y < vh && x < vw) o16[(by + y) * w + bx + x] = la(src[2 * x + 1], src[2 * x]);
                break;
            case GX_TF_RGB565:
                for (unsigned y = 0; y < 4; y++, src += 8)
                    for (unsigned x = 0; x < 4; x++)
                        if (y < vh && x < vw) o16[(by + y) * w + bx + x] = host565(be16(src + 2 * x));
                break;
            case GX_TF_RGB5A3:
                for (unsigned y = 0; y < 4; y++, src += 8)
                    for (unsigned x = 0; x < 4; x++)
                        if (y < vh && x < vw) o32[(by + y) * w + bx + x] = from_rgb5a3(be16(src + 2 * x));
                break;
            case GX_TF_RGBA8:
                /* 32 bytes de pares AR y luego 32 de pares GB */
                for (unsigned i = 0; i < 16; i++) {
                    unsigned y = i / 4, x = i % 4;
                    if (y < vh && x < vw)
                        o32[(by + y) * w + bx + x] = rgba(src[2 * i + 1], src[32 + 2 * i], src[32 + 2 * i + 1], src[2 * i]);
                }
                src += 64;
                break;
            case GX_TF_C4:
                for (unsigned y = 0; y < 8; y++, src += 4)
                    for (unsigned x = 0; x < 8; x++) {
                        if (y >= vh || x >= vw) continue;
                        unsigned i = (src[x >> 1] >> ((x & 1) ? 0 : 4)) & 15;
                        size_t at = (size_t)(by + y) * w + bx + x;
                        if (of == PN_TEX_RGBA8) o32[at] = tlut_rgba(tlut, tlut_fmt, i);
                        else o16[at] = tlut_16(tlut, tlut_fmt, i);
                    }
                break;
            case GX_TF_C8:
                for (unsigned y = 0; y < 4; y++, src += 8)
                    for (unsigned x = 0; x < 8; x++) {
                        if (y >= vh || x >= vw) continue;
                        size_t at = (size_t)(by + y) * w + bx + x;
                        if (of == PN_TEX_RGBA8) o32[at] = tlut_rgba(tlut, tlut_fmt, src[x]);
                        else o16[at] = tlut_16(tlut, tlut_fmt, src[x]);
                    }
                break;
            case GX_TF_C14X2:
                for (unsigned y = 0; y < 4; y++, src += 8)
                    for (unsigned x = 0; x < 4; x++) {
                        if (y >= vh || x >= vw) continue;
                        unsigned i = be16(src + 2 * x) & 0x3FFF;
                        size_t at = (size_t)(by + y) * w + bx + x;
                        if (of == PN_TEX_RGBA8) o32[at] = tlut_rgba(tlut, tlut_fmt, i);
                        else o16[at] = tlut_16(tlut, tlut_fmt, i);
                    }
                break;
            case GX_TF_CMPR:
                for (unsigned sub = 0; sub < 4; sub++, src += 8) {
                    unsigned sx = (sub & 1) * 4, sy = (sub >> 1) * 4;
                    if (sx >= vw || sy >= vh) continue;
                    dxt1_block(src, o32 + (size_t)(by + sy) * w + bx + sx, w, vw - sx, vh - sy);
                }
                break;
            default:
                return of;
            }
        }
    }
    return of;
}

/* ---- hash -------------------------------------------------------------- */
static inline uint64_t rotl(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
uint64_t gx_hash64(const void* data, size_t size, uint64_t seed) {
    /* mezcla tipo wyhash/xxh simplificada: 4 carriles de 64 bits, el A53
     * lleva dos multiplicaciones por ciclo de forma intercalada */
    const uint8_t* p = (const uint8_t*)data;
    const uint64_t k1 = 0x9E3779B185EBCA87ull, k2 = 0xC2B2AE3D27D4EB4Full;
    uint64_t a = seed ^ k1, b = seed ^ k2, c = seed + k1, d = seed - k2;
    while (size >= 32) {
        uint64_t w[4];
        memcpy(w, p, 32);
        a = rotl(a + w[0] * k2, 31) * k1;
        b = rotl(b + w[1] * k2, 31) * k1;
        c = rotl(c + w[2] * k2, 31) * k1;
        d = rotl(d + w[3] * k2, 31) * k1;
        p += 32;
        size -= 32;
    }
    uint64_t h = rotl(a, 1) + rotl(b, 7) + rotl(c, 12) + rotl(d, 18);
    while (size >= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        h = rotl(h ^ (w * k2), 27) * k1 + 0x85EBCA77C2B2AE63ull;
        p += 8;
        size -= 8;
    }
    while (size--) h = rotl(h ^ (*p++ * k1), 11) * k2;
    h ^= h >> 33;
    h *= k2;
    h ^= h >> 29;
    return h;
}
