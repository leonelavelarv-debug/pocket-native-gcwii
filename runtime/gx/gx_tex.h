/* gx_tex.h — decodificación de texturas de GX.
 * Pocket Native GC/Wii — GPL-3.0-or-later. */
#ifndef PN_GX_TEX_H
#define PN_GX_TEX_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    GX_TF_I4 = 0, GX_TF_I8 = 1, GX_TF_IA4 = 2, GX_TF_IA8 = 3, GX_TF_RGB565 = 4,
    GX_TF_RGB5A3 = 5, GX_TF_RGBA8 = 6, GX_TF_C4 = 8, GX_TF_C8 = 9, GX_TF_C14X2 = 10,
    GX_TF_CMPR = 14,
};
enum { GX_TL_IA8 = 0, GX_TL_RGB565 = 1, GX_TL_RGB5A3 = 2 };

/* Formato en que se sube a la GPU. En la Mali-G31 el ancho de banda es lo
 * que más cuesta, así que no todo se infla a RGBA8:
 *   RGB565 -> GL_RGB565 (2 bytes/píxel, solo cambiar el orden de bytes)
 *   I4/I8/IA4/IA8 -> GL_LUMINANCE_ALPHA (2 bytes/píxel) */
typedef enum { PN_TEX_RGBA8 = 0, PN_TEX_RGB565 = 1, PN_TEX_LA8 = 2 } PnTexOut;

/* Bytes que ocupa en la RAM del invitado (con el relleno de los bloques). */
size_t gx_tex_guest_size(unsigned fmt, unsigned w, unsigned h);
/* Bytes por píxel de la salida. */
unsigned gx_tex_out_bpp(PnTexOut o);
PnTexOut gx_tex_out_format(unsigned fmt, unsigned tlut_fmt);
/* Decodifica a w*h píxeles, fila por fila desde arriba a la izquierda.
 * `tlut` apunta a la paleta (big-endian, en TMEM) para C4/C8/C14X2. */
PnTexOut gx_tex_decode(const uint8_t* src, unsigned fmt, unsigned w, unsigned h,
                       const uint8_t* tlut, unsigned tlut_fmt, void* out);

/* Hash rápido de 64 bits para la caché de texturas. */
uint64_t gx_hash64(const void* data, size_t size, uint64_t seed);

#ifdef __cplusplus
}
#endif
#endif
