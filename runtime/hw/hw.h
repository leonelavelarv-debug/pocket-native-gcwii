/* hw.h — registros de hardware de GameCube (y la parte compartida de Wii),
 * reloj de eventos y disco.
 * Pocket Native GC/Wii — GPL-3.0-or-later. */
#ifndef PN_HW_H
#define PN_HW_H

#include <stdint.h>
#include "cpu/cpu.h"
#include "cpu/pn_run_ext.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Causas de interrupción de PI (registro 0xCC003000) */
enum {
    PI_INT_ERROR = 1u << 0, PI_INT_RSW = 1u << 1, PI_INT_DI = 1u << 2, PI_INT_SI = 1u << 3,
    PI_INT_EXI = 1u << 4, PI_INT_AI = 1u << 5, PI_INT_DSP = 1u << 6, PI_INT_MI = 1u << 7,
    PI_INT_VI = 1u << 8, PI_INT_PE_TOKEN = 1u << 9, PI_INT_PE_FINISH = 1u << 10,
    PI_INT_CP = 1u << 11, PI_INT_DEBUG = 1u << 12, PI_INT_HSP = 1u << 13, PI_INT_WII_IPC = 1u << 14,
};

typedef struct PnPad {
    uint16_t buttons; /* bits de SI de GameCube: ver hw_si_buttons */
    uint8_t sx, sy, cx, cy, l, r;
    int connected;
} PnPad;

enum {
    PAD_LEFT = 0x0001, PAD_RIGHT = 0x0002, PAD_DOWN = 0x0004, PAD_UP = 0x0008, PAD_Z = 0x0010,
    PAD_R = 0x0020, PAD_L = 0x0040, PAD_A = 0x0100, PAD_B = 0x0200, PAD_X = 0x0400, PAD_Y = 0x0800,
    PAD_START = 0x1000,
};

typedef struct PnHwConfig {
    int wii;
    double cpu_hz;   /* 486 MHz GC, 729 MHz Wii */
    int pal;         /* 50 Hz */
    void (*vi_frame)(void); /* cada retrazo vertical: ritmo de 60 Hz */
} PnHwConfig;

void hw_init(const PnHwConfig* cfg, CPUState* cpu);
void hw_set_pad(int port, const PnPad* pad);
/* La GPU avisa (desde su hilo) que terminó un dibujo o llegó a un token. */
void hw_pe_finish(void);
void hw_pe_token(uint16_t token);     /* BP 0x48: valor + interrupción */
void hw_pe_set_token(uint16_t token); /* BP 0x47: solo el valor */
void hw_set_audio_sink(void (*sink)(const int16_t* be_stereo, unsigned frames, unsigned rate));
void hw_raise(uint32_t pi_cause);
void hw_lower(uint32_t pi_cause);
uint64_t hw_dsp_lists(void);
/* salida del gather pipe: 1 si era una lista de dibujo y quedó en RAM, 0 si va a la GPU */
int hw_fifo_route(const uint8_t* p, size_t n);
uint64_t hw_fifo_dl_bytes(void);
/* para el latido: máscara y causa del PI, PE_INTSR, PE finish aplicados,
 * saltos de reloj impedidos (IOS o gather pipe pendientes) */
void hw_debug(uint32_t* pi_mask, uint32_t* pi_cause, uint32_t* pe_sr, uint64_t* finishes, uint64_t* idle_blocked); /* listas de órdenes AX recibidas por el DSP */

/* ---- disco ---- */
int disc_open(const char* path); /* ISO de GC, o carpeta extraída (sys/ + files/) */
int disc_read(uint64_t offset, void* dst, uint32_t size);
const char* disc_game_id(void);
void disc_close(void);
uint32_t disc_tmd(void* dst, uint32_t max); /* TMD de la partición; bytes copiados */
uint32_t disc_tmd_ios(void); /* IOS del TMD de la partición; 0 si no hay */
extern unsigned long long pn_lc_dma_count; /* DMA de la caché bloqueada hechos */
extern unsigned long long pn_lc_dma_in, pn_lc_dma_out_n; /* RAM->caché; caché->RAM (desde el último latido) */
extern uint32_t pn_lc_dma_lo, pn_lc_dma_hi;              /* destinos caché->RAM (físicos) en ese tramo */
extern unsigned long long pn_lc_dma_zero;                /* caché->RAM con el origen todo a cero */
extern uint32_t pn_lc_dma_mb[0x140];                     /* caché->RAM por MiB físico de destino */
extern unsigned long long disc_reads, disc_bytes; /* lecturas del disco y bytes (diagnóstico) */
int64_t disc_extent(uint64_t off); /* tamaño del archivo que empieza en off; -1 si no se sabe */

/* ---- arranque: DOL + FST + memoria baja, sin apploader ---- */
typedef struct PnBootInfo {
    uint32_t entry;
    uint8_t* text;      /* primera sección de código (compatibilidad) */
    uint32_t text_size, text_base;
    PnTextSection secs[7]; /* cada sección de código, copiada por separado */
    unsigned nsecs;
} PnBootInfo;
int boot_game(CPUState* cpu, int wii, PnBootInfo* info);

#ifdef __cplusplus
}
#endif
#endif
