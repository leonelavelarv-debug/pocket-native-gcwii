/* gx_shader.h — de los registros TEV/XF a shaders GLSL ES 3.00.
 * Pocket Native GC/Wii — GPL-3.0-or-later. */
#ifndef PN_GX_SHADER_H
#define PN_GX_SHADER_H

#include <stddef.h>
#include <stdint.h>

#include "gx.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Todo lo que cambia el TEXTO del shader, y nada más. Los valores que
 * solo cambian números (colores, matrices, referencias) van a uniforms:
 * así hay pocos programas distintos y casi nunca se compila en juego. */
typedef struct PnShaderKey {
    /* vértice */
    uint32_t attrs;        /* bit PN_VA_* presente */
    uint8_t num_chans, num_texgens, dual_tex, pad0;
    uint32_t chan[4];      /* color0, color1, alpha0, alpha1 (bits útiles) */
    uint32_t texgen[8];    /* XF 0x1040+i (bits útiles) */
    uint32_t posttex[8];   /* XF 0x1050+i (normalizar) */
    /* fragmento */
    uint8_t num_stages, alpha_test, fog, pad1;
    uint32_t color_env[16], alpha_env[16];
    uint16_t order[16];    /* texmap(3) texcoord(3) enable(1) chan(3) */
    uint16_t ksel[16];     /* kcsel(5) | kasel(5) << 5 */
    uint8_t swap[4][4];    /* tablas de intercambio usadas */
    uint32_t alpha_func;   /* BP 0xF3 sin las referencias */
    /* 0.2.46 (lo que corrigió Tuna Skyward): */
    uint8_t logic_op;      /* operación lógica del PE + 1 que hace el shader (0: ninguna) */
    uint8_t fb_fetch;      /* cómo lee el destino: 1 EXT_shader_framebuffer_fetch, 2 ARM, 3 textura s_efb */
    uint8_t ztex;          /* textura Z: operación (1 sumar, 2 reemplazar) | tipo << 2 (u8, u16, u24) */
    uint8_t pad2;
} PnShaderKey;

void pn_shader_key_from_state(const GxState* s, const GxHostFormat* fmt, PnShaderKey* key);
uint64_t pn_shader_key_hash(const PnShaderKey* key);

/* Escribe el texto en buf (devuelve la longitud, 0 si no cupo). */
size_t pn_shader_vertex(const PnShaderKey* key, char* buf, size_t cap);
size_t pn_shader_fragment(const PnShaderKey* key, char* buf, size_t cap);

/* Bloques de uniforms (std140), para que el backend los llene. */
#define PN_UBO_VS_BINDING 0
#define PN_UBO_PS_BINDING 1
typedef struct PnVsUniforms {
    float posmtx[64][4];   /* XF 0x000-0x0FF: posición y texturas */
    float nrmmtx[32][3][4];/* XF 0x400-0x45F, filas de 3 en vec4 */
    float postmtx[64][4];  /* XF 0x500-0x5FF */
    float light_color[8][4], light_cos[8][4], light_dist[8][4], light_pos[8][4], light_dir[8][4];
    float ambient[2][4], material[2][4];
    float proj[4][4];      /* por columnas, listo para GL */
    float depth[4];        /* x: escala z, y: desplazamiento z, z: voltea y, w: voltea x */
    uint32_t defmtx[4][4]; /* MATINDEX por defecto: pos, tex0..7 (en .x de cada fila) */
} PnVsUniforms;

typedef struct PnPsUniforms {
    float reg[4][4];       /* PREV, C0, C1, C2 iniciales */
    float konst[4][4];
    float alpha_ref[4];    /* x, y referencias /255 */
    float fog[4];          /* a, b_mag, b_shift, c */
    float fog_color[4];
    float dst_alpha[4];    /* x: activo, y: valor */
    float zbias[4];        /* x: sesgo de la textura Z (BP 0xF4) */
} PnPsUniforms;

#ifdef __cplusplus
}
#endif
#endif
