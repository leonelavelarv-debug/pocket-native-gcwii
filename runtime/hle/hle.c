/* hle.c — ganchos de alto nivel: RELs en dirección fija y mando de Wii.
 *
 * Pocket Native GC/Wii — GPL-3.0-or-later.
 * Estructuras (OSModuleHeader, KPADStatus) según la decompilación de
 * Skyward Sword (zeldaret/ss, CC0) y WiiBrew.
 *
 * ---- RELs ----
 * Un REL es código que el juego carga en su montón cuando lo necesita y
 * enlaza con OSLink. La dirección real depende del montón, así que ningún
 * recompilador puede saberla. Solución: el kit le da a cada REL una dirección
 * fija fuera de la RAM del juego, pero a menos de 32 MiB del código del DOL
 * (alcance de un bl): justo encima de MEM1 (0x81800000) o, si no caben,
 * justo debajo de 0x80000000. DolRecomp lo compila
 * ahí, y el kit guarda su imagen ya reubicada en rels.bin. Cuando el juego
 * llama a OSLink, aquí se copia esa imagen a su dirección fija, se borra su
 * BSS y se deja el encabezado del juego como OSLink lo dejaría, pero con
 * direcciones fijas. El prólogo, las vtables y los punteros del REL caen
 * así en código ya recompilado.
 *
 * ---- Mando ----
 * KPADReadEx / KPADRead / WPADProbe / KPADGetMplsStatus devuelven un
 * Wiimote + Nunchuk + MotionPlus sintéticos hechos con el mando de la
 * consola: el stick derecho es la pose de la espada; moverlo rápido es
 * un tajo en esa dirección (velocidad angular de la MotionPlus).
 */
#include "hle.h"
#include "../cpu/pn_mem.h"
#include "../cpu/pn_gp.h"
#include "../cpu/pn_run_ext.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t R32(uint32_t a) { const uint8_t* p = pn_host(a); return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static void W32(uint32_t a, uint32_t v) { uint8_t* p = pn_host(a); p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void WF(uint32_t a, float f) { uint32_t v; memcpy(&v, &f, 4); W32(a, v); }
static void W8(uint32_t a, uint8_t v) { *pn_host(a) = v; }

/* ===================================================================== RELs */
typedef struct RelImage {
    uint32_t id, base, fix_size, bss_size, bss_align, size;
    uint8_t* data;
} RelImage;
static RelImage* rels;
static uint32_t rel_count;

static uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

static void free_rels(RelImage* r, uint32_t n) {
    if (!r) return;
    for (uint32_t i = 0; i < n; i++) free(r[i].data);
    free(r);
}

/* La tabla solo se publica si la carga entera fue válida: un rels.bin a
 * medias no debe dejar módulos con dirección pero sin memoria. */
int hle_load_rels(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return HLE_RELS_MISSING;
    uint8_t h[8];
    if (fread(h, 1, 8, f) != 8 || memcmp(h, "PNRL", 4) != 0) { fclose(f); return HLE_RELS_BAD; }
    uint32_t n = be32(h + 4);
    if (!n || n > 4096) { fclose(f); return HLE_RELS_BAD; }
    RelImage* t = calloc(n, sizeof *t);
    if (!t) { fclose(f); return HLE_RELS_BAD; }
    uint32_t lo = 0xFFFFFFFFu, hi = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t e[28];
        if (fread(e, 1, 28, f) != 28) { fclose(f); free_rels(t, n); return HLE_RELS_BAD; }
        t[i].id = be32(e); t[i].base = be32(e + 4); t[i].fix_size = be32(e + 8);
        t[i].bss_size = be32(e + 12); t[i].bss_align = be32(e + 16); t[i].size = be32(e + 20);
        uint64_t end = (uint64_t)t[i].base + t[i].fix_size + t[i].bss_size + t[i].bss_align + 32;
        if (end > 0xFFFFFFFFull) { fclose(f); free_rels(t, n); return HLE_RELS_BAD; }
        if (t[i].base < lo) lo = t[i].base;
        if (end > hi) hi = (uint32_t)end;
    }
    for (uint32_t i = 0; i < n; i++) {
        t[i].data = malloc(t[i].size ? t[i].size : 1);
        if (!t[i].data || fread(t[i].data, 1, t[i].size, f) != t[i].size) { fclose(f); free_rels(t, n); return HLE_RELS_BAD; }
    }
    fclose(f);
    int m = pn_mem_map_extra(lo, hi - lo);
    if (m) {
        static const char* why[] = {"", "argumento", "fuera de la reserva", "solapa MEM1/MEM2/L2C", "mmap"};
        fprintf(stderr, "hle: no se pudo mapear la zona de RELs %08X-%08X (%s)\n", lo, hi, why[-m < 5 ? -m : 0]);
        free_rels(t, n);
        return HLE_RELS_NOMAP;
    }
    free_rels(rels, rel_count);
    rels = t;
    rel_count = n;
    fprintf(stderr, "hle: %u RELs en dirección fija %08X-%08X\n", rel_count, lo, hi);
    return (int)rel_count;
}

static RelImage* rel_by_id(uint32_t id) {
    for (uint32_t i = 0; i < rel_count; i++) if (rels[i].id == id) return &rels[i];
    return NULL;
}

#define OS_MODULE_HEAD 0x800030C8u
#define OS_MODULE_TAIL 0x800030CCu

static uint32_t align_up(uint32_t v, uint32_t a) { return a > 1 ? (v + a - 1) & ~(a - 1) : v; }

/* OSLink / OSLinkFixed (r3 = info, r4 = bss del juego, ignorado) */
static int hle_os_link(CPUState* c) {
    uint32_t m = c->gpr[3];
    uint32_t id = R32(m);
    RelImage* r = rel_by_id(id);
    if (!r) {
        fprintf(stderr, "hle: OSLink de un REL desconocido (id %u): recompila con el kit\n", id);
        c->gpr[3] = 0;
        return 1;
    }
    memcpy(pn_host(r->base), r->data, r->size);
    uint32_t bss = align_up(r->base + r->fix_size, r->bss_align ? r->bss_align : 4);
    memset(pn_host(bss), 0, r->bss_size);

    /* El encabezado del juego, como lo deja OSLink, pero con direcciones fijas.
     * Los desplazamientos salen SIEMPRE de la copia original (r->data, la
     * cabecera tal cual viene en el archivo), no de lo que haya en m: antes se
     * decidía "desplazamiento o ya absoluto" con 0x80000000, y en la ventana
     * baja (0x7F...) las direcciones absolutas quedaban por debajo, así que
     * OSLink -> OSUnlink -> OSLink las volvía a desplazar. Ahora reenlazar da
     * siempre el mismo resultado. */
    const uint8_t* h = r->data;
    uint32_t nsec = be32(h + 0x0C), info_off = be32(h + 0x10);
    if ((uint64_t)info_off + 8ull * nsec > r->size) {
        fprintf(stderr, "hle: cabecera del REL %u fuera de su imagen\n", id);
        c->gpr[3] = 0;
        return 1;
    }
    uint32_t info = m + info_off;
    W32(m + 0x0C, nsec);
    W32(m + 0x10, info);
    uint32_t bss_cursor = bss;
    for (uint32_t s = 0; s < nsec; s++) {
        uint32_t off = be32(h + info_off + 8 * s), size = be32(h + info_off + 8 * s + 4);
        uint32_t e = info + 8 * s;
        W32(e + 4, size);
        if (off) W32(e, (r->base + (off & ~1u)) | (off & 1u));
        else if (size) { W32(e, bss_cursor); bss_cursor = align_up(bss_cursor + size, r->bss_align ? r->bss_align : 4); }
        else W32(e, 0);
    }
    uint32_t name = be32(h + 0x14), relo = be32(h + 0x24), imp = be32(h + 0x28);
    W32(m + 0x14, name ? name + m : 0); /* nombre */
    W32(m + 0x24, relo + m);            /* reubicaciones */
    W32(m + 0x28, imp + m);             /* importaciones */
    for (int k = 0; k < 3; k++) {       /* prólogo, epílogo, no resuelto */
        uint8_t sec = h[0x30 + k];
        uint32_t fn = be32(h + 0x34 + 4u * (uint32_t)k);
        if (sec && sec < nsec) W32(m + 0x34 + 4u * (uint32_t)k, (R32(info + 8u * sec) & ~1u) + fn);
        else W32(m + 0x34 + 4u * (uint32_t)k, fn);
    }
    pn_lookup_invalidate(r->base, r->fix_size); /* el despachador no se fía de lo de antes */
    /* a la lista de módulos del SO (OSUnlink y el depurador la recorren) */
    uint32_t tail = R32(OS_MODULE_TAIL);
    W32(m + 4, 0);
    W32(m + 8, tail);
    if (tail) W32(tail + 4, m); else W32(OS_MODULE_HEAD, m);
    W32(OS_MODULE_TAIL, m);
    c->gpr[3] = 1;
    return 1;
}

static int hle_os_unlink(CPUState* c) {
    uint32_t m = c->gpr[3], next = R32(m + 4), prev = R32(m + 8);
    RelImage* r = rel_by_id(R32(m));
    if (r) pn_lookup_invalidate(r->base, r->fix_size);
    if (prev) W32(prev + 4, next); else W32(OS_MODULE_HEAD, next);
    if (next) W32(next + 8, prev); else W32(OS_MODULE_TAIL, prev);
    c->gpr[3] = 1;
    return 1;
}

/* ============================================================ mando de Wii */
/* La entrada la escribe el hilo principal y la lee el del CPU. Un mutex: se
 * toma una vez por sondeo y una por lectura de KPAD, coste despreciable, y a
 * diferencia del seqlock con memcpy no es una carrera de datos en C. */
static PnWiiInput input;
static pthread_mutex_t input_lock = PTHREAD_MUTEX_INITIALIZER;
static PnMplsTuning tune = {0.9f, 0.7f, 0.45f, 9.55f, {0, 1, 2}, {1.f, 1.f, 1.f}};
void hle_set_wii_input(const PnWiiInput* in) {
    pthread_mutex_lock(&input_lock);
    input = *in;
    pthread_mutex_unlock(&input_lock);
}
static void read_input(PnWiiInput* out) {
    pthread_mutex_lock(&input_lock);
    *out = input;
    pthread_mutex_unlock(&input_lock);
}
void hle_set_mpls_tuning(const PnMplsTuning* t) { tune = *t; }

static struct {
    float yaw, pitch, roll;
    float px, py;
    uint32_t prev_buttons;
    float prev_acc[3];
    float rates[3]; /* última velocidad angular (para lecturas repetidas) */
    float push[2];  /* último empujón del tajo */
    uint64_t last_tb;
} st;

/* Reloj del Wii: timebase a 243 MHz / 4. La pose avanza con el tiempo
 * emulado, no por lectura: si el juego llama a KPADRead dos veces en el
 * mismo cuadro, la espada no va al doble de rápido. Los ajustes del perfil
 * (follow, rot_scale) siguen expresados por cuadro de 60 Hz. */
#define WII_TB_HZ 60750000.0
static void fill_kpad(uint32_t a, uint64_t tb) {
    PnWiiInput in;
    read_input(&in);
    memset(pn_host(a), 0, 0xF0);

    uint32_t hold = in.buttons, trig = hold & ~st.prev_buttons, rel = st.prev_buttons & ~hold;
    st.prev_buttons = hold;
    W32(a + 0x00, hold); W32(a + 0x04, trig); W32(a + 0x08, rel);

    /* cuántos cuadros de 60 Hz pasaron desde la lectura anterior */
    float frames = 1.f;
    if (tb) {
        frames = st.last_tb && tb >= st.last_tb ? (float)((double)(tb - st.last_tb) * 60.0 / WII_TB_HZ) : 1.f;
        if (frames > 6.f) frames = 6.f; /* pausa larga: no dar un latigazo */
    }
    /* lecturas a menos de ~0.5 ms: misma muestra. La marca de tiempo solo
     * avanza cuando se integra: muchas lecturas seguidas suman su tiempo
     * (antes cada una reiniciaba el reloj y la espada no se movía nunca). */
    int advance = frames >= 0.03f;
    if (tb && advance) st.last_tb = tb;

    /* pose de la espada: sigue al stick derecho (salvo en modo puntero) */
    float ty = in.pointer_mode ? 0.f : -in.rx * tune.max_yaw;
    float tp = in.pointer_mode ? 0.f : in.ry * tune.max_pitch;
    if (advance) {
        float alpha = 1.f - powf(1.f - tune.follow, frames);
        float dyaw = (ty - st.yaw) * alpha, dpitch = (tp - st.pitch) * alpha;
        float droll = in.shake_remote ? 0.6f * frames : -st.roll * (1.f - powf(0.5f, frames));
        st.yaw += dyaw; st.pitch += dpitch; st.roll += droll;
        /* por cuadro de 60 Hz, como antes: rot_scale convierte rad/cuadro en vueltas/s */
        st.rates[0] = dpitch / frames; st.rates[1] = dyaw / frames; st.rates[2] = droll / frames;
        st.push[0] = dyaw / frames; st.push[1] = dpitch / frames;
    }
    float cy = cosf(st.yaw), sy = sinf(st.yaw), cp = cosf(st.pitch), sp = sinf(st.pitch);

    /* aceleración: gravedad en ejes del Wiimote + empujón del tajo */
    float acc[3] = {0.f, -cp, sp};
    acc[0] += st.push[0] * 6.f; acc[2] -= st.push[1] * 6.f;
    if (in.shake_remote) acc[1] += 2.5f;
    WF(a + 0x0C, acc[0]); WF(a + 0x10, acc[1]); WF(a + 0x14, acc[2]);
    float av = sqrtf(acc[0] * acc[0] + acc[1] * acc[1] + acc[2] * acc[2]);
    float ds = sqrtf((acc[0] - st.prev_acc[0]) * (acc[0] - st.prev_acc[0]) + (acc[1] - st.prev_acc[1]) * (acc[1] - st.prev_acc[1]) +
                     (acc[2] - st.prev_acc[2]) * (acc[2] - st.prev_acc[2]));
    memcpy(st.prev_acc, acc, sizeof acc);
    WF(a + 0x18, av); WF(a + 0x1C, ds);

    /* puntero (menús, apuntar objetos) */
    float decay = advance ? powf(0.8f, frames) : 1.f;
    float nx = in.pointer_mode ? in.rx : st.px * decay, ny = in.pointer_mode ? -in.ry : st.py * decay;
    WF(a + 0x20, nx); WF(a + 0x24, ny);
    WF(a + 0x28, nx - st.px); WF(a + 0x2C, ny - st.py);
    WF(a + 0x30, sqrtf((nx - st.px) * (nx - st.px) + (ny - st.py) * (ny - st.py)));
    st.px = nx; st.py = ny;
    WF(a + 0x34, 1.f);  /* horizonte */
    WF(a + 0x48, 1.f);  /* distancia a la barra */
    WF(a + 0x58, 1.f);  /* acc_vertical.y */
    W8(a + 0x5C, 6);    /* WPAD_DEV_MPLS_PT_FS: Wiimote + MotionPlus + Nunchuk */
    W8(a + 0x5D, 0);
    W8(a + 0x5E, 2);    /* puntero válido */
    W8(a + 0x5F, 16);   /* WPAD_FMT_MOTION_PLUS */

    /* Nunchuk */
    WF(a + 0x60, in.lx); WF(a + 0x64, in.ly);
    float sh = in.shake_nunchuk ? 2.5f : 0.f;
    WF(a + 0x68, 0.f); WF(a + 0x6C, -1.f + sh); WF(a + 0x70, 0.f);
    WF(a + 0x74, 1.f + sh); WF(a + 0x78, sh);

    /* MotionPlus: velocidad angular (vueltas/s) y base de orientación */
    for (int k = 0; k < 3; k++) WF(a + 0xB0 + 4u * (uint32_t)k, st.rates[tune.axis[k] % 3] * tune.rot_scale * tune.sign[k]);
    WF(a + 0xC8, cy);      WF(a + 0xCC, 0.f);  WF(a + 0xD0, -sy);
    WF(a + 0xD4, sy * sp); WF(a + 0xD8, cp);   WF(a + 0xDC, cy * sp);
    WF(a + 0xE0, sy * cp); WF(a + 0xE4, -sp);  WF(a + 0xE8, cy * cp);
}

/* API de pruebas: una lectura por cuadro nominal de 60 Hz */
void hle_fill_kpad(uint32_t a) { fill_kpad(a, 0); }

/* ---- retrollamada de configuración de la MotionPlus -----------------------
 * Skyward Sword registra con KPADSetControlMplsCallback una función que el
 * KPAD llama cuando termina de activar la MotionPlus (código 1). Sin un
 * Wiimote de verdad el KPAD nunca la llama y dPad se queda para siempre en
 * "activando MotionPlus": el juego no pasa del arranque (pantalla negra).
 * El KPADReadEx es nuestro, así que la llamamos aquí. La ranura donde el SDK
 * guarda el puntero se saca de leer el código de KPADSetControlMplsCallback,
 * que va justo después de KPADGetMplsStatus (gancho conocido). */
static uint32_t mpls_get_status_addr; /* KPADGetMplsStatus del DOL */
static int mpls_slot_state;           /* 0 sin buscar, 1 encontrada, -1 no */
static uint32_t mpls_slot_base, mpls_slot_stride;

typedef struct { int known; uint32_t a, b; int cb; } Lin; /* valor = a + b*canal */
/* Lee el código de KPADSetControlMplsCallback(chan=r3, cb=r4) y devuelve
 * dónde guarda cb: base + canal*stride. 0 si no se reconoce. */
/* mode 0: el stw del puntero de retrollamada (r4); mode 1: el primer stb/stbx
 * cuya dirección depende del canal (r3) */
static int decode_lin(uint32_t f, int mode, uint32_t* base, uint32_t* stride) {
    Lin r[32];
    memset(r, 0, sizeof r);
    r[3].known = 1; r[3].b = 1;
    r[4].cb = 1;
    for (unsigned i = 0; i < 40; i++) {
        uint32_t in = R32(f + 4u * i);
        unsigned op = in >> 26, d = (in >> 21) & 31, a = (in >> 16) & 31, b = (in >> 11) & 31;
        int16_t simm = (int16_t)(in & 0xFFFF);
        if (in == 0x4E800020u) break; /* blr */
        if (op == 15) { /* addis */
            Lin v = {0};
            if (a == 0) { v.known = 1; v.a = (uint32_t)simm << 16; }
            else if (r[a].known) { v = r[a]; v.a += (uint32_t)simm << 16; }
            r[d] = v;
        } else if (op == 14) { /* addi */
            Lin v = {0};
            if (a == 0) { v.known = 1; v.a = (uint32_t)(int32_t)simm; }
            else if (r[a].known) { v = r[a]; v.a += (uint32_t)(int32_t)simm; }
            r[d] = v;
        } else if (op == 7) { /* mulli */
            Lin v = {0};
            if (r[a].known) { v.known = 1; v.a = r[a].a * (uint32_t)(int32_t)simm; v.b = r[a].b * (uint32_t)(int32_t)simm; }
            r[d] = v;
        } else if (op == 31 && ((in >> 1) & 0x3FF) == 444 && d == b) { /* mr a, d */
            r[a] = r[d];
        } else if (op == 31 && ((in >> 1) & 0x3FF) == 266) { /* add d, a, b */
            Lin v = {0};
            if (r[a].known && r[b].known) { v.known = 1; v.a = r[a].a + r[b].a; v.b = r[a].b + r[b].b; }
            r[d] = v;
        } else if (op == 21) { /* rlwinm: solo slwi */
            unsigned sh = b, mb = (in >> 6) & 31, me = (in >> 1) & 31;
            Lin v = {0};
            if (mb == 0 && me == 31 - sh && r[d].known) { v.known = 1; v.a = r[d].a << sh; v.b = r[d].b << sh; }
            r[a] = v;
        } else if (op == 38 && mode == 1) { /* stb d, simm(a) */
            if (a != 0 && r[a].known && r[a].b) {
                *base = r[a].a + (uint32_t)(int32_t)simm;
                *stride = r[a].b;
                return 1;
            }
        } else if (op == 31 && ((in >> 1) & 0x3FF) == 215 && mode == 1) { /* stbx d, a, b */
            if (a != 0 && r[a].known && r[b].known && (r[a].b + r[b].b)) {
                *base = r[a].a + r[b].a;
                *stride = r[a].b + r[b].b;
                return 1;
            }
        } else if (op == 36 && mode == 0) { /* stw d, simm(a) */
            if (r[d].cb && a != 0 && r[a].known && r[a].b) {
                *base = r[a].a + (uint32_t)(int32_t)simm;
                *stride = r[a].b;
                return 1;
            }
        } else if (op == 18 && (in & 1)) { /* bl: se pierden los registros volátiles */
            for (unsigned k = 0; k <= 12; k++) if (k != 1 && k != 2) memset(&r[k], 0, sizeof r[k]);
        } else if (op == 32 || op == 34 || op == 40) { /* lwz/lbz/lhz: valor desconocido */
            memset(&r[d], 0, sizeof r[d]);
        }
    }
    return 0;
}
int hle_decode_cb_slot(uint32_t f, uint32_t* base, uint32_t* stride) { return decode_lin(f, 0, base, stride); }

/* ---- calibración de la MotionPlus (0.2.38) ---------------------------------
 * dPad::ex_c::workMplsCalibration copia cada cuadro KPADWorkMplsCalibration()
 * en mCalibrationWork (+0x40) mientras mIsCalibrating (+0x47); 0.0 es "hecho".
 * El KPAD real calibra con las lecturas crudas del giroscopio, que aquí no
 * existen (KPADReadEx es nuestro): nunca llegaba a 0 y a los 30 s salía
 * "No se ha podido realizar la calibración". Tras 1,5 s de reloj del juego con
 * el mando "quieto" se marca como terminada, igual que hace el propio
 * workMplsCalibration: mIsCalibrating = 0, mCalibrationWork = 0, field_0x48 = 60.
 * dPad::ex_c::m_ex se encuentra sin símbolos: la retrollamada de MotionPlus
 * (control_mpls_callback) salta a on_0x54..on_0x57, que hacen
 * m_ex[canal].field_0x54..57 = true; sus cuatro stb dan la base y el tamaño. */
static int ex_state; /* 0 sin buscar, 1 encontrada, -1 no */
static uint32_t ex_base, ex_stride;
static uint64_t calib_t0;
/* Plan B (0.2.39): en la PRIMERA llamada a la retrollamada con código 1,
 * on_0x57 pone m_ex[0].field_0x57 de 0 a 1. Se fotografía la zona de datos
 * del DOL antes y después y el único byte que pasó de 0 a 1 es ese campo. */
#define EX_SNAP_LO 0x804C0000u
#define EX_SNAP_HI 0x806A0000u
static uint8_t* ex_snap;
static int ex_diff_state; /* 0 sin hacer, 1 encontrado, -1 no */
static uint32_t ex_diff_field;

int hle_find_ex_array(uint32_t cb, uint32_t* base, uint32_t* stride) {
    uint32_t addr[8], st[8];
    unsigned n = 0;
    for (unsigned i = 0; i < 24 && n < 8; i++) {
        uint32_t pc = cb + 4u * i, in = R32(pc);
        if (in == 0x4E800020u) break;
        if ((in >> 26) == 18 && !(in & 2)) { /* b/bl relativo */
            int32_t li = (int32_t)(in & 0x03FFFFFCu);
            if (li & 0x02000000) li -= 0x04000000;
            uint32_t t = pc + (uint32_t)li, a, s2;
            if ((t & 0xF0000003u) == 0x80000000u && decode_lin(t, 1, &a, &s2)) { addr[n] = a; st[n] = s2; n++; }
        }
    }
    if (n < 2) return 0;
    uint32_t lo = addr[0], hi = addr[0];
    for (unsigned k = 0; k < n; k++) {
        if (st[k] != st[0]) return 0;
        if (addr[k] < lo) lo = addr[k];
        if (addr[k] > hi) hi = addr[k];
    }
    /* field_0x54..0x57: cuatro bytes seguidos, el más bajo es +0x54 */
    if (n != 4 || hi - lo != 3 || st[0] < 0x100u || st[0] > 0x10000u) return 0;
    *base = lo - 0x54u;
    *stride = st[0];
    return 1;
}

static void ex_snapshot_before(void) {
    if (ex_diff_state || ex_snap) return;
    ex_snap = malloc(EX_SNAP_HI - EX_SNAP_LO);
    if (ex_snap) memcpy(ex_snap, pn_host(EX_SNAP_LO), EX_SNAP_HI - EX_SNAP_LO);
    else ex_diff_state = -1;
}
static void ex_snapshot_after(void) {
    if (ex_diff_state || !ex_snap) return;
    const uint8_t* now = pn_host(EX_SNAP_LO);
    uint32_t hits[16], n = 0;
    for (uint32_t i = 0; i < EX_SNAP_HI - EX_SNAP_LO; i++)
        if (ex_snap[i] == 0 && now[i] == 1) { if (n < 16) hits[n] = EX_SNAP_LO + i; n++; }
    free(ex_snap);
    ex_snap = NULL;
    /* el constructor de ex_c deja field_0x50 = true y mNeedMplsCalibration
     * (+0x4E) = true: sirve para descartar otros bytes si cambió más de uno */
    uint32_t pick = 0, good = 0;
    for (uint32_t k = 0; k < n && k < 16; k++) {
        uint32_t b = hits[k] - 0x57u;
        if (hits[k] >= EX_SNAP_LO + 0x57u && *pn_host(b + 0x50) == 1 && *pn_host(b + 0x4E) == 1) { pick = hits[k]; good++; }
    }
    if (good == 1) { ex_diff_state = 1; ex_diff_field = pick; }
    else ex_diff_state = -1;
    fprintf(stderr, "hle: la retrollamada de MotionPlus cambió %u byte(s) de 0 a 1%s", n, n ? ":" : "");
    for (uint32_t k = 0; k < n && k < 4; k++) fprintf(stderr, " %08X", hits[k]);
    fprintf(stderr, " (%u con forma de dPad::ex_c)\n", good);
}

/* Estado de dPad::ex_c de la consola 0 en el registro cuando cambia */
static void ex_watch(CPUState* c) {
    static uint8_t last[0x60];
    static int have;
    static unsigned lines;
    if (lines >= 60) return;
    const uint8_t* e = pn_host(ex_base);
    static const uint8_t offs[] = {0x24, 0x30, 0x40, 0x47, 0x4E, 0x52, 0x54, 0x55, 0x56, 0x57, 0x5B};
    int changed = !have;
    for (unsigned k = 0; k < sizeof offs; k++)
        if (memcmp(last + offs[k], e + offs[k], offs[k] <= 0x40 ? 4u : 1u) != 0) changed = 1;
    if (!changed) return;
    memcpy(last, e, sizeof last);
    have = 1;
    lines++;
    float work;
    uint32_t w = R32(ex_base + 0x40);
    memcpy(&work, &w, 4);
    fprintf(stderr, "dpad: t=%.1fs sonda %d tipo %u calibrando %u trabajo %.3f f48 %d necesita %u mpls %u f54-57 %u%u%u%u f5B %u\n",
            (double)c->timebase / 60750000.0, (int32_t)R32(ex_base + 0x24), R32(ex_base + 0x30), e[0x47], (double)work,
            (int32_t)R32(ex_base + 0x48), e[0x4E], e[0x52], e[0x54], e[0x55], e[0x56], e[0x57], e[0x5B]);
}

static void mpls_calibration(CPUState* c) {
    if (mpls_slot_state != 1) return;
    if (ex_state == 0) {
        uint32_t cb = R32(mpls_slot_base);
        if ((cb & 0xF0000003u) != 0x80000000u) return;
        if (hle_find_ex_array(cb, &ex_base, &ex_stride)) {
            ex_state = 1;
            fprintf(stderr, "hle: dPad::ex_c::m_ex en %08X (tamaño %u): calibración de la MotionPlus simulada\n",
                    ex_base, ex_stride);
        } else if (ex_diff_state == 1) {
            ex_state = 1;
            ex_base = ex_diff_field - 0x57u;
            ex_stride = 0;
            fprintf(stderr, "hle: dPad::ex_c::m_ex[0] en %08X (por el byte que cambió la retrollamada): "
                            "calibración de la MotionPlus simulada\n", ex_base);
        } else if (ex_diff_state == -1) {
            ex_state = -1;
            fprintf(stderr, "hle: no se encontró dPad::ex_c::m_ex desde la retrollamada %08X: sin calibración simulada\n", cb);
        } else {
            return; /* la foto aún no está */
        }
    }
    if (ex_state != 1) return;
    ex_watch(c);
    uint32_t e = ex_base; /* canal 0 */
    if (!*pn_host(e + 0x47)) { calib_t0 = 0; return; }
    uint64_t tb = c->timebase ? c->timebase : 1;
    if (!calib_t0) { calib_t0 = tb; return; }
    if (tb - calib_t0 < 91125000ull) return; /* 1,5 s a 60,75 MHz */
    W8(e + 0x47, 0);
    W32(e + 0x40, 0);  /* 0.0f */
    W32(e + 0x48, 60);
    calib_t0 = 0;
    static unsigned logged;
    if (logged++ < 5) fprintf(stderr, "hle: calibración de la MotionPlus terminada\n");
}

static void mpls_config_done(CPUState* c) {
    if (mpls_slot_state == 0) {
        mpls_slot_state = -1;
        uint32_t f = mpls_get_status_addr ? mpls_get_status_addr + 0x10u : 0;
        if (f && (R32(f) >> 16) == 0x9421u && hle_decode_cb_slot(f, &mpls_slot_base, &mpls_slot_stride)) {
            mpls_slot_state = 1;
            fprintf(stderr, "hle: KPADSetControlMplsCallback en %08X guarda la retrollamada en %08X + canal*%u\n", f,
                    mpls_slot_base, mpls_slot_stride);
        } else
            fprintf(stderr, "hle: no se reconoce KPADSetControlMplsCallback (tras KPADGetMplsStatus %08X)\n",
                    mpls_get_status_addr);
    }
    if (mpls_slot_state != 1) return;
    uint32_t cb = R32(mpls_slot_base); /* canal 0 */
    if ((cb & 0xF0000003u) != 0x80000000u) return;
    static unsigned calls;
    if (!calls) ex_snapshot_before();
    int ok = pn_call_guest(c, cb, 0, 1);
    if (!calls) ex_snapshot_after();
    if (calls < 3) {
        calls++;
        fprintf(stderr, "hle: MotionPlus configurada: retrollamada %08X(0, 1) %s\n", cb, ok ? "hecha" : "FALLÓ");
    }
}

/* KPADReadEx(chan, status, count, *result) / KPADRead(chan, status, count) */
static int hle_kpad_read(CPUState* c, int ex) {
    int32_t chan = (int32_t)c->gpr[3];
    uint32_t status = c->gpr[4], result = ex ? c->gpr[6] : 0;
    if (chan != 0) {
        if (result) W32(result, (uint32_t)-1); /* WPAD_ERR_NO_CONTROLLER */
        c->gpr[3] = 0;
        return 1;
    }
    int32_t count = (int32_t)c->gpr[5];
    if (count <= 0) { /* pidió 0 muestras: no se escribe nada */
        if (result) W32(result, 0);
        c->gpr[3] = 0;
        return 1;
    }
    fill_kpad(status, c->timebase ? c->timebase : 1);
    if (result) W32(result, 0);
    mpls_config_done(c); /* restaura los registros: va antes de fijar r3 */
    mpls_calibration(c);
    c->gpr[3] = 1; /* una muestra por lectura, nunca más de las pedidas */
    return 1;
}

static int hle_wpad_probe(CPUState* c) {
    int32_t chan = (int32_t)c->gpr[3];
    if (chan == 0) { if (c->gpr[4]) W32(c->gpr[4], 6); c->gpr[3] = 0; }
    else { if (c->gpr[4]) W32(c->gpr[4], 253); c->gpr[3] = (uint32_t)-1; }
    return 1;
}
static int hle_mpls_status(CPUState* c) { c->gpr[3] = (int32_t)c->gpr[3] == 0 ? 5 : 0; return 1; }
static int hle_return0(CPUState* c) { c->gpr[3] = 0; return 1; }

/* ======================================================= tabla de ganchos */
typedef int (*Handler)(CPUState*);
static int h_kpad_ex(CPUState* c) { return hle_kpad_read(c, 1); }
static int h_kpad(CPUState* c) { return hle_kpad_read(c, 0); }
static const struct { const char* name; Handler fn; } known[] = {
    {"OSLink", hle_os_link},         {"OSLinkFixed", hle_os_link}, {"OSUnlink", hle_os_unlink},
    {"KPADReadEx", h_kpad_ex},       {"KPADRead", h_kpad},         {"WPADProbe", hle_wpad_probe},
    {"KPADGetMplsStatus", hle_mpls_status},
    {"WPADControlMotor", hle_return0}, /* sin motor de vibración en la RG35XX H */
};
typedef struct { uint32_t pc; Handler fn; const char* name; uint32_t calls; } Hook;
#define HOOK_CAP 128
static Hook hooks[HOOK_CAP];
static unsigned nhooks;
/* 0.2.44: con las funciones nativas hay decenas de ganchos y algunos se
 * llaman cientos de miles de veces por segundo: tabla hash en vez de lista */
#define HOOK_HASH 256
static int16_t hook_hash[HOOK_HASH];
static inline unsigned hook_slot(uint32_t pc) { return (pc >> 2) * 2654435761u >> 24; }
static void hook_hash_build(void) {
    for (unsigned i = 0; i < HOOK_HASH; i++) hook_hash[i] = -1;
    for (unsigned i = 0; i < nhooks; i++) {
        unsigned h = hook_slot(hooks[i].pc) & (HOOK_HASH - 1);
        while (hook_hash[h] >= 0) h = (h + 1) & (HOOK_HASH - 1);
        hook_hash[h] = (int16_t)i;
    }
}

int hle_load_hooks(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) return -1;
    char name[128];
    unsigned long addr;
    nhooks = 0;
    mpls_get_status_addr = 0;
    mpls_slot_state = 0;
    ex_state = 0;
    calib_t0 = 0;
    ex_diff_state = 0;
    free(ex_snap);
    ex_snap = NULL;
    unsigned natives = 0, rejected = 0;
    while (fscanf(f, "%127s %lx", name, &addr) == 2) {
        for (unsigned k = 0; k < sizeof known / sizeof known[0]; k++)
            if (!strcmp(known[k].name, name) && nhooks < HOOK_CAP) {
                hooks[nhooks].pc = (uint32_t)addr;
                hooks[nhooks].fn = known[k].fn;
                hooks[nhooks].name = known[k].name;
                hooks[nhooks].calls = 0;
                nhooks++;
                if (!strcmp(name, "KPADGetMplsStatus")) mpls_get_status_addr = (uint32_t)addr;
            }
        for (unsigned k = 0; k < pn_hle_native_count; k++)
            if (!strcmp(pn_hle_native_table[k].name, name) && nhooks < HOOK_CAP) {
                if (!pn_hle_native_check(pn_hle_native_table[k].check, (uint32_t)addr)) {
                    fprintf(stderr, "hle: %s en %08lX no parece la función del SDK: se deja la del juego\n", name, addr);
                    rejected++;
                    break;
                }
                hooks[nhooks].pc = (uint32_t)addr;
                hooks[nhooks].fn = pn_hle_native_table[k].fn;
                hooks[nhooks].name = pn_hle_native_table[k].name;
                hooks[nhooks].calls = 0;
                nhooks++;
                natives++;
            }
    }
    fclose(f);
    hook_hash_build();
    fprintf(stderr, "hle: %u ganchos (%u funciones nativas%s)\n", nhooks, natives,
            rejected ? ", algunas descartadas" : "");
    return (int)nhooks;
}

int dolrecomp_host_hook(CPUState* ctx, u32 pc) {
    if (!nhooks) return 0;
    unsigned h = hook_slot(pc) & (HOOK_HASH - 1);
    for (int i; (i = hook_hash[h]) >= 0; h = (h + 1) & (HOOK_HASH - 1)) {
        if (hooks[i].pc == pc) {
            hooks[i].calls++;
            if (!hooks[i].fn(ctx)) return 0;
            ctx->pc = ctx->lr; /* como un blr */
            return 1;
        }
    }
    return 0;
}

/* Los ganchos más llamados desde la última consulta: "nombre N, ..." (los 6 primeros). */
unsigned hle_hook_report(char* out, unsigned cap) {
    unsigned used = 0, shown = 0;
    if (cap) out[0] = 0;
    for (;;) {
        int best = -1;
        for (unsigned i = 0; i < nhooks; i++)
            if (hooks[i].calls && (best < 0 || hooks[i].calls > hooks[best].calls)) best = (int)i;
        if (best < 0 || shown == 6) break;
        int n = snprintf(out + used, cap > used ? cap - used : 0, "%s%s %u", shown ? ", " : "", hooks[best].name,
                         hooks[best].calls);
        if (n > 0 && used + (unsigned)n < cap) used += (unsigned)n;
        hooks[best].calls = 0;
        shown++;
    }
    for (unsigned i = 0; i < nhooks; i++) hooks[i].calls = 0;
    return shown;
}
