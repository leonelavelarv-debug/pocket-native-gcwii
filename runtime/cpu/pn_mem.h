/* pn_mem.h — memoria del invitado como un bloque plano (vista física).
 *
 *
 * Pocket Native GC/Wii — GPL-3.0-or-later.
 *
 * Idea tomada de Pocket Native/Zakuro (fastmem.rs, MIT) y de WiiCompiled
 * (guest_flat_memory.h, GPL-3): cada dirección del invitado vive en
 * PN_BASE + (dirección & 0x3FFFFFFF), así un lwz del PowerPC se vuelve
 *
 *     and  w1, w_ea, #0x3fffffff
 *     ldr  w0, [x_base, w1, uxtw]
 *     rev  w0, w0
 *
 * Sin tablas de páginas, sin llamadas a función.
 *
 * ¿Por qué la máscara y no tres mapeos de la misma RAM (0x00..., 0x80...,
 * 0xC0...)? Porque con espejos el compilador ve dos punteros distintos para
 * la misma memoria y puede reordenar un stw a 0x80001000 con un lwz de
 * 0xC0001000 (pasó en nuestras pruebas con GCC -O2). Con una sola vista
 * física cada byte tiene un único puntero y el alias es correcto siempre.
 * Además basta reservar 1 GiB en vez de 4.
 *
 *   física 0x00000000  MEM1 (24 MiB)  <- 0x80000000 con caché, 0xC0000000 sin
 *   física 0x10000000  MEM2 (64 MiB)  <- 0x90000000 / 0xD0000000 (solo Wii)
 *   física 0x20000000  caché L2 bloqueada (16 KiB) <- 0xE0000000
 *   0xCC000000 / 0xCD000000  registros de hardware: se miran ANTES de la
 *              máscara y pasan por pn_mmio_* (ver PN_IS_MMIO)
 *   resto      sin mapear: el manejador de SIGSEGV pone una página de
 *              ceros la primera vez (lo mismo que daría el hardware).
 */
#ifndef PN_MEM_H
#define PN_MEM_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#define PN_LIKELY(x) __builtin_expect(!!(x), 1)
#define PN_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define PN_INLINE static inline __attribute__((always_inline))
#else
#define PN_LIKELY(x) (x)
#define PN_UNLIKELY(x) (x)
#define PN_INLINE static inline
#endif

/* Base fija: 64 GiB. Cabe en núcleos ARM64 con VA de 39 bits (512 GiB),
 * como el 4.9/5.x de las H700 con Knulli, y queda lejos del PIE, el heap y
 * las bibliotecas (WiiCompiled lo comprobó en L4T con el mismo VA).
 * Con PN_DYNAMIC_BASE la base se elige al arrancar (una carga de más). */
#ifndef PN_DYNAMIC_BASE
#define PN_FIXED_BASE 0x0000001000000000ull
#define PN_BASE ((uint8_t*)(uintptr_t)PN_FIXED_BASE)
#else
extern uint8_t* pn_base;
#define PN_BASE (pn_base)
#endif

#define PN_CANON_MASK 0x3FFFFFFFu
#define PN_SPAN ((size_t)0x40000000u + 0x10000u)

#define PN_MEM1_SIZE 0x01800000u /* 24 MiB */
#define PN_MEM2_SIZE 0x04000000u /* 64 MiB */
#define PN_L2C_BASE 0x20000000u /* física; el juego la ve en 0xE0000000 */
#define PN_L2C_SIZE 0x00004000u

/* Registros de hardware de GameCube (0xCC......) y Hollywood (0xCD......). */
#define PN_IS_MMIO(ea) (((uint32_t)(ea) - 0xCC000000u) < 0x02000000u)
#define PN_GATHER_PIPE 0xCC008000u

typedef enum { PN_CONSOLE_GAMECUBE = 0, PN_CONSOLE_WII = 1 } PnConsole;

typedef struct PnMemInfo {
    PnConsole console;
    uint8_t* mem1; /* física 0x00000000 */
    uint8_t* mem2; /* física 0x10000000 o NULL en GameCube */
    size_t zero_page_faults;
} PnMemInfo;

extern PnMemInfo pn_mem;

/* Reserva y mapea todo. Devuelve 0 si salió bien. */
int pn_mem_init(PnConsole console);
void pn_mem_shutdown(void);
/* Mapea memoria extra (sin reservar RAM real hasta que se toque) en una
 * zona física libre: la usan los RELs en dirección fija (0x04000000+). */
int pn_mem_map_extra(uint32_t phys, uint32_t size);
/* Puntero del anfitrión para una dirección del invitado (sin comprobar). */
PN_INLINE uint8_t* pn_host(uint32_t ea) { return PN_BASE + (ea & PN_CANON_MASK); }

/* ---- Ruta lenta: hardware ---------------------------------------------- */
uint32_t pn_mmio_read(uint32_t ea, unsigned size);
void pn_mmio_write(uint32_t ea, uint32_t value, unsigned size);

/* ---- Gather pipe: el camino más caliente de GX --------------------------
 * Los juegos escriben comandos de GPU con stb/sth/stw/stfs a 0xCC008000.
 * En vez de mandar cada escritura por la ruta lenta del MMIO, se copian
 * en línea a un búfer (en orden big-endian, como los ve la GPU real) y
 * solo se llama a una función cuando el búfer se llena. */
typedef struct PnGatherPipe {
    uint8_t* wp;       /* siguiente byte libre */
    uint8_t* flush_at; /* cuando wp lo alcanza, pn_gp_flush() */
    uint8_t* start;
} PnGatherPipe;
extern PnGatherPipe pn_gp;
void pn_gp_flush(void);

PN_INLINE void pn_gp_put(uint32_t be_bytes_as_host, unsigned size) {
    uint8_t* p = pn_gp.wp;
    memcpy(p, &be_bytes_as_host, 4); /* siempre 4: el búfer tiene holgura */
    pn_gp.wp = p + size;
    if (PN_UNLIKELY(pn_gp.wp >= pn_gp.flush_at)) pn_gp_flush();
}

#ifdef __cplusplus
}
#endif
#endif
