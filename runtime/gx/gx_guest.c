/* gx_guest.c — qué memoria del juego puede leer la GPU.
 *
 * MEM1, MEM2 (Wii) y las zonas de los RELs en dirección fija: un módulo
 * puede traer sus propias listas de visualización, matrices o texturas.
 * No se abre toda la reserva de 1 GiB, porque eso ocultaría direcciones
 * erróneas. Es débil para que las pruebas puedan poner la suya.
 * Pocket Native GC/Wii — GPL-3.0-or-later. */
#include "gx.h"
#include "../cpu/pn_mem.h"
#include "../cpu/pn_gp.h"

__attribute__((weak)) const uint8_t* gx_guest_ptr(uint32_t a) {
    a &= 0x3FFFFFFFu;
    if (a < PN_MEM1_SIZE) return pn_host(a);
    if (pn_mem.mem2 && a >= 0x10000000u && a < 0x10000000u + PN_MEM2_SIZE) return pn_host(a);
    if (pn_mem_extra_contains(a, 1)) return pn_host(a);
    return NULL;
}
