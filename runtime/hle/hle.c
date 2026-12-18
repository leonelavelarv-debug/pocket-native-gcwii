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

#include <math.h>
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

int hle_load_rels(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return -1;
    uint8_t h[8];
    if (fread(h, 1, 8, f) != 8 || memcmp(h, "PNRL", 4) != 0) { fclose(f); return -1; }
    rel_count = be32(h + 4);
    rels = calloc(rel_count, sizeof *rels);
    uint32_t lo = 0xFFFFFFFFu, hi = 0;
    for (uint32_t i = 0; i < rel_count; i++) {
        uint8_t e[28];
        if (fread(e, 1, 28, f) != 28) { fclose(f); return -1; }
        rels[i].id = be32(e); rels[i].base = be32(e + 4); rels[i].fix_size = be32(e + 8);
        rels[i].bss_size = be32(e + 12); rels[i].bss_align = be32(e + 16); rels[i].size = be32(e + 20);
        uint32_t end = rels[i].base + rels[i].fix_size + rels[i].bss_size + rels[i].bss_align + 32;
        if (rels[i].base < lo) lo = rels[i].base;
        if (end > hi) hi = end;
    }
    for (uint32_t i = 0; i < rel_count; i++) {
        rels[i].data = malloc(rels[i].size ? rels[i].size : 1);
        if (!rels[i].data || fread(rels[i].data, 1, rels[i].size, f) != rels[i].size) { fclose(f); return -1; }
    }
    fclose(f);
    if (rel_count && pn_mem_map_extra(lo, hi - lo)) {
        fprintf(stderr, "hle: no se pudo mapear la zona de RELs %08X-%08X\n", lo, hi);
        return -1;
    }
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

    /* el encabezado del juego, como lo deja OSLink, pero con direcciones fijas */
    uint32_t nsec = R32(m + 0x0C), info = R32(m + 0x10);
    if (info < 0x80000000u) { info += m; W32(m + 0x10, info); }
    uint32_t bss_cursor = bss;
    for (uint32_t s = 0; s < nsec; s++) {
        uint32_t e = info + 8 * s, off = R32(e), size = R32(e + 4);
        if (off >= 0x80000000u) continue; /* ya absoluto */
        if (off) W32(e, (r->base + (off & ~1u)) | (off & 1u));
        else if (size) { W32(e, bss_cursor); bss_cursor = align_up(bss_cursor + size, r->bss_align ? r->bss_align : 4); }
    }
    if (R32(m + 0x14) && R32(m + 0x14) < 0x80000000u) W32(m + 0x14, R32(m + 0x14) + m); /* nombre */
    if (R32(m + 0x24) < 0x80000000u) W32(m + 0x24, R32(m + 0x24) + m);                  /* reubicaciones */
    if (R32(m + 0x28) < 0x80000000u) W32(m + 0x28, R32(m + 0x28) + m);                  /* importaciones */
    for (int k = 0; k < 3; k++) { /* prólogo, epílogo, no resuelto */
        uint8_t sec = *pn_host(m + 0x30 + (uint32_t)k);
        uint32_t fn = R32(m + 0x34 + 4u * (uint32_t)k);
        if (sec && fn < 0x80000000u) W32(m + 0x34 + 4u * (uint32_t)k, (R32(info + 8u * sec) & ~1u) + fn);
    }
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
    if (prev) W32(prev + 4, next); else W32(OS_MODULE_HEAD, next);
    if (next) W32(next + 8, prev); else W32(OS_MODULE_TAIL, prev);
    c->gpr[3] = 1;
    return 1;
}

/* ============================================================ mando de Wii */
static volatile PnWiiInput input;
static PnMplsTuning tune = {0.9f, 0.7f, 0.45f, 9.55f, {0, 1, 2}, {1.f, 1.f, 1.f}};
void hle_set_wii_input(const PnWiiInput* in) { memcpy((void*)&input, in, sizeof *in); }
void hle_set_mpls_tuning(const PnMplsTuning* t) { tune = *t; }

static struct {
    float yaw, pitch, roll;
    float px, py;
    uint32_t prev_buttons;
    float prev_acc[3];
} st;

void hle_fill_kpad(uint32_t a) {
    PnWiiInput in;
    memcpy(&in, (const void*)&input, sizeof in);
    memset(pn_host(a), 0, 0xF0);

    uint32_t hold = in.buttons, trig = hold & ~st.prev_buttons, rel = st.prev_buttons & ~hold;
    st.prev_buttons = hold;
    W32(a + 0x00, hold); W32(a + 0x04, trig); W32(a + 0x08, rel);

    /* pose de la espada: sigue al stick derecho (salvo en modo puntero) */
    float ty = in.pointer_mode ? 0.f : -in.rx * tune.max_yaw;
    float tp = in.pointer_mode ? 0.f : in.ry * tune.max_pitch;
    float dyaw = (ty - st.yaw) * tune.follow, dpitch = (tp - st.pitch) * tune.follow;
    float droll = in.shake_remote ? 0.6f : -st.roll * 0.5f;
    st.yaw += dyaw; st.pitch += dpitch; st.roll += droll;
    float cy = cosf(st.yaw), sy = sinf(st.yaw), cp = cosf(st.pitch), sp = sinf(st.pitch);

    /* aceleración: gravedad en ejes del Wiimote + empujón del tajo */
    float acc[3] = {0.f, -cp, sp};
    acc[0] += dyaw * 6.f; acc[2] -= dpitch * 6.f;
    if (in.shake_remote) acc[1] += 2.5f;
    WF(a + 0x0C, acc[0]); WF(a + 0x10, acc[1]); WF(a + 0x14, acc[2]);
    float av = sqrtf(acc[0] * acc[0] + acc[1] * acc[1] + acc[2] * acc[2]);
    float ds = sqrtf((acc[0] - st.prev_acc[0]) * (acc[0] - st.prev_acc[0]) + (acc[1] - st.prev_acc[1]) * (acc[1] - st.prev_acc[1]) +
                     (acc[2] - st.prev_acc[2]) * (acc[2] - st.prev_acc[2]));
    memcpy(st.prev_acc, acc, sizeof acc);
    WF(a + 0x18, av); WF(a + 0x1C, ds);

    /* puntero (menús, apuntar objetos) */
    float nx = in.pointer_mode ? in.rx : st.px * 0.8f, ny = in.pointer_mode ? -in.ry : st.py * 0.8f;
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
    float rates[3] = {dpitch, dyaw, droll};
    for (int k = 0; k < 3; k++) WF(a + 0xB0 + 4u * (uint32_t)k, rates[tune.axis[k] % 3] * tune.rot_scale * tune.sign[k]);
    WF(a + 0xC8, cy);      WF(a + 0xCC, 0.f);  WF(a + 0xD0, -sy);
    WF(a + 0xD4, sy * sp); WF(a + 0xD8, cp);   WF(a + 0xDC, cy * sp);
    WF(a + 0xE0, sy * cp); WF(a + 0xE4, -sp);  WF(a + 0xE8, cy * cp);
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
    hle_fill_kpad(status);
    if (result) W32(result, 0);
    c->gpr[3] = 1;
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
typedef struct { uint32_t pc; Handler fn; } Hook;
static Hook hooks[64];
static unsigned nhooks;

int hle_load_hooks(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) return -1;
    char name[128];
    unsigned long addr;
    nhooks = 0;
    while (fscanf(f, "%127s %lx", name, &addr) == 2) {
        for (unsigned k = 0; k < sizeof known / sizeof known[0]; k++)
            if (!strcmp(known[k].name, name) && nhooks < 64) {
                hooks[nhooks].pc = (uint32_t)addr;
                hooks[nhooks].fn = known[k].fn;
                nhooks++;
            }
    }
    fclose(f);
    fprintf(stderr, "hle: %u ganchos\n", nhooks);
    return (int)nhooks;
}

int dolrecomp_host_hook(CPUState* ctx, u32 pc) {
    for (unsigned i = 0; i < nhooks; i++) {
        if (hooks[i].pc == pc) {
            if (!hooks[i].fn(ctx)) return 0;
            ctx->pc = ctx->lr; /* como un blr */
            return 1;
        }
    }
    return 0;
}
