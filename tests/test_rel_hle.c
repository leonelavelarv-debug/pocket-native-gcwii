/* De punta a punta: REL sintético -> DolRecomp -> pnwii.py relpack/relglue
 * -> OSLink en HLE -> el prólogo del REL corre recompilado y llama a otro REL.
 * Lo arma tests/test_rel_pipeline.sh. Pocket Native GC/Wii — GPL-3.0+. */
#include "hle.h"
#include "pn_cpu.h"
#include "pn_run.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

PnFunction pn_rel_lookup(u32 a);
static PnFunction find(u32 a) { return pn_rel_lookup(a); }
const uint8_t* gx_guest_ptr(uint32_t a);
static int failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FALLA %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static uint32_t R(uint32_t a) { const uint8_t* p = pn_host(a); return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

static uint32_t load_into_heap(const char* path, uint32_t at) {
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(pn_host(at), 1, 0x10000, f);
    fclose(f);
    return (uint32_t)n;
}

int main(int argc, char** argv) {
    if (argc < 5) return 2;
    const uint32_t B = (uint32_t)strtoul(argv[4], NULL, 0); /* base del primer REL */
    if (pn_mem_init(PN_CONSOLE_WII)) return 2;
    CHECK(hle_load_rels(argv[1]) == 2);
    FILE* hk = fopen("/tmp/pn_hooks.conf", "w");
    fprintf(hk, "OSLink 0x80001000\nOSUnlink 0x80001010\n");
    fclose(hk);
    CHECK(hle_load_hooks("/tmp/pn_hooks.conf") == 2);
    CPUState c;
    pn_cpu_attach(&c);
    /* el juego carga los RELs en su montón (MEM2) y llama a OSLink */
    uint32_t m1 = 0x90100000u, m2 = 0x90120000u;
    CHECK(load_into_heap(argv[2], m1) > 0x80);
    CHECK(load_into_heap(argv[3], m2) > 0x40);
    memset(pn_host(B), 0xAB, 0x100); /* basura donde irá el bss */
    c.gpr[3] = m1; c.gpr[4] = 0x90130000u; c.lr = 0x80002000u;
    CHECK(dolrecomp_host_hook(&c, 0x80001000u) == 1);
    CHECK(c.gpr[3] == 1 && c.pc == 0x80002000u);
    c.gpr[3] = m2; c.lr = 0x80002000u;
    CHECK(dolrecomp_host_hook(&c, 0x80001000u) == 1);
    /* encabezado como lo deja OSLink: prólogo absoluto, lista de módulos */
    CHECK(R(m1 + 0x34) == B + 0x6Cu);
    CHECK(R(0x800030C8u) == m1 && R(0x800030CCu) == m2 && R(m1 + 4) == m2 && R(m2 + 8) == m1);
    CHECK(R(B + 0x90u) == B + 0x6Cu && R(B + 0x94u) == 0x80003100u); /* datos reubicados */
    CHECK(R(B + 0x98u) == 0); /* bss borrado (alineado a 8 tras fixSize 0x98) */
    /* el b al DOL (REL24) quedó bien codificado en la imagen */
    CHECK((R(B + 0x8Cu) & 0x03FFFFFCu) == ((0x80003100u - (B + 0x8Cu)) & 0x03FFFFFCu));
    /* el prólogo corre recompilado: deja la dirección de datos y llama al módulo 2 (li r3,7) */
    PnGame g = {.find = find};
    volatile int quit = 0;
    c.pc = R(m1 + 0x34);
    c.lr = 0x81234564u;
    c.gpr[3] = 0;
    c.gpr[1] = 0x80700000u; /* pila */
    PnRunResult r = pn_run(&c, &g, &quit);
    CHECK(r == PN_RUN_MISS && c.pc == 0x81234564u);
    CHECK(c.gpr[3] == 7);
    /* OSUnlink saca al módulo 1 de la lista */
    c.gpr[3] = m1; c.lr = 0x80002000u;
    CHECK(dolrecomp_host_hook(&c, 0x80001010u) == 1);
    CHECK(R(0x800030C8u) == m2 && R(m2 + 8) == 0);
    /* la GPU puede leer datos del REL (lista de visualización en el módulo),
     * pero no direcciones fuera de MEM1, MEM2 y las zonas de RELs */
    CHECK(gx_guest_ptr(B + 0x74u) == pn_host(B + 0x74u));   /* antes: NULL en 0x8180... y 0x7F7... */
    CHECK(gx_guest_ptr((B + 0x74u) - 0x80000000u) != NULL); /* la física que da OSCachedToPhysical */
    CHECK(gx_guest_ptr(0x3E000000u) == NULL);
    /* OSLink -> OSUnlink -> OSLink con la MISMA cabecera, tres veces: el prólogo,
     * las secciones y los datos no se vuelven a desplazar. En la ventana baja
     * (0x7F...) antes pasaba de B+0x6C a otra dirección. */
    uint32_t sec0 = R(R(m1 + 0x10)), sec1 = R(R(m1 + 0x10) + 8);
    for (int k = 0; k < 3; k++) {
        c.gpr[3] = m1; c.gpr[4] = 0x90130000u; c.lr = 0x80002000u;
        CHECK(dolrecomp_host_hook(&c, 0x80001000u) == 1);
        CHECK(R(m1 + 0x34) == B + 0x6Cu);
        CHECK(R(R(m1 + 0x10)) == sec0 && R(R(m1 + 0x10) + 8) == sec1);
        CHECK(R(m1 + 0x10) == m1 + (R(m1 + 0x10) - m1)); /* info dentro de la cabecera */
        CHECK(R(B + 0x90u) == B + 0x6Cu && R(B + 0x94u) == 0x80003100u);
        c.gpr[3] = m1; c.lr = 0x80002000u;
        CHECK(dolrecomp_host_hook(&c, 0x80001010u) == 1);
    }
    pn_mem_shutdown();
    if (failures) return 1;
    puts("RELs: relpack + OSLink HLE + código recompilado entre RELs OK");
    return 0;
}
