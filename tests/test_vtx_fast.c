/* Lectura de vértices por columnas (0.2.45) contra la de siempre: miles de
 * formatos VCD/VAT al azar, datos directos e indexados, deben dar los mismos
 * bytes. Mide también las dos en este PC. Pocket Native GC/Wii — GPL-3.0+. */
#include "gx.h"
#include "gx_shader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FALLA %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint8_t ram[1 << 20];
const uint8_t* gx_guest_ptr(uint32_t a) { a &= 0x3FFFFFFFu; return a < sizeof(ram) ? ram + a : NULL; }

static uint32_t rng = 12345u;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

static uint8_t in[64 * 1024], out_a[256 * 1024], out_b[256 * 1024];

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

int main(void) {
    gx_init(NULL);
    for (size_t i = 0; i < sizeof ram; i++) ram[i] = (uint8_t)rnd();
    unsigned tested = 0, with_nbt3 = 0;
    for (int iter = 0; iter < 20000; iter++) {
        /* formato al azar; la mitad de las veces sin NBT de tres índices */
        uint32_t lo = rnd() & 0x1FFFFu, hi = rnd() & 0xFFFFu;
        if (!((lo >> 9) & 3)) lo |= 1u << 9; /* con posición */
        uint32_t a = rnd(), b = rnd(), c = rnd();
        if (iter & 1) a &= ~(1u << 31);
        gx.cp_vcd_lo = lo; gx.cp_vcd_hi = hi;
        gx.cp_vat_a[0] = a; gx.cp_vat_b[0] = b; gx.cp_vat_c[0] = c;
        gx.cp_matindex_a = rnd(); gx.cp_matindex_b = rnd();
        for (unsigned k = 0; k < 12; k++) {
            gx.cp_array_base[k] = 0x80000000u | ((rnd() % 0x40000u) & ~3u);
            gx.cp_array_stride[k] = 1u + rnd() % 64u;
        }
        unsigned size = gx_vertex_size(0);
        unsigned count = 1u + rnd() % 40u;
        if (size * count > sizeof in) continue;
        /* índices pequeños: siempre dentro de la "RAM" (alguno fuera de vez en cuando) */
        for (unsigned i = 0; i < size * count; i++) in[i] = (uint8_t)(rnd() % (iter % 7 == 0 ? 256u : 40u));
        if (iter % 5 == 0) for (unsigned i = 0; i < size * count; i++) in[i] = (uint8_t)rnd();
        const GxHostFormat* f = gx_host_format(0);
        size_t bytes = (size_t)f->stride * count;
        memset(out_a, 0xCD, bytes + 64);
        memset(out_b, 0xCD, bytes + 64);
        size_t ua = gx_decode_vertices_slow(0, in, count, out_a);
        size_t ub = gx_decode_vertices(0, in, count, out_b);
        if (ua != ub || memcmp(out_a, out_b, bytes + 64) != 0) {
            failures++;
            if (failures < 5) {
                size_t k = 0;
                while (k < bytes + 64 && out_a[k] == out_b[k]) k++;
                fprintf(stderr, "FALLA formato %05X/%04X VAT %08X %08X %08X x%u: usados %zu/%zu, byte %zu de %u por vértice\n",
                        lo, hi, a, b, c, count, ua, ub, k % f->stride, f->stride);
            }
        }
        tested++;
        with_nbt3 += (a >> 31) && ((lo >> 11) & 3) > 1 && ((a >> 9) & 1);
    }
    printf("vtx: %u formatos comparados (%u con NBT de tres índices)\n", tested, with_nbt3);

    /* medición: posición S16 indexada + normal S8 indexada + color RGBA8 indexado + UV S16 indexada */
    gx.cp_vcd_lo = (3u << 9) | (3u << 11) | (3u << 13);
    gx.cp_vcd_hi = 3u;
    gx.cp_vat_a[0] = 1u | (3u << 1) | (8u << 4) | (1u << 10) | (5u << 14) | (1u << 21) | (3u << 22) | (10u << 25);
    gx.cp_vat_b[0] = 0; gx.cp_vat_c[0] = 0;
    for (unsigned k = 0; k < 12; k++) { gx.cp_array_base[k] = 0x10000u * (k + 1); gx.cp_array_stride[k] = 6 + 2 * k; }
    unsigned size = gx_vertex_size(0), count = 12;
    for (unsigned i = 0; i < size * count; i++) in[i] = (uint8_t)(rnd() % 100u);
    double t0 = now();
    for (int r = 0; r < 200000; r++) gx_decode_vertices_slow(0, in, count, out_a);
    double t1 = now();
    for (int r = 0; r < 200000; r++) gx_decode_vertices(0, in, count, out_b);
    double t2 = now();
    printf("vtx: 12 vértices indexados: antes %.0f ns, ahora %.0f ns por dibujo (este PC)\n", (t1 - t0) / 200000 * 1e9,
           (t2 - t1) / 200000 * 1e9);
    CHECK(memcmp(out_a, out_b, (size_t)gx_host_format(0)->stride * count) == 0);
    if (failures) return 1;
    puts("vtx: lectura por columnas igual a la de siempre OK");
    return 0;
}
