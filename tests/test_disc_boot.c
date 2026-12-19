/* Disco extraído (sys/ + files/) y arranque directo de un DOL sintético.
 * Pocket Native GC/Wii — GPL-3.0-or-later. */
#include "hw.h"
#include "pn_cpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

void pn_cpu_attach(CPUState* cpu);
static int failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FALLA %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static void p32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void wfile(const char* path, const void* d, size_t n) { FILE* f = fopen(path, "wb"); fwrite(d, 1, n, f); fclose(f); }

int main(void) {
    const char* r = "/tmp/pn_disc";
    if (system("rm -rf /tmp/pn_disc && mkdir -p /tmp/pn_disc/sys /tmp/pn_disc/files/dir") != 0) return 2;
    uint8_t boot[0x440] = {0};
    memcpy(boot, "PNTE01", 6);
    p32(boot + 0x420, 0x10000); /* DOL */
    p32(boot + 0x424, 0x20000); /* FST */
    p32(boot + 0x428, 0x30);
    p32(boot + 0x42C, 0x30);
    char path[256];
    snprintf(path, sizeof path, "%s/sys/boot.bin", r); wfile(path, boot, sizeof boot);
    uint8_t bi2[0x2000] = {0};
    snprintf(path, sizeof path, "%s/sys/bi2.bin", r); wfile(path, bi2, sizeof bi2);
    /* DOL: una sección de texto (8 bytes en 0x80003100), una de datos, bss */
    uint8_t dol[0x120] = {0};
    p32(dol + 0x00, 0x100); p32(dol + 0x48, 0x80003100u); p32(dol + 0x90, 8);
    p32(dol + 0x1C, 0x108); p32(dol + 0x64, 0x80200000u); p32(dol + 0xAC, 4);
    p32(dol + 0xD8, 0x80300000u); p32(dol + 0xDC, 0x40);
    p32(dol + 0xE0, 0x80003100u);
    p32(dol + 0x100, 0x38600001u); p32(dol + 0x104, 0x4E800020u); /* li r3,1; blr */
    p32(dol + 0x108, 0xCAFEBABEu);
    snprintf(path, sizeof path, "%s/sys/main.dol", r); wfile(path, dol, sizeof dol);
    /* FST: raíz (3 entradas), dir "dir", archivo "dir/a.bin" en 0x40000 */
    uint8_t fst[0x30] = {0};
    fst[0] = 1; p32(fst + 8, 3);
    fst[12] = 1; p32(fst + 12, 0x01000000u | 0); p32(fst + 16, 0); p32(fst + 20, 3);
    p32(fst + 24, 4); p32(fst + 28, 0x40000); p32(fst + 32, 5);
    memcpy(fst + 36, "dir\0a.bin\0", 10);
    snprintf(path, sizeof path, "%s/sys/fst.bin", r); wfile(path, fst, sizeof fst);
    snprintf(path, sizeof path, "%s/files/dir/a.bin", r); wfile(path, "HOLA!", 5);

    CHECK(disc_open(r) == 0);
    CHECK(strcmp(disc_game_id(), "PNTE01") == 0);
    char buf[16] = {0};
    CHECK(disc_read(0x40000, buf, 5) == 0 && memcmp(buf, "HOLA!", 5) == 0);
    /* lectura que cruza del final de un archivo a un hueco: ceros */
    memset(buf, 0x55, sizeof buf);
    disc_read(0x40003, buf, 4);
    CHECK(buf[0] == 'A' && buf[1] == '!' && buf[2] == 0 && buf[3] == 0);

    if (pn_mem_init(PN_CONSOLE_GAMECUBE)) return 2;
    CPUState cpu;
    pn_cpu_attach(&cpu);
    PnBootInfo info;
    pn_w32(&cpu, 0x80300010u, 0x12345678u); /* el bss se borra */
    CHECK(boot_game(&cpu, 0, &info) == 0);
    CHECK(cpu.pc == 0x80003100u && info.entry == 0x80003100u);
    CHECK(pn_r32(&cpu, 0x80003104u) == 0x4E800020u);
    CHECK(pn_r32(&cpu, 0x80200000u) == 0xCAFEBABEu);
    CHECK(pn_r32(&cpu, 0x80300010u) == 0);
    CHECK(pn_r32(&cpu, 0x80000020u) == 0x0D15EA5Eu);
    CHECK(memcmp(pn_host(0x80000000u), "PNTE01", 6) == 0);
    CHECK(info.text_size == 8 && info.text_base == 0x80003100u);
    uint32_t fst_addr = pn_r32(&cpu, 0x80000038u);
    CHECK(fst_addr == 0x817FFFC0u && pn_r32(&cpu, fst_addr + 8) == 3);
    disc_close();
    pn_mem_shutdown();

    /* Wii: el IOS en marcha (0x3140) y el que pide el disco (0x3188) deben
     * coincidir o el SDK muestra "ERROR #002" (SOUP01). Antes: IOS36 y 0. */
    /* cabecera de Wii: firma en 0x18 y desplazamientos guardados >> 2 */
    p32(boot + 0x18, 0x5D1C9EA3u);
    p32(boot + 0x420, 0x10000 >> 2); p32(boot + 0x424, 0x20000 >> 2);
    p32(boot + 0x428, 0x30 >> 2); p32(boot + 0x42C, 0x30 >> 2);
    snprintf(path, sizeof path, "%s/sys/boot.bin", r); wfile(path, boot, sizeof boot);
    for (int with_tmd = 0; with_tmd <= 1; with_tmd++) {
        if (with_tmd) {
            static uint8_t tmd[0x1E4];
            p32(tmd, 0x00010001u);
            p32(tmd + 0x184, 1); p32(tmd + 0x188, 58); /* IOS58 */
            snprintf(path, sizeof path, "%s/tmd.bin", r); wfile(path, tmd, sizeof tmd);
        }
        CHECK(disc_open(r) == 0);
        if (pn_mem_init(PN_CONSOLE_WII)) return 2;
        pn_cpu_attach(&cpu);
        CHECK(boot_game(&cpu, 1, &info) == 0);
        uint32_t running = pn_r32(&cpu, 0x80003140u), wanted = pn_r32(&cpu, 0x80003188u);
        CHECK(running == wanted);
        CHECK((running >> 16) == (with_tmd ? 58u : 56u));
        disc_close();
        pn_mem_shutdown();
    }
    if (failures) return 1;
    puts("disco extraído + arranque DOL + IOS del TMD OK");
    return 0;
}
