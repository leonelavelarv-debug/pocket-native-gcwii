/* gx_vtx.c — de los vértices del stream de GX a un formato fijo del
 * anfitrión (float/RGBA8) que el shader de vértices lee tal cual.
 *
 * Pocket Native GC/Wii — GPL-3.0-or-later.
 *
 * Por cada combinación de VCD+VAT se arma una sola vez un "plan": la
 * lista de atributos presentes con su formato y su escala. Decodificar es
 * recorrer ese plan; el plan se cachea por VAT y solo se rehace cuando el
 * juego cambia VCD o VAT (GX_DIRTY_VTXFMT).
 */
#include "gx.h"

#include <math.h>
#include <string.h>

enum { A_PNMTX, A_TEXMTX0 /* ..7 */, A_POS = A_TEXMTX0 + 8, A_NRM, A_CLR0, A_CLR1, A_TEX0 /* ..7 */, A_COUNT = A_TEX0 + 8 };

typedef struct Step {
    uint8_t attr, mode, fmt, comps; /* comps: componentes en el stream */
    uint8_t dst;                    /* PN_VA_* */
    uint8_t nbt3;                   /* NBT con tres índices */
    float scale;
} Step;

typedef struct Plan {
    uint32_t vcd_lo, vcd_hi, vat_a, vat_b, vat_c;
    int valid;
    unsigned nsteps;
    Step steps[A_COUNT];
    unsigned in_size; /* bytes por vértice en el stream */
    int has_mtx;
    GxHostFormat host;
} Plan;

static Plan plans[8];

static unsigned comp_size(unsigned fmt) {
    switch (fmt) {
    case GX_U8: case GX_S8: return 1;
    case GX_U16: case GX_S16: return 2;
    default: return 4;
    }
}
static unsigned color_size(unsigned fmt) {
    switch (fmt) {
    case GX_RGB565: case GX_RGBA4: return 2;
    case GX_RGB888: case GX_RGBA6: return 3;
    default: return 4;
    }
}
static unsigned index_size(unsigned mode) { return mode == GX_INDEX8 ? 1 : mode == GX_INDEX16 ? 2 : 0; }

static void build(Plan* pl, unsigned vat) {
    uint32_t lo = gx.cp_vcd_lo, hi = gx.cp_vcd_hi;
    uint32_t a = gx.cp_vat_a[vat], b = gx.cp_vat_b[vat], c = gx.cp_vat_c[vat];
    memset(pl, 0, sizeof(*pl));
    pl->vcd_lo = lo; pl->vcd_hi = hi; pl->vat_a = a; pl->vat_b = b; pl->vat_c = c;
    pl->valid = 1;
    memset(pl->host.offset, 0xFF, sizeof(pl->host.offset));
    unsigned off = 0, in = 0;
    int byte_dequant = (a >> 30) & 1;

#define HOST(va, bytes, ncomp) do { pl->host.offset[va] = (uint8_t)off; pl->host.components[va] = (ncomp); off += (bytes); } while (0)

    /* índices de matriz: un byte directo cada uno */
    unsigned mtx_present = lo & 0x1FFu;
    for (unsigned i = 0; i < 9; i++) {
        if (mtx_present & (1u << i)) {
            Step* s = &pl->steps[pl->nsteps++];
            s->attr = (uint8_t)(A_PNMTX + i);
            s->mode = GX_DIRECT;
            in += 1;
            pl->has_mtx = 1;
        }
    }
    if (pl->has_mtx) {
        HOST(PN_VA_MTX, 4, 4);
        HOST(PN_VA_MTX2, 4, 4);
    }

    /* posición */
    unsigned mode = GX_BITS(lo, 9, 2);
    if (mode) {
        Step* s = &pl->steps[pl->nsteps++];
        s->attr = A_POS; s->mode = (uint8_t)mode; s->dst = PN_VA_POS;
        s->fmt = (uint8_t)GX_BITS(a, 1, 3);
        s->comps = GX_BITS(a, 0, 1) ? 3 : 2;
        unsigned shift = GX_BITS(a, 4, 5);
        int is8 = s->fmt == GX_U8 || s->fmt == GX_S8;
        s->scale = (s->fmt == GX_F32 || (is8 && !byte_dequant)) ? 1.0f : 1.0f / (float)(1u << shift);
        in += mode == GX_DIRECT ? s->comps * comp_size(s->fmt) : index_size(mode);
        HOST(PN_VA_POS, 12, 3);
    }
    /* normal (o normal + binormal + tangente) */
    mode = GX_BITS(lo, 11, 2);
    if (mode) {
        Step* s = &pl->steps[pl->nsteps++];
        s->attr = A_NRM; s->mode = (uint8_t)mode; s->dst = PN_VA_NRM;
        s->fmt = (uint8_t)GX_BITS(a, 10, 3);
        s->comps = GX_BITS(a, 9, 1) ? 9 : 3;
        s->nbt3 = s->comps == 9 && GX_BITS(a, 31, 1) && mode != GX_DIRECT;
        s->scale = s->fmt == GX_F32 ? 1.0f : comp_size(s->fmt) == 1 ? 1.0f / 64.0f : 1.0f / 16384.0f;
        if (mode == GX_DIRECT) in += s->comps * comp_size(s->fmt);
        else in += index_size(mode) * (s->nbt3 ? 3 : 1);
        HOST(PN_VA_NRM, 12, 3);
        if (s->comps == 9) { HOST(PN_VA_BIN, 12, 3); HOST(PN_VA_TAN, 12, 3); }
    }
    /* colores */
    for (unsigned k = 0; k < 2; k++) {
        mode = GX_BITS(lo, 13 + 2 * k, 2);
        if (!mode) continue;
        Step* s = &pl->steps[pl->nsteps++];
        s->attr = (uint8_t)(A_CLR0 + k); s->mode = (uint8_t)mode; s->dst = (uint8_t)(PN_VA_CLR0 + k);
        s->fmt = (uint8_t)GX_BITS(a, k ? 18 : 14, 3);
        in += mode == GX_DIRECT ? color_size(s->fmt) : index_size(mode);
        HOST(PN_VA_CLR0 + k, 4, 4);
    }
    /* coordenadas de textura: cnt/fmt/shift repartidos entre VAT A, B y C */
    const struct { uint32_t reg; unsigned cnt, fmt, shf; } tex[8] = {
        {a, 21, 22, 25}, {b, 0, 1, 4}, {b, 9, 10, 13}, {b, 18, 19, 22},
        {b, 27, 28, 0xFF}, {c, 5, 6, 9}, {c, 14, 15, 18}, {c, 23, 24, 27}};
    for (unsigned t = 0; t < 8; t++) {
        mode = GX_BITS(hi, 2 * t, 2);
        if (!mode) continue;
        Step* s = &pl->steps[pl->nsteps++];
        s->attr = (uint8_t)(A_TEX0 + t); s->mode = (uint8_t)mode; s->dst = (uint8_t)(PN_VA_TEX0 + t);
        s->fmt = (uint8_t)GX_BITS(tex[t].reg, tex[t].fmt, 3);
        s->comps = GX_BITS(tex[t].reg, tex[t].cnt, 1) ? 2 : 1;
        unsigned shift = t == 4 ? GX_BITS(c, 0, 5) : GX_BITS(tex[t].reg, tex[t].shf, 5);
        int is8 = s->fmt == GX_U8 || s->fmt == GX_S8;
        s->scale = (s->fmt == GX_F32 || (is8 && !byte_dequant)) ? 1.0f : 1.0f / (float)(1u << shift);
        in += mode == GX_DIRECT ? s->comps * comp_size(s->fmt) : index_size(mode);
        HOST(PN_VA_TEX0 + t, 8, 2);
    }
#undef HOST
    pl->in_size = in;
    pl->host.stride = (uint16_t)((off + 3u) & ~3u);
    pl->host.key = (lo & 0x1FFFFu) ^ (hi << 17) ^ ((a & 0x80002A01u) * 2654435761u); /* presencia/cuenta */
}

static Plan* plan(unsigned vat) {
    Plan* pl = &plans[vat & 7];
    if (!pl->valid || pl->vcd_lo != gx.cp_vcd_lo || pl->vcd_hi != gx.cp_vcd_hi || pl->vat_a != gx.cp_vat_a[vat] ||
        pl->vat_b != gx.cp_vat_b[vat] || pl->vat_c != gx.cp_vat_c[vat])
        build(pl, vat);
    return pl;
}

unsigned gx_vertex_size(unsigned vat) { return plan(vat)->in_size; }
const GxHostFormat* gx_host_format(unsigned vat) { return &plan(vat)->host; }

/* ---- lectura de componentes -------------------------------------------- */
static inline float read_comp(const uint8_t* p, unsigned fmt, float scale) {
    switch (fmt) {
    case GX_U8: return (float)p[0] * scale;
    case GX_S8: return (float)(int8_t)p[0] * scale;
    case GX_U16: return (float)(uint16_t)((p[0] << 8) | p[1]) * scale;
    case GX_S16: return (float)(int16_t)((p[0] << 8) | p[1]) * scale;
    default: {
        uint32_t v = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
        float f;
        memcpy(&f, &v, 4);
        return f;
    }
    }
}

static inline void read_color(const uint8_t* p, unsigned fmt, uint8_t* out) {
    switch (fmt) {
    case GX_RGB565: {
        unsigned v = (p[0] << 8) | p[1], r = v >> 11, g = (v >> 5) & 63, b = v & 31;
        out[0] = (uint8_t)((r << 3) | (r >> 2)); out[1] = (uint8_t)((g << 2) | (g >> 4));
        out[2] = (uint8_t)((b << 3) | (b >> 2)); out[3] = 255;
        break;
    }
    case GX_RGB888: case GX_RGB888X:
        out[0] = p[0]; out[1] = p[1]; out[2] = p[2]; out[3] = 255;
        break;
    case GX_RGBA4: {
        unsigned v = (p[0] << 8) | p[1];
        out[0] = (uint8_t)((v >> 12) * 17); out[1] = (uint8_t)(((v >> 8) & 15) * 17);
        out[2] = (uint8_t)(((v >> 4) & 15) * 17); out[3] = (uint8_t)((v & 15) * 17);
        break;
    }
    case GX_RGBA6: {
        uint32_t v = ((uint32_t)p[0] << 16) | (p[1] << 8) | p[2];
        for (int i = 0; i < 4; i++) {
            unsigned x = (v >> (18 - 6 * i)) & 63;
            out[i] = (uint8_t)((x << 2) | (x >> 4));
        }
        break;
    }
    default:
        memcpy(out, p, 4);
        break;
    }
}

static const uint8_t* indexed(unsigned attr_array, unsigned index) {
    return gx_guest_ptr(gx.cp_array_base[attr_array] + index * gx.cp_array_stride[attr_array]);
}

/* Caché por llamada de cada arreglo indexado (0.2.42): antes cada atributo de
 * cada vértice llamaba a gx_guest_ptr (función débil en otro archivo, con sus
 * comprobaciones de rango). Ahora se guarda la base en el host y hasta qué
 * desplazamiento ya se comprobó que la memoria es contigua; solo se vuelve a
 * preguntar al pasar de ese límite (en la práctica, unas pocas veces). */
typedef struct { const uint8_t* base; uint32_t addr, stride, ok_end; int state; } ArrCache; /* state 0 sin mirar, 1 vale, -1 no */
static inline const uint8_t* idx_ptr(ArrCache* c, unsigned array, unsigned index, unsigned need) {
    if (c->state == 0) {
        c->addr = gx.cp_array_base[array];
        c->stride = gx.cp_array_stride[array];
        c->base = gx_guest_ptr(c->addr);
        c->ok_end = 0;
        c->state = c->base ? 1 : -1;
    }
    if (c->state < 0) return indexed(array, index);
    uint32_t off = index * c->stride, end = off + need;
    if (end > c->ok_end) {
        /* comprobar el último byte: tiene que estar justo donde la base dice */
        const uint8_t* last = gx_guest_ptr(c->addr + end - 1u);
        if (last != c->base + end - 1u) return indexed(array, index);
        c->ok_end = end;
    }
    return c->base + off;
}

size_t gx_decode_vertices(unsigned vat, const uint8_t* src, unsigned count, uint8_t* dst) {
    Plan* pl = plan(vat);
    const unsigned stride = pl->host.stride;
    const uint8_t* s0 = src;
    /* índices de matriz por defecto (MATINDEX) para los que no vengan */
    uint8_t def[9];
    def[0] = (uint8_t)GX_BITS(gx.cp_matindex_a, 0, 6);
    for (unsigned t = 0; t < 4; t++) def[1 + t] = (uint8_t)GX_BITS(gx.cp_matindex_a, 6 + 6 * t, 6);
    for (unsigned t = 0; t < 4; t++) def[5 + t] = (uint8_t)GX_BITS(gx.cp_matindex_b, 6 * t, 6);

    ArrCache ac[12];
    memset(ac, 0, sizeof ac);
    for (unsigned v = 0; v < count; v++, dst += stride) {
        if (pl->has_mtx) memcpy(dst + pl->host.offset[PN_VA_MTX], def, 4), memcpy(dst + pl->host.offset[PN_VA_MTX2], def + 4, 4);
        for (unsigned k = 0; k < pl->nsteps; k++) {
            const Step* s = &pl->steps[k];
            if (s->attr < A_POS) { /* índice de matriz */
                unsigned slot = s->attr - A_PNMTX; /* 0 = posición, 1..8 = tex0..7 */
                uint8_t value = src[0] & 63;
                src += 1;
                if (slot < 4) dst[pl->host.offset[PN_VA_MTX] + slot] = value;
                else if (slot < 8) dst[pl->host.offset[PN_VA_MTX2] + slot - 4] = value;
                continue;
            }
            const uint8_t* p;
            unsigned array = s->attr == A_POS ? 0 : s->attr == A_NRM ? 1 : s->attr <= A_CLR1 ? 2u + (s->attr - A_CLR0) : 4u + (s->attr - A_TEX0);
            unsigned idx = 0;
            if (s->mode == GX_DIRECT) {
                p = src;
            } else {
                idx = s->mode == GX_INDEX8 ? src[0] : (unsigned)((src[0] << 8) | src[1]);
                src += index_size(s->mode);
                {
                    unsigned need = (s->attr == A_CLR0 || s->attr == A_CLR1) ? color_size(s->fmt) : s->comps * comp_size(s->fmt);
                    if (s->nbt3) need = 3u * comp_size(s->fmt);
                    p = idx_ptr(&ac[array], array, idx, need);
                }
                if (!p) continue;
            }
            uint8_t* o = dst + pl->host.offset[s->dst];
            if (s->attr == A_CLR0 || s->attr == A_CLR1) {
                read_color(p, s->fmt, o);
                if (s->mode == GX_DIRECT) src += color_size(s->fmt);
                continue;
            }
            const unsigned cs = comp_size(s->fmt);
            float f[9] = {0};
            if (s->nbt3) {
                /* tres índices: N, B, T cada uno de su propia entrada */
                for (unsigned part = 0; part < 3; part++) {
                    const uint8_t* q = part == 0 ? p : NULL;
                    if (part) {
                        unsigned j = s->mode == GX_INDEX8 ? src[0] : (unsigned)((src[0] << 8) | src[1]);
                        src += index_size(s->mode);
                        q = idx_ptr(&ac[1], 1, j, 9u * cs);
                        if (!q) continue;
                        q += 3 * cs * part;
                    }
                    for (unsigned c = 0; c < 3; c++) f[3 * part + c] = read_comp(q + c * cs, s->fmt, s->scale);
                }
            } else {
                /* el formato no cambia dentro del bucle: un switch por atributo, no por componente */
                const unsigned n = s->comps;
                const float sc = s->scale;
                switch (s->fmt) {
                case GX_U8: for (unsigned c = 0; c < n; c++) f[c] = (float)p[c] * sc; break;
                case GX_S8: for (unsigned c = 0; c < n; c++) f[c] = (float)(int8_t)p[c] * sc; break;
                case GX_U16: for (unsigned c = 0; c < n; c++) f[c] = (float)(uint16_t)((p[2 * c] << 8) | p[2 * c + 1]) * sc; break;
                case GX_S16: for (unsigned c = 0; c < n; c++) f[c] = (float)(int16_t)((p[2 * c] << 8) | p[2 * c + 1]) * sc; break;
                default:
                    for (unsigned c = 0; c < n; c++) {
                        uint32_t w;
                        memcpy(&w, p + 4 * c, 4);
                        w = __builtin_bswap32(w);
                        memcpy(&f[c], &w, 4);
                    }
                    break;
                }
                if (s->mode == GX_DIRECT) src += n * cs;
            }
            if (s->attr == A_NRM) {
                memcpy(o, f, 12);
                if (s->comps == 9) {
                    memcpy(dst + pl->host.offset[PN_VA_BIN], f + 3, 12);
                    memcpy(dst + pl->host.offset[PN_VA_TAN], f + 6, 12);
                }
            } else if (s->attr == A_POS) {
                memcpy(o, f, 12); /* z = 0 si solo hay XY */
            } else {
                memcpy(o, f, 8); /* t = 0 si solo hay S */
            }
        }
    }
    return (size_t)(src - s0);
}
