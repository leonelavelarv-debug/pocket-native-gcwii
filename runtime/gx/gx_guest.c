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

/* Además de la dirección inicial, comprobar todos los bytes que van
 * a entrar en la huella o en el decodificador de texturas. */
const uint8_t* gx_guest_range(uint32_t a, uint32_t len) {
    uint32_t p = a & PN_CANON_MASK;
    if (!len) return NULL;
    if (p < PN_MEM1_SIZE) return len <= PN_MEM1_SIZE - p ? gx_guest_ptr(a) : NULL;
    if (pn_mem.mem2 && p - 0x10000000u < PN_MEM2_SIZE)
        return len <= PN_MEM2_SIZE - (p - 0x10000000u) ? gx_guest_ptr(a) : NULL;
    return pn_mem_extra_contains(p, len) ? gx_guest_ptr(a) : NULL;
}
