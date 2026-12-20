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
#include "gx/gx_shader.h"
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
    if (system("rm -rf /tmp/pn_test_shaders && mkdir -p /tmp/pn_test_shaders") != 0) return 2;
    PnGlesConfig cfg = {.screen_w = 64, .screen_h = 64, .efb_scale = 0.5f, .texture_cache_mb = 8,
                        .shader_cache_dir = "/tmp/pn_test_shaders",
                        .get_proc = (void* (*)(const char*))eglGetProcAddress};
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

    /* ---- 3) borrar tras copiar: solo el rectángulo y con las máscaras del PE ---- */
    {
        GLint efb = 0;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &efb);
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)efb);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(1, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);                 /* todo rojo */
        bp(0x43000000u);                              /* RGB8_Z24 */
        bp(0x41000018u);                              /* color y alfa habilitados */
        bp(0x40000010u);                              /* z: escribir */
        bp(0x4F00FF00u); bp(0x5000FF00u);             /* borrar a verde */
        bp(0x49000000u); bp(0x4A000000u | (31u << 10) | 31u); /* 32x32 desde el origen */
        bp(0x4B000000u | (0x00200000u >> 5));
        bp(0x52000800u);                              /* a textura y borrar */
        uint8_t px[4];
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)efb);
        glReadPixels(2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        CHECK(px[0] == 0 && px[1] == 255);            /* dentro: verde */
        glReadPixels(60, 60, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        CHECK(px[0] == 255 && px[1] == 0);            /* fuera: sigue rojo (antes: verde) */
        bp(0x41000010u);                              /* sin permiso de color */
        bp(0x4F00FF00u); bp(0x500000FFu);             /* azul */
        bp(0x52000800u);
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)efb);
        glReadPixels(2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        CHECK(px[1] == 255 && px[2] == 0);            /* sigue verde (antes: azul) */
        bp(0x41000018u);
        CHECK(glGetError() == GL_NO_ERROR);
    }

    /* ---- 3b) 0.2.46: copias con formato, de profundidad, reinterpretar y lógica ---- */
    {
        GLint efb = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &efb);
        GLuint rd;
        glGenFramebuffers(1, &rd);
        uint8_t px[4];
#define READ_COPY(addr)                                                                               \
        do {                                                                                          \
            GLuint t_ = gx_gles_debug_copy_texture(addr);                                             \
            CHECK(t_ != 0);                                                                           \
            glBindFramebuffer(GL_FRAMEBUFFER, rd);                                                    \
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t_, 0);       \
            glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);                                  \
            glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)efb);                                           \
        } while (0)
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)efb);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDepthMask(GL_TRUE);
        glClearColor(0x20 / 255.f, 0x80 / 255.f, 0xF0 / 255.f, 0x40 / 255.f);
        glClearDepthf(0.5f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        bp(0x43000000u);                                   /* RGB8_Z24 */
        bp(0x49000000u); bp(0x4A000000u | (7u << 10) | 7u); /* 8x8 */
        /* GB8 (tp 9): se lee como IA8 = (G, G, G, B) */
        bp(0x4B000000u | (0x00400000u >> 5));
        bp(0x52000000u | (9u << 3));
        READ_COPY(0x00400000u);
        CHECK(px[0] == 0x80 && px[1] == 0x80 && px[2] == 0x80 && px[3] == 0xF0);
        /* R8 con intensidad (tp 1, bits 15 y 16): Y = 112 */
        bp(0x4B000000u | (0x00410000u >> 5));
        bp(0x52000000u | (1u << 3) | (1u << 15) | (1u << 16));
        READ_COPY(0x00410000u);
        CHECK(px[0] == 112 && px[3] == 112);
        /* RGBA8 sin alfa en el EFB: alfa 255 (blit de siempre) */
        bp(0x4B000000u | (0x00420000u >> 5));
        bp(0x52000000u | (12u << 3));
        READ_COPY(0x00420000u);
        CHECK(px[0] == 0x20 && px[1] == 0x80 && px[2] == 0xF0 && px[3] == 255);
        /* profundidad (Z24): 0.5 -> 0x800000; RGBA8 = (80, 00, 00, FF); G8 (tp 3) = 0 */
        bp(0x43000003u);
        bp(0x4B000000u | (0x00430000u >> 5));
        bp(0x52000000u | (12u << 3));
        READ_COPY(0x00430000u);
        CHECK(px[0] == 0x80 && px[1] == 0 && px[2] == 0 && px[3] == 255);
        bp(0x4B000000u | (0x00440000u >> 5));
        bp(0x52000000u | (3u << 3));
        READ_COPY(0x00440000u);
        CHECK(px[0] == 0 && px[3] == 0);
        CHECK(pn_gpu_stats.efb_depth_copies == 2);
        /* reinterpretar: 0x2080F0 en RGB8 -> RGBA6 (8, 8, 3, 48) = (32, 32, 12, 195) y vuelta exacta */
        bp(0x43000000u);
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)efb);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(0x20 / 255.f, 0x80 / 255.f, 0xF0 / 255.f, 0x40 / 255.f);
        glClear(GL_COLOR_BUFFER_BIT);
        unsigned ri = pn_gpu_stats.efb_reinterprets;
        bp(0x43000001u);
        CHECK(pn_gpu_stats.efb_reinterprets == ri + 1);
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)efb);
        glReadPixels(3, 3, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        CHECK(px[0] == 32 && px[1] == 32 && px[2] == 12 && px[3] == 195);
        bp(0x43000000u);
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)efb);
        glReadPixels(3, 3, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        if (!(px[0] == 0x20 && px[1] == 0x80 && px[2] == 0xF0 && px[3] == 255)) fprintf(stderr, "vuelta: %02X %02X %02X %02X\n", px[0], px[1], px[2], px[3]);
        CHECK(px[0] == 0x20 && px[1] == 0x80 && px[2] == 0xF0 && px[3] == 255);
        CHECK(glGetError() == GL_NO_ERROR);
        glDeleteFramebuffers(1, &rd);
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)efb);
        /* shaders con operación lógica (OR) y textura Z: compilan y enlazan en cada modo */
        {
            uint32_t keep41 = gx.bp[0x41], keepF5 = gx.bp[0xF5];
            gx.bp[0x41] = (1u << 1) | (1u << 3) | (7u << 12);
            gx.bp[0xF5] = 2u | (2u << 2);
            static char vs[1 << 16], fs[1 << 16];
            for (int mode = 1; mode <= 3; mode++) {
                if (mode == 1 && gx_gles_debug_fetch_mode() != 1) continue;
                if (mode == 2) continue; /* ARM: no lo tiene Mesa */
                PnShaderKey k;
                pn_shader_key_from_state(&gx, gx_host_format(0), &k);
                CHECK(k.logic_op == 8 && k.ztex == (2 | (2 << 2)));
                k.fb_fetch = (uint8_t)mode;
                CHECK(pn_shader_vertex(&k, vs, sizeof vs) > 0 && pn_shader_fragment(&k, fs, sizeof fs) > 0);
                GLuint pr = glCreateProgram();
                const char* srcs[2] = {vs, fs};
                GLenum types[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
                for (int i = 0; i < 2; i++) {
                    GLuint sh = glCreateShader(types[i]);
                    glShaderSource(sh, 1, &srcs[i], NULL);
                    glCompileShader(sh);
                    GLint ok = 0;
                    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
                    if (!ok) { char log[1024]; glGetShaderInfoLog(sh, sizeof log, NULL, log); fprintf(stderr, "modo %d:\n%s\n%s\n", mode, log, srcs[i]); }
                    CHECK(ok);
                    glAttachShader(pr, sh);
                    glDeleteShader(sh);
                }
                glLinkProgram(pr);
                GLint linked = 0;
                glGetProgramiv(pr, GL_LINK_STATUS, &linked);
                CHECK(linked);
                glDeleteProgram(pr);
            }
            gx.bp[0x41] = keep41;
            gx.bp[0xF5] = keepF5;
        }
        /* un dibujo de verdad con OR: el programa se crea y no hay errores de GL */
        {
            unsigned ld = pn_gpu_stats.logic_draws, fails = pn_gpu_stats.program_failures;
            bp(0x41000000u | (1u << 1) | (1u << 3) | (7u << 12));
            plan.offset[PN_VA_CLR0] = 0xFF; plan.components[PN_VA_CLR0] = 0; plan.stride = 12; plan.key = 1;
            d.vertices = (const uint8_t*)tri12;
            be->draw(&d);
            be->draw(&d);
            be->sync_point();
            CHECK(pn_gpu_stats.logic_draws > ld && pn_gpu_stats.program_failures == fails);
            CHECK(glGetError() == GL_NO_ERROR);
            bp(0x41000018u);
        }
        printf("gles: copias con formato, de profundidad y reinterpretar OK (operaciones lógicas: modo %d)\n",
               gx_gles_debug_fetch_mode());
#undef READ_COPY
    }

    /* ---- 4) copia RGBA8 de 128x128 (64 KiB en RAM): la CPU escribe en +8 KiB ---- */
    {
        uint32_t D = 0x00300000u;
        gx.frame++;
        bp(0x49000000u); bp(0x4A000000u | (127u << 10) | 127u);
        bp(0x4B000000u | (D >> 5));
        bp(0x52000060u);                              /* formato RGBA8, a textura */
        unsigned ow = pn_gpu_stats.efb_copies_overwritten;
        gx.frame++;
        memset(pn_host(D + 8256u), 0x33, 32);         /* fuera de los primeros 4 KiB */
        bp(0x88000000u | (6u << 20) | (127u << 10) | 127u);
        bp(0x94000000u | (D >> 5));
        gx.dirty |= GX_DIRTY_TEXTURES;
        be->draw(&d);
        be->sync_point();
        CHECK(pn_gpu_stats.efb_copies_overwritten == ow + 1); /* escritura entre dos muestras */
        bp(0x52000060u);                              /* crear otra copia para probar +8192 */
        memset(pn_host(D + 8192u), 0x55, 32);
        bp(0x66001000u);
        be->draw(&d);
        be->sync_point();
        CHECK(pn_gpu_stats.efb_copies_overwritten == ow + 2);
    }

    /* ---- 5) cuatro texturas de 4 MiB en un cuadro con presupuesto de 8 MiB ---- */
    {
        gx.frame++;
        for (unsigned i = 0; i < 4; i++) {
            uint32_t a = 0x00800000u + i * 0x400000u;
            memset(pn_host(a), (int)(0x10 * (i + 1)), 0x400000);
            bp(0x88000000u | (6u << 20) | (1023u << 10) | 1023u); /* 1024x1024 RGBA8 */
            bp(0x94000000u | (a >> 5));
            gx.dirty |= GX_DIRTY_TEXTURES;
            be->draw(&d);
            GLint bound = 0;
            glActiveTexture(GL_TEXTURE0);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
            CHECK(bound != 0 && glIsTexture((GLuint)bound)); /* antes: 0 en la 2.ª y la 4.ª */
            be->sync_point();
        }
        CHECK(glGetError() == GL_NO_ERROR);
        printf("texturas: %.1f MiB en uso en el cuadro, %u sobrepasos registrados\n",
               (double)pn_gpu_stats.texture_bytes / 1048576.0, pn_gpu_stats.budget_overflows);
    }

    /* ---- 6) C14X2: cambiar la entrada 300 de la paleta en el MISMO cuadro ---- */
    {
        const uint32_t T = 0x00600000u, P = 0x00610000u;
        uint8_t* tex = pn_host(T);
        for (int i = 0; i < 16; i++) { tex[2 * i] = 300 >> 8; tex[2 * i + 1] = 300 & 0xFF; } /* 4x4, índice 300 */
        uint8_t* pal = pn_host(P);
        memset(pal, 0, 32768);
        pal[600] = 0xF8; pal[601] = 0x00;                           /* entrada 300: rojo RGB565 */
        gx.frame++;
        bp(0x64000000u | (P >> 5));
        bp(0x65000000u | (1024u << 10) | (0x40000u >> 9));         /* 32 KiB a TMEM 0x40000 */
        bp(0x88000000u | (0xAu << 20) | (3u << 10) | 3u);          /* 4x4 C14X2 */
        bp(0x94000000u | (T >> 5));
        bp(0x98000000u | (1u << 10) | (0x40000u >> 9));            /* paleta RGB565 en 0x40000 */
        GLuint rd = 0;
        glGenFramebuffers(1, &rd);
        uint8_t px[4] = {0};
        for (int round = 0; round < 2; round++) {
            gx.dirty |= GX_DIRTY_TEXTURES;
            be->draw(&d);
            be->sync_point();
            GLint bound = 0;
            glActiveTexture(GL_TEXTURE0);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
            GLint prev = 0;
            glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev);
            glBindFramebuffer(GL_FRAMEBUFFER, rd);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, (GLuint)bound, 0);
            glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev);
            if (round == 0) {
                CHECK(px[0] > 200 && px[1] < 50);                  /* rojo */
                pal[600] = 0x07; pal[601] = 0xE0;                   /* verde */
                bp(0x65000000u | (1024u << 10) | (0x40000u >> 9)); /* el juego recarga la paleta */
            }
        }
        CHECK(px[1] > 200 && px[0] < 50);                          /* verde, en el mismo cuadro (antes: rojo) */
        glDeleteFramebuffers(1, &rd);
        CHECK(glGetError() == GL_NO_ERROR);
    }

    /* RGB565 sin paleta, misma dirección y cuadro. Solo cambia la RAM.
     * Debe bastar BP 0x66, incluso si vuelve a escribir el mismo valor. */
    {
        const uint32_t addr = 0x00620000u;
        uint8_t* tex = pn_host(addr);
        bp(0x88000000u | (4u << 20) | (3u << 10) | 3u);
        bp(0x94000000u | (addr >> 5));
        unsigned uploads = pn_gpu_stats.texture_uploads;
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 32; j += 2) {
                tex[j] = i ? 0x07 : 0xF8;
                tex[j + 1] = i ? 0xE0 : 0;
            }
            bp(0x66001000u);
            be->draw(&d);
            be->sync_point();
            CHECK(pn_gpu_stats.texture_uploads == uploads + (i ? 2u : 1u));
        }
        CHECK(glGetError() == GL_NO_ERROR);
        CHECK(gx_guest_range(PN_MEM1_SIZE - 32, 32) != NULL);
        CHECK(gx_guest_range(PN_MEM1_SIZE - 32, 33) == NULL);
    }

    /* ---- 7) tabla de programas llena (PN_PROG_CAP=16 en la prueba): se vacía y sigue ---- */
    {
        unsigned flushes = pn_gpu_stats.program_table_flushes, nodraw = pn_gpu_stats.draws_without_program;
        bp(0x28000000u); bp(0x29000000u); bp(0x2A000000u); bp(0x2B000000u); /* sin texturas */
        for (unsigned st = 0; st < 16; st++) {
            bp(0x00000000u | (st << 10) | 1u);   /* genmode: st+1 etapas TEV, 1 texgen */
            be->draw(&d);
            be->sync_point();
        }
        CHECK(pn_gpu_stats.program_table_flushes == flushes + 1); /* antes: NULL para siempre */
        CHECK(pn_gpu_stats.draws_without_program == nodraw);
        bp(0x00000001u);
    }
    /* ---- 8) precarga sin función de progreso: cuenta lo que lee ---- */
    {
        unsigned before = pn_gpu_stats.precache_keys;
        int n = gx_gles_precache(NULL);
        CHECK(n >= 1 && pn_gpu_stats.precache_keys == before + (unsigned)n); /* antes: 0 */
    }

    gx_gles_shutdown();
    pn_mem_shutdown();
    if (failures) return 1;
    puts("gles_batch: formato por lote y presupuesto de copias EFB OK");
    return 0;
}
