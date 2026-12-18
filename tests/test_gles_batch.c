/* Regresiones de GX sobre GLES real (Mesa llvmpipe en PC, sin pantalla):
 *  - un lote pendiente conserva SU formato aunque el plan del VAT cambie
 *    (auditoría: 12 bytes por vértice enviados con paso 16);
 *  - las copias del EFB respetan el presupuesto común de texturas.
 * Pocket Native GC/Wii — GPL-3.0-or-later. */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gx/gx.h"
#include "gx/gx_gles.h"
#include "pn_mem.h"

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FALLA %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

const uint8_t* gx_guest_ptr(uint32_t a) {
    a &= 0x3FFFFFFFu;
    return a < PN_MEM1_SIZE ? pn_host(a) : NULL;
}

static int egl_context(void) {
    setenv("EGL_PLATFORM", "surfaceless", 0);
    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL)) return -1;
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE};
    EGLConfig conf;
    EGLint n = 0;
    if (!eglChooseConfig(dpy, ca, &conf, 1, &n) || n < 1) return -1;
    const EGLint sa[] = {EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE};
    EGLSurface surf = eglCreatePbufferSurface(dpy, conf, sa);
    const EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLContext ctx = eglCreateContext(dpy, conf, EGL_NO_CONTEXT, xa);
    if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, surf, surf, ctx)) return -1;
    return 0;
}

static GLint attrib_stride(unsigned a) {
    GLint v = -1;
    glGetVertexAttribiv(a, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &v);
    return v;
}

static void bp(uint32_t v) { gx_load_bp(v); }

int main(void) {
    if (egl_context()) { puts("gles_batch: sin EGL/GLES 3 por software, se omite"); return 77; }
    if (pn_mem_init(PN_CONSOLE_GAMECUBE)) return 2;
    PnGlesConfig cfg = {.screen_w = 64, .screen_h = 64, .efb_scale = 0.5f, .texture_cache_mb = 8};
    if (gx_gles_init(&cfg)) return 2;
    const GxBackend* be = gx_gles_backend();
    gx_init(be);

    /* ---- 1) formato del lote ---- */
    GxHostFormat plan; /* hace de plan del VAT 0: se reconstruye en el mismo sitio */
    memset(&plan, 0, sizeof plan);
    memset(plan.offset, 0xFF, sizeof plan.offset);
    plan.offset[PN_VA_POS] = 0; plan.components[PN_VA_POS] = 3;
    plan.stride = 12; plan.key = 1;
    float tri12[9] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    GxDraw d = {.primitive = GX_TRIANGLES, .vat = 0, .count = 3, .fmt = &plan, .vertices = (const uint8_t*)tri12};
    be->draw(&d);
    be->draw(&d); /* se une al mismo lote */
    CHECK(pn_gpu_stats.batches == 0);
    /* el juego cambia el VCD: posición + color, mismo VAT */
    plan.offset[PN_VA_CLR0] = 12; plan.components[PN_VA_CLR0] = 4;
    plan.stride = 16; plan.key = 2;
    uint8_t tri16[48];
    memset(tri16, 0x7F, sizeof tri16);
    d.vertices = tri16;
    be->draw(&d); /* no se une: se envía el lote anterior */
    CHECK(pn_gpu_stats.batches == 1);
    CHECK(attrib_stride(PN_VA_POS) == 12);  /* antes: 16 */
    GLint en = 1;
    glGetVertexAttribiv(PN_VA_CLR0, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &en);
    CHECK(en == 0);                         /* el lote de 12 bytes no tiene color */
    be->sync_point();
    CHECK(pn_gpu_stats.batches == 2);
    CHECK(attrib_stride(PN_VA_POS) == 16);
    /* y de vuelta a 12 */
    plan.offset[PN_VA_CLR0] = 0xFF; plan.components[PN_VA_CLR0] = 0;
    plan.stride = 12; plan.key = 1;
    d.vertices = (const uint8_t*)tri12;
    be->draw(&d);
    be->sync_point();
    CHECK(attrib_stride(PN_VA_POS) == 12);
    CHECK(glGetError() == GL_NO_ERROR);

    /* ---- 2) presupuesto con copias del EFB ---- */
    /* copia de 640x528 a escala 0.5: 320x264x4 = ~330 KiB cada una; 340 destinos */
    bp(0x49000000u);                                  /* origen 0,0 */
    bp(0x4A000000u | (527u << 10) | 639u);           /* 640x528 */
    size_t peak = 0;
    for (unsigned i = 0; i < 340; i++) {
        bp(0x4B000000u | ((0x00400000u + i * 0x2000u) >> 5)); /* destinos distintos (y solapados) */
        bp(0x52000000u);                              /* a textura, sin borrar */
        if (pn_gpu_stats.texture_bytes > peak) peak = pn_gpu_stats.texture_bytes;
        gx.frame++;                                   /* un cuadro por copia */
    }
    size_t limit = 8u << 20, hard = limit + limit / 2, one = 320u * 264u * 4u;
    printf("copias EFB: pico %.2f MiB (presupuesto 8, tope duro 12), expulsadas %u\n", (double)peak / 1048576.0,
           pn_gpu_stats.efb_copies_dropped);
    CHECK(peak <= hard + one);
    CHECK(pn_gpu_stats.efb_copy_bytes <= pn_gpu_stats.texture_bytes);

    /* una copia cuya RAM de destino reescribe la CPU deja de usarse */
    unsigned before = pn_gpu_stats.efb_copies_overwritten;
    bp(0x4B000000u | (0x00100000u >> 5));
    bp(0x52000000u);
    gx.frame++;
    bp(0x28000040u);                                  /* etapa 0 usa el mapa 0 */
    bp(0x88000000u | (4u << 20) | (7u << 10) | 7u);   /* 8x8 RGB565 */
    bp(0x94000000u | (0x00100000u >> 5));             /* en la dirección de la copia */
    plan.stride = 12; plan.key = 1;
    be->draw(&d);                                     /* RAM intacta: se usa la copia */
    be->sync_point();
    CHECK(pn_gpu_stats.efb_copies_overwritten == before);
    gx.frame++;
    memset(pn_host(0x00100000u), 0x5A, 4096);        /* la CPU carga otra textura ahí */
    gx.dirty |= GX_DIRTY_TEXTURES;
    be->draw(&d);
    be->sync_point();
    CHECK(pn_gpu_stats.efb_copies_overwritten == before + 1);
    CHECK(glGetError() == GL_NO_ERROR);

    gx_gles_shutdown();
    pn_mem_shutdown();
    if (failures) return 1;
    puts("gles_batch: formato por lote y presupuesto de copias EFB OK");
    return 0;
}
