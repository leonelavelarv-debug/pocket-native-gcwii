/* Pruebas de GX sin GPU: FIFO, vértices, texturas y generación de shaders.
 * Los shaders se escriben a un directorio para validarlos con glslang
 * (tests/run_tests.sh). Pocket Native GC/Wii — GPL-3.0-or-later. */
#include "gx.h"
#include "gx_shader.h"
#include "gx_tex.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FALLA %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint8_t ram[1 << 20]; /* "RAM del invitado" para arrays y listas */
const uint8_t* gx_guest_ptr(uint32_t a) { a &= 0x3FFFFFFFu; return a < sizeof(ram) ? ram + a : NULL; }

static GxDraw last;
static float last_pos[16][3];
static uint8_t last_col[16][4];
static int draws, copies, syncs;
static void on_draw(const GxDraw* d) {
    last = *d;
    draws++;
    for (unsigned i = 0; i < d->count && i < 16; i++) {
        memcpy(last_pos[i], d->vertices + i * d->fmt->stride + d->fmt->offset[PN_VA_POS], 12);
        if (d->fmt->offset[PN_VA_CLR0] != 0xFF) memcpy(last_col[i], d->vertices + i * d->fmt->stride + d->fmt->offset[PN_VA_CLR0], 4);
    }
}
static void on_copy(void) { copies++; }
static void on_sync(void) { syncs++; }

/* ---- constructor de comandos big-endian ---- */
static uint8_t cmd[4096];
static size_t n;
static void b8(unsigned v) { cmd[n++] = (uint8_t)v; }
static void b16(unsigned v) { b8(v >> 8); b8(v); }
static void b32(uint32_t v) { b16(v >> 16); b16(v & 0xFFFF); }
static void bf(float f) { uint32_t v; memcpy(&v, &f, 4); b32(v); }
static void cp(unsigned reg, uint32_t v) { b8(0x08); b8(reg); b32(v); }
static void bp(uint32_t v) { b8(0x61); b32(v); }

static void test_fifo_and_vertices(void) {
    GxBackend be = {.draw = on_draw, .efb_copy = on_copy, .sync_point = on_sync};
    gx_init(&be);
    n = 0;
    /* VCD: posición directa, color0 directo; VAT0: pos XYZ F32, clr0 RGBA8 */
    cp(0x50, (1u << 9) | (1u << 13));
    cp(0x60, 0);
    cp(0x70, (1u << 0) | (GX_F32 << 1) | (1u << 13) | (GX_RGBA8 << 14));
    /* XF: matriz de proyección (7 palabras desde 0x1020) */
    b8(0x10); b32((6u << 16) | 0x1020); for (int i = 0; i < 6; i++) bf((float)i); b32(1);
    bp(0x45000002); /* draw done */
    /* triángulo */
    b8(GX_TRIANGLES | 0); b16(3);
    for (int v = 0; v < 3; v++) { bf((float)v); bf(2.0f * v); bf(-1.0f); b32(0x11223344u + (uint32_t)v); }
    bp(0x52000000); /* copia de EFB */

    /* se entrega partido en dos trozos arbitrarios: debe dar lo mismo */
    size_t cut = 37;
    gx_fifo_feed(cmd, cut);
    CHECK(draws == 0);
    gx_fifo_feed(cmd + cut, n - cut);
    CHECK(draws == 1 && copies == 1 && syncs == 1);
    CHECK(last.count == 3 && last.primitive == GX_TRIANGLES);
    CHECK(last_pos[2][0] == 2.0f && last_pos[2][1] == 4.0f && last_pos[2][2] == -1.0f);
    CHECK(last_col[1][0] == 0x11 && last_col[1][3] == 0x45);
    float proj3;
    memcpy(&proj3, &gx.xf_regs[0x23], 4);
    CHECK(proj3 == 3.0f && gx.xf_regs[0x26] == 1);
    CHECK(gx_vertex_size(0) == 16);

    /* indexado: posición S16 INDEX16 con escala 2^-4, color RGB565 INDEX8 */
    n = 0;
    cp(0x50, (GX_INDEX16 << 9) | (GX_INDEX8 << 13));
    cp(0x71, (1u << 0) | (GX_S16 << 1) | (4u << 4) | (0u << 13) | (GX_RGB565 << 14));
    cp(0xA0, 0x1000); cp(0xB0, 6);  /* array de posiciones */
    cp(0xA2, 0x2000); cp(0xB2, 2);  /* array de colores */
    /* posición 5 = (16, -32, 48) en S16 -> (1, -2, 3) */
    int16_t pos[3] = {16, -32, 48};
    for (int i = 0; i < 3; i++) { ram[0x1000 + 5 * 6 + 2 * i] = (uint8_t)(pos[i] >> 8); ram[0x1000 + 5 * 6 + 2 * i + 1] = (uint8_t)pos[i]; }
    ram[0x2000 + 2 * 7] = 0xF8; ram[0x2000 + 2 * 7 + 1] = 0x00; /* rojo puro 565 */
    b8(GX_POINTS | 1); b16(1); b16(5); b8(7);
    gx_fifo_feed(cmd, n);
    CHECK(draws == 2);
    CHECK(last_pos[0][0] == 1.0f && last_pos[0][1] == -2.0f && last_pos[0][2] == 3.0f);
    CHECK(last_col[0][0] == 255 && last_col[0][1] == 0 && last_col[0][3] == 255);

    /* caché de arreglos (0.2.42): varios vértices del mismo arreglo, y uno que se sale de la RAM */
    n = 0;
    { int16_t p2[3] = {32, 64, -16};
      for (int i = 0; i < 3; i++) { ram[0x1000 + 9 * 6 + 2 * i] = (uint8_t)(p2[i] >> 8); ram[0x1000 + 9 * 6 + 2 * i + 1] = (uint8_t)p2[i]; } }
    b8(GX_POINTS | 1); b16(3); b16(5); b8(7); b16(9); b8(7); b16(5); b8(7);
    gx_fifo_feed(cmd, n);
    CHECK(last_pos[0][0] == 1.0f && last_pos[0][2] == 3.0f);
    CHECK(last_pos[1][0] == 2.0f && last_pos[1][1] == 4.0f && last_pos[1][2] == -1.0f);
    CHECK(last_pos[2][1] == -2.0f);
    cp(0xA0, (uint32_t)sizeof(ram) - 40); /* el índice 9 cae fuera: sin lectura, sin caída */
    n = 0;
    b8(GX_POINTS | 1); b16(2); b16(1); b8(7); b16(9); b8(7);
    gx_fifo_feed(cmd, n);
    cp(0xA0, 0x1000);

    /* lista de pantalla en RAM: un BP de máscara + escritura enmascarada */
    gx.bp[0xC0] = 0xABCDEF;
    uint8_t* dl = ram + 0x3000;
    dl[0] = 0x61; dl[1] = 0xFE; dl[2] = 0x00; dl[3] = 0x00; dl[4] = 0xFF; /* máscara 0x0000FF */
    dl[5] = 0x61; dl[6] = 0xC0; dl[7] = 0x12; dl[8] = 0x34; dl[9] = 0x56;
    n = 0;
    b8(0x40); b32(0x80003000u); b32(10);
    gx_fifo_feed(cmd, n);
    CHECK(gx.bp[0xC0] == 0xABCD56);
}

/* ---- texturas ---- */
static void test_textures(void) {
    /* RGB565 4x4: bloque único, píxel (1,2) */
    uint8_t src[64] = {0};
    src[(2 * 4 + 1) * 2] = 0x07; src[(2 * 4 + 1) * 2 + 1] = 0xE0; /* verde */
    uint16_t out16[16];
    CHECK(gx_tex_decode(src, GX_TF_RGB565, 4, 4, NULL, 0, out16) == PN_TEX_RGB565);
    CHECK(out16[2 * 4 + 1] == 0x07E0);
    /* I8 de 16x4: dos bloques de 8x4 */
    uint8_t i8[64];
    for (int i = 0; i < 64; i++) i8[i] = (uint8_t)i;
    uint16_t la8[64];
    gx_tex_decode(i8, GX_TF_I8, 16, 4, NULL, 0, la8);
    CHECK((la8[0 * 16 + 9] & 0xFF) == 32 + 1); /* bloque 2, fila 0, x=1 */
    CHECK((la8[3 * 16 + 7] & 0xFF) == 31 && (la8[3 * 16 + 7] >> 8) == 31);
    /* RGBA8: AR luego GB */
    uint8_t r8[64] = {0};
    r8[2 * 5] = 0x80; r8[2 * 5 + 1] = 0x10; r8[32 + 2 * 5] = 0x20; r8[32 + 2 * 5 + 1] = 0x30;
    uint32_t o32[16];
    gx_tex_decode(r8, GX_TF_RGBA8, 4, 4, NULL, 0, o32);
    CHECK(o32[5] == 0x80302010u);
    /* RGB5A3 con alfa (bit 15 a 0): 0x7F00 -> a=7, r=15 */
    uint8_t a3[32] = {0x7F, 0x00};
    gx_tex_decode(a3, GX_TF_RGB5A3, 4, 4, NULL, 0, o32);
    CHECK(o32[0] == 0xFF0000FFu);
    /* C8 con paleta RGB5A3 */
    uint8_t c8[32] = {3};
    uint8_t tlut[8] = {0, 0, 0, 0, 0, 0, 0xFC, 0x00}; /* entrada 3: rojo opaco */
    CHECK(gx_tex_decode(c8, GX_TF_C8, 8, 4, tlut, GX_TL_RGB5A3, o32) == PN_TEX_RGBA8);
    CHECK(o32[0] == 0xFF0000FFu);
    /* CMPR: un bloque 8x8, sub-bloque 0 de un color, índices 0 */
    uint8_t cm[32] = {0xF8, 0x00, 0x00, 0x1F, 0, 0, 0, 0};
    uint32_t big[64];
    gx_tex_decode(cm, GX_TF_CMPR, 8, 8, NULL, 0, big);
    CHECK(big[0] == 0xFF0000FFu && big[3 * 8 + 3] == 0xFF0000FFu);
    /* textura no múltiplo del bloque: 6x3 en I4 */
    CHECK(gx_tex_guest_size(GX_TF_I4, 6, 3) == 32);
    CHECK(gx_tex_guest_size(GX_TF_RGBA8, 5, 5) == 4 * 64);
    /* hash estable y sensible */
    CHECK(gx_hash64(big, sizeof big, 1) == gx_hash64(big, sizeof big, 1));
    big[17] ^= 1;
    uint64_t h1 = gx_hash64(big, sizeof big, 1);
    big[17] ^= 1;
    CHECK(h1 != gx_hash64(big, sizeof big, 1));
}

/* ---- shaders: muchas configuraciones al azar ---- */
static uint32_t rs = 0xC0FFEE;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }

static void test_shaders(const char* dir, int count) {
    static char vs[1 << 16], fs[1 << 16];
    for (int i = 0; i < count; i++) {
        GxState* s = &gx;
        memset(s->bp, 0, sizeof s->bp);
        memset(s->xf_regs, 0, sizeof s->xf_regs);
        unsigned stages = 1 + rnd() % 16, texgens = rnd() % 9, chans = rnd() % 3;
        s->bp[0x00] = texgens | (chans << 4) | ((stages - 1) << 10);
        for (unsigned st = 0; st < 16; st++) {
            s->bp[0xC0 + 2 * st] = rnd() & 0xFFFFFF;
            s->bp[0xC1 + 2 * st] = rnd() & 0xFFFFFF;
        }
        for (unsigned r = 0; r < 8; r++) s->bp[0x28 + r] = rnd() & 0xFFFFFF;
        for (unsigned r = 0; r < 8; r++) s->bp[0xF6 + r] = rnd() & 0xFFFFFF;
        s->bp[0xF3] = rnd() & 0xFFFFFF;
        s->bp[0xF1] = rnd() & 0xFFFFFF;
        for (unsigned c = 0; c < 4; c++) s->xf_regs[0x0E + c] = rnd();
        s->xf_regs[0x12] = rnd() & 1;
        for (unsigned t = 0; t < 8; t++) { s->xf_regs[0x40 + t] = rnd(); s->xf_regs[0x50 + t] = rnd(); }
        GxHostFormat fmt;
        memset(fmt.offset, 0xFF, sizeof fmt.offset);
        for (unsigned a = 0; a < PN_VA_COUNT; a++)
            if (a == PN_VA_POS || (rnd() & 1)) fmt.offset[a] = 0;
        if (fmt.offset[PN_VA_MTX] == 0) fmt.offset[PN_VA_MTX2] = 0;
        PnShaderKey k;
        pn_shader_key_from_state(s, &fmt, &k);
        size_t lv = pn_shader_vertex(&k, vs, sizeof vs), lf = pn_shader_fragment(&k, fs, sizeof fs);
        CHECK(lv > 0 && lf > 0);
        if (dir) {
            char path[512];
            snprintf(path, sizeof path, "%s/s%04d.vert", dir, i);
            FILE* f = fopen(path, "w"); if (f) { fwrite(vs, 1, lv, f); fclose(f); }
            snprintf(path, sizeof path, "%s/s%04d.frag", dir, i);
            f = fopen(path, "w"); if (f) { fwrite(fs, 1, lf, f); fclose(f); }
        }
    }
    /* la misma configuración da la misma clave */
    PnShaderKey a, b;
    GxHostFormat fmt;
    memset(fmt.offset, 0xFF, sizeof fmt.offset);
    fmt.offset[PN_VA_POS] = 0;
    pn_shader_key_from_state(&gx, &fmt, &a);
    pn_shader_key_from_state(&gx, &fmt, &b);
    CHECK(pn_shader_key_hash(&a) == pn_shader_key_hash(&b));
}

int main(int argc, char** argv) {
    test_fifo_and_vertices();
    test_textures();
    test_shaders(argc > 1 ? argv[1] : NULL, argc > 2 ? atoi(argv[2]) : 300);
    if (failures) { fprintf(stderr, "%d fallas\n", failures); return 1; }
    puts("gx: fifo, vértices, texturas y shaders OK");
    return 0;
}
