/* Funciones del SDK hechas en nativo (0.2.44).
 *
 * El código recompilado imita al PowerPC: cada lectura voltea bytes, los
 * registros viven en memoria y las instrucciones "paired single" se simulan
 * en doble precisión con redondeo a simple en cada paso. Para funciones
 * pequeñas y muy llamadas sale mucho más barato hacerlas aquí, en C del ARM,
 * leyendo y escribiendo la RAM del juego directamente.
 *
 *  - memcpy / memset (MSL, sección .init): solo si los dos rangos caen enteros
 *    en MEM1 o en MEM2; si no (caché bloqueada, MMIO), se ejecuta la del juego.
 *  - PSMTX* / PSVEC* (biblioteca MTX del SDK): mismas fórmulas que las
 *    versiones en C del SDK (C_MTX*), en float. Pueden diferir del hardware en
 *    el último bit (la Wii fusiona multiplicación y suma de otra manera).
 *  - AXFX*Callback (reverberación por CPU): el DSP de este runtime (ax.c) no
 *    sube ni mezcla los buses AUX, así que lo que calcula la reverberación no
 *    se oye nunca. Se devuelve sin hacer nada: mismo sonido, ~5 % menos de CPU
 *    en el registro de 0.2.43.
 *
 * Cada función descuenta del reloj emulado un coste aproximado, para que el
 * tiempo del juego avance más o menos como antes.
 * Pocket Native GC/Wii — GPL-3.0-or-later. */
#include "hle.h"
#include "../cpu/pn_mem.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

PnHleNativeStats pn_hle_native_stats;

/* ---- memoria del juego ---------------------------------------------------- */
static inline uint32_t rd32(uint32_t a) {
    const uint8_t* p = pn_host(a);
    uint32_t v;
    memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}
static inline void wr32(uint32_t a, uint32_t v) {
    v = __builtin_bswap32(v);
    memcpy(pn_host(a), &v, 4);
}
static inline float rdf(uint32_t a) { uint32_t v = rd32(a); float f; memcpy(&f, &v, 4); return f; }
static inline void wrf(uint32_t a, float f) { uint32_t v; memcpy(&v, &f, 4); wr32(a, v); }

/* ¿[a, a+n) es RAM normal y contigua? (MEM1 o MEM2, con o sin caché) */
static int plain_ram(uint32_t a, uint32_t n) {
    if (!n) return 1;
    uint32_t seg = a & 0xF0000000u;
    if (seg != 0x80000000u && seg != 0x90000000u && seg != 0xC0000000u && seg != 0xD0000000u) return 0;
    uint32_t p = a & 0x1FFFFFFFu;
    if (p + n < p) return 0;
    if (p < PN_MEM1_SIZE) return p + n <= PN_MEM1_SIZE;
    if (p >= 0x10000000u && p < 0x10000000u + PN_MEM2_SIZE) return p + n <= 0x10000000u + PN_MEM2_SIZE;
    return 0;
}

static inline void cost(CPUState* c, unsigned cycles) { c->downcount -= (s64)cycles; }
static inline float farg(const CPUState* c, unsigned r) { return (float)c->fpr[r]; }
static inline void fret(CPUState* c, float f) { c->fpr[1] = (double)f; c->ps1[1] = (double)f; }

/* ---- memcpy / memset -------------------------------------------------------- */
static int n_memcpy(CPUState* c) {
    uint32_t dst = c->gpr[3], src = c->gpr[4], n = c->gpr[5];
    if (!plain_ram(dst, n) || !plain_ram(src, n)) { pn_hle_native_stats.fallbacks++; return 0; }
    memmove(pn_host(dst), pn_host(src), n); /* r3 sigue siendo dst */
    cost(c, 20u + n / 4u);
    pn_hle_native_stats.mem_bytes += n;
    return 1;
}
static int n_memset(CPUState* c) {
    uint32_t dst = c->gpr[3], n = c->gpr[5];
    if (!plain_ram(dst, n)) { pn_hle_native_stats.fallbacks++; return 0; }
    memset(pn_host(dst), (int)(c->gpr[4] & 0xFFu), n);
    cost(c, 20u + n / 8u);
    pn_hle_native_stats.mem_bytes += n;
    return 1;
}

/* ---- matrices 3x4 (fila mayor, como el SDK) -------------------------------- */
typedef float M34[3][4];
static void ldm(uint32_t a, M34 m) {
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 4; j++) m[i][j] = rdf(a + (uint32_t)(16 * i + 4 * j));
}
static void stm(uint32_t a, const M34 m) {
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 4; j++) wrf(a + (uint32_t)(16 * i + 4 * j), m[i][j]);
}
static void concat(const M34 a, const M34 b, M34 o) {
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) o[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j];
        o[i][3] = a[i][0] * b[0][3] + a[i][1] * b[1][3] + a[i][2] * b[2][3] + a[i][3];
    }
}
static int mtx_ok(uint32_t a) { return plain_ram(a, 48); }
static int vec_ok(uint32_t a) { return plain_ram(a, 12); }
#define NEED(cond) do { if (!(cond)) { pn_hle_native_stats.fallbacks++; return 0; } } while (0)
#define DONE(cyc) do { cost(c, (cyc)); pn_hle_native_stats.math_calls++; return 1; } while (0)

static int n_mtx_identity(CPUState* c) {
    NEED(mtx_ok(c->gpr[3]));
    M34 m = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    stm(c->gpr[3], m);
    DONE(12);
}
static int n_mtx_copy(CPUState* c) {
    NEED(mtx_ok(c->gpr[3]) && mtx_ok(c->gpr[4]));
    if (c->gpr[3] != c->gpr[4]) memmove(pn_host(c->gpr[4]), pn_host(c->gpr[3]), 48);
    DONE(14);
}
static int n_mtx_concat(CPUState* c) {
    NEED(mtx_ok(c->gpr[3]) && mtx_ok(c->gpr[4]) && mtx_ok(c->gpr[5]));
    M34 a, b, o;
    ldm(c->gpr[3], a);
    ldm(c->gpr[4], b);
    concat(a, b, o); /* a o b pueden ser el destino: se calcula aparte */
    stm(c->gpr[5], o);
    DONE(50);
}
static int n_mtx_concat_array(CPUState* c) {
    uint32_t a_addr = c->gpr[3], src = c->gpr[4], dst = c->gpr[5], n = c->gpr[6];
    NEED(n < 0x100000u && mtx_ok(a_addr) && plain_ram(src, 48u * n) && plain_ram(dst, 48u * n));
    M34 a, b, o;
    ldm(a_addr, a);
    for (uint32_t k = 0; k < n; k++) {
        ldm(src + 48u * k, b);
        concat(a, b, o);
        stm(dst + 48u * k, o);
    }
    DONE(10u + 40u * n);
}
static int n_mtx_inverse(CPUState* c, int xpose) {
    NEED(mtx_ok(c->gpr[3]) && mtx_ok(c->gpr[4]));
    M34 m, r;
    ldm(c->gpr[3], m);
    float det = m[0][0] * m[1][1] * m[2][2] + m[0][1] * m[1][2] * m[2][0] + m[0][2] * m[1][0] * m[2][1] -
                m[2][0] * m[1][1] * m[0][2] - m[1][0] * m[0][1] * m[2][2] - m[0][0] * m[2][1] * m[1][2];
    if (det == 0.0f) { c->gpr[3] = 0; DONE(30); }
    det = 1.0f / det;
    float i00 = (m[1][1] * m[2][2] - m[2][1] * m[1][2]) * det;
    float i01 = -(m[0][1] * m[2][2] - m[2][1] * m[0][2]) * det;
    float i02 = (m[0][1] * m[1][2] - m[1][1] * m[0][2]) * det;
    float i10 = -(m[1][0] * m[2][2] - m[2][0] * m[1][2]) * det;
    float i11 = (m[0][0] * m[2][2] - m[2][0] * m[0][2]) * det;
    float i12 = -(m[0][0] * m[1][2] - m[1][0] * m[0][2]) * det;
    float i20 = (m[1][0] * m[2][1] - m[2][0] * m[1][1]) * det;
    float i21 = -(m[0][0] * m[2][1] - m[2][0] * m[0][1]) * det;
    float i22 = (m[0][0] * m[1][1] - m[1][0] * m[0][1]) * det;
    if (!xpose) {
        r[0][0] = i00; r[0][1] = i01; r[0][2] = i02;
        r[1][0] = i10; r[1][1] = i11; r[1][2] = i12;
        r[2][0] = i20; r[2][1] = i21; r[2][2] = i22;
        for (int i = 0; i < 3; i++) r[i][3] = -(r[i][0] * m[0][3] + r[i][1] * m[1][3] + r[i][2] * m[2][3]);
    } else {
        r[0][0] = i00; r[0][1] = i10; r[0][2] = i20; r[0][3] = 0;
        r[1][0] = i01; r[1][1] = i11; r[1][2] = i21; r[1][3] = 0;
        r[2][0] = i02; r[2][1] = i12; r[2][2] = i22; r[2][3] = 0;
    }
    stm(c->gpr[4], r);
    c->gpr[3] = 1;
    DONE(60);
}
static int n_mtx_inv(CPUState* c) { return n_mtx_inverse(c, 0); }
static int n_mtx_invxpose(CPUState* c) { return n_mtx_inverse(c, 1); }

static int rot_trig(uint32_t addr, uint32_t axis, float s, float co) {
    M34 m = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    switch (axis & 0xFFu) {
    case 'x': case 'X': m[1][1] = co; m[1][2] = -s; m[2][1] = s; m[2][2] = co; break;
    case 'y': case 'Y': m[0][0] = co; m[0][2] = s; m[2][0] = -s; m[2][2] = co; break;
    case 'z': case 'Z': m[0][0] = co; m[0][1] = -s; m[1][0] = s; m[1][1] = co; break;
    default: return 0; /* el SDK no toca la matriz */
    }
    stm(addr, m);
    return 1;
}
static int n_mtx_rot_rad(CPUState* c) {
    NEED(mtx_ok(c->gpr[3]));
    float r = farg(c, 1);
    rot_trig(c->gpr[3], c->gpr[4], sinf(r), cosf(r));
    DONE(80);
}
static int n_mtx_rot_trig(CPUState* c) {
    NEED(mtx_ok(c->gpr[3]));
    rot_trig(c->gpr[3], c->gpr[4], farg(c, 1), farg(c, 2));
    DONE(20);
}
static int n_mtx_rot_axis_rad(CPUState* c) {
    NEED(mtx_ok(c->gpr[3]) && vec_ok(c->gpr[4]));
    float x = rdf(c->gpr[4]), y = rdf(c->gpr[4] + 4), z = rdf(c->gpr[4] + 8);
    float l = sqrtf(x * x + y * y + z * z);
    if (l > 0.0f) { x /= l; y /= l; z /= l; }
    float r = farg(c, 1), s = sinf(r), co = cosf(r), t = 1.0f - co;
    M34 m = {{t * x * x + co, t * x * y - s * z, t * x * z + s * y, 0},
             {t * x * y + s * z, t * y * y + co, t * y * z - s * x, 0},
             {t * x * z - s * y, t * y * z + s * x, t * z * z + co, 0}};
    stm(c->gpr[3], m);
    DONE(100);
}
static int n_mtx_trans(CPUState* c) {
    NEED(mtx_ok(c->gpr[3]));
    M34 m = {{1, 0, 0, farg(c, 1)}, {0, 1, 0, farg(c, 2)}, {0, 0, 1, farg(c, 3)}};
    stm(c->gpr[3], m);
    DONE(12);
}
static int n_mtx_trans_apply(CPUState* c) {
    NEED(mtx_ok(c->gpr[3]) && mtx_ok(c->gpr[4]));
    M34 m;
    ldm(c->gpr[3], m);
    m[0][3] += farg(c, 1); m[1][3] += farg(c, 2); m[2][3] += farg(c, 3);
    stm(c->gpr[4], m);
    DONE(16);
}
static int n_mtx_scale(CPUState* c) {
    NEED(mtx_ok(c->gpr[3]));
    M34 m = {{farg(c, 1), 0, 0, 0}, {0, farg(c, 2), 0, 0}, {0, 0, farg(c, 3), 0}};
    stm(c->gpr[3], m);
    DONE(12);
}
static int n_mtx_scale_apply(CPUState* c) {
    NEED(mtx_ok(c->gpr[3]) && mtx_ok(c->gpr[4]));
    M34 m;
    ldm(c->gpr[3], m);
    for (int j = 0; j < 4; j++) { m[0][j] *= farg(c, 1); m[1][j] *= farg(c, 2); m[2][j] *= farg(c, 3); }
    stm(c->gpr[4], m);
    DONE(20);
}
static int n_mtx_quat(CPUState* c) {
    NEED(mtx_ok(c->gpr[3]) && plain_ram(c->gpr[4], 16));
    float x = rdf(c->gpr[4]), y = rdf(c->gpr[4] + 4), z = rdf(c->gpr[4] + 8), w = rdf(c->gpr[4] + 12);
    float n = x * x + y * y + z * z + w * w;
    float s = n > 0.0f ? 2.0f / n : 0.0f;
    float xs = x * s, ys = y * s, zs = z * s;
    float wx = w * xs, wy = w * ys, wz = w * zs, xx = x * xs, xy = x * ys, xz = x * zs;
    float yy = y * ys, yz = y * zs, zz = z * zs;
    M34 m = {{1.0f - (yy + zz), xy - wz, xz + wy, 0},
             {xy + wz, 1.0f - (xx + zz), yz - wx, 0},
             {xz - wy, yz + wx, 1.0f - (xx + yy), 0}};
    stm(c->gpr[3], m);
    DONE(40);
}
static void mult_vec(const M34 m, uint32_t src, uint32_t dst, int sr) {
    float x = rdf(src), y = rdf(src + 4), z = rdf(src + 8);
    float t = sr ? 0.0f : 1.0f;
    float ox = m[0][0] * x + m[0][1] * y + m[0][2] * z + m[0][3] * t;
    float oy = m[1][0] * x + m[1][1] * y + m[1][2] * z + m[1][3] * t;
    float oz = m[2][0] * x + m[2][1] * y + m[2][2] * z + m[2][3] * t;
    wrf(dst, ox); wrf(dst + 4, oy); wrf(dst + 8, oz);
}
static int n_mtx_mult_vec_x(CPUState* c, int sr) {
    NEED(mtx_ok(c->gpr[3]) && vec_ok(c->gpr[4]) && vec_ok(c->gpr[5]));
    M34 m;
    ldm(c->gpr[3], m);
    mult_vec(m, c->gpr[4], c->gpr[5], sr);
    DONE(24);
}
static int n_mtx_mult_vec(CPUState* c) { return n_mtx_mult_vec_x(c, 0); }
static int n_mtx_mult_vec_sr(CPUState* c) { return n_mtx_mult_vec_x(c, 1); }
static int n_mtx_mult_vec_array_x(CPUState* c, int sr) {
    uint32_t n = c->gpr[6];
    NEED(n < 0x100000u && mtx_ok(c->gpr[3]) && plain_ram(c->gpr[4], 12u * n) && plain_ram(c->gpr[5], 12u * n));
    M34 m;
    ldm(c->gpr[3], m);
    for (uint32_t k = 0; k < n; k++) mult_vec(m, c->gpr[4] + 12u * k, c->gpr[5] + 12u * k, sr);
    DONE(10u + 12u * n);
}
static int n_mtx_mult_vec_array(CPUState* c) { return n_mtx_mult_vec_array_x(c, 0); }
static int n_mtx_mult_vec_array_sr(CPUState* c) { return n_mtx_mult_vec_array_x(c, 1); }

/* ---- vectores ---------------------------------------------------------------- */
typedef struct { float x, y, z; } V3;
static V3 ldv(uint32_t a) { V3 v = {rdf(a), rdf(a + 4), rdf(a + 8)}; return v; }
static void stv(uint32_t a, V3 v) { wrf(a, v.x); wrf(a + 4, v.y); wrf(a + 8, v.z); }

static int n_vec_add(CPUState* c) {
    NEED(vec_ok(c->gpr[3]) && vec_ok(c->gpr[4]) && vec_ok(c->gpr[5]));
    V3 a = ldv(c->gpr[3]), b = ldv(c->gpr[4]);
    stv(c->gpr[5], (V3){a.x + b.x, a.y + b.y, a.z + b.z});
    DONE(8);
}
static int n_vec_sub(CPUState* c) {
    NEED(vec_ok(c->gpr[3]) && vec_ok(c->gpr[4]) && vec_ok(c->gpr[5]));
    V3 a = ldv(c->gpr[3]), b = ldv(c->gpr[4]);
    stv(c->gpr[5], (V3){a.x - b.x, a.y - b.y, a.z - b.z});
    DONE(8);
}
static int n_vec_scale(CPUState* c) {
    NEED(vec_ok(c->gpr[3]) && vec_ok(c->gpr[4]));
    V3 a = ldv(c->gpr[3]);
    float s = farg(c, 1);
    stv(c->gpr[4], (V3){a.x * s, a.y * s, a.z * s});
    DONE(7);
}
static int n_vec_normalize(CPUState* c) {
    NEED(vec_ok(c->gpr[3]) && vec_ok(c->gpr[4]));
    V3 a = ldv(c->gpr[3]);
    float r = 1.0f / sqrtf(a.x * a.x + a.y * a.y + a.z * a.z);
    stv(c->gpr[4], (V3){a.x * r, a.y * r, a.z * r});
    DONE(16);
}
static int n_vec_square_mag(CPUState* c) {
    NEED(vec_ok(c->gpr[3]));
    V3 a = ldv(c->gpr[3]);
    fret(c, a.x * a.x + a.y * a.y + a.z * a.z);
    DONE(6);
}
static int n_vec_mag(CPUState* c) {
    NEED(vec_ok(c->gpr[3]));
    V3 a = ldv(c->gpr[3]);
    fret(c, sqrtf(a.x * a.x + a.y * a.y + a.z * a.z));
    DONE(16);
}
static int n_vec_dot(CPUState* c) {
    NEED(vec_ok(c->gpr[3]) && vec_ok(c->gpr[4]));
    V3 a = ldv(c->gpr[3]), b = ldv(c->gpr[4]);
    fret(c, a.x * b.x + a.y * b.y + a.z * b.z);
    DONE(7);
}
static int n_vec_cross(CPUState* c) {
    NEED(vec_ok(c->gpr[3]) && vec_ok(c->gpr[4]) && vec_ok(c->gpr[5]));
    V3 a = ldv(c->gpr[3]), b = ldv(c->gpr[4]);
    stv(c->gpr[5], (V3){a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x});
    DONE(14);
}
static int n_vec_square_distance(CPUState* c) {
    NEED(vec_ok(c->gpr[3]) && vec_ok(c->gpr[4]));
    V3 a = ldv(c->gpr[3]), b = ldv(c->gpr[4]);
    float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    fret(c, dx * dx + dy * dy + dz * dz);
    DONE(9);
}
static int n_vec_distance(CPUState* c) {
    NEED(vec_ok(c->gpr[3]) && vec_ok(c->gpr[4]));
    V3 a = ldv(c->gpr[3]), b = ldv(c->gpr[4]);
    float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    fret(c, sqrtf(dx * dx + dy * dy + dz * dz));
    DONE(18);
}

/* ---- reverberación por CPU ------------------------------------------------------ */
static int n_axfx_skip(CPUState* c) {
    pn_hle_native_stats.axfx_skipped++;
    cost(c, 8);
    return 1;
}

/* Tipos de comprobación del código antes de instalar un gancho: si el
 * escáner se equivoca de función, mejor no tocarla. */
enum { CHK_NONE, CHK_PAIRED, CHK_INIT };
const PnHleNative pn_hle_native_table[] = {
    {"memcpy", n_memcpy, CHK_INIT},
    {"memset", n_memset, CHK_INIT},
    {"PSMTXIdentity", n_mtx_identity, CHK_PAIRED},
    {"PSMTXCopy", n_mtx_copy, CHK_PAIRED},
    {"PSMTXConcat", n_mtx_concat, CHK_PAIRED},
    {"PSMTXConcatArray", n_mtx_concat_array, CHK_PAIRED},
    {"PSMTXInverse", n_mtx_inv, CHK_PAIRED},
    {"PSMTXInvXpose", n_mtx_invxpose, CHK_PAIRED},
    {"PSMTXRotRad", n_mtx_rot_rad, CHK_NONE},
    {"PSMTXRotTrig", n_mtx_rot_trig, CHK_NONE},
    {"PSMTXRotAxisRad", n_mtx_rot_axis_rad, CHK_NONE},
    {"PSMTXTrans", n_mtx_trans, CHK_PAIRED},
    {"PSMTXTransApply", n_mtx_trans_apply, CHK_PAIRED},
    {"PSMTXScale", n_mtx_scale, CHK_PAIRED},
    {"PSMTXScaleApply", n_mtx_scale_apply, CHK_PAIRED},
    {"PSMTXQuat", n_mtx_quat, CHK_PAIRED},
    {"PSMTXMultVec", n_mtx_mult_vec, CHK_PAIRED},
    {"PSMTXMultVecArray", n_mtx_mult_vec_array, CHK_PAIRED},
    {"PSMTXMultVecSR", n_mtx_mult_vec_sr, CHK_PAIRED},
    {"PSMTXMultVecArraySR", n_mtx_mult_vec_array_sr, CHK_PAIRED},
    {"PSVECAdd", n_vec_add, CHK_PAIRED},
    {"PSVECSubtract", n_vec_sub, CHK_PAIRED},
    {"PSVECScale", n_vec_scale, CHK_PAIRED},
    {"PSVECNormalize", n_vec_normalize, CHK_PAIRED},
    {"PSVECSquareMag", n_vec_square_mag, CHK_PAIRED},
    {"PSVECMag", n_vec_mag, CHK_PAIRED},
    {"PSVECDotProduct", n_vec_dot, CHK_PAIRED},
    {"PSVECCrossProduct", n_vec_cross, CHK_PAIRED},
    {"PSVECSquareDistance", n_vec_square_distance, CHK_PAIRED},
    {"PSVECDistance", n_vec_distance, CHK_PAIRED},
    {"AXFXReverbStdExpCallback", n_axfx_skip, CHK_NONE},
    {"AXFXReverbStdExpCallbackDpl2", n_axfx_skip, CHK_NONE},
    {"AXFXReverbHiExpCallback", n_axfx_skip, CHK_NONE},
    {"AXFXReverbHiExpCallbackDpl2", n_axfx_skip, CHK_NONE},
    {"AXFXChorusExpCallback", n_axfx_skip, CHK_NONE},
    {"AXFXChorusExpCallbackDpl2", n_axfx_skip, CHK_NONE},
    {"AXFXDelayExpCallback", n_axfx_skip, CHK_NONE},
    {"AXFXDelayExpCallbackDpl2", n_axfx_skip, CHK_NONE},
};
const unsigned pn_hle_native_count = sizeof pn_hle_native_table / sizeof pn_hle_native_table[0];

/* ¿Parece código del SDK de matrices? Entre las 12 primeras instrucciones
 * tiene que haber alguna paired single (psq_l/psq_st o el grupo 4) o una
 * lfs/stfs: si no, el escáner encontró otra cosa. */
int pn_hle_native_check(int kind, uint32_t addr) {
    /* memcpy y memset del SDK viven en .init, justo después de 0x80003100 */
    if (kind == CHK_INIT) return (addr & 0x3FFFFFFFu) >= 0x3000u && (addr & 0x3FFFFFFFu) < 0x6000u;
    if (kind != CHK_PAIRED) return 1;
    if (!plain_ram(addr, 48)) return 0;
    for (unsigned i = 0; i < 12; i++) {
        uint32_t op = rd32(addr + 4u * i) >> 26;
        if (op == 4 || op == 56 || op == 57 || op == 60 || op == 61 || op == 48 || op == 52) return 1;
    }
    return 0;
}
