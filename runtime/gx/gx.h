/* gx.h — estado de la GPU de GameCube/Wii (Flipper/Hollywood) y su API.
 *
 * Pocket Native GC/Wii — GPL-3.0-or-later.
 *
 * Flujo:  gather pipe (CPU) -> gx_fifo (hilo GPU) -> registros BP/CP/XF
 *         -> gx_vtx (vértices a formato del anfitrión) -> backend GLES.
 *
 * El estado se guarda tal cual lo escribe el juego (los mismos bits que
 * los registros reales) y se interpreta al dibujar: así un cambio de
 * registro cuesta una escritura, y el backend decide cuándo hay que
 * cambiar de shader o de estado de GL.
 */
#ifndef PN_GX_H
#define PN_GX_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- campos de bits ---------------------------------------------------- */
#define GX_BITS(v, lo, n) (((uint32_t)(v) >> (lo)) & ((1u << (n)) - 1u))

/* ---- tipos de primitiva (comando & 0xF8) ------------------------------- */
enum {
    GX_QUADS = 0x80, GX_QUADS2 = 0x88, GX_TRIANGLES = 0x90, GX_TRISTRIP = 0x98,
    GX_TRIFAN = 0xA0, GX_LINES = 0xA8, GX_LINESTRIP = 0xB0, GX_POINTS = 0xB8,
};

/* ---- atributos de vértice ---------------------------------------------- */
enum { GX_NONE = 0, GX_DIRECT = 1, GX_INDEX8 = 2, GX_INDEX16 = 3 };
enum { GX_U8 = 0, GX_S8 = 1, GX_U16 = 2, GX_S16 = 3, GX_F32 = 4 };
enum { GX_RGB565 = 0, GX_RGB888 = 1, GX_RGB888X = 2, GX_RGBA4 = 3, GX_RGBA6 = 4, GX_RGBA8 = 5 };

/* Formato de vértice del anfitrión: siempre float para posición/normal/
 * coordenadas y RGBA8 para color, con solo los atributos presentes. */
enum {
    PN_VA_POS, PN_VA_NRM, PN_VA_BIN, PN_VA_TAN, PN_VA_CLR0, PN_VA_CLR1,
    PN_VA_TEX0, /* .. PN_VA_TEX7 */
    PN_VA_MTX = PN_VA_TEX0 + 8, /* 4 bytes: posmtx, tex0..2 o empaquetado */
    PN_VA_MTX2,                  /* tex3..6 (raro) */
    PN_VA_COUNT
};

typedef struct GxHostFormat {
    uint32_t key;    /* VCD + bits de VAT relevantes, para cachear el VAO */
    uint16_t stride; /* bytes por vértice */
    uint8_t offset[PN_VA_COUNT]; /* 0xFF = ausente */
    uint8_t components[PN_VA_COUNT];
} GxHostFormat;

/* ---- estado de registros ------------------------------------------------ */
typedef struct GxState {
    uint32_t bp[256];
    uint32_t cp_matindex_a, cp_matindex_b;
    uint32_t cp_vcd_lo, cp_vcd_hi;
    uint32_t cp_vat_a[8], cp_vat_b[8], cp_vat_c[8];
    uint32_t cp_array_base[16], cp_array_stride[16];
    /* XF: memoria de matrices/luces (0x0000-0x07FF) y registros 0x1000-0x10FF */
    float xf_mem[0x800];
    uint32_t xf_regs[0x100];
    uint32_t bp_mask; /* 0xFE: máscara de la siguiente escritura BP */
    /* qué cambió desde el último dibujo (el backend lo limpia) */
    uint32_t dirty;
    /* TMEM: tablas de paleta cargadas con TLUT load (512 KiB en Wii/GC) */
    uint8_t tmem[0x80000];
    /* EFB */
    uint32_t pe_token;
    uint32_t tex_gen;  /* invalidación explícita de texturas (BP 0x66) */
    uint32_t tlut_gen; /* sube con cada carga de paleta (BP 0x65) */
    int draw_done, token_hit, token_irq; /* token_irq: BP 0x48 (0x47 solo actualiza el valor) */
    uint64_t frame;
    uint64_t prims, verts;
} GxState;

enum {
    GX_DIRTY_VTXFMT = 1u << 0, GX_DIRTY_MATRICES = 1u << 1, GX_DIRTY_TEV = 1u << 2,
    GX_DIRTY_TEXTURES = 1u << 3, GX_DIRTY_PE = 1u << 4, GX_DIRTY_VIEWPORT = 1u << 5,
    GX_DIRTY_LIGHTS = 1u << 6, GX_DIRTY_TEXGEN = 1u << 7, GX_DIRTY_SCISSOR = 1u << 8,
    GX_DIRTY_ALL = 0xFFFFFFFFu,
};

extern GxState gx;

/* ---- interfaz del backend (gx_gles.c lo implementa; las pruebas, otro) -- */
typedef struct GxDraw {
    uint8_t primitive; /* GX_TRIANGLES... */
    uint8_t vat;
    uint16_t count;    /* vértices */
    const GxHostFormat* fmt;
    const uint8_t* vertices; /* count * fmt->stride bytes */
} GxDraw;

typedef struct GxBackend {
    void (*draw)(const GxDraw* d);
    void (*efb_copy)(void);      /* BP 0x52: copia del EFB (a textura o XFB) */
    void (*bp_written)(uint32_t reg, uint32_t old_value);
    void (*sync_point)(void);    /* PE finish / token: el CPU puede estar esperando */
} GxBackend;

void gx_init(const GxBackend* backend);

/* Procesa bytes de comandos (big-endian). Guarda lo que quede a medias
 * para la siguiente llamada. Hilo de la GPU. */
void gx_fifo_feed(const uint8_t* data, size_t size);
void gx_fifo_state(size_t* pending, unsigned* cmd, size_t* need); /* diagnóstico */
extern volatile unsigned long long gx_draw_done_seen;             /* BP 0x45 vistos */
/* Procesa una lista de pantalla en memoria del invitado (CALL_DL). */
void gx_run_display_list(uint32_t address, uint32_t size);
/* Llamado por el hardware al escribir registros de BP desde el CPU, etc. */
void gx_load_bp(uint32_t value);
void gx_load_cp(uint8_t reg, uint32_t value);
void gx_load_xf(uint16_t address, const uint32_t* values, unsigned count);

/* ---- decodificación de vértices (gx_vtx.c) ------------------------------ */
/* Tamaño en bytes de un vértice en el stream con el VCD/VAT actuales. */
unsigned gx_vertex_size(unsigned vat);
const GxHostFormat* gx_host_format(unsigned vat);
/* Convierte count vértices del stream big-endian a formato del anfitrión.
 * Devuelve bytes consumidos del stream. */
size_t gx_decode_vertices(unsigned vat, const uint8_t* src, unsigned count, uint8_t* dst);
/* 0.2.43: tiempo de leer vértices medido en 1 de cada 16 dibujos (y cuántos) */
extern uint64_t gx_vtx_sampled_ns, gx_vtx_sampled_calls;
/* 0.2.45: lectura por columnas (rápida) o la de siempre (NBT con tres índices) */
extern uint64_t gx_vtx_fast_calls, gx_vtx_slow_calls;
/* la lectura de siempre, para comparar en las pruebas */
size_t gx_decode_vertices_slow(unsigned vat, const uint8_t* src, unsigned count, uint8_t* dst);

/* Memoria del invitado para arrays indexados y listas (la da runtime/cpu). */
const uint8_t* gx_guest_ptr(uint32_t address);
const uint8_t* gx_guest_range(uint32_t address, uint32_t len);

#ifdef __cplusplus
}
#endif
#endif
