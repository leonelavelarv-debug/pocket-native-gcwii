/* boot.c — arranque directo del DOL (lo que harían el IPL y el apploader).
 *
 * Pocket Native GC/Wii — GPL-3.0-or-later.
 * Formato DOL y memoria baja según YAGCD §4 y WiiBrew ("Memory map").
 */
#include "hw.h"
#include "../cpu/pn_mem.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static void put32(uint32_t ea, uint32_t v) {
    uint8_t* p = pn_host(ea);
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

int boot_game(CPUState* cpu, int wii, PnBootInfo* info) {
    uint8_t hdr[0x440];
    if (disc_read(0, hdr, sizeof hdr)) return -1;
    int sh = wii ? 2 : 0;
    uint64_t dol_off = (uint64_t)be32(hdr + 0x420) << sh;
    uint64_t fst_off = (uint64_t)be32(hdr + 0x424) << sh;
    uint32_t fst_size = be32(hdr + 0x428) << sh, fst_max = be32(hdr + 0x42C) << sh;

    /* ---- DOL ---- */
    uint8_t dh[0x100];
    if (disc_read(dol_off, dh, sizeof dh)) return -1;
    uint32_t tmin = 0xFFFFFFFFu, tmax = 0;
    /* validar antes de copiar nada: secciones dentro de la RAM, al menos una de
     * código y la entrada dentro de una de ellas */
    {
        uint32_t ram_end = wii ? 0x94000000u : 0x81800000u, entry = be32(dh + 0xE0);
        int code = 0, entry_ok = 0;
        int64_t dol_len = disc_extent(dol_off); /* -1: no se sabe (se confía en la cabecera) */
        for (int i = 0; i < 18; i++) {
            uint32_t off = be32(dh + 4 * i), addr = be32(dh + 0x48 + 4 * i), size = be32(dh + 0x90 + 4 * i);
            if (!size) continue;
            /* la sección tiene que estar entera en el archivo: antes un DOL corto
             * se completaba con ceros y "arrancaba" */
            if (dol_len >= 0 && (uint64_t)off + size > (uint64_t)dol_len) {
                fprintf(stderr, "arranque: la sección %d del DOL termina en %u, pero main.dol mide %lld bytes\n",
                        i, off + size, (long long)dol_len);
                return -1;
            }
            int in_ram = (addr >= 0x80000000u && addr + size <= 0x81800000u && addr + size > addr) ||
                         (wii && addr >= 0x90000000u && addr + size <= ram_end && addr + size > addr);
            if (!in_ram) {
                fprintf(stderr, "arranque: la sección %d del DOL (%08X, %u bytes) está fuera de la RAM\n", i, addr, size);
                return -1;
            }
            if (i < 7) {
                code = 1;
                if (entry >= addr && entry < addr + size) entry_ok = 1;
            }
        }
        if (!code || !entry_ok || (entry & 3)) {
            fprintf(stderr, "arranque: DOL no válido (secciones de código: %d, entrada %08X)\n", code, entry);
            return -1;
        }
    }
    for (int i = 0; i < 18; i++) {
        uint32_t off = be32(dh + 4 * i), addr = be32(dh + 0x48 + 4 * i), size = be32(dh + 0x90 + 4 * i);
        if (!size || !addr) continue;
        if (disc_read(dol_off + off, pn_host(addr), size)) {
            fprintf(stderr, "arranque: no se pudo leer la sección %d del DOL (%08X, %u bytes)\n", i, addr, size);
            return -1;
        }
        if (i < 7) {
            if (addr < tmin) tmin = addr;
            if (addr + size > tmax) tmax = addr + size;
        }
    }
    uint32_t bss = be32(dh + 0xD8), bss_size = be32(dh + 0xDC);
    if (bss_size && !((bss >= 0x80000000u && bss + bss_size <= 0x81800000u && bss + bss_size > bss) ||
                      (wii && bss >= 0x90000000u && bss + bss_size <= 0x94000000u && bss + bss_size > bss))) {
        fprintf(stderr, "arranque: el BSS del DOL (%08X, %u bytes) está fuera de la RAM\n", bss, bss_size);
        return -1;
    }
    /* el bss puede pisar secciones de datos ya cargadas: no borrar esas */
    for (uint32_t a = bss; a < bss + bss_size; a += 4) {
        int inside = 0;
        for (int i = 7; i < 18 && !inside; i++) {
            uint32_t s = be32(dh + 0x48 + 4 * i), z = be32(dh + 0x90 + 4 * i);
            inside = z && a >= s && a < s + z;
        }
        if (!inside) put32(a, 0);
    }
    info->entry = be32(dh + 0xE0);
    /* cada sección de código por separado: copiar de la primera a la última
     * eran 256 MiB si había código en MEM1 y en MEM2 */
    info->nsecs = 0;
    for (int i = 0; i < 7; i++) {
        uint32_t addr = be32(dh + 0x48 + 4 * i), size = be32(dh + 0x90 + 4 * i);
        if (!size || !addr) continue;
        uint8_t* copy = malloc(size);
        if (!copy) continue;
        memcpy(copy, pn_host(addr), size);
        info->secs[info->nsecs++] = (PnTextSection){addr, size, copy};
    }
    info->text_base = info->nsecs ? info->secs[0].addr : 0;
    info->text_size = info->nsecs ? info->secs[0].size : 0;
    info->text = info->nsecs ? (uint8_t*)info->secs[0].data : NULL;

    /* ---- memoria baja (lo que deja el IPL) ---- */
    memcpy(pn_host(0x80000000u), hdr, 0x20);       /* ID del juego, versión... */
    put32(0x80000020u, 0x0D15EA5Eu);               /* arranque normal */
    put32(0x80000024u, 1);
    put32(0x80000028u, PN_MEM1_SIZE);
    put32(0x8000002Cu, wii ? 0x00000023u : 0x00000003u); /* consola comercial */
    put32(0x800000CCu, (hdr[3] == 'P') ? 1u : 0u); /* PAL / NTSC */
    put32(0x800000D0u, 0x01000000u);               /* 16 MiB de ARAM */
    put32(0x800000F8u, wii ? 243000000u : 162000000u);
    put32(0x800000FCu, wii ? 729000000u : 486000000u);
    put32(0x80000060u, 0x4E800020u);               /* gancho del depurador: blr */
    /* FST arriba de MEM1; el arena termina justo debajo */
    if (fst_size) {
        int64_t fl = disc_extent(fst_off);
        if (fl >= 0 && (uint64_t)fst_size > (uint64_t)fl) {
            fprintf(stderr, "arranque: boot.bin declara un FST de %u bytes y fst.bin mide %lld\n", fst_size, (long long)fl);
            return -1;
        }
        if (fst_size > 0x00400000u) {
            fprintf(stderr, "arranque: FST de %u bytes, demasiado grande\n", fst_size);
            return -1;
        }
    }
    uint32_t fst_addr = (0x81800000u - fst_size) & ~31u;
    if (fst_size && disc_read(fst_off, pn_host(fst_addr), fst_size)) {
        fprintf(stderr, "arranque: no se pudo leer el FST\n");
        return -1;
    }
    put32(0x80000034u, fst_addr);
    put32(0x80000038u, fst_addr);
    put32(0x8000003Cu, fst_max);
    if (wii) {
        put32(0x80003118u, PN_MEM2_SIZE);
        put32(0x8000311Cu, PN_MEM2_SIZE);
        put32(0x80003120u, 0x93400000u);
        put32(0x80003124u, 0x90000800u); /* MEM2 utilizable */
        put32(0x80003128u, 0x933E0000u);
        put32(0x80003130u, 0x933E0000u); /* montón de IOS */
        put32(0x80003134u, 0x93400000u);
        /* IOS en marcha (0x3140) y el que pide el TMD del disco (0x3188),
         * (número << 16) | revisión. El SDK reciente (IOS55 y posteriores)
         * compara los dos y, si no coinciden, OSFatal "ERROR #002" (SOUP01).
         * Antes se ponía IOS36 y 0x3188 quedaba a 0. Sin TMD: IOS56 v5661,
         * el de los juegos de la última época. */
        uint32_t ios = disc_tmd_ios();
        uint32_t ios_rev = ios ? (ios << 16) | 0xFFFFu : 0x0038161Du;
        if (ios == 56u) ios_rev = 0x0038161Du;
        put32(0x80003140u, ios_rev);
        put32(0x80003188u, ios_rev);
        memcpy(pn_host(0x80003180u), hdr, 4);
    }

    /* ---- CPU ---- */
    cpu->pc = info->entry;
    cpu->msr = 0x00002032u; /* FP, traducción de instrucciones y datos, RI */
    cpu->gpr[1] = 0x816FFFF0u;
    fprintf(stderr, "boot: %.6s entrada %08X, código %08X-%08X, FST %08X (%u bytes)\n",
            (const char*)hdr, info->entry, tmin, tmax, fst_addr, fst_size);
    if (wii)
        fprintf(stderr, "boot: IOS%u (%s)\n", (unsigned)(be32(pn_host(0x80003140u)) >> 16),
                disc_tmd_ios() ? "del TMD del disco" : "sin tmd.bin: IOS56 por defecto");
    return 0;
}
