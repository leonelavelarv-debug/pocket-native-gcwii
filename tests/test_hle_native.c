/* Funciones del SDK en nativo (0.2.44): memcpy/memset, matrices y vectores
 * del SDK, reverberación AXFX saltada y comprobación del código antes de
 * instalar el gancho. Pocket Native GC/Wii — GPL-3.0-or-later. */
#include "hle.h"
#include "pn_cpu.h"
#include "pn_run.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FALLA %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static uint32_t R(uint32_t a) { const uint8_t* p = pn_host(a); return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static void W(uint32_t a, uint32_t v) { uint8_t* p = pn_host(a); p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static float F(uint32_t a) { uint32_t v = R(a); float f; memcpy(&f, &v, 4); return f; }
static void WF(uint32_t a, float f) { uint32_t v; memcpy(&v, &f, 4); W(a, v); }
static void wm(uint32_t a, const float m[12]) { for (int i = 0; i < 12; i++) WF(a + 4u * (uint32_t)i, m[i]); }
static int near(float a, float b) { return fabsf(a - b) < 1e-4f; }

static CPUState c;
static int call(uint32_t pc) {
    c.lr = 0x80001234u;
    c.pc = pc;
    return dolrecomp_host_hook(&c, pc);
}

int main(void) {
    if (pn_mem_init(PN_CONSOLE_WII)) return 2;
    memset(&c, 0, sizeof c);
    pn_cpu_attach(&c);
    /* "código" de cada función: una psq_l al principio, como las del SDK */
    for (uint32_t a = 0x80010000u; a < 0x80010400u; a += 4) W(a, 0xE0230000u);
    W(0x80020000u, 0x38600000u); /* li r3,0: no parece del SDK de matrices */
    FILE* f = fopen("/tmp/pn_hooks_native.conf", "w");
    fprintf(f, "memcpy 0x80004000\nmemset 0x80004040\nmemcpy 0x80100000\nPSMTXConcat 0x80010000\nPSMTXInverse 0x80010040\n"
               "PSMTXMultVec 0x80010080\nPSVECMag 0x800100C0\nPSMTXConcatArray 0x80010100\n"
               "PSVECCrossProduct 0x80010140\nAXFXReverbStdExpCallback 0x80009000\nPSVECAdd 0x80020000\n"
               "KPADRead 0x80002000\n");
    fclose(f);
    CHECK(hle_load_hooks("/tmp/pn_hooks_native.conf") == 10); /* PSVECAdd y el memcpy fuera de .init se descartan */

    /* memcpy y memset en RAM; con la caché bloqueada se deja al juego */
    for (uint32_t i = 0; i < 100; i++) *pn_host(0x80100000u + i) = (uint8_t)i;
    c.gpr[3] = 0x90100000u; c.gpr[4] = 0x80100000u; c.gpr[5] = 100;
    CHECK(call(0x80004000u) == 1 && c.pc == 0x80001234u && c.gpr[3] == 0x90100000u);
    CHECK(*pn_host(0x90100000u + 63) == 63);
    c.gpr[3] = 0xE0000000u; c.gpr[4] = 0x80100000u; c.gpr[5] = 32;
    CHECK(call(0x80004000u) == 0);
    c.gpr[3] = 0x80100010u; c.gpr[4] = 0xAB; c.gpr[5] = 8;
    CHECK(call(0x80004040u) == 1 && *pn_host(0x80100017u) == 0xAB && *pn_host(0x80100018u) == 0x18);

    /* PSMTXConcat con el destino igual a la primera matriz */
    const float a[12] = {1, 2, 0, 5, 0, 1, 0, 6, 0, 0, 2, 7};
    const float b[12] = {0, -1, 0, 1, 1, 0, 0, 2, 0, 0, 1, 3};
    wm(0x80200000u, a);
    wm(0x80200040u, b);
    c.gpr[3] = 0x80200000u; c.gpr[4] = 0x80200040u; c.gpr[5] = 0x80200000u;
    CHECK(call(0x80010000u) == 1);
    /* fila 0 de a*b: (1,2,0)·cols = (2,-1,0), traslación 1+4+0+5 = 10 */
    CHECK(near(F(0x80200000u), 2) && near(F(0x80200004u), -1) && near(F(0x80200008u), 0) && near(F(0x8020000Cu), 10));
    /* fila 2: (0,0,2) -> (0,0,2), 2*3+7 = 13 */
    CHECK(near(F(0x80200028u), 2) && near(F(0x8020002Cu), 13));

    /* inversa: a * inv(a) = identidad; singular -> 0 */
    wm(0x80200000u, a);
    c.gpr[3] = 0x80200000u; c.gpr[4] = 0x80200080u;
    CHECK(call(0x80010040u) == 1 && c.gpr[3] == 1);
    c.gpr[3] = 0x80200000u; c.gpr[4] = 0x80200080u; c.gpr[5] = 0x802000C0u;
    CHECK(call(0x80010000u) == 1);
    const float id[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    int ok = 1;
    for (int i = 0; i < 12; i++) ok &= near(F(0x802000C0u + 4u * (uint32_t)i), id[i]);
    CHECK(ok);
    const float sing[12] = {1, 2, 3, 0, 2, 4, 6, 0, 0, 0, 1, 0};
    wm(0x80200000u, sing);
    W(0x80200080u, 0x12345678u);
    c.gpr[3] = 0x80200000u; c.gpr[4] = 0x80200080u;
    CHECK(call(0x80010040u) == 1 && c.gpr[3] == 0 && R(0x80200080u) == 0x12345678u);

    /* PSMTXMultVec y PSMTXConcatArray */
    wm(0x80200000u, a);
    WF(0x80200100u, 1); WF(0x80200104u, 1); WF(0x80200108u, 1);
    c.gpr[3] = 0x80200000u; c.gpr[4] = 0x80200100u; c.gpr[5] = 0x80200110u;
    CHECK(call(0x80010080u) == 1);
    CHECK(near(F(0x80200110u), 8) && near(F(0x80200114u), 7) && near(F(0x80200118u), 9));
    wm(0x80200140u, b); wm(0x80200170u, id);
    c.gpr[3] = 0x80200000u; c.gpr[4] = 0x80200140u; c.gpr[5] = 0x80200200u; c.gpr[6] = 2;
    CHECK(call(0x80010100u) == 1);
    CHECK(near(F(0x80200200u), 2) && near(F(0x8020020Cu), 10)); /* a*b */
    CHECK(near(F(0x80200230u), 1) && near(F(0x8020023Cu), 5));  /* a*I = a */

    /* PSVECMag devuelve en f1; producto vectorial */
    WF(0x80200300u, 3); WF(0x80200304u, 4); WF(0x80200308u, 12);
    c.gpr[3] = 0x80200300u;
    CHECK(call(0x800100C0u) == 1 && near((float)c.fpr[1], 13));
    WF(0x80200310u, 1); WF(0x80200314u, 0); WF(0x80200318u, 0);
    WF(0x80200320u, 0); WF(0x80200324u, 1); WF(0x80200328u, 0);
    c.gpr[3] = 0x80200310u; c.gpr[4] = 0x80200320u; c.gpr[5] = 0x80200330u;
    CHECK(call(0x80010140u) == 1 && near(F(0x80200330u), 0) && near(F(0x80200338u), 1));

    /* reverberación: vuelve sin tocar nada */
    W(0x80300000u, 0xCAFEBABEu);
    c.gpr[3] = 0x80300000u; c.gpr[4] = 0x80300100u;
    CHECK(call(0x80009000u) == 1 && c.pc == 0x80001234u && R(0x80300000u) == 0xCAFEBABEu);
    CHECK(pn_hle_native_stats.axfx_skipped == 1);

    /* gancho descartado: el juego hace su PSVECAdd */
    CHECK(call(0x80020000u) == 0);

    char rep[256];
    CHECK(hle_hook_report(rep, sizeof rep) >= 3 && strstr(rep, "PSMTXConcat") != NULL);

    pn_mem_shutdown();
    if (failures) return 1;
    puts("hle_native: memcpy, matrices, vectores y AXFX OK");
    return 0;
}
