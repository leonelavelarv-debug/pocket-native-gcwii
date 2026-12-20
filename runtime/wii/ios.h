/* ios.h — IOS de Wii en alto nivel (HLE): lo que el juego pide por IPC.
 * Pocket Native GC/Wii — GPL-3.0-or-later. */
#ifndef PN_IOS_H
#define PN_IOS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* nand_dir: carpeta del anfitrión que hace de NAND (partidas guardadas,
 * SYSCONF). title_id4: los 4 primeros caracteres del ID del juego. */
void ios_init(const char* nand_dir, const char* game_id, int language);
/* Registros de Hollywood 0xCD000000-0xCD0003FF (off = desplazamiento). */
uint32_t ios_hw_read(unsigned off, unsigned size);
void ios_hw_write(unsigned off, uint32_t value, unsigned size);
/* Cada tick de eventos: entrega una respuesta pendiente si el PPC ya
 * reconoció la anterior. Devuelve 1 si hay interrupción de IPC activa. */
int ios_tick(void);
int ios_irq_pending(void);
int ios_busy(void); /* respuestas o eventos pendientes */
void ios_debug_line(char* out, size_t n); /* estado de IPC para el latido */
extern void (*ios_on_nand_write)(void); /* se llama en la primera escritura en la NAND */

/* Para las pruebas: crea el SYSCONF por defecto en memoria. */
int ios_sysconf_valid(const uint8_t* b, size_t size); /* lo aceptaría el SDK */
unsigned ios_build_sysconf(uint8_t* out /* 0x4000 */, int language);

#ifdef __cplusplus
}
#endif
#endif
