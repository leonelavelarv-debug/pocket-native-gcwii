/* Pruebas de la memoria plana y de psq_l/psq_st en línea contra la ruta
 * de referencia de DolRecomp (cpu.c). Pocket Native GC/Wii — GPL-3.0+. */
#include "pn_cpu.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

void pn_cpu_attach(CPUState* cpu);
void pn_gp_set_sink(void (*sink)(const uint8_t*, size_t));

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FALLA %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static u32 mmio_last_addr, mmio_last_value, mmio_reads;
uint32_t pn_mmio_read(uint32_t ea, unsigned size) { (void)size; mmio_reads++; return ea ^ 0x5A5A5A5Au; }
void pn_mmio_write(uint32_t ea, uint32_t value, unsigned size) { (void)size; mmio_last_addr = ea; mmio_last_value = value; }

static uint8_t gp_seen[256];
static size_t gp_seen_n;
static void gp_sink(const uint8_t* p, size_t n) { memcpy(gp_seen + gp_seen_n, p, n); gp_seen_n += n; }

static u64 bits(f64 v) { u64 b; memcpy(&b, &v, 8); return b; }

static u32 rng = 12345;
static u32 next(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

static void test_memory(CPUState* c) {
    /* espejos de MEM1 */
    pn_w32(c, 0x80001000u, 0xDEADBEEFu);
    CHECK(pn_r32(c, 0xC0001000u) == 0xDEADBEEFu);
    CHECK(pn_r32(c, 0x00001000u) == 0xDEADBEEFu);
    CHECK(pn_r8(c, 0x80001000u) == 0xDE);
    CHECK(pn_r16(c, 0x80001002u) == 0xBEEF);
    /* mismo dato a través de cpu.c de DolRecomp */
    CHECK(mem_read32 != 0); /* macro */
    {
#undef mem_read32
        extern u32 mem_read32(CPUState*, u32);
        CHECK(mem_read32(c, 0x80001000u) == 0xDEADBEEFu);
        CHECK(mem_read32(c, 0xC0001000u) == 0xDEADBEEFu);
#define mem_read32(c, a) pn_r32((c), (a))
    }
    /* desalineado */
    pn_w32(c, 0x80002001u, 0x11223344u);
    CHECK(pn_r32(c, 0x80002001u) == 0x11223344u);
    pn_w64(c, 0x80002010u, 0x0102030405060708ull);
    CHECK(pn_r64(c, 0x80002010u) == 0x0102030405060708ull);
    CHECK(pn_r8(c, 0x80002017u) == 0x08);
    /* memoria sin mapear: página de ceros bajo demanda, luego escribible */
    size_t before = pn_mem.zero_page_faults;
    CHECK(pn_r32(c, 0xBF000000u) == 0); /* física 0x3F000000: nada mapeado */
    pn_w32(c, 0xBF000004u, 7);
    CHECK(pn_r32(c, 0xBF000004u) == 7);
    CHECK(pn_mem.zero_page_faults == before + 1);
    /* MMIO */
    CHECK(pn_r32(c, 0xCC006400u) == (0xCC006400u ^ 0x5A5A5A5Au));
    pn_w16(c, 0xCC002002u, 0x1234);
    CHECK(mmio_last_addr == 0xCC002002u && mmio_last_value == 0x1234);
    /* gather pipe: llega en orden big-endian */
    pn_gp_set_sink(gp_sink);
    pn_w8(c, PN_GATHER_PIPE, 0x61);
    pn_w32(c, PN_GATHER_PIPE, 0x58000F00u);
    pn_w16(c, PN_GATHER_PIPE, 0xABCD);
    pn_gp_flush();
    const uint8_t want[] = {0x61, 0x58, 0x00, 0x0F, 0x00, 0xAB, 0xCD};
    CHECK(gp_seen_n == sizeof(want) && memcmp(gp_seen, want, sizeof(want)) == 0);
    /* reserva lwarx: una escritura al mismo bloque la borra */
    c->reserve_valid = true;
    c->reserve_addr = 0x80003000u;
    pn_w32(c, 0xC0003010u, 1);
    CHECK(!c->reserve_valid);
}

static void test_psq(CPUState* ref, CPUState* fast) {
    for (int iter = 0; iter < 200000; iter++) {
        u32 type = next() % 8u;
        if (type >= 1 && type <= 3) type = 0;
        u32 scale = next() & 0x3Fu;
        u32 gqr = (scale << 24) | (type << 16) | (scale << 8) | type;
        int w = next() & 1;
        u32 ea = 0x80100000u + (next() & 0xFFF0u) + ((type == 0) ? 0 : (next() & 7u));
        /* datos al azar en memoria */
        for (int i = 0; i < 8; i++) pn_host(ea)[i] = (u8)next();
        ref->gqr[2] = fast->gqr[2] = gqr;
        bool a = ppc_psq_load(ref, 4, ea, w, 2, false, 0x80000000u);
        bool b = pn_psq_load_inline(fast, 4, ea, w, 2, false, 0x80000000u);
        CHECK(a == b);
#ifdef PN_FAST_FLOAT
        /* modo rápido: un NaN señalizador sale silenciado (documentado) */
#define SAME(x, y) (bits(x) == bits(y) || (isnan(x) && isnan(y)))
#else
#define SAME(x, y) (bits(x) == bits(y))
#endif
        if (!SAME(ref->fpr[4], fast->fpr[4]) || !SAME(ref->ps1[4], fast->ps1[4])) {
            {
                failures++;
                if (failures < 10)
                    fprintf(stderr, "psq_l tipo %u escala %u: %a/%a vs %a/%a\n", type, scale,
                            ref->fpr[4], ref->ps1[4], fast->fpr[4], fast->ps1[4]);
            }
        }
        /* almacenamiento: valores variados, incluidos extremos */
        f64 vals[] = {(f64)(s32)next() / 1000.0, (f64)(next() % 300) - 20.0, INFINITY, -INFINITY, NAN, 0.5, -0.0, 1e30};
        f64 v0 = vals[next() % 8], v1 = vals[next() % 8];
        ref->fpr[5] = fast->fpr[5] = v0;
        ref->ps1[5] = fast->ps1[5] = v1;
        u8 save[8];
        memset(pn_host(ea), 0xEE, 8);
        a = ppc_psq_store(ref, 5, ea, w, 2, true, 0x80000000u);
        memcpy(save, pn_host(ea), 8);
        memset(pn_host(ea), 0xEE, 8);
        b = pn_psq_store_inline(fast, 5, ea, w, 2, true, 0x80000000u);
        CHECK(a == b);
        if (memcmp(save, pn_host(ea), 8) != 0) {
            failures++;
            if (failures < 10) fprintf(stderr, "psq_st tipo %u escala %u w %d: %a %a\n", type, scale, w, v0, v1);
        }
    }
    /* ruta lenta: PSE apagado lanza excepción igual en ambos */
    ref->hid2 = fast->hid2 = 0;
    ref->exception = fast->exception = 0;
    CHECK(!ppc_psq_load(ref, 1, 0x80100000u, 0, 0, false, 0x80000010u));
    CHECK(!pn_psq_load_inline(fast, 1, 0x80100000u, 0, 0, false, 0x80000010u));
    CHECK(ref->exception == fast->exception && ref->pc == fast->pc);
}

int main(void) {
    if (pn_mem_init(PN_CONSOLE_WII) != 0) return 2;
    CPUState ref, fast;
    pn_cpu_attach(&ref);
    pn_cpu_attach(&fast);
    test_memory(&fast);
    /* MEM2 y sus espejos */
    pn_w32(&fast, 0x90000100u, 0xCAFEF00Du);
    CHECK(pn_r32(&fast, 0xD0000100u) == 0xCAFEF00Du);
    CHECK(pn_r32(&fast, 0x10000100u) == 0xCAFEF00Du);
    test_psq(&ref, &fast);
    pn_mem_shutdown();
    if (failures) {
        fprintf(stderr, "%d fallas\n", failures);
        return 1;
    }
    puts("fastmem + psq: todo coincide con DolRecomp");
    return 0;
}
