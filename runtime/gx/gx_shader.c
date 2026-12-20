/* gx_shader.c — generador de shaders GLSL ES 3.00 para TEV, iluminación y
 * generación de coordenadas de textura de GX.
 *
 * Pocket Native GC/Wii — GPL-3.0-or-later.
 * Semántica de TEV según YAGCD, libogc y la documentación de Dolphin (las
 * fórmulas se reescribieron aquí; no se copia código de Dolphin).
 *
 * Decisiones para la Mali-G31 (Bifrost, 2 núcleos):
 *  - Un shader especializado por configuración, sin ramas ni bucles: la
 *    Mali-G31 paga caro el control de flujo divergente y los uber-shaders
 *    (como el de NWiiRecomp) llevan cientos de instrucciones muertas.
 *  - Fragmento en mediump: Bifrost hace fp16 al doble de ritmo, y 8 bits
 *    de color de TEV caben de sobra en 10 bits de mantisa.
 *  - Iluminación y texgen por vértice (como el hardware real), nunca por
 *    píxel.
 *  - `discard` solo si la prueba de alfa puede fallar: un discard apaga el
 *    early-Z y en una GPU por tiles eso cuesta mucho.
 */
#include "gx_shader.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* ---- clave -------------------------------------------------------------- */
static uint32_t xf(const GxState* s, unsigned reg) { return s->xf_regs[reg - 0x1000]; }

/* Prueba de alfa que siempre pasa: no hace falta discard. */
static int alpha_always_passes(uint32_t af) {
    unsigned c0 = GX_BITS(af, 16, 3), c1 = GX_BITS(af, 19, 3), logic = GX_BITS(af, 22, 2);
    int a0 = c0 == 7, a1 = c1 == 7, n0 = c0 == 0, n1 = c1 == 0;
    switch (logic) {
    case 0: return a0 && a1;           /* AND */
    case 1: return a0 || a1;           /* OR  */
    case 2: return (a0 && n1) || (n0 && a1); /* XOR */
    default: return (a0 && a1) || (n0 && n1); /* XNOR */
    }
}

void pn_shader_key_from_state(const GxState* s, const GxHostFormat* fmt, PnShaderKey* k) {
    memset(k, 0, sizeof(*k));
    for (unsigned i = 0; i < PN_VA_COUNT; i++)
        if (fmt->offset[i] != 0xFF) k->attrs |= 1u << i;

    uint32_t gen = s->bp[0x00];
    k->num_texgens = (uint8_t)GX_BITS(gen, 0, 4);
    k->num_chans = (uint8_t)GX_BITS(gen, 4, 3);
    if (k->num_chans > 2) k->num_chans = 2;
    k->num_stages = (uint8_t)(GX_BITS(gen, 10, 4) + 1);
    k->dual_tex = (uint8_t)(xf(s, 0x1012) & 1);

    for (unsigned i = 0; i < 2; i++) {
        k->chan[i] = xf(s, 0x100E + i) & 0x7FFFu;
        k->chan[2 + i] = xf(s, 0x1010 + i) & 0x7FFFu;
    }
    for (unsigned i = 0; i < k->num_texgens && i < 8; i++) {
        k->texgen[i] = xf(s, 0x1040 + i) & 0x3FFFFu;
        k->posttex[i] = k->dual_tex ? (xf(s, 0x1050 + i) & 0x13Fu) : 0;
    }
    for (unsigned i = 0; i < k->num_stages; i++) {
        k->color_env[i] = s->bp[0xC0 + 2 * i] & 0xFFFFFFu;
        k->alpha_env[i] = s->bp[0xC1 + 2 * i] & 0xFFFFFFu;
        uint32_t tref = s->bp[0x28 + i / 2];
        unsigned sh = (i & 1) ? 12 : 0;
        k->order[i] = (uint16_t)GX_BITS(tref, sh, 10);
        uint32_t ks = s->bp[0xF6 + i / 2];
        unsigned ksh = (i & 1) ? 14 : 4;
        k->ksel[i] = (uint16_t)GX_BITS(ks, ksh, 10);
    }
    for (unsigned t = 0; t < 4; t++) {
        k->swap[t][0] = (uint8_t)GX_BITS(s->bp[0xF6 + 2 * t], 0, 2);
        k->swap[t][1] = (uint8_t)GX_BITS(s->bp[0xF6 + 2 * t], 2, 2);
        k->swap[t][2] = (uint8_t)GX_BITS(s->bp[0xF7 + 2 * t], 0, 2);
        k->swap[t][3] = (uint8_t)GX_BITS(s->bp[0xF7 + 2 * t], 2, 2);
    }
    uint32_t af = s->bp[0xF3];
    k->alpha_func = af & 0xFF0000u;
    k->alpha_test = !alpha_always_passes(af);
    k->fog = (uint8_t)GX_BITS(s->bp[0xF1], 21, 3) | (uint8_t)(GX_BITS(s->bp[0xF1], 20, 1) << 3);
    /* Operación lógica del PE (sin mezcla ni resta): GLES no la tiene. CLEAR,
     * COPY y SET se hacen con la mezcla; las demás (OR, AND, XOR...) las hace
     * el shader leyendo el destino. El backend dice cómo leerlo (fb_fetch). */
    uint32_t cm = s->bp[0x41];
    unsigned lop = GX_BITS(cm, 12, 4);
    if (!GX_BITS(cm, 0, 1) && GX_BITS(cm, 1, 1) && !GX_BITS(cm, 11, 1) && lop != 0 && lop != 3 && lop != 15)
        k->logic_op = (uint8_t)(lop + 1);
    /* textura Z: la última muestra de textura cambia la profundidad */
    unsigned zop = GX_BITS(s->bp[0xF5], 2, 2), ztype = GX_BITS(s->bp[0xF5], 0, 2);
    if (zop == 1 || zop == 2) k->ztex = (uint8_t)(zop | (ztype << 2));
}

uint64_t pn_shader_key_hash(const PnShaderKey* k) {
    const uint8_t* p = (const uint8_t*)k;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < sizeof(*k); i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

/* ---- escritor de texto -------------------------------------------------- */
typedef struct { char* p; size_t n, cap; int overflow; } Out;
static void put(Out* o, const char* fmt, ...) {
    if (o->overflow) return;
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(o->p + o->n, o->cap - o->n, fmt, ap);
    va_end(ap);
    if (w < 0 || (size_t)w >= o->cap - o->n) { o->overflow = 1; return; }
    o->n += (size_t)w;
}

static const char* UBO_VS =
    "layout(std140) uniform VS {\n"
    "  vec4 u_posmtx[64];\n  vec4 u_nrmmtx[96];\n  vec4 u_postmtx[64];\n"
    "  vec4 u_lcol[8]; vec4 u_lcos[8]; vec4 u_ldist[8]; vec4 u_lpos[8]; vec4 u_ldir[8];\n"
    "  vec4 u_amb[2]; vec4 u_mat[2];\n  mat4 u_proj;\n  vec4 u_depth;\n  ivec4 u_defmtx[4];\n};\n";

static const char* UBO_PS =
    "layout(std140) uniform PS {\n"
    "  vec4 u_reg[4]; vec4 u_konst[4]; vec4 u_aref; vec4 u_fog; vec4 u_fogcol; vec4 u_dstalpha; highp vec4 u_zbias;\n};\n";

/* ---- shader de vértices ---------------------------------------------------- */
static int has(const PnShaderKey* k, unsigned va) { return (k->attrs >> va) & 1u; }

static void emit_channel(Out* o, const PnShaderKey* k, unsigned ci, int alpha) {
    /* ci: 0 o 1; alpha: 0 color, 1 alfa */
    uint32_t c = k->chan[ci + 2 * (unsigned)alpha];
    int matsrc = c & 1, enable = (c >> 1) & 1, ambsrc = (c >> 6) & 1;
    unsigned diff = GX_BITS(c, 7, 2), attn_en = GX_BITS(c, 9, 1), attn_spot = GX_BITS(c, 10, 1);
    unsigned mask = GX_BITS(c, 2, 4) | (GX_BITS(c, 11, 4) << 4);
    const char* sw = alpha ? "a" : "rgb";
    const char* vtype = alpha ? "float" : "vec3";
    int vcol = has(k, PN_VA_CLR0 + ci);
    const char* msrc = matsrc ? (vcol ? (ci ? "a_clr1" : "a_clr0") : "vec4(1.0)") : (ci ? "u_mat[1]" : "u_mat[0]");
    put(o, "  {\n    %s mat = %s.%s;\n", vtype, msrc, sw);
    if (!enable) {
        put(o, "    v_col%u.%s = mat;\n  }\n", ci, sw);
        return;
    }
    if (ambsrc && vcol) put(o, "    %s lit = a_clr%u.%s;\n", vtype, ci, sw);
    else put(o, "    %s lit = u_amb[%u].%s;\n", vtype, ci, sw);
    for (unsigned l = 0; l < 8; l++) {
        if (!(mask & (1u << l))) continue;
        put(o, "    { vec3 ld = u_lpos[%u].xyz - vpos; float dist2 = dot(ld, ld); float dist = sqrt(dist2); ld /= max(dist, 1e-6);\n", l);
        if (!attn_en) {
            put(o, "      float attn = 1.0;\n");
        } else if (attn_spot) {
            put(o, "      float cs = max(0.0, dot(ld, u_ldir[%u].xyz));\n"
                   "      float attn = max(0.0, dot(u_lcos[%u].xyz, vec3(1.0, cs, cs*cs))) / max(1e-6, dot(u_ldist[%u].xyz, vec3(1.0, dist, dist2)));\n", l, l, l);
        } else {
            /* especular: usa la dirección (medio vector) de la luz */
            put(o, "      float sp = dot(vnrm, ld) >= 0.0 ? max(0.0, dot(vnrm, u_ldir[%u].xyz)) : 0.0;\n"
                   "      float attn = max(0.0, dot(u_lcos[%u].xyz, vec3(1.0, sp, sp*sp))) / max(1e-6, dot(u_ldist[%u].xyz, vec3(1.0, sp, sp*sp)));\n", l, l, l);
        }
        const char* d = diff == 0 ? "1.0" : diff == 1 ? "dot(vnrm, ld)" : "max(0.0, dot(vnrm, ld))";
        put(o, "      lit += attn * %s * u_lcol[%u].%s; }\n", d, l, sw);
    }
    put(o, "    v_col%u.%s = mat * clamp(lit, 0.0, 1.0);\n  }\n", ci, sw);
}

size_t pn_shader_vertex(const PnShaderKey* k, char* buf, size_t cap) {
    Out o = {buf, 0, cap, 0};
    put(&o, "#version 300 es\nprecision highp float;\nprecision highp int;\n%s", UBO_VS);
    put(&o, "in vec3 a_pos;\n");
    if (has(k, PN_VA_NRM)) put(&o, "in vec3 a_nrm;\n");
    if (has(k, PN_VA_BIN)) put(&o, "in vec3 a_bin;\nin vec3 a_tan;\n");
    if (has(k, PN_VA_CLR0)) put(&o, "in vec4 a_clr0;\n");
    if (has(k, PN_VA_CLR1)) put(&o, "in vec4 a_clr1;\n");
    for (unsigned t = 0; t < 8; t++)
        if (has(k, PN_VA_TEX0 + t)) put(&o, "in vec2 a_tex%u;\n", t);
    int mtx = has(k, PN_VA_MTX);
    if (mtx) put(&o, "in uvec4 a_mtx;\nin uvec4 a_mtx2;\n");
    put(&o, "out mediump vec4 v_col0;\nout mediump vec4 v_col1;\n");
    for (unsigned t = 0; t < k->num_texgens; t++) put(&o, "out vec3 v_tex%u;\n", t);

    put(&o, "vec3 xform3(int r, vec4 p) { return vec3(dot(u_posmtx[r], p), dot(u_posmtx[r+1], p), dot(u_posmtx[r+2], p)); }\n");
    put(&o, "void main() {\n");
    put(&o, "  int pm = %s;\n", mtx ? "int(a_mtx.x)" : "u_defmtx[0].x");
    put(&o, "  vec4 p4 = vec4(a_pos, 1.0);\n  vec3 vpos = xform3(pm, p4);\n");
    if (has(k, PN_VA_NRM)) {
        put(&o, "  int nm = pm & 31; /* la normal de pm empieza en el float 3*(pm&31) = fila pm&31 */\n"
                "  vec3 vnrm = normalize(vec3(dot(u_nrmmtx[nm].xyz, a_nrm), dot(u_nrmmtx[nm+1].xyz, a_nrm), dot(u_nrmmtx[nm+2].xyz, a_nrm)));\n");
    } else {
        put(&o, "  vec3 vnrm = vec3(0.0, 0.0, 1.0);\n");
    }
    put(&o, "  vec4 clip = u_proj * vec4(vpos, 1.0);\n");
    /* x/y: volteos por el viewport (renderizamos el EFB con la fila 0 arriba);
     * z: el rango [-w, 0] de GX + el viewport de z de XF, a [-w, w] de GL */
    put(&o, "  gl_Position = vec4(clip.x * u_depth.w, clip.y * u_depth.z,\n"
            "                     2.0 * (clip.z * u_depth.x + clip.w * u_depth.y) - clip.w, clip.w);\n"
            "  gl_PointSize = 1.0;\n");

    /* canales de color */
    put(&o, "  v_col0 = %s;\n  v_col1 = %s;\n", has(k, PN_VA_CLR0) ? "a_clr0" : "vec4(1.0)", has(k, PN_VA_CLR1) ? "a_clr1" : "vec4(1.0)");
    for (unsigned ci = 0; ci < k->num_chans; ci++) {
        emit_channel(&o, k, ci, 0);
        emit_channel(&o, k, ci, 1);
    }

    /* coordenadas de textura */
    for (unsigned t = 0; t < k->num_texgens; t++) {
        uint32_t tg = k->texgen[t];
        unsigned proj = GX_BITS(tg, 1, 1), form = GX_BITS(tg, 2, 1), type = GX_BITS(tg, 4, 3), row = GX_BITS(tg, 7, 5);
        put(&o, "  {\n    vec4 src = ");
        if (row == 0) put(&o, "p4");
        else if (row == 1) put(&o, "vec4(%s, 1.0)", has(k, PN_VA_NRM) ? "a_nrm" : "vec3(0.0)");
        else if (row == 2) put(&o, "vec4(v_col0.rgb, 1.0)");
        else if (row == 3) put(&o, "vec4(%s, 1.0)", has(k, PN_VA_BIN) ? "a_tan" : "vec3(0.0)");
        else if (row == 4) put(&o, "vec4(%s, 1.0)", has(k, PN_VA_BIN) ? "a_bin" : "vec3(0.0)");
        else if (row >= 5 && row <= 12 && has(k, PN_VA_TEX0 + row - 5)) put(&o, "vec4(a_tex%u, 1.0, 1.0)", row - 5);
        else put(&o, "vec4(0.0, 0.0, 1.0, 1.0)");
        put(&o, ";\n");
        if (form == 0) put(&o, "    src.z = 1.0;\n"); /* AB11 */
        if (type == 0) {
            /* matriz por vértice (tex t) o la de MATINDEX */
            if (mtx) put(&o, "    int tm = int(%s);\n", t < 3 ? (t == 0 ? "a_mtx.y" : t == 1 ? "a_mtx.z" : "a_mtx.w")
                                                     : (t == 3 ? "a_mtx2.x" : t == 4 ? "a_mtx2.y" : t == 5 ? "a_mtx2.z" : t == 6 ? "a_mtx2.w" : "u_defmtx[2].x"));
            else put(&o, "    int tm = u_defmtx[%u][%u];\n", (1 + t) / 4, (1 + t) % 4);
            put(&o, "    vec3 uv = vec3(dot(u_posmtx[tm], src), dot(u_posmtx[tm+1], src), %s);\n",
                proj ? "dot(u_posmtx[tm+2], src)" : "1.0");
        } else if (type == 1) {
            /* emboss: aproximación sin desplazamiento por luz (fase 2) */
            put(&o, "    vec3 uv = v_tex%u;\n", GX_BITS(tg, 12, 3) < t ? GX_BITS(tg, 12, 3) : 0);
        } else {
            put(&o, "    vec3 uv = vec3(v_col0.rg, 1.0);\n");
        }
        if (k->dual_tex && type == 0) {
            unsigned pidx = GX_BITS(k->posttex[t], 0, 6) > 61 ? 61 : GX_BITS(k->posttex[t], 0, 6), norm = GX_BITS(k->posttex[t], 8, 1);
            if (norm) put(&o, "    uv = normalize(uv);\n");
            put(&o, "    vec4 q = vec4(uv, 1.0);\n    uv = vec3(dot(u_postmtx[%u], q), dot(u_postmtx[%u], q), dot(u_postmtx[%u], q));\n",
                pidx, pidx + 1, pidx + 2);
        }
        put(&o, "    v_tex%u = uv;\n  }\n", t);
    }
    put(&o, "}\n");
    return o.overflow ? 0 : o.n;
}

/* ---- shader de fragmentos (TEV) --------------------------------------------- */
static const char* tev_c_in(unsigned i) {
    static const char* t[16] = {"prev.rgb", "prev.aaa", "c0.rgb", "c0.aaa", "c1.rgb", "c1.aaa", "c2.rgb", "c2.aaa",
                                "tex.rgb", "tex.aaa", "ras.rgb", "ras.aaa", "vec3(1.0)", "vec3(0.5)", "kc", "vec3(0.0)"};
    return t[i & 15];
}
static const char* tev_a_in(unsigned i) {
    static const char* t[8] = {"prev.a", "c0.a", "c1.a", "c2.a", "tex.a", "ras.a", "ka", "0.0"};
    return t[i & 7];
}
static const char* dest(unsigned d) { static const char* t[4] = {"prev", "c0", "c1", "c2"}; return t[d & 3]; }

static void konst(Out* o, unsigned kc, unsigned ka) {
    static const char* frac[8] = {"1.0", "0.875", "0.75", "0.625", "0.5", "0.375", "0.25", "0.125"};
    static const char* ch = "rgba";
    if (kc < 8) put(o, "    vec3 kc = vec3(%s);\n", frac[kc]);
    else if (kc >= 12 && kc < 16) put(o, "    vec3 kc = u_konst[%u].rgb;\n", kc - 12);
    else if (kc >= 16) put(o, "    vec3 kc = vec3(u_konst[%u].%c);\n", kc & 3, ch[(kc - 16) / 4]);
    else put(o, "    vec3 kc = vec3(0.0);\n");
    if (ka < 8) put(o, "    float ka = %s;\n", frac[ka]);
    else if (ka >= 16) put(o, "    float ka = u_konst[%u].%c;\n", ka & 3, ch[(ka - 16) / 4]);
    else put(o, "    float ka = 0.0;\n");
}

static const char* swz(const PnShaderKey* k, unsigned table, char* buf) {
    static const char* ch = "rgba";
    for (int i = 0; i < 4; i++) buf[i] = ch[k->swap[table & 3][i]];
    buf[4] = 0;
    return buf;
}

static const char* cmp_op(unsigned f) {
    static const char* t[8] = {"false", "<", "==", "<=", ">", "!=", ">=", "true"};
    return t[f & 7];
}

size_t pn_shader_fragment(const PnShaderKey* k, char* buf, size_t cap) {
    Out o = {buf, 0, cap, 0};
    char sw[5];
    const unsigned fetch = k->logic_op ? k->fb_fetch : 0;
    put(&o, "#version 300 es\n");
    if (fetch == 1) put(&o, "#extension GL_EXT_shader_framebuffer_fetch : require\n");
    else if (fetch == 2) put(&o, "#extension GL_ARM_shader_framebuffer_fetch : require\n");
    put(&o, "precision mediump float;\nprecision highp int;\n%s", UBO_PS);
    put(&o, "uniform sampler2D s_tex[8];\n");
    if (fetch == 3) put(&o, "uniform highp sampler2D s_efb;\n");
    put(&o, "in mediump vec4 v_col0;\nin mediump vec4 v_col1;\n");
    for (unsigned t = 0; t < k->num_texgens; t++) put(&o, "in highp vec3 v_tex%u;\n", t);
    put(&o, fetch == 1 ? "inout vec4 o_color;\n" : "out vec4 o_color;\n");
    put(&o, "void main() {\n  vec4 prev = u_reg[0], c0 = u_reg[1], c1 = u_reg[2], c2 = u_reg[3];\n");
    put(&o, "  vec4 tex = vec4(0.0), ras = vec4(0.0);\n");

    for (unsigned st = 0; st < k->num_stages; st++) {
        uint32_t ce = k->color_env[st], ae = k->alpha_env[st];
        unsigned map = GX_BITS(k->order[st], 0, 3), coord = GX_BITS(k->order[st], 3, 3);
        unsigned ten = GX_BITS(k->order[st], 6, 1), chan = GX_BITS(k->order[st], 7, 3);
        unsigned rswap = GX_BITS(ae, 0, 2), tswap = GX_BITS(ae, 2, 2);
        put(&o, "  { // etapa %u\n", st);
        konst(&o, GX_BITS(k->ksel[st], 0, 5), GX_BITS(k->ksel[st], 5, 5));
        if (ten && coord < k->num_texgens)
            put(&o, "    tex = texture(s_tex[%u], v_tex%u.xy / v_tex%u.z).%s;\n", map, coord, coord, swz(k, tswap, sw));
        else if (ten)
            put(&o, "    tex = texture(s_tex[%u], vec2(0.0)).%s;\n", map, swz(k, tswap, sw));
        if (chan == 0) put(&o, "    ras = v_col0.%s;\n", swz(k, rswap, sw));
        else if (chan == 1) put(&o, "    ras = v_col1.%s;\n", swz(k, rswap, sw));
        else put(&o, "    ras = vec4(0.0);\n");

        /* color */
        unsigned d = GX_BITS(ce, 0, 4), c = GX_BITS(ce, 4, 4), b = GX_BITS(ce, 8, 4), a = GX_BITS(ce, 12, 4);
        unsigned bias = GX_BITS(ce, 16, 2), sub = GX_BITS(ce, 18, 1), clampv = GX_BITS(ce, 19, 1);
        unsigned scale = GX_BITS(ce, 20, 2), dst = GX_BITS(ce, 22, 2);
        put(&o, "    vec3 ca = clamp(%s, 0.0, 1.0), cb = clamp(%s, 0.0, 1.0), cc = clamp(%s, 0.0, 1.0), cd = %s;\n",
            tev_c_in(a), tev_c_in(b), tev_c_in(c), tev_c_in(d));
        if (bias == 3) {
            unsigned mode = (scale << 1) | sub;
            const char* eq = (mode & 1) ? "abs(%s - %s) < 0.5/255.0" : "%s > %s";
            char cond[160];
            switch (mode >> 1) {
            case 0: snprintf(cond, sizeof cond, eq, "ca.r", "cb.r"); break;
            case 1: snprintf(cond, sizeof cond, eq, "dot(ca.rg, vec2(1.0, 256.0))", "dot(cb.rg, vec2(1.0, 256.0))"); break;
            case 2: snprintf(cond, sizeof cond, eq, "dot(ca, vec3(1.0, 256.0, 65536.0))", "dot(cb, vec3(1.0, 256.0, 65536.0))"); break;
            default: cond[0] = 0; break;
            }
            if (mode >> 1 == 3) {
                /* RGB8: comparación por componente */
                if (mode & 1) put(&o, "    vec3 cr = cd + cc * vec3(lessThan(abs(ca - cb), vec3(0.5/255.0)));\n");
                else put(&o, "    vec3 cr = cd + cc * vec3(greaterThan(ca, cb));\n");
            } else {
                put(&o, "    vec3 cr = cd + ((%s) ? cc : vec3(0.0));\n", cond);
            }
        } else {
            static const char* bs[3] = {"0.0", "0.5", "-0.5"};
            static const char* sc[4] = {"1.0", "2.0", "4.0", "0.5"};
            put(&o, "    vec3 cr = (cd %s mix(ca, cb, cc) + %s) * %s;\n", sub ? "-" : "+", bs[bias], sc[scale]);
        }
        put(&o, "    %s.rgb = %s;\n", dest(dst), clampv ? "clamp(cr, 0.0, 1.0)" : "clamp(cr, -4.0, 4.0)");

        /* alfa */
        d = GX_BITS(ae, 4, 3); c = GX_BITS(ae, 7, 3); b = GX_BITS(ae, 10, 3); a = GX_BITS(ae, 13, 3);
        bias = GX_BITS(ae, 16, 2); sub = GX_BITS(ae, 18, 1); clampv = GX_BITS(ae, 19, 1);
        scale = GX_BITS(ae, 20, 2); dst = GX_BITS(ae, 22, 2);
        put(&o, "    float aa = clamp(%s, 0.0, 1.0), ab = clamp(%s, 0.0, 1.0), ac = clamp(%s, 0.0, 1.0), ad = %s;\n",
            tev_a_in(a), tev_a_in(b), tev_a_in(c), tev_a_in(d));
        if (bias == 3) {
            unsigned mode = (scale << 1) | sub;
            const char* l = mode >> 1 == 0 ? "ca.r" : mode >> 1 == 1 ? "dot(ca.rg, vec2(1.0, 256.0))" : mode >> 1 == 2 ? "dot(ca, vec3(1.0, 256.0, 65536.0))" : "aa";
            const char* r = mode >> 1 == 0 ? "cb.r" : mode >> 1 == 1 ? "dot(cb.rg, vec2(1.0, 256.0))" : mode >> 1 == 2 ? "dot(cb, vec3(1.0, 256.0, 65536.0))" : "ab";
            if (mode & 1) put(&o, "    float ar = ad + (abs(%s - %s) < 0.5/255.0 ? ac : 0.0);\n", l, r);
            else put(&o, "    float ar = ad + (%s > %s ? ac : 0.0);\n", l, r);
        } else {
            static const char* bs[3] = {"0.0", "0.5", "-0.5"};
            static const char* sc[4] = {"1.0", "2.0", "4.0", "0.5"};
            put(&o, "    float ar = (ad %s mix(aa, ab, ac) + %s) * %s;\n", sub ? "-" : "+", bs[bias], sc[scale]);
        }
        put(&o, "    %s.a = %s;\n  }\n", dest(dst), clampv ? "clamp(ar, 0.0, 1.0)" : "clamp(ar, -4.0, 4.0)");
    }

    put(&o, "  vec4 col = clamp(prev, 0.0, 1.0);\n");
    if (k->alpha_test) {
        uint32_t af = k->alpha_func;
        unsigned c0 = GX_BITS(af, 16, 3), c1 = GX_BITS(af, 19, 3), logic = GX_BITS(af, 22, 2);
        /* alfa a 8 bits para comparar igual que el hardware */
        put(&o, "  float a8 = floor(col.a * 255.0 + 0.5);\n");
        char t0[64], t1[64];
        if (c0 == 0 || c0 == 7) snprintf(t0, sizeof t0, "%s", cmp_op(c0));
        else snprintf(t0, sizeof t0, "(a8 %s u_aref.x)", cmp_op(c0));
        if (c1 == 0 || c1 == 7) snprintf(t1, sizeof t1, "%s", cmp_op(c1));
        else snprintf(t1, sizeof t1, "(a8 %s u_aref.y)", cmp_op(c1));
        static const char* lg[4] = {"&&", "||", "!=", "=="};
        put(&o, "  if (!(%s %s %s)) discard;\n", t0, lg[logic], t1);
    }
    if (k->fog & 7) {
        unsigned fsel = k->fog & 7, ortho = (k->fog >> 3) & 1;
        put(&o, "  highp float z = gl_FragCoord.z * 16777215.0;\n");
        if (ortho) put(&o, "  highp float ze = u_fog.x * z / 16777216.0;\n");
        else put(&o, "  highp float ze = u_fog.x / max(1e-6, u_fog.y - z / u_fog.z);\n");
        put(&o, "  float f = clamp(ze - u_fog.w, 0.0, 1.0);\n");
        switch (fsel) {
        case 4: put(&o, "  f = 1.0 - exp2(-8.0 * f);\n"); break;
        case 5: put(&o, "  f = 1.0 - exp2(-8.0 * f * f);\n"); break;
        case 6: put(&o, "  f = exp2(-8.0 * (1.0 - f));\n"); break;
        case 7: put(&o, "  f = 1.0 - f; f = exp2(-8.0 * f * f);\n"); break;
        default: break;
        }
        put(&o, "  col.rgb = mix(col.rgb, u_fogcol.rgb, f);\n");
    }
    if (k->ztex) {
        /* como Dolphin: u8 = A, u16 = R + 256 A, u24 = 65536 R + 256 G + B, más el sesgo */
        unsigned zop = k->ztex & 3, ztype = (k->ztex >> 2) & 3;
        put(&o, "  highp uvec4 zt = uvec4(clamp(tex, 0.0, 1.0) * 255.0 + 0.5);\n");
        if (ztype == 0) put(&o, "  highp uint zv = zt.a;\n");
        else if (ztype == 1) put(&o, "  highp uint zv = zt.r + (zt.a << 8);\n");
        else put(&o, "  highp uint zv = (zt.r << 16) + (zt.g << 8) + zt.b;\n");
        put(&o, "  zv += uint(u_zbias.x);\n");
        if (zop == 1) put(&o, "  zv += uint(gl_FragCoord.z * 16777215.0 + 0.5);\n");
        put(&o, "  gl_FragDepth = float(zv & 0xFFFFFFu) / 16777215.0;\n");
    }
    put(&o, "  col.a = mix(col.a, u_dstalpha.y, u_dstalpha.x);\n");
    if (k->logic_op) {
        static const char* dsts[4] = {"vec4(0.0)", "o_color", "gl_LastFragColorARM", "texelFetch(s_efb, ivec2(gl_FragCoord.xy), 0)"};
        static const char* ops[16] = {
            "uvec4(0u)", "ls & ld", "ls & ~ld", "ls", "~ls & ld", "ld", "ls ^ ld", "ls | ld",
            "~(ls | ld)", "~(ls ^ ld)", "~ld", "ls | ~ld", "~ls", "~ls | ld", "~(ls & ld)", "uvec4(255u)"};
        put(&o, "  highp uvec4 ls = uvec4(clamp(col, 0.0, 1.0) * 255.0 + 0.5);\n");
        put(&o, "  highp uvec4 ld = uvec4(clamp(%s, 0.0, 1.0) * 255.0 + 0.5);\n", dsts[fetch & 3]);
        put(&o, "  col = vec4((%s) & 255u) / 255.0;\n", ops[(k->logic_op - 1) & 15]);
    }
    put(&o, "  o_color = col;\n}\n");
    return o.overflow ? 0 : o.n;
}
