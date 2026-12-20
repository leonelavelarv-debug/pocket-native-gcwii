/* Wiimote + Nunchuk + MotionPlus sintéticos: botones, stick, tajo con el
 * stick derecho y ganchos de KPAD/WPAD. Pocket Native GC/Wii — GPL-3.0+. */
#include "hle.h"
#include "pn_cpu.h"
#include "pn_run.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FALLA %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static uint32_t R(uint32_t a) { const uint8_t* p = pn_host(a); return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static float F(uint32_t a) { uint32_t v = R(a); float f; memcpy(&f, &v, 4); return f; }

int main(void) {
    if (pn_mem_init(PN_CONSOLE_WII)) return 2;
    FILE* f = fopen("/tmp/pn_hooks_w.conf", "w");
    fprintf(f, "KPADReadEx 0x80002000\nWPADProbe 0x80002010\nKPADGetMplsStatus 0x80002020\n");
    fclose(f);
    CHECK(hle_load_hooks("/tmp/pn_hooks_w.conf") == 3);
    CPUState c;
    memset(&c, 0, sizeof c);
    pn_cpu_attach(&c);

    /* KPADSetControlMplsCallback: de su código sale dónde guarda la
     * retrollamada (base + canal*tamaño); como lo compila el SDK */
    {
        static const uint32_t code[] = {
            0x9421FFF0, 0x7C0802A6, 0x90010014, 0x93E1000C, 0x7C9F2378, /* stwu; mflr; stw; stw; mr r31,r4 */
            0x93C10008, 0x7C7E1B78, 0x48000001,                         /* stw; mr r30,r3; bl */
            0x1C9E0750, 0x3CA08058, 0x38A5EDCC, 0x7C852214,             /* mulli; lis; addi; add */
            0x93E406C0, 0x48000001, 0x4E800020,                         /* stw r31,0x6C0(r4); bl; blr */
        };
        for (unsigned i = 0; i < sizeof code / sizeof code[0]; i++) {
            uint8_t* p = pn_host(0x80003000u + 4u * i);
            p[0] = (uint8_t)(code[i] >> 24); p[1] = (uint8_t)(code[i] >> 16);
            p[2] = (uint8_t)(code[i] >> 8); p[3] = (uint8_t)code[i];
        }
        uint32_t base = 0, stride = 0;
        CHECK(hle_decode_cb_slot(0x80003000u, &base, &stride));
        CHECK(base == 0x80580000u - 0x1234u + 0x6C0u && stride == 0x750u);
    }
    /* control_mpls_callback salta a on_0x54..57 (m_ex[canal].field_0x5X = true):
     * de ahí salen dPad::ex_c::m_ex y su tamaño (calibración simulada, 0.2.38) */
    {
        for (unsigned k = 0; k < 4; k++) {
            uint32_t at = 0x80004000u + 4u * k, to = 0x80004100u + 0x40u * k;
            uint32_t br = 0x48000000u | ((to - at) & 0x03FFFFFCu);
            static const uint32_t body[] = {0x1C0322DC, 0x3C808059, 0x38847A80, 0x38A00001, 0x7C840214, 0, 0x4E800020};
            uint32_t words[8] = {br};
            for (unsigned i = 0; i < 7; i++) {
                uint32_t w = i == 5 ? 0x98A40054u + k : body[i]; /* stb r5,0x54+k(r4) */
                uint8_t* p = pn_host(to + 4u * i);
                p[0] = (uint8_t)(w >> 24); p[1] = (uint8_t)(w >> 16); p[2] = (uint8_t)(w >> 8); p[3] = (uint8_t)w;
            }
            uint8_t* p = pn_host(at);
            p[0] = (uint8_t)(words[0] >> 24); p[1] = (uint8_t)(words[0] >> 16); p[2] = (uint8_t)(words[0] >> 8); p[3] = (uint8_t)words[0];
        }
        uint8_t* p = pn_host(0x80004010u);
        p[0] = 0x4E; p[1] = 0x80; p[2] = 0x00; p[3] = 0x20;
        uint32_t base = 0, stride = 0;
        CHECK(hle_find_ex_array(0x80004000u, &base, &stride));
        CHECK(base == 0x80597A80u && stride == 0x22DCu);
    }
    const uint64_t FRAME = 1012500u; /* 1/60 s de timebase de Wii (60.75 MHz) */
    c.timebase = FRAME;
    const uint32_t S = 0x90200000u, RES = 0x90201000u, TYPE = 0x90201004u;

    PnWiiInput in = {0};
    in.buttons = WB_A | WB_Z;
    in.lx = 0.5f; in.ly = -1.f;
    hle_set_wii_input(&in);
    c.gpr[3] = 0; c.gpr[4] = S; c.gpr[5] = 16; c.gpr[6] = RES; c.lr = 0x80001234u;
    CHECK(dolrecomp_host_hook(&c, 0x80002000u) && c.gpr[3] == 1 && c.pc == 0x80001234u && R(RES) == 0);
    CHECK(R(S) == (WB_A | WB_Z) && R(S + 4) == (WB_A | WB_Z));
    CHECK(*pn_host(S + 0x5C) == 6 && *pn_host(S + 0x5F) == 16);
    CHECK(F(S + 0x60) == 0.5f && F(S + 0x64) == -1.f);
    CHECK(fabsf(F(S + 0xD8) - 1.f) < 1e-5f); /* base y = (0,1,0) en reposo */
    /* segundo cuadro: A sigue apretado (no es trig), Z soltado (release) */
    in.buttons = WB_A;
    hle_set_wii_input(&in);
    c.timebase += FRAME;
    c.gpr[3] = 0; c.gpr[4] = S; c.gpr[6] = RES;
    dolrecomp_host_hook(&c, 0x80002000u);
    CHECK(R(S) == WB_A && R(S + 4) == 0 && R(S + 8) == WB_Z);
    /* tajo: stick derecho a la derecha de golpe -> giro grande en guiñada */
    in.rx = 1.f;
    hle_set_wii_input(&in);
    c.timebase += FRAME;
    c.gpr[3] = 0; c.gpr[4] = S; c.gpr[5] = 16; c.gpr[6] = RES;
    dolrecomp_host_hook(&c, 0x80002000u);
    float yaw_rate = F(S + 0xB4), basis = F(S + 0xC8);
    CHECK(fabsf(yaw_rate) > 1.f);
    /* el juego vuelve a leer en el mismo cuadro: misma pose, misma velocidad
     * (antes la espada avanzaba otra vez y el tajo salía distinto) */
    c.gpr[3] = 0; c.gpr[4] = S; c.gpr[5] = 16; c.gpr[6] = RES;
    dolrecomp_host_hook(&c, 0x80002000u);
    CHECK(F(S + 0xB4) == yaw_rate && F(S + 0xC8) == basis);
    /* pedir 0 muestras no escribe nada */
    memset(pn_host(S), 0xEE, 4);
    c.gpr[3] = 0; c.gpr[4] = S; c.gpr[5] = 0; c.gpr[6] = RES;
    dolrecomp_host_hook(&c, 0x80002000u);
    CHECK(c.gpr[3] == 0 && R(S) == 0xEEEEEEEEu);
    /* manteniendo la pose, la velocidad baja */
    for (int i = 0; i < 20; i++) { c.timebase += FRAME; c.gpr[3] = 0; c.gpr[4] = S; c.gpr[5] = 16; dolrecomp_host_hook(&c, 0x80002000u); }
    CHECK(fabsf(F(S + 0xB4)) < 0.05f);
    /* misma trayectoria a 60 y a 30 lecturas por segundo */
    {
        float pose60, pose30;
        in.rx = -1.f; hle_set_wii_input(&in);
        for (int i = 0; i < 6; i++) { c.timebase += FRAME; c.gpr[3] = 0; c.gpr[4] = S; c.gpr[5] = 16; dolrecomp_host_hook(&c, 0x80002000u); }
        pose60 = F(S + 0xC8);
        in.rx = 1.f; hle_set_wii_input(&in);
        for (int i = 0; i < 40; i++) { c.timebase += FRAME; c.gpr[3] = 0; c.gpr[4] = S; c.gpr[5] = 16; dolrecomp_host_hook(&c, 0x80002000u); }
        in.rx = -1.f; hle_set_wii_input(&in);
        for (int i = 0; i < 3; i++) { c.timebase += 2 * FRAME; c.gpr[3] = 0; c.gpr[4] = S; c.gpr[5] = 16; dolrecomp_host_hook(&c, 0x80002000u); }
        pose30 = F(S + 0xC8);
        CHECK(fabsf(pose60 - pose30) < 1e-3f);
    }
    /* lecturas muy seguidas (cada 0.1 ms durante 10 ms): la pose avanza igual
     * que con una sola lectura a los 10 ms */
    {
        in.rx = 0.f; hle_set_wii_input(&in);
        for (int i = 0; i < 60; i++) { c.timebase += FRAME; c.gpr[3] = 0; c.gpr[4] = S; c.gpr[5] = 16; dolrecomp_host_hook(&c, 0x80002000u); }
        float rest = F(S + 0xD0); /* -sen(giro) */
        in.rx = 1.f; hle_set_wii_input(&in);
        for (int i = 0; i < 100; i++) { c.timebase += 6075u; c.gpr[3] = 0; c.gpr[4] = S; c.gpr[5] = 16; dolrecomp_host_hook(&c, 0x80002000u); }
        float many = F(S + 0xD0);
        CHECK(fabsf(many - rest) > 0.15f); /* antes: no se movía nada */
    }
    /* canal 1: sin mando */
    c.gpr[3] = 1; c.gpr[4] = S; c.gpr[6] = RES;
    dolrecomp_host_hook(&c, 0x80002000u);
    CHECK(c.gpr[3] == 0 && (int32_t)R(RES) == -1);
    /* WPADProbe y estado de la MotionPlus */
    c.gpr[3] = 0; c.gpr[4] = TYPE;
    dolrecomp_host_hook(&c, 0x80002010u);
    CHECK(c.gpr[3] == 0 && R(TYPE) == 6);
    c.gpr[3] = 0;
    dolrecomp_host_hook(&c, 0x80002020u);
    CHECK(c.gpr[3] == 5);
    pn_mem_shutdown();
    if (failures) return 1;
    printf("Wiimote sintético OK (tajo: %.2f vueltas/s)\n", yaw_rate);
    return 0;
}
