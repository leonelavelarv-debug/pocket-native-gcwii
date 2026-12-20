/* gx_gles.h — backend OpenGL ES 3.0 de GX para la Mali-G31.
 * Pocket Native GC/Wii — GPL-3.0-or-later. */
#ifndef PN_GX_GLES_H
#define PN_GX_GLES_H
#include <stdint.h>

#include "gx.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PnGlesConfig {
    int screen_w, screen_h; /* panel: 640x480 en la RG35XX H */
    float efb_scale;        /* 1.0 = 640x528 nativo; 0.5 para juegos pesados */
    int texture_cache_mb;   /* tope de la caché de texturas (por defecto 96) */
    int efb_copy_to_ram;    /* 1 si el juego lee copias del EFB con la CPU */
    const char* shader_cache_dir; /* binarios de programas y lista de precarga */
    void (*present)(void);  /* el frontend hace el swap */
    const char* capture_dir; /* capturas BMP de algunos cuadros (diagnóstico); NULL: ninguna */
    void* (*get_proc)(const char* name); /* funciones de extensiones (SDL_GL_GetProcAddress); NULL: sin ellas */
} PnGlesConfig;

int gx_gles_init(const PnGlesConfig* cfg);
const GxBackend* gx_gles_backend(void);
void gx_gles_shutdown(void);
/* texturas I8 grandes usadas desde la última llamada (planos de vídeo THP) */
void gx_debug_textures(char* out, size_t cap);
/* ns del hilo de la GPU desde la última llamada: subir y dibujar lotes, preparar
 * estado (programa, texturas), copias del EFB a textura, copia a pantalla (con el
 * intercambio de búferes); binds = cambios de estado (lotes nuevos) */
void gx_debug_times(uint64_t* flush, uint64_t* bind, uint64_t* copy, uint64_t* present, unsigned* binds);
/* veces que el búfer persistente tuvo que esperar a la GPU desde la última llamada */
uint64_t gx_debug_ring_waits(void);
/* pruebas (0.2.46): textura GL de la copia del EFB en addr (0 si no hay) y cómo lee el destino */
unsigned gx_gles_debug_copy_texture(uint32_t addr);
int gx_gles_debug_fetch_mode(void);
/* 0.2.43: tiempo solo en glDraw*, tiempo en uniformes y cuántos se subieron o eran iguales */
void gx_debug_times2(uint64_t* draw, uint64_t* ubo, unsigned* ubo_up, unsigned* ubo_same);
/* Compila los programas de la lista de precarga (pantalla de carga). */
int gx_gles_precache(void (*progress)(int done, int total));

typedef struct PnGpuStats {
    unsigned draws, batches, programs_compiled, texture_uploads, efb_copies, frames;
    size_t texture_bytes;  /* total en la GPU: texturas normales + copias del EFB */
    size_t efb_copy_bytes; /* de ese total, las copias del EFB */
    unsigned efb_copies_dropped;     /* copias expulsadas por presupuesto (solo vivían en GPU) */
    unsigned efb_copies_overwritten; /* copias descartadas porque la CPU escribió encima */
    unsigned efb_alpha_fixes;        /* copias con alfa forzado a 1 (EFB sin alfa) */
    unsigned budget_overflows;       /* veces que lo usado en un cuadro pasó de 1.5× el presupuesto */
    unsigned programs_loaded;        /* programas sacados de la caché de binarios */
    unsigned program_failures;       /* programas que no compilaron o no enlazaron */
    unsigned program_table_flushes;  /* veces que la tabla de programas se llenó y se vació */
    unsigned draws_without_program;  /* dibujos omitidos por no tener programa */
    unsigned precache_keys;          /* claves leídas de precache.keys */
    /* 0.2.46 */
    unsigned efb_reinterprets;       /* cambios RGB8 <-> RGBA6 del EFB reinterpretados */
    unsigned efb_copy_converted;     /* copias con conversión de formato (canales, intensidad) */
    unsigned efb_depth_copies;       /* copias de la profundidad (formato Z24) */
    unsigned logic_draws;            /* lotes con operación lógica hecha en el shader */
    unsigned logic_scratch_copies;   /* copias del EFB para leer el destino (sin framebuffer fetch) */
} PnGpuStats;
extern PnGpuStats pn_gpu_stats;

#ifdef __cplusplus
}
#endif
#endif
