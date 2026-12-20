/* hle.h — funciones del SDK que el runtime hace él mismo (ganchos).
 * Pocket Native GC/Wii — GPL-3.0-or-later. */
#ifndef PN_HLE_H
#define PN_HLE_H

#include <stdint.h>
#include "cpu/cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* hooks.conf: una línea "Nombre 0xDIRECCION" por función (lo escribe el kit
 * con pn_sigscan.py). Los nombres conocidos están en hle.c. */
int hle_load_hooks(const char* path);
/* rels.bin: imágenes de RELs ya reubicadas a su dirección fija (kit). */
/* >= 0: módulos cargados; si no, HLE_RELS_* */
enum { HLE_RELS_MISSING = -1, HLE_RELS_BAD = -2, HLE_RELS_NOMAP = -3 };
int hle_load_rels(const char* path);
/* Para las pruebas: dónde guarda KPADSetControlMplsCallback la retrollamada. */
int hle_decode_cb_slot(uint32_t f, uint32_t* base, uint32_t* stride);
/* Desde control_mpls_callback (cb) encuentra dPad::ex_c::m_ex: base del canal 0
 * y tamaño de cada elemento. 0 si no se reconoce. */
int hle_find_ex_array(uint32_t cb, uint32_t* base, uint32_t* stride);

/* Lo llama el código generado (parche 0002 de DolRecomp). */
int dolrecomp_host_hook(CPUState* ctx, u32 pc);

/* ---- funciones del SDK hechas en nativo (hle_native.c, 0.2.44) ----------- */
typedef struct PnHleNative {
    const char* name;
    int (*fn)(CPUState*); /* 0: no se pudo (rango raro): se ejecuta la del juego */
    int check;            /* comprobación del código antes de instalar el gancho */
} PnHleNative;
extern const PnHleNative pn_hle_native_table[];
extern const unsigned pn_hle_native_count;
int pn_hle_native_check(int kind, uint32_t addr);
typedef struct PnHleNativeStats {
    uint64_t math_calls, mem_bytes, axfx_skipped, fallbacks;
} PnHleNativeStats;
extern PnHleNativeStats pn_hle_native_stats;
/* veces que se llamó a cada gancho desde la última consulta (para el latido) */
unsigned hle_hook_report(char* out, unsigned cap);

/* ---- mando de Wii sintético ---------------------------------------------- */
enum {
    WB_LEFT = 1 << 0, WB_RIGHT = 1 << 1, WB_DOWN = 1 << 2, WB_UP = 1 << 3, WB_PLUS = 1 << 4,
    WB_2 = 1 << 8, WB_1 = 1 << 9, WB_B = 1 << 10, WB_A = 1 << 11, WB_MINUS = 1 << 12,
    WB_Z = 1 << 13, WB_C = 1 << 14, WB_HOME = 1 << 15,
};
typedef struct PnWiiInput {
    uint32_t buttons;  /* WB_* */
    float lx, ly;      /* stick del Nunchuk, -1..1 (y hacia arriba) */
    float rx, ry;      /* stick derecho: pose de la espada / puntero */
    int shake_remote;  /* sacudir el Wiimote (ataque giratorio, etc.) */
    int shake_nunchuk; /* sacudir el Nunchuk (escudo) */
    int pointer_mode;  /* 1: el stick derecho mueve el puntero en vez de la espada */
} PnWiiInput;
void hle_set_wii_input(const PnWiiInput* in);

/* Ajustes de la MotionPlus sintética (perfil del juego). */
typedef struct PnMplsTuning {
    float max_yaw, max_pitch; /* radianes a los que llega el stick al tope */
    float follow;             /* 0..1: qué tan rápido sigue la pose al stick */
    float rot_scale;          /* vueltas/s por rad/cuadro */
    int axis[3];              /* qué eje de giro va en mpls_rot.x/y/z: 0 cabeceo, 1 guiñada, 2 alabeo */
    float sign[3];
} PnMplsTuning;
void hle_set_mpls_tuning(const PnMplsTuning* t);

/* Para las pruebas: llena un KPADStatus (0xF0 bytes) en memoria del invitado. */
void hle_fill_kpad(uint32_t guest_addr);

#ifdef __cplusplus
}
#endif
#endif
