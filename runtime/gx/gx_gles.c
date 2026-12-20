/* gx_gles.c — backend OpenGL ES 3.0 de GX, pensado para la Mali-G31 MP2
 * de la Allwinner H700 (RG35XX H) con el controlador de Knulli.
 *
 * Pocket Native GC/Wii — GPL-3.0-or-later.
 *
 * Lo que más pesa en una GPU por tiles con memoria compartida de 32 bits:
 *   1. ancho de banda: EFB a escala ajustable, texturas de 16 bits cuando
 *      se puede, glInvalidateFramebuffer para no leer/escribir de más;
 *   2. llamadas de dibujo: los dibujos seguidos con el mismo estado se
 *      juntan en un lote (un solo glDrawElements);
 *   3. compilar shaders en juego: caché en disco de binarios de programa
 *      y lista de precarga por juego (como los shaders.txt de Pocket Native);
 *   4. sincronizaciones: nunca glReadPixels en el camino normal; las copias
 *      del EFB quedan como texturas de GL (opcionalmente a RAM).
 */
#include "gx_gles.h"
#include "gx_shader.h"
#include "gx_tex.h"

#include <GLES3/gl3.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

PnGpuStats pn_gpu_stats;

static PnGlesConfig cfg;
static GLuint efb_fbo, efb_color, efb_depth; /* 0.2.46: texturas (antes renderbuffers) para poder leerlas en shaders */
/* 0.2.46, ideas de Tuna Skyward: copias con formato, profundidad, reinterpretar
 * RGB8 <-> RGBA6 y operaciones lógicas por shader */
static GLuint blit_vao, copy_prog, reint_prog, scratch_tex, scratch_fbo;
static GLint copy_u_rect = -1, copy_u_fmt = -1, copy_u_flags = -1, reint_u_to6 = -1;
static int fb_fetch_mode = 3; /* 1 EXT, 2 ARM, 3 copiar el EFB a s_efb */
#define EFB_SCRATCH_UNIT 8
static int efb_w, efb_h;
static GLuint vbo, ibo, ubo_vs, ubo_ps, vao;
static PnVsUniforms vsu;
static PnPsUniforms psu;
static int vsu_dirty = 1, psu_dirty = 1;

/* registros de TEV: la misma dirección de BP sirve a color y a konst */
static int16_t tev_reg[4][4];
static uint8_t tev_konst[4][4];

/* ---- sombra del estado GL (0.2.43) -------------------------------------------------
 * En el título de Skyward Sword hay ~700 cambios de estado por cuadro y cada
 * uno volvía a mandar a GL TODO el estado del PE, el viewport, el programa,
 * las texturas y sus parámetros, aunque no hubiera cambiado. Con el driver de
 * Mali cada llamada marca estado para revalidar en el siguiente dibujo. Aquí
 * se recuerda lo último que se mandó y solo se manda lo distinto. Lo que toca
 * GL fuera de los dibujos (copias del EFB, presentar, compilar programas)
 * llama a gs_reset() y todo vuelve a "desconocido". */
static struct {
    uint8_t depth_test, blend, cull, scissor_test; /* 0 desconocido, 1 apagado, 2 encendido */
    uint8_t have_depth_func, have_depth_mask, have_cmask, have_beq, have_bfunc, have_front, have_cullface, have_vp, have_sc;
    uint8_t have_attr;
    GLenum depth_func, beq, bsrc, bdst, front, cullface;
    GLboolean depth_mask;
    uint8_t cmask;
    GLint vp[4], sc[4];
    GLuint prog;
    unsigned active; /* unidad + 1 */
    GLuint tex[16];
    uint32_t attr_enabled;
    uint32_t attr_key, attr_stride;
    uint8_t attr_offset[16], attr_comp[16];
    size_t attr_base;
} gs;
static void gs_reset(void) { memset(&gs, 0, sizeof gs); }
static void gs_cap(GLenum cap, uint8_t* slot, int on) {
    uint8_t v = on ? 2 : 1;
    if (*slot == v) return;
    if (on) glEnable(cap); else glDisable(cap);
    *slot = v;
}
static void gs_depth_func(GLenum f) { if (!gs.have_depth_func || gs.depth_func != f) { glDepthFunc(f); gs.depth_func = f; gs.have_depth_func = 1; } }
static void gs_depth_mask(GLboolean m) { if (!gs.have_depth_mask || gs.depth_mask != m) { glDepthMask(m); gs.depth_mask = m; gs.have_depth_mask = 1; } }
static void gs_color_mask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
    uint8_t m = (uint8_t)((r ? 1 : 0) | (g ? 2 : 0) | (b ? 4 : 0) | (a ? 8 : 0));
    if (!gs.have_cmask || gs.cmask != m) { glColorMask(r, g, b, a); gs.cmask = m; gs.have_cmask = 1; }
}
static void gs_blend_eq(GLenum e) { if (!gs.have_beq || gs.beq != e) { glBlendEquation(e); gs.beq = e; gs.have_beq = 1; } }
static void gs_blend_func(GLenum sf, GLenum df) {
    if (!gs.have_bfunc || gs.bsrc != sf || gs.bdst != df) { glBlendFunc(sf, df); gs.bsrc = sf; gs.bdst = df; gs.have_bfunc = 1; }
}
static void gs_front_face(GLenum f) { if (!gs.have_front || gs.front != f) { glFrontFace(f); gs.front = f; gs.have_front = 1; } }
static void gs_cull_face(GLenum f) { if (!gs.have_cullface || gs.cullface != f) { glCullFace(f); gs.cullface = f; gs.have_cullface = 1; } }
static void gs_viewport(GLint x, GLint y, GLsizei w, GLsizei h) {
    if (!gs.have_vp || gs.vp[0] != x || gs.vp[1] != y || gs.vp[2] != w || gs.vp[3] != h) {
        glViewport(x, y, w, h);
        gs.vp[0] = x; gs.vp[1] = y; gs.vp[2] = w; gs.vp[3] = h; gs.have_vp = 1;
    }
}
static void gs_scissor(GLint x, GLint y, GLsizei w, GLsizei h) {
    if (!gs.have_sc || gs.sc[0] != x || gs.sc[1] != y || gs.sc[2] != w || gs.sc[3] != h) {
        glScissor(x, y, w, h);
        gs.sc[0] = x; gs.sc[1] = y; gs.sc[2] = w; gs.sc[3] = h; gs.have_sc = 1;
    }
}
static void gs_program(GLuint p) { if (!p || gs.prog != p) { glUseProgram(p); gs.prog = p; } }
static void gs_active(unsigned unit) { if (gs.active != unit + 1u) { glActiveTexture(GL_TEXTURE0 + unit); gs.active = unit + 1u; } }
static void gs_bind_tex(unsigned unit, GLuint t) {
    gs_active(unit);
    if (gs.tex[unit] != t || !t) { glBindTexture(GL_TEXTURE_2D, t); gs.tex[unit] = t; }
}
static void gs_forget_tex(GLuint t) {
    for (unsigned u = 0; u < 16; u++) if (gs.tex[u] == t) gs.tex[u] = 0;
}

/* ---- buffers de streaming ------------------------------------------------- */
#define VBO_SIZE (8u << 20)
#define IBO_SIZE (2u << 20)
static size_t vbo_pos, ibo_pos;

/* ---- búfer de vértices persistente (0.2.42) -------------------------------------------
 * En el título de Skyward Sword cada lote costaba ~60 µs, casi todo en los dos
 * glMapBufferRange/glUnmapBuffer. Con GL_EXT_buffer_storage (la Mali-G31 lo
 * tiene) los búferes se mapean una vez y se escriben directamente; cada octavo
 * del búfer lleva una valla para no pisar datos que la GPU aún no ha leído.
 * Sin la extensión se sigue como antes. */
#define PN_MAP_PERSISTENT 0x0040u
#define PN_MAP_COHERENT 0x0080u
#define PRING_SEGS 8u
#define PRING_V (32u << 20) /* 8 octavos de 4 MiB */
#define PRING_I (8u << 20)
#define PRING_U (16u << 20) /* uniformes: ~4,5 KiB por cambio de matrices */
typedef struct { uint8_t* ptr; size_t size, pos, cur; GLsync fence[PRING_SEGS]; } PRing;
static int persistent;
static PRing pr_v, pr_i, pr_u;
static uint64_t pring_waits;
typedef void (*DrawBaseVertexFn)(GLenum, GLsizei, GLenum, const void*, GLint);
static DrawBaseVertexFn draw_base_vertex; /* GLES 3.2 / EXT / OES; NULL: sin él */
static GLuint ubo_ring;
static GLint ubo_align = 256;
static int gl_lost = 1; /* el estado GL lo tocó otra cosa: volver a aplicar PE y viewport */
static uint64_t t_draw_ns, t_ubo_ns;
static unsigned n_ubo_up, n_ubo_same;
/* Reserva `need` bytes alineados a `align` (no hace falta que sea potencia de
 * 2: los vértices se alinean a su tamaño para dibujar con vértice base). Al
 * pasar de octavo se pone una valla al que se deja y se espera la del
 * siguiente. 0.2.43: el octavo actual se lleva aparte (antes, si la posición
 * caía justo en el borde, se escribía en el siguiente sin esperar su valla). */
static void* pring_alloc(PRing* r, size_t need, size_t align, size_t* off) {
    size_t seg = r->size / PRING_SEGS;
    if (need + align > seg) return NULL;
    size_t pos = (r->pos + align - 1u) / align * align;
    if (pos + need > (r->cur + 1u) * seg) {
        if (r->fence[r->cur]) glDeleteSync(r->fence[r->cur]);
        r->fence[r->cur] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        size_t next = (r->cur + 1u) % PRING_SEGS;
        if (r->fence[next]) {
            GLenum st = glClientWaitSync(r->fence[next], GL_SYNC_FLUSH_COMMANDS_BIT, 0);
            if (st == GL_TIMEOUT_EXPIRED) {
                pring_waits++;
                for (int k = 0; k < 20 && st == GL_TIMEOUT_EXPIRED; k++)
                    st = glClientWaitSync(r->fence[next], GL_SYNC_FLUSH_COMMANDS_BIT, 50000000u);
            }
            glDeleteSync(r->fence[next]);
            r->fence[next] = 0;
        }
        r->cur = next;
        pos = (next * seg + align - 1u) / align * align;
    }
    *off = pos;
    r->pos = pos + need;
    return r->ptr + pos;
}

static void* stream_map(GLenum target, GLuint buf, size_t size, size_t* pos, size_t need) {
    glBindBuffer(target, buf);
    GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT;
    if (*pos + need > size) {
        *pos = 0; /* vuelta al inicio: se huérfana todo el buffer */
        flags = GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT;
    }
    return glMapBufferRange(target, (GLintptr)*pos, (GLsizeiptr)need, flags);
}

/* ---- programas ------------------------------------------------------------- */
typedef struct Program {
    uint64_t hash;
    PnShaderKey key;
    GLuint prog;
    int failed; /* no compiló: se recuerda para no recompilar en cada dibujo */
} Program;
#ifndef PN_PROG_CAP
#define PN_PROG_CAP 4096 /* las pruebas la bajan para llenar la tabla */
#endif
#define PROG_CAP PN_PROG_CAP
static Program programs[PROG_CAP];
static unsigned program_count;
static FILE* precache_list;

static const char* attr_names[PN_VA_COUNT] = {"a_pos", "a_nrm", "a_bin", "a_tan", "a_clr0", "a_clr1",
                                              "a_tex0", "a_tex1", "a_tex2", "a_tex3", "a_tex4", "a_tex5", "a_tex6", "a_tex7",
                                              "a_mtx", "a_mtx2"};

static GLuint compile(GLenum type, const char* src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(sh, sizeof log, NULL, log);
        fprintf(stderr, "gx_gles: shader no compila:\n%s\n", log);
    }
    return sh;
}

static void binary_path(char* out, size_t cap, uint64_t hash) {
    snprintf(out, cap, "%s/%016llx.bin", cfg.shader_cache_dir, (unsigned long long)hash);
}

static int load_binary(GLuint prog, uint64_t hash) {
    if (!cfg.shader_cache_dir) return 0;
    char path[1024];
    binary_path(path, sizeof path, hash);
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    GLenum format;
    long size = 0;
    int ok = 0;
    if (fread(&format, sizeof format, 1, f) == 1 && fseek(f, 0, SEEK_END) == 0 && (size = ftell(f)) > (long)sizeof format) {
        size -= (long)sizeof format;
        void* data = malloc((size_t)size);
        fseek(f, (long)sizeof format, SEEK_SET);
        if (data && fread(data, 1, (size_t)size, f) == (size_t)size) {
            glProgramBinary(prog, format, data, (GLsizei)size);
            GLint linked = 0;
            glGetProgramiv(prog, GL_LINK_STATUS, &linked);
            ok = linked; /* un binario de otro controlador se rechaza: se recompila */
        }
        free(data);
    }
    fclose(f);
    return ok;
}

static void save_binary(GLuint prog, uint64_t hash) {
    if (!cfg.shader_cache_dir) return;
    GLint len = 0;
    glGetProgramiv(prog, GL_PROGRAM_BINARY_LENGTH, &len);
    if (len <= 0) return;
    void* data = malloc((size_t)len);
    GLenum format;
    glGetProgramBinary(prog, len, NULL, &format, data);
    char path[1024];
    binary_path(path, sizeof path, hash);
    FILE* f = fopen(path, "wb");
    if (f) {
        fwrite(&format, sizeof format, 1, f);
        fwrite(data, 1, (size_t)len, f);
        fclose(f);
    }
    free(data);
}

static GLuint build_program(const PnShaderKey* key, uint64_t hash) {
    GLuint prog = glCreateProgram();
    int from_cache = load_binary(prog, hash);
    if (from_cache) pn_gpu_stats.programs_loaded++;
    if (!from_cache) {
        static char vs[1 << 16], fs[1 << 16];
        if (!pn_shader_vertex(key, vs, sizeof vs) || !pn_shader_fragment(key, fs, sizeof fs)) {
            pn_gpu_stats.program_failures++;
            glDeleteProgram(prog);
            return 0;
        }
        GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
        glAttachShader(prog, v);
        glAttachShader(prog, f);
        for (unsigned i = 0; i < PN_VA_COUNT; i++) glBindAttribLocation(prog, i, attr_names[i]);
        glProgramParameteri(prog, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
        glLinkProgram(prog);
        glDeleteShader(v);
        glDeleteShader(f);
        GLint ok = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[2048];
            glGetProgramInfoLog(prog, sizeof log, NULL, log);
            fprintf(stderr, "gx_gles: programa no enlaza:\n%s\n", log);
            glDeleteProgram(prog);
            pn_gpu_stats.program_failures++;
            return 0;
        }
        save_binary(prog, hash);
        pn_gpu_stats.programs_compiled++;
    }
    /* bloques y samplers: fijos para todos los programas */
    GLuint b = glGetUniformBlockIndex(prog, "VS");
    if (b != GL_INVALID_INDEX) glUniformBlockBinding(prog, b, PN_UBO_VS_BINDING);
    b = glGetUniformBlockIndex(prog, "PS");
    if (b != GL_INVALID_INDEX) glUniformBlockBinding(prog, b, PN_UBO_PS_BINDING);
    glUseProgram(prog);
    gs.prog = prog;
    for (int i = 0; i < 8; i++) {
        char name[16];
        snprintf(name, sizeof name, "s_tex[%d]", i);
        GLint loc = glGetUniformLocation(prog, name);
        if (loc >= 0) glUniform1i(loc, i);
    }
    GLint le = glGetUniformLocation(prog, "s_efb");
    if (le >= 0) glUniform1i(le, EFB_SCRATCH_UNIT);
    return prog;
}

/* Tabla llena (3/4 de PROG_CAP): antes devolvía NULL para siempre y el
 * dibujo seguía con el programa anterior. Ahora se vacía entera y se vuelve
 * a llenar con lo que se use; la caché de binarios en disco hace que
 * recargar sea barato. Queda anotado en el registro. */
static void program_table_flush(void) {
    glUseProgram(0);
    gs.prog = 0;
    for (unsigned i = 0; i < PROG_CAP; i++)
        if (programs[i].prog) glDeleteProgram(programs[i].prog);
    memset(programs, 0, sizeof programs);
    pn_gpu_stats.program_table_flushes++;
    fprintf(stderr, "gx_gles: tabla de programas llena (%u): se vacía y se recarga desde la caché\n", program_count);
    program_count = 0;
}

static Program* get_program(const PnShaderKey* key) {
    uint64_t h = pn_shader_key_hash(key);
    unsigned slot = (unsigned)h & (PROG_CAP - 1);
    for (unsigned probe = 0; probe < PROG_CAP; probe++, slot = (slot + 1) & (PROG_CAP - 1)) {
        Program* p = &programs[slot];
        if ((p->prog || p->failed) && p->hash == h && memcmp(&p->key, key, sizeof *key) == 0) return p->failed ? NULL : p;
        if (!p->prog && !p->failed) {
            if (program_count >= PROG_CAP * 3 / 4) {
                program_table_flush();
                return get_program(key); /* tabla vacía: ahora sí hay sitio */
            }
            p->prog = build_program(key, h);
            p->hash = h;
            p->key = *key;
            program_count++;
            if (!p->prog) { p->failed = 1; return NULL; }
            if (precache_list) { fwrite(key, sizeof *key, 1, precache_list); fflush(precache_list); }
            return p;
        }
    }
    return NULL;
}

int gx_gles_precache(void (*progress)(int, int)) {
    if (!cfg.shader_cache_dir) return 0;
    char path[1024];
    snprintf(path, sizeof path, "%s/precache2.keys", cfg.shader_cache_dir);
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    int total = (int)(ftell(f) / (long)sizeof(PnShaderKey));
    fseek(f, 0, SEEK_SET);
    PnShaderKey k;
    int done = 0;
    while (fread(&k, sizeof k, 1, f) == 1) {
        FILE* keep = precache_list;
        precache_list = NULL; /* no volver a anotar lo que ya está */
        get_program(&k);
        precache_list = keep;
        pn_gpu_stats.precache_keys++;
        ++done; /* antes solo contaba si había función de progreso */
        if (progress) progress(done, total);
    }
    fclose(f);
    return done;
}

/* ---- caché de texturas ----------------------------------------------------- */
typedef struct TexEntry {
    uint32_t addr, fmt, w, h, tlut_key;
    uint64_t hash;
    uint64_t checked_frame, used_frame;
    GLuint tex;
    size_t bytes;
    int from_efb;
    uint64_t ram_hash; /* copias del EFB: huella de la RAM de destino al copiar */
    uint32_t tex_gen;
    uint32_t tlut_gen; /* con paleta: generación de TLUT con la que se comprobó */
    uint32_t ram_len;
    uint32_t pkey; /* parámetros de muestreo ya puestos en esta textura GL (+1); 0: ninguno */
} TexEntry;
#define TEX_CAP 2048
static TexEntry textures[TEX_CAP];
static uint8_t* decode_buf;
static size_t decode_cap;

static void tex_free(TexEntry* e) {
    if (e->tex) { gs_forget_tex(e->tex); glDeleteTextures(1, &e->tex); }
    pn_gpu_stats.texture_bytes -= e->bytes;
    if (e->from_efb) pn_gpu_stats.efb_copy_bytes -= e->bytes;
    memset(e, 0, sizeof *e);
}

/* Presupuesto común para texturas normales y copias del EFB.
 * Una textura normal se puede volver a decodificar desde la RAM del juego;
 * una copia del EFB solo existe en la GPU (no se escribe a RAM), así que
 * expulsarla puede perder la única versión válida. Orden:
 *   1. texturas normales no usadas en este cuadro, la más vieja primero;
 *   2. copias del EFB sin uso en 120 cuadros;
 *   3. por encima del tope duro (presupuesto × 1.5), cualquier copia vieja. */
#define EFB_COPY_IDLE_FRAMES 120u
static void tex_evict_if_needed(void) {
    size_t limit = (size_t)(cfg.texture_cache_mb > 0 ? cfg.texture_cache_mb : 96) << 20;
    size_t hard = limit + limit / 2;
    while (pn_gpu_stats.texture_bytes > limit) {
        TexEntry* oldest = NULL;
        for (unsigned i = 0; i < TEX_CAP; i++) {
            TexEntry* e = &textures[i];
            if (e->tex && !e->from_efb && e->used_frame < gx.frame && (!oldest || e->used_frame < oldest->used_frame))
                oldest = e;
        }
        if (!oldest) {
            int over_hard = pn_gpu_stats.texture_bytes > hard;
            for (unsigned i = 0; i < TEX_CAP; i++) {
                TexEntry* e = &textures[i];
                if (e->tex && e->from_efb && e->used_frame < gx.frame &&
                    (over_hard || gx.frame - e->used_frame > EFB_COPY_IDLE_FRAMES) &&
                    (!oldest || e->used_frame < oldest->used_frame))
                    oldest = e;
            }
            if (oldest) pn_gpu_stats.efb_copies_dropped++;
        }
        if (!oldest) { /* todo se usa en este cuadro: se tolera el exceso, pero se registra */
            if (pn_gpu_stats.texture_bytes > hard) {
                static unsigned last_warn = 0xFFFFFFFFu;
                pn_gpu_stats.budget_overflows++;
                if (last_warn == 0xFFFFFFFFu || gx.frame - last_warn >= 300) {
                    last_warn = gx.frame;
                    fprintf(stderr, "gx: %.1f MiB de texturas en uso en un cuadro (presupuesto %zu MiB)\n",
                            (double)pn_gpu_stats.texture_bytes / 1048576.0, limit >> 20);
                }
            }
            break;
        }
        tex_free(oldest);
    }
}

/* Huella de la RAM donde el juego pidió la copia. Si la CPU la reescribe
 * (otra textura cargada en el mismo sitio), la copia ya no es válida. */
/* El muestreo cada 512 bytes dejaba escrituras intermedias sin detectar.
 * Una huella por copia y otra al primer uso tras cambiar cuadro o generación. */
static uint64_t efb_dest_hash(uint32_t addr, uint32_t len) {
    const uint8_t* p = gx_guest_range(addr, len);
    return p ? gx_hash64(p, len, 0xEFB) : 0;
}

/* bytes que ocupa en RAM una copia del EFB (formato de destino, en bloques
 * de 32 bytes como las texturas del GX) */
static uint32_t efb_copy_ram_size(uint32_t trig, unsigned w, unsigned h) {
    unsigned tpf = GX_BITS(trig, 3, 4);
    unsigned real = tpf / 2 + (tpf & 1) * 8; /* EFBCopyFormat de Dolphin */
    unsigned bpp, bw, bh;
    switch (real) {
    case 0: bpp = 4; bw = 8; bh = 8; break;                      /* R4/I4 */
    case 1: case 2: case 7: case 8: case 9: case 10: bpp = 8; bw = 8; bh = 4; break;
    case 6: bpp = 32; bw = 4; bh = 4; break;                     /* RGBA8 */
    default: bpp = 16; bw = 4; bh = 4; break;                    /* RA8, RGB565, RGB5A3, RG8, GB8 */
    }
    uint32_t ww = (w + bw - 1) / bw * bw, hh = (h + bh - 1) / bh * bh;
    return ww * hh * bpp / 8;
}
static int efb_copy_still_valid(TexEntry* e) {
    if (e->checked_frame == gx.frame && e->tex_gen == gx.tex_gen) return 1;
    e->tex_gen = gx.tex_gen;
    e->checked_frame = gx.frame;
    if (efb_dest_hash(e->addr, e->ram_len) == e->ram_hash) return 1;
    pn_gpu_stats.efb_copies_overwritten++;
    tex_free(e);
    return 0;
}

/* Tabla abierta de 16 sondeos. Dos correcciones de 0.2.5:
 *  - la búsqueda recorre TODA la cadena antes de usar un hueco: al expulsar
 *    una entrada intermedia, la búsqueda paraba en el hueco y perdía de
 *    vista una textura que seguía más adelante (y la duplicaba);
 *  - hash de Fibonacci: con (addr >> 5) a secas, los destinos alineados a
 *    64 KiB (habituales en copias del EFB) caían todos en el mismo sondeo. */
#define TEX_SLOT_BITS 11 /* TEX_CAP = 2048 */
_Static_assert(TEX_CAP == (1 << TEX_SLOT_BITS), "TEX_CAP y TEX_SLOT_BITS");
static TexEntry* tex_slot(uint32_t addr) {
    unsigned slot = (unsigned)(((addr >> 5) * 2654435761u) >> (32 - TEX_SLOT_BITS)) & (TEX_CAP - 1);
    TexEntry* hole = NULL;
    for (unsigned probe = 0; probe < 16; probe++) {
        TexEntry* e = &textures[(slot + probe) & (TEX_CAP - 1)];
        if (e->tex && e->addr == addr) return e;
        if (!e->tex && !hole) hole = e;
    }
    if (hole) return hole;
    /* lleno en esta zona: se recicla el menos usado, mejor si no es de este cuadro */
    TexEntry* victim = NULL;
    for (unsigned probe = 0; probe < 16; probe++) {
        TexEntry* e = &textures[(slot + probe) & (TEX_CAP - 1)];
        int cur_busy = victim && victim->used_frame == gx.frame, e_busy = e->used_frame == gx.frame;
        if (!victim || (cur_busy && !e_busy) || (cur_busy == e_busy && e->used_frame < victim->used_frame)) victim = e;
    }
    tex_free(victim);
    return victim;
}

static GLenum gl_wrap(unsigned w) { return w == 0 ? GL_CLAMP_TO_EDGE : w == 2 ? GL_MIRRORED_REPEAT : GL_REPEAT; }

/* Diagnóstico de vídeo (0.2.38): texturas I8 grandes (los planos Y/U/V de
 * un THP) usadas en el intervalo, y si su contenido cambió (subidas). */
typedef struct { uint32_t addr; uint16_t w, h; uint32_t binds, uploads; } BigI8;
static BigI8 big_i8[8];
static unsigned big_i8_n;
static void note_i8(uint32_t addr, unsigned w, unsigned h, int uploaded) {
    BigI8* b = NULL;
    for (unsigned i = 0; i < big_i8_n; i++)
        if (big_i8[i].addr == addr) { b = &big_i8[i]; break; }
    if (!b) {
        if (big_i8_n >= 8) return;
        b = &big_i8[big_i8_n++];
        b->addr = addr; b->w = (uint16_t)w; b->h = (uint16_t)h; b->binds = b->uploads = 0;
    }
    b->binds++;
    if (uploaded) b->uploads++;
}
void gx_debug_textures(char* out, size_t cap) {
    size_t at = 0;
    out[0] = 0;
    for (unsigned i = 0; i < big_i8_n && at + 80 < cap; i++) {
        /* contenido actual en RAM: mínimo, máximo y una huella corta */
        uint32_t n = (uint32_t)big_i8[i].w * big_i8[i].h;
        const uint8_t* p = gx_guest_range(big_i8[i].addr, n);
        unsigned lo = 255, hi = 0;
        uint64_t h = 0;
        if (p) {
            for (uint32_t k = 0; k < n; k += 7) { if (p[k] < lo) lo = p[k]; if (p[k] > hi) hi = p[k]; }
            h = gx_hash64(p, n, 1);
        }
        at += (size_t)snprintf(out + at, cap - at, " %08X %ux%u usos %u subidas %u [%u-%u %04X];", big_i8[i].addr,
                               big_i8[i].w, big_i8[i].h, big_i8[i].binds, big_i8[i].uploads, p ? lo : 0u, p ? hi : 0u,
                               (unsigned)(h & 0xFFFF));
    }
    big_i8_n = 0;
}

/* Rastro de un cuadro (0.2.39): copias del EFB y uso de sus texturas, en
 * los cuadros 1000-4000, para entender el rectángulo negro del título */
static int ftrace_on;
static char ftrace[8192];
static size_t ftrace_len;
static unsigned ftrace_draws0;
static uint32_t ftrace_last_use;
static void ftrace_add(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void ftrace_add(const char* fmt, ...) {
    if (!ftrace_on || ftrace_len + 200 >= sizeof ftrace) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(ftrace + ftrace_len, sizeof ftrace - ftrace_len, fmt, ap);
    va_end(ap);
    if (n > 0) ftrace_len += (size_t)n;
}

static GLuint bind_texture(unsigned map) {
    unsigned b = map < 4 ? 0x80 + map : 0xA0 + (map - 4);
    uint32_t mode0 = gx.bp[b], img0 = gx.bp[b + 8], img3 = gx.bp[b + 0x14], tlut = gx.bp[b + 0x18];
    uint32_t addr = (img3 & 0xFFFFFFu) << 5;
    unsigned w = GX_BITS(img0, 0, 10) + 1, h = GX_BITS(img0, 10, 10) + 1, fmt = GX_BITS(img0, 20, 4);
    unsigned tlut_off = GX_BITS(tlut, 0, 10) << 9, tlut_fmt = GX_BITS(tlut, 10, 2);
    TexEntry* e = tex_slot(addr);
    int paletted = fmt == GX_TF_C4 || fmt == GX_TF_C8 || fmt == GX_TF_C14X2;
    uint32_t tlut_key = paletted ? (tlut_off | (tlut_fmt << 20)) : 0;

    gs_active(map);
    if (e->tex && e->addr == addr && e->from_efb && efb_copy_still_valid(e)) {
        /* copia del EFB: ya vive en la GPU */
        e->used_frame = gx.frame;
        if (ftrace_on && ftrace_last_use != addr) {
            ftrace_last_use = addr;
            ftrace_add(" [%u dib] usa %08X", pn_gpu_stats.draws - ftrace_draws0, addr);
        }
        gs_bind_tex(map, e->tex);
    } else {
        size_t gsize = gx_tex_guest_size(fmt, w, h);
        const uint8_t* src = gx_guest_range(addr, (uint32_t)gsize);
        if (!src) return 0;
        int same_shape = e->tex && e->addr == addr && e->fmt == fmt && e->w == w && e->h == h && e->tlut_key == tlut_key;
        uint64_t hash = e->hash;
        /* La orden de invalidación fuerza una comprobación, no una subida. */
        if (!same_shape || e->checked_frame != gx.frame || e->tex_gen != gx.tex_gen ||
            (paletted && e->tlut_gen != gx.tlut_gen)) {
            hash = gx_hash64(src, gsize, fmt);
            if (paletted) {
                uint32_t pal = fmt == GX_TF_C4 ? 32u : fmt == GX_TF_C8 ? 512u : 32768u;
                if (tlut_off + pal > sizeof(gx.tmem)) pal = (uint32_t)sizeof(gx.tmem) - tlut_off;
                hash ^= gx_hash64(gx.tmem + tlut_off, pal, 7);
            }
        }
        if (!same_shape || hash != e->hash) {
            if (e->tex && !same_shape) tex_free(e);
            PnTexOut of = gx_tex_out_format(fmt, tlut_fmt);
            size_t out = (size_t)w * h * gx_tex_out_bpp(of);
            if (out > decode_cap) { decode_cap = out; decode_buf = realloc(decode_buf, decode_cap); }
            gx_tex_decode(src, fmt, w, h, gx.tmem + tlut_off, tlut_fmt, decode_buf);
            if (!e->tex) { glGenTextures(1, &e->tex); e->pkey = 0; }
            gs_bind_tex(map, e->tex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
            if (of == PN_TEX_RGB565)
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB565, (GLsizei)w, (GLsizei)h, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, decode_buf);
            else if (of == PN_TEX_LA8)
                glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE_ALPHA, (GLsizei)w, (GLsizei)h, 0, GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, decode_buf);
            else
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, decode_buf);
            pn_gpu_stats.texture_bytes -= e->bytes;
            e->bytes = out;
            pn_gpu_stats.texture_bytes += out;
            pn_gpu_stats.texture_uploads++;
            if (fmt == GX_TF_I8 && w * h >= 128u * 128u) note_i8(addr, w, h, 1);
            e->addr = addr; e->fmt = fmt; e->w = w; e->h = h; e->tlut_key = tlut_key; e->from_efb = 0;
            /* marcar el uso ANTES de expulsar: si no, la textura recién subida era
             * la candidata más vieja y se borraba a sí misma (id GL 0) */
            e->used_frame = gx.frame;
            tex_evict_if_needed();
        } else {
            gs_bind_tex(map, e->tex);
            if (fmt == GX_TF_I8 && w * h >= 128u * 128u) note_i8(addr, w, h, 0);
        }
        e->hash = hash;
        e->checked_frame = gx.frame;
        e->tex_gen = gx.tex_gen;
        e->tlut_gen = gx.tlut_gen;
        e->used_frame = gx.frame;
    }
    /* muestreo: sin mipmaps por ahora (fase 2); filtro según MODE0 */
    unsigned mag = GX_BITS(mode0, 4, 1), min = GX_BITS(mode0, 5, 3);
    uint32_t pkey = (GX_BITS(mode0, 0, 4) | (mag << 4) | (min << 5)) + 1u;
    if (e->pkey != pkey) { /* los parámetros viven en la textura GL: solo si cambian */
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (GLint)gl_wrap(GX_BITS(mode0, 0, 2)));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (GLint)gl_wrap(GX_BITS(mode0, 2, 2)));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mag ? GL_LINEAR : GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (min & 1) || min == 4 ? GL_LINEAR : GL_NEAREST);
        e->pkey = pkey;
    }
    return e->tex;
}

/* ---- uniforms ----------------------------------------------------------------- */
static float f32_of(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
static uint32_t xfu(unsigned reg) { return gx.xf_regs[reg - 0x1000]; }
static float xff(unsigned reg) { return f32_of(xfu(reg)); }
static void rgba_u32(uint32_t c, float* out) {
    out[0] = (float)(c >> 24) / 255.f; out[1] = (float)((c >> 16) & 255) / 255.f;
    out[2] = (float)((c >> 8) & 255) / 255.f; out[3] = (float)(c & 255) / 255.f;
}

/* Sube un bloque de uniformes si cambió (0.2.43). Con el búfer persistente
 * se escribe en el anillo y se apunta con glBindBufferRange; sin él, como
 * antes (glBufferData huérfano). Lo que no cambió no se sube. */
static void upload_ubo(GLuint fallback_buf, GLuint binding, const void* data, size_t size, void* last, int* have_last) {
    if (*have_last && memcmp(last, data, size) == 0) { n_ubo_same++; return; }
    memcpy(last, data, size);
    *have_last = 1;
    n_ubo_up++;
    if (persistent && ubo_ring) {
        size_t off;
        void* d = pring_alloc(&pr_u, size, (size_t)ubo_align, &off);
        if (d) {
            memcpy(d, data, size);
            glBindBufferRange(GL_UNIFORM_BUFFER, binding, ubo_ring, (GLintptr)off, (GLsizeiptr)size);
            return;
        }
    }
    glBindBuffer(GL_UNIFORM_BUFFER, fallback_buf);
    glBufferData(GL_UNIFORM_BUFFER, (GLsizeiptr)size, data, GL_STREAM_DRAW); /* huérfano: sin esperar a la GPU */
    glBindBufferBase(GL_UNIFORM_BUFFER, binding, fallback_buf);
}
static PnVsUniforms vsu_last;
static PnPsUniforms psu_last;
static int vsu_have, psu_have;

static void update_vs_uniforms(void) {
    memcpy(vsu.posmtx, gx.xf_mem, sizeof vsu.posmtx);
    for (unsigned r = 0; r < 96; r++) {
        float* row = &vsu.nrmmtx[0][0][0] + 4 * r;
        memcpy(row, &gx.xf_mem[0x400 + 3 * r], 12);
        row[3] = 0;
    }
    memcpy(vsu.postmtx, &gx.xf_mem[0x500], sizeof vsu.postmtx);
    for (unsigned l = 0; l < 8; l++) {
        const float* L = &gx.xf_mem[0x600 + 16 * l];
        uint32_t col;
        memcpy(&col, &L[3], 4);
        rgba_u32(col, vsu.light_color[l]);
        memcpy(vsu.light_cos[l], &L[4], 12);
        memcpy(vsu.light_dist[l], &L[7], 12);
        memcpy(vsu.light_pos[l], &L[10], 12);
        memcpy(vsu.light_dir[l], &L[13], 12);
    }
    for (unsigned i = 0; i < 2; i++) {
        rgba_u32(xfu(0x100A + i), vsu.ambient[i]);
        rgba_u32(xfu(0x100C + i), vsu.material[i]);
    }
    /* proyección de GX, guardada por columnas */
    float p[6];
    for (int i = 0; i < 6; i++) p[i] = xff(0x1020 + (unsigned)i);
    memset(vsu.proj, 0, sizeof vsu.proj);
    if (xfu(0x1026) == 0) { /* perspectiva */
        vsu.proj[0][0] = p[0]; vsu.proj[2][0] = p[1];
        vsu.proj[1][1] = p[2]; vsu.proj[2][1] = p[3];
        vsu.proj[2][2] = p[4]; vsu.proj[3][2] = p[5];
        vsu.proj[2][3] = -1.f;
    } else { /* ortográfica */
        vsu.proj[0][0] = p[0]; vsu.proj[3][0] = p[1];
        vsu.proj[1][1] = p[2]; vsu.proj[3][1] = p[3];
        vsu.proj[2][2] = p[4]; vsu.proj[3][2] = p[5];
        vsu.proj[3][3] = 1.f;
    }
    float sx = xff(0x101A), sy = xff(0x101B), sz = xff(0x101C), oz = xff(0x101F);
    vsu.depth[0] = sz / 16777215.f;
    vsu.depth[1] = oz / 16777215.f;
    vsu.depth[2] = sy < 0 ? -1.f : 1.f;
    vsu.depth[3] = sx < 0 ? -1.f : 1.f;
    uint32_t a = gx.cp_matindex_a, b = gx.cp_matindex_b;
    unsigned def[12] = {GX_BITS(a, 0, 6), GX_BITS(a, 6, 6), GX_BITS(a, 12, 6), GX_BITS(a, 18, 6), GX_BITS(a, 24, 6),
                        GX_BITS(b, 0, 6), GX_BITS(b, 6, 6), GX_BITS(b, 12, 6), GX_BITS(b, 18, 6), 0, 0, 0};
    memcpy(vsu.defmtx, def, sizeof def);
    upload_ubo(ubo_vs, PN_UBO_VS_BINDING, &vsu, sizeof vsu, &vsu_last, &vsu_have);
}

static float fog_float(uint32_t v) { return f32_of(v << 12); }

static void update_ps_uniforms(void) {
    for (int i = 0; i < 4; i++)
        for (int c = 0; c < 4; c++) {
            psu.reg[i][c] = (float)tev_reg[i][c] / 255.f;
            psu.konst[i][c] = (float)tev_konst[i][c] / 255.f;
        }
    psu.alpha_ref[0] = (float)GX_BITS(gx.bp[0xF3], 0, 8);
    psu.alpha_ref[1] = (float)GX_BITS(gx.bp[0xF3], 8, 8);
    psu.fog[0] = fog_float(gx.bp[0xEE] & 0xFFFFFu) * 16777216.f;
    psu.fog[1] = (float)(gx.bp[0xEF] & 0xFFFFFFu);
    psu.fog[2] = (float)(1u << GX_BITS(gx.bp[0xF0], 0, 5));
    psu.fog[3] = fog_float(gx.bp[0xF1] & 0xFFFFFu);
    uint32_t fc = gx.bp[0xF2];
    psu.fog_color[0] = (float)GX_BITS(fc, 16, 8) / 255.f;
    psu.fog_color[1] = (float)GX_BITS(fc, 8, 8) / 255.f;
    psu.fog_color[2] = (float)GX_BITS(fc, 0, 8) / 255.f;
    /* Alfa de destino constante (PE_DSTALPHA): el GX la escribe en el EFB pero
     * mezcla con el alfa real del TEV. Sin mezcla de doble origen (GLES 3.0
     * en Mali) no se pueden tener las dos: si la mezcla lee el alfa de origen,
     * gana el color correcto y el alfa guardado queda aproximado. */
    uint32_t cm = gx.bp[0x41];
    unsigned sf = GX_BITS(cm, 8, 3), df = GX_BITS(cm, 5, 3);
    int blend_reads_src_alpha = GX_BITS(cm, 0, 1) && !GX_BITS(cm, 11, 1) && (sf == 4 || sf == 5 || df == 4 || df == 5);
    psu.dst_alpha[0] = blend_reads_src_alpha ? 0.f : (float)GX_BITS(gx.bp[0x42], 8, 1);
    psu.dst_alpha[1] = (float)GX_BITS(gx.bp[0x42], 0, 8) / 255.f;
    psu.zbias[0] = (float)(gx.bp[0xF4] & 0xFFFFFFu);
    upload_ubo(ubo_ps, PN_UBO_PS_BINDING, &psu, sizeof psu, &psu_last, &psu_have);
}

static void flush_batch(void);
static void efb_reinterpret(int to6);
static void on_bp(uint32_t reg, uint32_t old) {
    if (reg == 0x43) {
        /* El EFB guarda 24 bits por píxel; RGB8_Z24 los lee como R8 G8 B8 y
         * RGBA6_Z24 como R6 G6 B6 A6. Skyward Sword dibuja en RGB8, cambia a
         * RGBA6 y saca su máscara del desenfoque del alfa (y al revés): hay
         * que convertir lo que ya está dibujado, como la Wii y Dolphin. */
        unsigned was = GX_BITS(old, 0, 3), now = GX_BITS(gx.bp[0x43], 0, 3);
        if (was != now && was <= 1 && now <= 1) {
            flush_batch();
            efb_reinterpret(now == 1);
        }
        return;
    }
    if (reg >= 0xE0 && reg <= 0xE7) {
        uint32_t v = gx.bp[reg];
        unsigned i = (reg - 0xE0) / 2;
        int konst = GX_BITS(v, 23, 1);
        int16_t lo = (int16_t)(GX_BITS(v, 0, 11) << 5) >> 5, hi = (int16_t)(GX_BITS(v, 12, 11) << 5) >> 5;
        if (konst) {
            if (reg & 1) { tev_konst[i][2] = (uint8_t)lo; tev_konst[i][1] = (uint8_t)hi; }
            else { tev_konst[i][0] = (uint8_t)lo; tev_konst[i][3] = (uint8_t)hi; }
        } else {
            if (reg & 1) { tev_reg[i][2] = lo; tev_reg[i][1] = hi; }
            else { tev_reg[i][0] = lo; tev_reg[i][3] = hi; }
        }
        psu_dirty = 1;
    } else if (reg == 0xF3 || reg == 0xF4 || (reg >= 0xEE && reg <= 0xF2) || reg == 0x42 || reg == 0x41) {
        psu_dirty = 1;
    }
}

/* ---- estado de dibujo ----------------------------------------------------------- */
static GLenum blend_factor(unsigned f, int is_src, int dst_has_alpha) {
    switch (f) {
    case 0: return GL_ZERO;
    case 1: return GL_ONE;
    case 2: return is_src ? GL_DST_COLOR : GL_SRC_COLOR;
    case 3: return is_src ? GL_ONE_MINUS_DST_COLOR : GL_ONE_MINUS_SRC_COLOR;
    case 4: return GL_SRC_ALPHA;
    case 5: return GL_ONE_MINUS_SRC_ALPHA;
    case 6: return dst_has_alpha ? GL_DST_ALPHA : GL_ONE;
    default: return dst_has_alpha ? GL_ONE_MINUS_DST_ALPHA : GL_ZERO;
    }
}

static void apply_pe_state(void) {
    uint32_t z = gx.bp[0x40], cm = gx.bp[0x41];
    int dst_alpha = GX_BITS(gx.bp[0x43], 0, 3) == 1; /* RGBA6_Z24 */
    if (GX_BITS(z, 0, 1)) {
        static const GLenum f[8] = {GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS};
        gs_cap(GL_DEPTH_TEST, &gs.depth_test, 1);
        gs_depth_func(f[GX_BITS(z, 1, 3)]);
    } else {
        gs_cap(GL_DEPTH_TEST, &gs.depth_test, 0);
    }
    gs_depth_mask(GX_BITS(z, 4, 1) ? GL_TRUE : GL_FALSE);
    GLboolean cu = GX_BITS(cm, 3, 1) ? GL_TRUE : GL_FALSE, au = (GX_BITS(cm, 4, 1) && dst_alpha) ? GL_TRUE : GL_FALSE;
    gs_color_mask(cu, cu, cu, au);
    if (GX_BITS(cm, 11, 1)) { /* resta: dst - src */
        gs_cap(GL_BLEND, &gs.blend, 1);
        gs_blend_eq(GL_FUNC_REVERSE_SUBTRACT);
        gs_blend_func(GL_ONE, GL_ONE);
    } else if (GX_BITS(cm, 0, 1)) {
        gs_cap(GL_BLEND, &gs.blend, 1);
        gs_blend_eq(GL_FUNC_ADD);
        gs_blend_func(blend_factor(GX_BITS(cm, 8, 3), 1, dst_alpha), blend_factor(GX_BITS(cm, 5, 3), 0, dst_alpha));
    } else if (GX_BITS(cm, 1, 1)) {
        /* GLES no tiene logic op: solo CLEAR/COPY/SET, lo demás se dibuja normal */
        unsigned op = GX_BITS(cm, 12, 4);
        gs_cap(GL_BLEND, &gs.blend, 1);
        gs_blend_eq(GL_FUNC_ADD);
        if (op == 0) gs_blend_func(GL_ZERO, GL_ZERO);
        else if (op == 15) { glBlendColor(1, 1, 1, 1); gs_blend_func(GL_CONSTANT_COLOR, GL_ZERO); }
        else gs_blend_func(GL_ONE, GL_ZERO);
    } else {
        gs_cap(GL_BLEND, &gs.blend, 0);
    }
    /* recorte de caras: el frente de GX es horario en pantalla (y hacia abajo) */
    unsigned cull = GX_BITS(gx.bp[0x00], 14, 2);
    float sx = xff(0x101A), sy = xff(0x101B);
    int odd = (sx < 0) ^ (sy > 0);
    gs_front_face(odd ? GL_CW : GL_CCW);
    if (cull == 0) gs_cap(GL_CULL_FACE, &gs.cull, 0);
    else {
        gs_cap(GL_CULL_FACE, &gs.cull, 1);
        gs_cull_face(cull == 1 ? GL_FRONT : cull == 2 ? GL_BACK : GL_FRONT_AND_BACK);
    }
}

static void apply_viewport_scissor(void) {
    float s = cfg.efb_scale;
    float sx = xff(0x101A), sy = xff(0x101B), ox = xff(0x101D), oy = xff(0x101E);
    float ax = sx < 0 ? -sx : sx, ay = sy < 0 ? -sy : sy;
    gs_viewport((GLint)((ox - 342.f - ax) * s), (GLint)((oy - 342.f - ay) * s), (GLsizei)(2.f * ax * s), (GLsizei)(2.f * ay * s));
    uint32_t tl = gx.bp[0x20], br = gx.bp[0x21], off = gx.bp[0x59];
    int offx = (int)GX_BITS(off, 0, 10) * 2 - 342, offy = (int)GX_BITS(off, 10, 10) * 2 - 342;
    int x0 = (int)GX_BITS(tl, 12, 11) - 342 - offx, y0 = (int)GX_BITS(tl, 0, 11) - 342 - offy;
    int x1 = (int)GX_BITS(br, 12, 11) - 342 - offx + 1, y1 = (int)GX_BITS(br, 0, 11) - 342 - offy + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    gs_cap(GL_SCISSOR_TEST, &gs.scissor_test, 1);
    gs_scissor((GLint)(x0 * s), (GLint)(y0 * s), (GLsizei)((x1 > x0 ? x1 - x0 : 0) * s), (GLsizei)((y1 > y0 ? y1 - y0 : 0) * s));
}

/* ---- tiempos del hilo de la GPU (0.2.41): dónde se va el tiempo ----------------------- */
#include <time.h>
static uint64_t t_flush_ns, t_bind_ns, t_copy_ns, t_present_ns;
static unsigned n_bind;
static inline uint64_t gx_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
uint64_t gx_debug_ring_waits(void) { uint64_t w = pring_waits; pring_waits = 0; return w; }
void gx_debug_times2(uint64_t* draw, uint64_t* ubo, unsigned* ubo_up, unsigned* ubo_same) {
    *draw = t_draw_ns; *ubo = t_ubo_ns; *ubo_up = n_ubo_up; *ubo_same = n_ubo_same;
    t_draw_ns = t_ubo_ns = 0;
    n_ubo_up = n_ubo_same = 0;
}
void gx_debug_times(uint64_t* flush, uint64_t* bind, uint64_t* copy, uint64_t* present, unsigned* binds) {
    *flush = t_flush_ns; *bind = t_bind_ns; *copy = t_copy_ns; *present = t_present_ns; *binds = n_bind;
    t_flush_ns = t_bind_ns = t_copy_ns = t_present_ns = 0;
    n_bind = 0;
}

/* ---- lotes ------------------------------------------------------------------------ */
enum { CLASS_TRIS, CLASS_LINES, CLASS_POINTS };
/* Un lote acumula dibujos compatibles en RAM y se sube de una vez al
 * hacer flush: un solo mapeo de VBO y uno de IBO por lote (antes eran dos
 * por dibujo). El lote guarda su PROPIA copia del formato: el plan del
 * VAT se reconstruye en el mismo sitio cuando cambia el VCD, y un puntero
 * hacía que el lote pendiente se enviara con el formato del dibujo
 * siguiente (12 bytes por vértice leídos con paso 16). */
static uint8_t stage_v[VBO_SIZE];
static uint16_t stage_i[IBO_SIZE / 2];
static struct {
    int active, cls;
    int solo;         /* operación lógica leyendo una copia del EFB: un dibujo por lote */
    GxHostFormat fmt; /* copia inmutable */
    size_t vbytes;    /* bytes de vértices en stage_v */
    unsigned verts;   /* vértices en el lote */
    unsigned indices; /* índices en stage_i */
} batch;

static void bind_attributes(const GxHostFormat* f, size_t base) {
    /* con vértice base los punteros no cambian de lote a lote: solo con el formato */
    if (gs.have_attr && gs.attr_key == f->key && gs.attr_stride == f->stride && gs.attr_base == base &&
        memcmp(gs.attr_offset, f->offset, PN_VA_COUNT) == 0 && memcmp(gs.attr_comp, f->components, PN_VA_COUNT) == 0)
        return;
    uint32_t want = 0;
    for (unsigned a = 0; a < PN_VA_COUNT; a++)
        if (f->offset[a] != 0xFF) want |= 1u << a;
    for (unsigned a = 0; a < PN_VA_COUNT; a++) {
        uint32_t bit = 1u << a;
        if (!gs.have_attr || ((want ^ gs.attr_enabled) & bit)) {
            if (want & bit) glEnableVertexAttribArray(a); else glDisableVertexAttribArray(a);
        }
    }
    gs.attr_enabled = want;
    gs.have_attr = 1;
    gs.attr_key = f->key;
    gs.attr_stride = f->stride;
    gs.attr_base = base;
    memcpy(gs.attr_offset, f->offset, PN_VA_COUNT);
    memcpy(gs.attr_comp, f->components, PN_VA_COUNT);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    for (unsigned a = 0; a < PN_VA_COUNT; a++) {
        if (f->offset[a] == 0xFF) continue;
        const void* off = (const void*)(base + f->offset[a]);
        if (a == PN_VA_MTX || a == PN_VA_MTX2) glVertexAttribIPointer(a, 4, GL_UNSIGNED_BYTE, f->stride, off);
        else if (a == PN_VA_CLR0 || a == PN_VA_CLR1) glVertexAttribPointer(a, 4, GL_UNSIGNED_BYTE, GL_TRUE, f->stride, off);
        else glVertexAttribPointer(a, f->components[a], GL_FLOAT, GL_FALSE, f->stride, off);
    }
}

static void flush_batch_inner(void);
static void flush_batch(void) {
    if (!(batch.active && batch.indices && batch.vbytes)) { flush_batch_inner(); return; }
    uint64_t t0 = gx_now();
    flush_batch_inner();
    t_flush_ns += gx_now() - t0;
}
static void flush_batch_inner(void) {
    if (persistent && batch.active && batch.indices && batch.vbytes) {
        size_t ib = (size_t)batch.indices * 2, voff, ioff;
        const size_t stride = batch.fmt.stride ? batch.fmt.stride : 4u;
        uint8_t* v = pring_alloc(&pr_v, batch.vbytes, draw_base_vertex ? stride : 4u, &voff);
        uint8_t* i = v ? pring_alloc(&pr_i, ib, 4u, &ioff) : NULL;
        if (v && i) {
            memcpy(v, stage_v, batch.vbytes);
            memcpy(i, stage_i, ib);
            GLenum mode = batch.cls == CLASS_TRIS ? GL_TRIANGLES : batch.cls == CLASS_LINES ? GL_LINES : GL_POINTS;
            if (draw_base_vertex) {
                bind_attributes(&batch.fmt, 0);
                uint64_t td = gx_now();
                draw_base_vertex(mode, (GLsizei)batch.indices, GL_UNSIGNED_SHORT, (const void*)ioff, (GLint)(voff / stride));
                t_draw_ns += gx_now() - td;
            } else {
                bind_attributes(&batch.fmt, voff);
                uint64_t td = gx_now();
                glDrawElements(mode, (GLsizei)batch.indices, GL_UNSIGNED_SHORT, (const void*)ioff);
                t_draw_ns += gx_now() - td;
            }
            pn_gpu_stats.batches++;
        }
        batch.active = 0;
        batch.vbytes = 0;
        batch.verts = batch.indices = 0;
        return;
    }
    if (batch.active && batch.indices && batch.vbytes) {
        size_t ib = (size_t)batch.indices * 2;
        void* v = stream_map(GL_ARRAY_BUFFER, vbo, VBO_SIZE, &vbo_pos, batch.vbytes);
        if (v) {
            memcpy(v, stage_v, batch.vbytes);
            glUnmapBuffer(GL_ARRAY_BUFFER);
            size_t vbase = vbo_pos;
            vbo_pos += batch.vbytes;
            void* i = stream_map(GL_ELEMENT_ARRAY_BUFFER, ibo, IBO_SIZE, &ibo_pos, ib);
            if (i) {
                memcpy(i, stage_i, ib);
                glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER);
                glBindBuffer(GL_ARRAY_BUFFER, vbo);
                bind_attributes(&batch.fmt, vbase);
                GLenum mode = batch.cls == CLASS_TRIS ? GL_TRIANGLES : batch.cls == CLASS_LINES ? GL_LINES : GL_POINTS;
                uint64_t td = gx_now();
                glDrawElements(mode, (GLsizei)batch.indices, GL_UNSIGNED_SHORT, (const void*)ibo_pos);
                t_draw_ns += gx_now() - td;
                ibo_pos += ib;
                pn_gpu_stats.batches++;
            }
        }
    }
    batch.active = 0;
    batch.vbytes = 0;
    batch.verts = batch.indices = 0;
}

static unsigned index_count(unsigned prim, unsigned n) {
    switch (prim) {
    case GX_QUADS: case GX_QUADS2: return n / 4 * 6;
    case GX_TRIANGLES: return n / 3 * 3;
    case GX_TRISTRIP: case GX_TRIFAN: return n >= 3 ? (n - 2) * 3 : 0;
    case GX_LINES: return n / 2 * 2;
    case GX_LINESTRIP: return n >= 2 ? (n - 1) * 2 : 0;
    default: return n;
    }
}

static void write_indices(uint16_t* o, unsigned prim, unsigned n, unsigned b) {
    switch (prim) {
    case GX_QUADS: case GX_QUADS2:
        for (unsigned q = 0; q + 3 < n; q += 4) {
            *o++ = (uint16_t)(b + q); *o++ = (uint16_t)(b + q + 1); *o++ = (uint16_t)(b + q + 2);
            *o++ = (uint16_t)(b + q); *o++ = (uint16_t)(b + q + 2); *o++ = (uint16_t)(b + q + 3);
        }
        break;
    case GX_TRISTRIP:
        for (unsigned i = 2; i < n; i++) { /* alternar para mantener la orientación */
            if (i & 1) { *o++ = (uint16_t)(b + i - 1); *o++ = (uint16_t)(b + i - 2); }
            else { *o++ = (uint16_t)(b + i - 2); *o++ = (uint16_t)(b + i - 1); }
            *o++ = (uint16_t)(b + i);
        }
        break;
    case GX_TRIFAN:
        for (unsigned i = 2; i < n; i++) { *o++ = (uint16_t)b; *o++ = (uint16_t)(b + i - 1); *o++ = (uint16_t)(b + i); }
        break;
    case GX_LINESTRIP:
        for (unsigned i = 1; i < n; i++) { *o++ = (uint16_t)(b + i - 1); *o++ = (uint16_t)(b + i); }
        break;
    default:
        for (unsigned i = 0, m = index_count(prim, n); i < m; i++) *o++ = (uint16_t)(b + i);
        break;
    }
}

static int bind_state_for_draw(const GxDraw* d) {
    if (gx.dirty & (GX_DIRTY_MATRICES | GX_DIRTY_LIGHTS | GX_DIRTY_VIEWPORT | GX_DIRTY_TEXGEN)) vsu_dirty = 1;
    if (vsu_dirty || psu_dirty) {
        uint64_t tu = gx_now();
        if (vsu_dirty) { update_vs_uniforms(); vsu_dirty = 0; }
        if (psu_dirty) { update_ps_uniforms(); psu_dirty = 0; }
        t_ubo_ns += gx_now() - tu;
    }
    batch.solo = 0;
    {
        /* operación lógica sin framebuffer fetch: el shader lee el destino de
         * una copia del EFB hecha justo antes, y cada dibujo va solo en su lote
         * (el siguiente tiene que ver lo que dibujó este) */
        uint32_t cm = gx.bp[0x41];
        unsigned lop = GX_BITS(cm, 12, 4);
        int logic = !GX_BITS(cm, 0, 1) && GX_BITS(cm, 1, 1) && !GX_BITS(cm, 11, 1) && lop != 0 && lop != 3 && lop != 15;
        if (logic) {
            pn_gpu_stats.logic_draws++;
            if (fb_fetch_mode == 3 && scratch_fbo) {
                gs_cap(GL_SCISSOR_TEST, &gs.scissor_test, 0);
                glBindFramebuffer(GL_READ_FRAMEBUFFER, efb_fbo);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, scratch_fbo);
                glBlitFramebuffer(0, 0, efb_w, efb_h, 0, 0, efb_w, efb_h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
                glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo);
                gs_bind_tex(EFB_SCRATCH_UNIT, scratch_tex);
                pn_gpu_stats.logic_scratch_copies++;
                batch.solo = 1;
                gl_lost = 1; /* el recorte vuelve a ponerse abajo */
            }
        }
    }
    if (gl_lost || (gx.dirty & (GX_DIRTY_PE | GX_DIRTY_VIEWPORT))) apply_pe_state();
    if (gl_lost || (gx.dirty & (GX_DIRTY_VIEWPORT | GX_DIRTY_SCISSOR))) apply_viewport_scissor();
    gl_lost = 0;
    PnShaderKey key;
    pn_shader_key_from_state(&gx, d->fmt, &key);
    if (key.logic_op) key.fb_fetch = (uint8_t)fb_fetch_mode;
    Program* p = get_program(&key);
    if (!p) {
        /* sin programa (no compiló): mejor no dibujar que dibujar con el de antes */
        pn_gpu_stats.draws_without_program++;
        return 0;
    }
    gs_program(p->prog);
    /* texturas de las etapas que las usan */
    unsigned stages = GX_BITS(gx.bp[0], 10, 4) + 1;
    unsigned used = 0;
    for (unsigned st = 0; st < stages; st++) {
        uint32_t tref = gx.bp[0x28 + st / 2];
        unsigned sh = (st & 1) ? 12 : 0;
        if (GX_BITS(tref, sh + 6, 1)) used |= 1u << GX_BITS(tref, sh, 3);
    }
    for (unsigned m = 0; m < 8; m++)
        if (used & (1u << m)) bind_texture(m);
    gx.dirty = 0;
    return 1;
}

static int same_format(const GxHostFormat* a, const GxHostFormat* b) {
    return a->key == b->key && a->stride == b->stride && memcmp(a->offset, b->offset, sizeof a->offset) == 0 &&
           memcmp(a->components, b->components, sizeof a->components) == 0;
}

static void gles_draw(const GxDraw* d) {
    pn_gpu_stats.draws++;
    int cls = (d->primitive == GX_LINES || d->primitive == GX_LINESTRIP) ? CLASS_LINES : d->primitive == GX_POINTS ? CLASS_POINTS : CLASS_TRIS;
    unsigned nidx = index_count(d->primitive, d->count);
    if (!nidx) return;
    size_t vbytes = (size_t)d->count * d->fmt->stride;
    const size_t vmax = persistent ? PRING_V / PRING_SEGS : VBO_SIZE, imax = persistent ? PRING_I / PRING_SEGS : IBO_SIZE;
    if (vbytes > vmax || (size_t)nidx * 2 > imax) return; /* no cabe ni solo */
    /* ¿se puede añadir al lote actual? mismo estado, mismo formato completo, misma clase */
    int join = batch.active && !batch.solo && gx.dirty == 0 && !psu_dirty && batch.cls == cls && same_format(&batch.fmt, d->fmt) &&
               batch.verts + d->count <= 65535 && batch.vbytes + vbytes <= vmax &&
               ((size_t)batch.indices + nidx) * 2 <= imax;
    if (!join) {
        flush_batch();
        uint64_t tb = gx_now();
        int ok = bind_state_for_draw(d);
        t_bind_ns += gx_now() - tb;
        n_bind++;
        if (!ok) return; /* sin programa: este dibujo no se hace */
        batch.active = 1;
        batch.cls = cls;
        batch.fmt = *d->fmt;
    }
    memcpy(stage_v + batch.vbytes, d->vertices, vbytes);
    write_indices(stage_i + batch.indices, d->primitive, d->count, batch.verts);
    batch.vbytes += vbytes;
    batch.verts += d->count;
    batch.indices += nidx;
}

/* ---- copias del EFB y presentación ----------------------------------------------------- */
/* Capturas: lo que se manda a la pantalla en los cuadros 30, 150, 500, 1000,
 * 2000, 3000... (hasta 12) como captura-NNNNN.bmp. Sirve para ver qué dibuja
 * el juego cuando la consola muestra negro o algo raro. */
static void write_bmp(const char* path, const uint8_t* rgba, int w, int h) {
    FILE* f = fopen(path, "wb");
    if (!f) return;
    unsigned row = (unsigned)(w * 3 + 3) & ~3u, size = 54u + row * (unsigned)h;
    uint8_t hd[54] = {'B', 'M'};
    hd[2] = (uint8_t)size; hd[3] = (uint8_t)(size >> 8); hd[4] = (uint8_t)(size >> 16); hd[5] = (uint8_t)(size >> 24);
    hd[10] = 54; hd[14] = 40;
    hd[18] = (uint8_t)w; hd[19] = (uint8_t)(w >> 8); hd[22] = (uint8_t)h; hd[23] = (uint8_t)(h >> 8);
    hd[26] = 1; hd[28] = 24;
    fwrite(hd, 1, sizeof hd, f);
    uint8_t* line = calloc(1, row);
    for (int y = 0; y < h && line; y++) { /* glReadPixels ya da la fila de abajo primero, como BMP */
        const uint8_t* src = rgba + (size_t)y * (size_t)w * 4u;
        for (int x = 0; x < w; x++) { line[x * 3] = src[x * 4 + 2]; line[x * 3 + 1] = src[x * 4 + 1]; line[x * 3 + 2] = src[x * 4]; }
        fwrite(line, 1, row, f);
    }
    free(line);
    fclose(f);
}
static void maybe_capture(int x, int y, int w, int h) {
    static unsigned taken;
    unsigned f = (unsigned)pn_gpu_stats.frames + 1u;
    int due = f == 30u || f == 150u || f == 500u || (f % 1000u == 0u);
    if (!cfg.capture_dir || !due || taken >= 12u || w <= 0 || h <= 0) return;
    uint8_t* px = malloc((size_t)w * (size_t)h * 4u);
    if (!px) return;
    glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    char path[600];
    snprintf(path, sizeof path, "%s/captura-%05u.bmp", cfg.capture_dir, f);
    write_bmp(path, px, w, h);
    free(px);
    taken++;
    fprintf(stderr, "gx: captura del cuadro %u en %s\n", f, path);
}

static void present_xfb(int sx, int sy, int sw, int sh) {
    if (ftrace_on) {
        fprintf(stderr, "gx: cuadro %u:%s [%u dib] XFB (%d,%d %dx%d)\n", (unsigned)pn_gpu_stats.frames + 1u, ftrace,
                pn_gpu_stats.draws - ftrace_draws0, sx, sy, sw, sh);
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, efb_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    const GLenum color = GL_COLOR;
    glInvalidateFramebuffer(GL_DRAW_FRAMEBUFFER, 1, &color); /* no hay que leer el cuadro anterior */
    glDisable(GL_SCISSOR_TEST);
    /* encajar manteniendo 4:3 en el panel */
    int W = cfg.screen_w, H = cfg.screen_h;
    int dw = W, dh = W * sh / (sw ? sw : 1);
    if (dh > H) { dh = H; dw = H * sw / (sh ? sh : 1); }
    int dx = (W - dw) / 2, dy = (H - dh) / 2;
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    float s = cfg.efb_scale;
    /* el EFB tiene la fila 0 arriba: se voltea al copiar a pantalla */
    glBlitFramebuffer((GLint)(sx * s), (GLint)(sy * s), (GLint)((sx + sw) * s), (GLint)((sy + sh) * s),
                      dx, dy + dh, dx + dw, dy, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    maybe_capture(dx, dy, dw, dh);
    glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo);
    if (cfg.present) cfg.present();
    gx.frame++;
    pn_gpu_stats.frames++;
    gx.dirty |= GX_DIRTY_SCISSOR | GX_DIRTY_VIEWPORT;
    unsigned nf = (unsigned)pn_gpu_stats.frames + 1u;
    ftrace_on = nf == 1000u || nf == 1500u || nf == 2000u || nf == 2500u || nf == 3000u || nf == 4000u;
    ftrace_len = 0;
    ftrace[0] = 0;
    ftrace_draws0 = pn_gpu_stats.draws;
    ftrace_last_use = 0;
}

/* ---- pasadas auxiliares (0.2.46) ------------------------------------------------
 * Un triángulo que cubre la pantalla, sin atributos (VAO vacío). */
static const char* BLIT_VS =
    "#version 300 es\n"
    "out highp vec2 v_uv;\n"
    "void main() {\n"
    "  vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
    "  v_uv = p;\n"
    "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
/* Copia del EFB a textura con el formato de destino. flags: 1 profundidad,
 * 2 intensidad (YUV), 4 el EFB no tiene alfa (se lee 255). */
static const char* COPY_FS =
    "#version 300 es\n"
    "precision highp float;\nprecision highp int;\n"
    "uniform highp sampler2D u_color;\nuniform highp sampler2D u_depth;\n"
    "uniform vec4 u_rect;\nuniform int u_fmt;\nuniform int u_flags;\n"
    "in highp vec2 v_uv;\nout vec4 o;\n"
    "vec4 x4(uvec4 c) { return vec4(c >> 4u) * (17.0 / 255.0); }\n"
    "void main() {\n"
    "  vec2 uv = u_rect.xy + v_uv * u_rect.zw;\n"
    "  uvec4 t;\n"
    "  if ((u_flags & 1) != 0) {\n"
    "    ivec2 sz = textureSize(u_depth, 0);\n"
    "    ivec2 p = clamp(ivec2(uv * vec2(sz)), ivec2(0), sz - 1);\n"
    "    uint z = uint(clamp(texelFetch(u_depth, p, 0).r, 0.0, 1.0) * 16777215.0 + 0.5);\n"
    "    t = uvec4((z >> 16) & 255u, (z >> 8) & 255u, z & 255u, 255u);\n"
    "  } else {\n"
    "    t = uvec4(clamp(texture(u_color, uv), 0.0, 1.0) * 255.0 + 0.5);\n"
    "    if ((u_flags & 4) != 0) t.a = 255u;\n"
    "  }\n"
    "  if ((u_flags & 2) != 0) {\n"
    "    ivec3 c = ivec3(t.rgb);\n"
    "    ivec3 yuv = ivec3(((66 * c.r + 129 * c.g + 25 * c.b + 128) >> 8) + 16,\n"
    "                      ((-38 * c.r - 74 * c.g + 112 * c.b + 128) >> 8) + 128,\n"
    "                      ((112 * c.r - 94 * c.g - 18 * c.b + 128) >> 8) + 128);\n"
    "    t.rgb = uvec3(clamp(yuv, 0, 255));\n"
    "  }\n"
    "  vec4 f = vec4(t) / 255.0;\n"
    "  switch (u_fmt) {\n"
    "  case 0: o = x4(t.rrrr); break;\n"                       /* R4 -> I4 */
    "  case 1: case 8: o = f.rrrr; break;\n"                   /* R8 -> I8 */
    "  case 2: o = x4(t.rrra); break;\n"                       /* RA4 -> IA4 */
    "  case 3: o = f.rrra; break;\n"                           /* RA8 -> IA8 */
    "  case 4: {\n"                                            /* RGB565 */
    "    uvec3 q = uvec3(t.r >> 3, t.g >> 2, t.b >> 3);\n"
    "    o = vec4(vec3((q.r << 3) | (q.r >> 2), (q.g << 2) | (q.g >> 4), (q.b << 3) | (q.b >> 2)) / 255.0, 1.0);\n"
    "    break;\n"
    "  }\n"
    "  case 5:\n"                                              /* RGB5A3 */
    "    if (t.a > 224u) {\n"
    "      uvec3 q = t.rgb >> 3;\n"
    "      o = vec4(vec3((q << 3) | (q >> 2)) / 255.0, 1.0);\n"
    "    } else {\n"
    "      uvec3 q = t.rgb >> 4;\n"
    "      uint a = t.a >> 5;\n"
    "      o = vec4(vec3(q * 17u) / 255.0, float((a << 5) | (a << 2) | (a >> 1)) / 255.0);\n"
    "    }\n"
    "    break;\n"
    "  case 7: o = f.aaaa; break;\n"                           /* A8 */
    "  case 9: o = f.gggg; break;\n"                           /* G8 */
    "  case 10: o = f.bbbb; break;\n"                          /* B8 */
    "  case 11: o = f.rrrg; break;\n"                          /* RG8 */
    "  case 12: o = f.gggb; break;\n"                          /* GB8 */
    "  default: o = f; break;\n"                               /* RGBA8 */
    "  }\n"
    "}\n";
/* Reinterpretar el EFB: los mismos 24 bits como R8 G8 B8 o R6 G6 B6 A6. */
static const char* REINT_FS =
    "#version 300 es\n"
    "precision highp float;\nprecision highp int;\n"
    "uniform highp sampler2D u_src;\nuniform int u_to6;\n"
    "out vec4 o;\n"
    "void main() {\n"
    "  uvec4 c = uvec4(clamp(texelFetch(u_src, ivec2(gl_FragCoord.xy), 0), 0.0, 1.0) * 255.0 + 0.5);\n"
    "  if (u_to6 != 0) {\n"
    "    uint v = (c.r << 16) | (c.g << 8) | c.b;\n"
    "    uvec4 q = uvec4((v >> 18) & 63u, (v >> 12) & 63u, (v >> 6) & 63u, v & 63u);\n"
    "    o = vec4((q << 2) | (q >> 4)) / 255.0;\n"
    "  } else {\n"
    "    uvec4 q = c >> 2;\n"
    "    uint v = (q.r << 18) | (q.g << 12) | (q.b << 6) | q.a;\n"
    "    o = vec4(float((v >> 16) & 255u), float((v >> 8) & 255u), float(v & 255u), 255.0) / 255.0;\n"
    "  }\n"
    "}\n";

/* nombre exacto en la lista de extensiones (no un prefijo de otra) */
static int has_ext(const char* list, const char* name) {
    size_t n = strlen(name);
    for (const char* p = list; p && (p = strstr(p, name)) != NULL; p += n)
        if ((p == list || p[-1] == ' ') && (p[n] == ' ' || p[n] == 0)) return 1;
    return 0;
}

/* textura GL de la copia del EFB que vive en addr (pruebas) */
unsigned gx_gles_debug_copy_texture(uint32_t addr) {
    TexEntry* e = tex_slot(addr);
    return e->tex && e->from_efb && e->addr == addr ? e->tex : 0;
}
int gx_gles_debug_fetch_mode(void) { return fb_fetch_mode; }

static GLuint link_simple(const char* vs, const char* fs) {
    GLuint p = glCreateProgram(), v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetProgramInfoLog(p, sizeof log, NULL, log);
        fprintf(stderr, "gx_gles: programa auxiliar no enlaza:\n%s\n", log);
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

static void efb_reinterpret(int to6) {
    if (!reint_prog || !scratch_fbo) return;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, efb_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, scratch_fbo);
    glDisable(GL_SCISSOR_TEST);
    glBlitFramebuffer(0, 0, efb_w, efb_h, 0, 0, efb_w, efb_h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, efb_w, efb_h);
    glUseProgram(reint_prog);
    glUniform1i(reint_u_to6, to6);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, scratch_tex);
    glBindVertexArray(blit_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(vao);
    gs_reset();
    gl_lost = 1;
    pn_gpu_stats.efb_reinterprets++;
    ftrace_add(" [%u dib] reinterpreta a %s", pn_gpu_stats.draws - ftrace_draws0, to6 ? "RGBA6" : "RGB8");
}

static void gles_efb_copy_inner(void);
static void gles_efb_copy(void) {
    flush_batch();
    uint64_t t0 = gx_now();
    int xfb = GX_BITS(gx.bp[0x52], 14, 1);
    gles_efb_copy_inner();
    gs_reset(); /* la copia (y el presentar) tocan GL directamente */
    gl_lost = 1;
    uint64_t dt = gx_now() - t0;
    if (xfb) t_present_ns += dt; else t_copy_ns += dt;
}
static void gles_efb_copy_inner(void) {
    uint32_t src = gx.bp[0x49], size = gx.bp[0x4A], trig = gx.bp[0x52];
    int sx = (int)GX_BITS(src, 0, 10), sy = (int)GX_BITS(src, 10, 10);
    int sw = (int)GX_BITS(size, 0, 10) + 1, sh = (int)GX_BITS(size, 10, 10) + 1;
    uint32_t dest = (gx.bp[0x4B] & 0xFFFFFFu) << 5;
    pn_gpu_stats.efb_copies++;
    float s = cfg.efb_scale;

    if (GX_BITS(trig, 14, 1)) {
        present_xfb(sx, sy, sw, sh);
    } else {
        /* a textura: queda en la GPU con la dirección de destino como clave */
        int half = GX_BITS(trig, 9, 1);
        ftrace_add(" [%u dib] copia (%d,%d %dx%d)->%08X fmt %u pf %u%s%s%s", pn_gpu_stats.draws - ftrace_draws0, sx, sy, sw,
                   sh, dest, (GX_BITS(trig, 3, 4) >> 1) | ((GX_BITS(trig, 3, 4) & 1u) << 3), GX_BITS(gx.bp[0x43], 0, 3),
                   half ? " mitad" : "", GX_BITS(trig, 11, 1) ? " borra" : "",
                   GX_BITS(trig, 15, 1) && GX_BITS(trig, 16, 1) ? " intensidad" : "");
        ftrace_last_use = 0;
        int tw = half ? sw / 2 : sw, th = half ? sh / 2 : sh;
        TexEntry* e = tex_slot(dest);
        if (e->tex && (!e->from_efb || e->w != (unsigned)tw || e->h != (unsigned)th)) tex_free(e);
        int fresh = !e->tex;
        if (fresh) {
            glGenTextures(1, &e->tex);
            glBindTexture(GL_TEXTURE_2D, e->tex);
            glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, (GLsizei)(tw * s), (GLsizei)(th * s));
            e->bytes = (size_t)(tw * s) * (size_t)(th * s) * 4;
            pn_gpu_stats.texture_bytes += e->bytes;
            pn_gpu_stats.efb_copy_bytes += e->bytes;
        }
        e->addr = dest; e->w = (unsigned)tw; e->h = (unsigned)th; e->from_efb = 1; e->used_frame = gx.frame;
        e->ram_len = efb_copy_ram_size(trig, (unsigned)tw, (unsigned)th);
        e->ram_hash = efb_dest_hash(dest, e->ram_len);
        e->checked_frame = gx.frame;
        e->tex_gen = gx.tex_gen;
        if (fresh) tex_evict_if_needed(); /* la copia nueva está en uso: no se expulsa a sí misma */
        static GLuint copy_fbo;
        if (!copy_fbo) glGenFramebuffers(1, &copy_fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, copy_fbo);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, e->tex, 0);
        unsigned pf = GX_BITS(gx.bp[0x43], 0, 3);
        unsigned tp = GX_BITS(trig, 3, 4), real = (tp >> 1) | ((tp & 1u) << 3);
        int depth = pf == 3; /* Z24: se copia la profundidad */
        int yuv = !depth && GX_BITS(trig, 15, 1) && GX_BITS(trig, 16, 1);
        /* Formato del destino (como el TextureConverterShaderGen de Dolphin,
         * reescrito): la textura guarda lo que el juego leería al muestrearla,
         * p. ej. GB8 leída como IA8 = (G, G, G, B). RGBA8 sin conversión y en
         * color sigue con el blit de siempre, que es lo más barato. */
        if (copy_prog && (depth || yuv || real != 6)) {
            glBindFramebuffer(GL_FRAMEBUFFER, copy_fbo);
            glDisable(GL_SCISSOR_TEST);
            glDisable(GL_BLEND);
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_CULL_FACE);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glViewport(0, 0, (GLsizei)(tw * s), (GLsizei)(th * s));
            glUseProgram(copy_prog);
            glBindVertexArray(blit_vao);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, efb_color);
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, efb_depth);
            glUniform4f(copy_u_rect, sx * s / (float)efb_w, sy * s / (float)efb_h, sw * s / (float)efb_w,
                        sh * s / (float)efb_h);
            glUniform1i(copy_u_fmt, (GLint)real);
            glUniform1i(copy_u_flags, (depth ? 1 : 0) | (yuv ? 2 : 0) | (pf != 1 ? 4 : 0));
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glBindVertexArray(vao);
            glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo);
            pn_gpu_stats.efb_copy_converted++;
            if (depth) pn_gpu_stats.efb_depth_copies++;
            gx.dirty |= GX_DIRTY_SCISSOR | GX_DIRTY_TEXTURES; /* PE y viewport: gl_lost en gles_efb_copy */
            goto copied;
        }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, efb_fbo);
        glDisable(GL_SCISSOR_TEST);
        glBlitFramebuffer((GLint)(sx * s), (GLint)(sy * s), (GLint)((sx + sw) * s), (GLint)((sy + sh) * s),
                          0, 0, (GLint)(tw * s), (GLint)(th * s), GL_COLOR_BUFFER_BIT, GL_LINEAR);
        /* EFB sin alfa (RGB8_Z24, el habitual): el hardware lee alfa = 255. El
         * canal alfa de nuestro EFB guarda lo que quedó de un formato con alfa
         * (a menudo 0) y la textura copiada salía transparente: al devolver al
         * EFB la zona guardada (Skyward Sword lo hace con la zona de trabajo
         * del resplandor en 336,224) no se pintaba nada y quedaba el rectángulo
         * negro. Se fuerza alfa = 1 en la copia. */
        if (pf != 1) {
            glBindFramebuffer(GL_FRAMEBUFFER, copy_fbo);
            glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
            glClearColor(0.f, 0.f, 0.f, 1.f);
            glClear(GL_COLOR_BUFFER_BIT);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            pn_gpu_stats.efb_alpha_fixes++;
            gx.dirty |= GX_DIRTY_PE; /* la máscara de color vuelve con el siguiente dibujo */
        }
        glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo);
        gx.dirty |= GX_DIRTY_SCISSOR | GX_DIRTY_TEXTURES;
    copied:
        /* efb_copy_to_ram (fase 2): glReadPixels a un PBO y codificar al
         * formato de GX en el destino, solo para juegos que lo necesiten */
    }
    if (GX_BITS(trig, 11, 1)) { /* borrar el EFB después de copiar */
        /* Solo el rectángulo copiado y con los permisos del PE (como el GX y
         * Dolphin): color si colorupdate, alfa si alphaupdate, profundidad si
         * zmode.update. Sin alfa en el formato del EFB, el alfa queda a 1.
         * Antes se borraba toda la imagen con todas las máscaras abiertas. */
        uint32_t ar = gx.bp[0x4F], gb = gx.bp[0x50], z = gx.bp[0x51] & 0xFFFFFFu, cm = gx.bp[0x41];
        int has_alpha = GX_BITS(gx.bp[0x43], 0, 3) == 1; /* RGBA6_Z24 */
        GLboolean cu = GX_BITS(cm, 3, 1) ? GL_TRUE : GL_FALSE;
        GLboolean au = (!has_alpha || GX_BITS(cm, 4, 1)) ? GL_TRUE : GL_FALSE;
        GLboolean zu = GX_BITS(gx.bp[0x40], 4, 1) ? GL_TRUE : GL_FALSE;
        if (cu || au || zu) {
            int x0 = (int)(sx * s), y0 = (int)(sy * s);
            int x1 = (int)((sx + sw) * s + 0.5f), y1 = (int)((sy + sh) * s + 0.5f);
            if (x1 > efb_w) x1 = efb_w;
            if (y1 > efb_h) y1 = efb_h;
            glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo);
            glEnable(GL_SCISSOR_TEST);
            glScissor(x0, y0, x1 > x0 ? x1 - x0 : 0, y1 > y0 ? y1 - y0 : 0);
            glColorMask(cu, cu, cu, au);
            glDepthMask(zu);
            glClearColor((float)GX_BITS(ar, 0, 8) / 255.f, (float)GX_BITS(gb, 8, 8) / 255.f, (float)GX_BITS(gb, 0, 8) / 255.f,
                         has_alpha ? (float)GX_BITS(ar, 8, 8) / 255.f : 1.f);
            glClearDepthf((float)z / 16777215.f);
            glClear((cu || au ? GL_COLOR_BUFFER_BIT : 0u) | (zu ? GL_DEPTH_BUFFER_BIT : 0u));
        }
        /* el siguiente dibujo vuelve a poner sus máscaras y su recorte */
        gx.dirty |= GX_DIRTY_PE | GX_DIRTY_SCISSOR;
    }
}

static void gles_sync(void) { flush_batch(); }

static GxBackend gles_backend = {gles_draw, gles_efb_copy, on_bp, gles_sync};
const GxBackend* gx_gles_backend(void) { return &gles_backend; }

int gx_gles_init(const PnGlesConfig* c) {
    cfg = *c;
    if (cfg.efb_scale <= 0) cfg.efb_scale = 1.0f;
    efb_w = (int)(640 * cfg.efb_scale);
    efb_h = (int)(528 * cfg.efb_scale);
    /* 0.2.46: color y profundidad del EFB como texturas, para leerlos en las
     * copias con formato, en la reinterpretación y en las copias de Z */
    glGenFramebuffers(1, &efb_fbo);
    glGenTextures(1, &efb_color);
    glBindTexture(GL_TEXTURE_2D, efb_color);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, efb_w, efb_h);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenTextures(1, &efb_depth);
    glBindTexture(GL_TEXTURE_2D, efb_depth);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH_COMPONENT24, efb_w, efb_h);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, efb_color, 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, efb_depth, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "gx_gles: EFB incompleto\n");
        return -1;
    }
    /* copia de trabajo del EFB: reinterpretar y operaciones lógicas sin fetch */
    glGenTextures(1, &scratch_tex);
    glBindTexture(GL_TEXTURE_2D, scratch_tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, efb_w, efb_h);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &scratch_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, scratch_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, scratch_tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) scratch_fbo = 0;
    glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo);
    glGenVertexArrays(1, &blit_vao);
    copy_prog = link_simple(BLIT_VS, COPY_FS);
    if (copy_prog) {
        glUseProgram(copy_prog);
        glUniform1i(glGetUniformLocation(copy_prog, "u_color"), 0);
        glUniform1i(glGetUniformLocation(copy_prog, "u_depth"), 1);
        copy_u_rect = glGetUniformLocation(copy_prog, "u_rect");
        copy_u_fmt = glGetUniformLocation(copy_prog, "u_fmt");
        copy_u_flags = glGetUniformLocation(copy_prog, "u_flags");
    }
    reint_prog = link_simple(BLIT_VS, REINT_FS);
    if (reint_prog) {
        glUseProgram(reint_prog);
        glUniform1i(glGetUniformLocation(reint_prog, "u_src"), 0);
        reint_u_to6 = glGetUniformLocation(reint_prog, "u_to6");
    }
    glUseProgram(0);
    {
        const char* ext = (const char*)glGetString(GL_EXTENSIONS);
        const char* env = getenv("PN_FB_FETCH");
        fb_fetch_mode = 3;
        if (has_ext(ext, "GL_EXT_shader_framebuffer_fetch")) fb_fetch_mode = 1;
        else if (has_ext(ext, "GL_ARM_shader_framebuffer_fetch")) fb_fetch_mode = 2;
        if (env && *env >= '1' && *env <= '3') fb_fetch_mode = *env - '0';
        fprintf(stderr, "gx_gles: copias con formato %s, reinterpretar EFB %s, operaciones lógicas %s\n",
                copy_prog ? "sí" : "NO", reint_prog && scratch_fbo ? "sí" : "NO",
                fb_fetch_mode == 1 ? "con EXT_shader_framebuffer_fetch" : fb_fetch_mode == 2 ? "con ARM_shader_framebuffer_fetch"
                                                                         : "con copia del EFB");
    }
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, VBO_SIZE, NULL, GL_STREAM_DRAW);
    glGenBuffers(1, &ibo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, IBO_SIZE, NULL, GL_STREAM_DRAW);
    {
        const char* ext = (const char*)glGetString(GL_EXTENSIONS);
        typedef void (*BufferStorageFn)(GLenum, GLsizeiptr, const void*, GLbitfield);
        BufferStorageFn bs = (ext && strstr(ext, "GL_EXT_buffer_storage") && cfg.get_proc)
                                 ? (BufferStorageFn)cfg.get_proc("glBufferStorageEXT") : NULL;
        if (bs) {
            GLbitfield fl = GL_MAP_WRITE_BIT | PN_MAP_PERSISTENT | PN_MAP_COHERENT;
            GLuint nv, ni;
            glGenBuffers(1, &nv);
            glBindBuffer(GL_ARRAY_BUFFER, nv);
            bs(GL_ARRAY_BUFFER, PRING_V, NULL, fl);
            void* pv = glMapBufferRange(GL_ARRAY_BUFFER, 0, PRING_V, fl);
            glGenBuffers(1, &ni);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ni);
            bs(GL_ELEMENT_ARRAY_BUFFER, PRING_I, NULL, fl);
            void* pi = glMapBufferRange(GL_ELEMENT_ARRAY_BUFFER, 0, PRING_I, fl);
            if (pv && pi && glGetError() == GL_NO_ERROR) {
                glDeleteBuffers(1, &vbo);
                glDeleteBuffers(1, &ibo);
                vbo = nv; ibo = ni;
                pr_v.ptr = pv; pr_v.size = PRING_V;
                pr_i.ptr = pi; pr_i.size = PRING_I;
                persistent = 1;
                /* uniformes en otro anillo persistente */
                GLuint nu;
                glGenBuffers(1, &nu);
                glBindBuffer(GL_UNIFORM_BUFFER, nu);
                bs(GL_UNIFORM_BUFFER, PRING_U, NULL, fl);
                void* pu = glMapBufferRange(GL_UNIFORM_BUFFER, 0, PRING_U, fl);
                if (pu && glGetError() == GL_NO_ERROR) {
                    ubo_ring = nu;
                    pr_u.ptr = pu; pr_u.size = PRING_U;
                    glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &ubo_align);
                    if (ubo_align < 4) ubo_align = 4;
                } else {
                    glDeleteBuffers(1, &nu);
                }
            } else {
                glDeleteBuffers(1, &nv);
                glDeleteBuffers(1, &ni);
                glBindBuffer(GL_ARRAY_BUFFER, vbo);
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
            }
        }
        /* dibujar con vértice base: los punteros de atributos solo cambian con el formato */
        if (cfg.get_proc) {
            const char* ver = (const char*)glGetString(GL_VERSION);
            int es32 = ver && (strstr(ver, "OpenGL ES 3.2") != NULL);
            if (es32) draw_base_vertex = (DrawBaseVertexFn)cfg.get_proc("glDrawElementsBaseVertex");
            if (!draw_base_vertex && ext && strstr(ext, "GL_EXT_draw_elements_base_vertex"))
                draw_base_vertex = (DrawBaseVertexFn)cfg.get_proc("glDrawElementsBaseVertexEXT");
            if (!draw_base_vertex && ext && strstr(ext, "GL_OES_draw_elements_base_vertex"))
                draw_base_vertex = (DrawBaseVertexFn)cfg.get_proc("glDrawElementsBaseVertexOES");
        }
        if (!persistent) draw_base_vertex = NULL; /* solo se usa con el anillo persistente */
        fprintf(stderr, "gx_gles: búferes de vértices %s, uniformes %s (alineación %d), vértice base %s\n",
                persistent ? "persistentes (GL_EXT_buffer_storage)" : "con mapeo por lote",
                ubo_ring ? "en anillo persistente" : "con glBufferData", (int)ubo_align, draw_base_vertex ? "sí" : "no");
    }
    glGenBuffers(1, &ubo_vs);
    glGenBuffers(1, &ubo_ps);
    glBindBuffer(GL_UNIFORM_BUFFER, ubo_vs);
    glBufferData(GL_UNIFORM_BUFFER, sizeof vsu, NULL, GL_STREAM_DRAW);
    glBindBuffer(GL_UNIFORM_BUFFER, ubo_ps);
    glBufferData(GL_UNIFORM_BUFFER, sizeof psu, NULL, GL_STREAM_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, PN_UBO_VS_BINDING, ubo_vs);
    glBindBufferBase(GL_UNIFORM_BUFFER, PN_UBO_PS_BINDING, ubo_ps);
    glDisable(GL_DITHER);
    if (cfg.shader_cache_dir) {
        char path[1024];
        snprintf(path, sizeof path, "%s/precache2.keys", cfg.shader_cache_dir);
        precache_list = fopen(path, "ab");
    }
    gs_reset();
    gl_lost = 1;
    vsu_have = psu_have = 0;
    return 0;
}

void gx_gles_shutdown(void) {
    flush_batch();
    if (precache_list) fclose(precache_list);
    precache_list = NULL;
    for (unsigned i = 0; i < TEX_CAP; i++) if (textures[i].tex) tex_free(&textures[i]);
    for (unsigned i = 0; i < PROG_CAP; i++) if (programs[i].prog) glDeleteProgram(programs[i].prog);
    memset(programs, 0, sizeof programs);
    program_count = 0;
}
