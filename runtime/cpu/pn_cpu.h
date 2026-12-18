/* pn_cpu.h — encabezado de CPU que el código generado por DolRecomp
 * incluye en lugar de su cpu/cpu.h (se compila con
 * -DDOLRECOMP_CPU_HEADER='"pn_cpu.h"').
 *
 * Pocket Native GC/Wii — GPL-3.0-or-later.
 *
 * DolRecomp escribe cada acceso a memoria como una llamada a
 * mem_read32(ctx, ea), una función fuera de línea que compara rangos de RAM
 * y llama a callbacks. En un Cortex-A53 en orden eso es una llamada, varias
 * ramas y un retorno por cada lwz del juego. Aquí esas llamadas se vuelven
 * macros en línea sobre la memoria plana de pn_mem.h:
 *
 *     ldr  w0, [x_base, w_ea, uxtw]   ; un acceso
 *     rev  w0, w0                     ; big-endian -> little-endian
 *
 * con una sola comparación (casi siempre predicha) para los registros de
 * hardware. Lo mismo para psq_l/psq_st (paired singles cuantizados) y,
 * con PN_FAST_FLOAT, para las conversiones de float del invitado.
 */
#ifndef PN_CPU_H
#define PN_CPU_H

#include "cpu/cpu.h" /* el de DolRecomp: CPUState y la ruta lenta */
#include "pn_mem.h"

/* ---- Cargas ----------------------------------------------------------- */
PN_INLINE u8 pn_r8(CPUState* c, u32 ea) {
    (void)c;
    if (PN_UNLIKELY(PN_IS_MMIO(ea))) return (u8)pn_mmio_read(ea, 1);
    return *pn_host(ea);
}
PN_INLINE u16 pn_r16(CPUState* c, u32 ea) {
    (void)c;
    if (PN_UNLIKELY(PN_IS_MMIO(ea))) return (u16)pn_mmio_read(ea, 2);
    u16 v;
    memcpy(&v, pn_host(ea), 2);
    return __builtin_bswap16(v);
}
PN_INLINE u32 pn_r32(CPUState* c, u32 ea) {
    (void)c;
    if (PN_UNLIKELY(PN_IS_MMIO(ea))) return pn_mmio_read(ea, 4);
    u32 v;
    memcpy(&v, pn_host(ea), 4);
    return __builtin_bswap32(v);
}
PN_INLINE u64 pn_r64(CPUState* c, u32 ea) {
    (void)c;
    if (PN_UNLIKELY(PN_IS_MMIO(ea)))
        return ((u64)pn_mmio_read(ea, 4) << 32) | pn_mmio_read(ea + 4, 4);
    u64 v;
    memcpy(&v, pn_host(ea), 8);
    return __builtin_bswap64(v);
}

/* ---- Escrituras --------------------------------------------------------
 * Una escritura normal borra la reserva de lwarx si apunta al mismo bloque
 * (lo hace también cpu.c de DolRecomp). Solo cuesta una comprobación de un
 * byte, casi siempre falsa. */
void pn_reservation_store(CPUState* c, u32 ea);
#define PN_STORE_RESERVATION(c, ea) \
    do { if (PN_UNLIKELY((c)->reserve_valid)) pn_reservation_store((c), (ea)); } while (0)

PN_INLINE void pn_w8(CPUState* c, u32 ea, u8 v) {
    if (PN_UNLIKELY(PN_IS_MMIO(ea))) {
        if (ea == PN_GATHER_PIPE) { pn_gp_put(v, 1); return; }
        pn_mmio_write(ea, v, 1);
        return;
    }
    PN_STORE_RESERVATION(c, ea);
    *pn_host(ea) = v;
}
PN_INLINE void pn_w16(CPUState* c, u32 ea, u16 v) {
    if (PN_UNLIKELY(PN_IS_MMIO(ea))) {
        if (ea == PN_GATHER_PIPE) { pn_gp_put(__builtin_bswap16(v), 2); return; }
        pn_mmio_write(ea, v, 2);
        return;
    }
    PN_STORE_RESERVATION(c, ea);
    v = __builtin_bswap16(v);
    memcpy(pn_host(ea), &v, 2);
}
PN_INLINE void pn_w32(CPUState* c, u32 ea, u32 v) {
    if (PN_UNLIKELY(PN_IS_MMIO(ea))) {
        if (ea == PN_GATHER_PIPE) { pn_gp_put(__builtin_bswap32(v), 4); return; }
        pn_mmio_write(ea, v, 4);
        return;
    }
    PN_STORE_RESERVATION(c, ea);
    v = __builtin_bswap32(v);
    memcpy(pn_host(ea), &v, 4);
}
PN_INLINE void pn_w64(CPUState* c, u32 ea, u64 v) {
    if (PN_UNLIKELY(PN_IS_MMIO(ea))) {
        pn_w32(c, ea, (u32)(v >> 32));
        pn_w32(c, ea + 4, (u32)v);
        return;
    }
    PN_STORE_RESERVATION(c, ea);
    v = __builtin_bswap64(v);
    memcpy(pn_host(ea), &v, 8);
}

/* El código generado escribe estos nombres; desde aquí van en línea. */
#define mem_read8(c, a) pn_r8((c), (a))
#define mem_read16(c, a) pn_r16((c), (a))
#define mem_read32(c, a) pn_r32((c), (a))
#define mem_read64(c, a) pn_r64((c), (a))
#define mem_write8(c, a, v) pn_w8((c), (a), (u8)(v))
#define mem_write16(c, a, v) pn_w16((c), (a), (u16)(v))
#define mem_write32(c, a, v) pn_w32((c), (a), (u32)(v))
#define mem_write64(c, a, v) pn_w64((c), (a), (u64)(v))

#include "pn_float.h"
#include "pn_psq.h"

#define ppc_psq_load_inline pn_psq_load_inline
#define ppc_psq_store_inline pn_psq_store_inline

#endif
