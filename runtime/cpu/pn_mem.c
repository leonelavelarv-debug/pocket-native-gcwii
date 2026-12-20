/* pn_mem.c — reserva de la memoria del invitado (1 GiB físico), páginas de
 * ceros bajo demanda, gather pipe y tablas de cuantización.
 *
 * Pocket Native GC/Wii — GPL-3.0-or-later.
 * El manejo de fallos sigue la idea de engine/core/src/memory/fastmem.rs
 * de Pocket Native/Zakuro (MIT, fearkov).
 */
#define _GNU_SOURCE
#include "pn_cpu.h"
#include "pn_gp.h"
#include "pn_run_ext.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

PnMemInfo pn_mem;
#ifdef PN_DYNAMIC_BASE
uint8_t* pn_base;
#endif

static uint8_t* reservation;
static struct sigaction previous_segv, previous_bus;
static long page_size;

/* ---- tablas de cuantización ------------------------------------------- */
#define Q(n) (float)(1.0 / (double)(1ull << (n)))
#define P(n) (float)(double)(1ull << (n))
/* índice = 6 bits crudos del GQR: 0..31 positivos, 32..63 son -32..-1 */
const f32 pn_dequant[64] = {
    1.f, Q(1), Q(2), Q(3), Q(4), Q(5), Q(6), Q(7), Q(8), Q(9), Q(10), Q(11), Q(12), Q(13), Q(14), Q(15),
    Q(16), Q(17), Q(18), Q(19), Q(20), Q(21), Q(22), Q(23), Q(24), Q(25), Q(26), Q(27), Q(28), Q(29), Q(30), Q(31),
    P(32), P(31), P(30), P(29), P(28), P(27), P(26), P(25), P(24), P(23), P(22), P(21), P(20), P(19), P(18), P(17),
    P(16), P(15), P(14), P(13), P(12), P(11), P(10), P(9), P(8), P(7), P(6), P(5), P(4), P(3), P(2), P(1)};
const f32 pn_quant[64] = {
    1.f, P(1), P(2), P(3), P(4), P(5), P(6), P(7), P(8), P(9), P(10), P(11), P(12), P(13), P(14), P(15),
    P(16), P(17), P(18), P(19), P(20), P(21), P(22), P(23), P(24), P(25), P(26), P(27), P(28), P(29), P(30), P(31),
    Q(32), Q(31), Q(30), Q(29), Q(28), Q(27), Q(26), Q(25), Q(24), Q(23), Q(22), Q(21), Q(20), Q(19), Q(18), Q(17),
    Q(16), Q(15), Q(14), Q(13), Q(12), Q(11), Q(10), Q(9), Q(8), Q(7), Q(6), Q(5), Q(4), Q(3), Q(2), Q(1)};
#undef Q
#undef P

/* ---- fallos: página de ceros donde el juego toque memoria sin mapear --- */
static void on_fault(int sig, siginfo_t* info, void* uctx) {
    uint8_t* addr = (uint8_t*)info->si_addr;
    if (reservation && addr >= reservation && addr < reservation + PN_SPAN) {
        uintptr_t page = (uintptr_t)addr & ~(uintptr_t)(page_size - 1);
        void* got = mmap((void*)page, (size_t)page_size, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (got != MAP_FAILED) {
            __atomic_add_fetch(&pn_mem.zero_page_faults, 1, __ATOMIC_RELAXED);
            return; /* se repite la instrucción, ahora con memoria */
        }
    }
    /* no es nuestro: al manejador anterior, o morir con la señal */
    struct sigaction* prev = sig == SIGBUS ? &previous_bus : &previous_segv;
    if (prev->sa_flags & SA_SIGINFO) {
        prev->sa_sigaction(sig, info, uctx);
    } else if (prev->sa_handler != SIG_IGN && prev->sa_handler != SIG_DFL) {
        prev->sa_handler(sig);
    } else {
        signal(sig, SIG_DFL);
        raise(sig);
    }
}

static int map_rw(uint32_t phys, size_t size) {
    void* want = PN_BASE + phys;
    void* got = mmap(want, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    return got == want ? 0 : -1;
}

int pn_mem_init(PnConsole console) {
    page_size = sysconf(_SC_PAGESIZE);
    pn_mem.console = console;

#ifdef PN_DYNAMIC_BASE
    reservation = mmap(NULL, PN_SPAN, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (reservation == MAP_FAILED) return -1;
    pn_base = reservation;
#else
    reservation = mmap(PN_BASE, PN_SPAN, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (reservation == MAP_FAILED || reservation != PN_BASE) {
        fprintf(stderr, "pn_mem: no se pudo reservar 1 GiB en %p (%s). "
                        "Compila con -DPN_DYNAMIC_BASE=1.\n",
                (void*)PN_BASE, reservation == MAP_FAILED ? strerror(errno) : "ocupado");
        if (reservation != MAP_FAILED) munmap(reservation, PN_SPAN);
        reservation = NULL;
        return -1;
    }
#endif

    if (map_rw(0x00000000u, PN_MEM1_SIZE)) return -1;
    pn_mem.mem1 = PN_BASE;
    if (console == PN_CONSOLE_WII) {
        if (map_rw(0x10000000u, PN_MEM2_SIZE)) return -1;
        pn_mem.mem2 = PN_BASE + 0x10000000u;
    }
    if (map_rw(PN_L2C_BASE, PN_L2C_SIZE)) return -1;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &previous_segv);
    sigaction(SIGBUS, &sa, &previous_bus);
    return 0;
}

static uint64_t extra_zones[8][2];
static unsigned n_extra;

static int overlaps(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1) { return a0 < b1 && b0 < a1; }

/* Mapea una zona extra (los RELs en dirección fija). La base que elige el kit
 * va alineada a 0x100, no a página: se mapea desde el inicio de la página que
 * la contiene hasta el final de la última, sin mover las direcciones de enlace.
 * MAP_FIXED pisaría sin avisar lo que ya hubiera ahí, así que se rechaza
 * cualquier solape con MEM1, MEM2 o L2C. */
int pn_mem_map_extra(uint32_t phys, uint32_t size) {
    phys &= PN_CANON_MASK;
    if (!reservation || !size) return PN_MAP_EINVAL;
    uint64_t ps = (uint64_t)page_size;
    uint64_t start = (uint64_t)phys & ~(ps - 1);
    uint64_t end = ((uint64_t)phys + size + ps - 1) & ~(ps - 1);
    if (end > 0x40000000ull) return PN_MAP_ERANGE;
    if (overlaps(start, end, 0, PN_MEM1_SIZE) || overlaps(start, end, PN_L2C_BASE, PN_L2C_BASE + PN_L2C_SIZE) ||
        (pn_mem.mem2 && overlaps(start, end, 0x10000000u, 0x10000000ull + PN_MEM2_SIZE)))
        return PN_MAP_EOVERLAP;
    void* want = PN_BASE + start;
    void* got = mmap(want, (size_t)(end - start), PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
    if (got != want) return PN_MAP_EMMAP;
    /* se recuerda la zona exacta (física) para quien valida direcciones (GX) */
    if (n_extra < 8) { extra_zones[n_extra][0] = phys; extra_zones[n_extra][1] = (uint64_t)phys + size; n_extra++; }
    return 0;
}

int pn_mem_extra_contains(uint32_t phys, uint32_t len) {
    phys &= PN_CANON_MASK;
    for (unsigned i = 0; i < n_extra; i++)
        if (phys >= extra_zones[i][0] && (uint64_t)phys + len <= extra_zones[i][1]) return 1;
    return 0;
}

void pn_mem_shutdown(void) {
    if (reservation) munmap(reservation, PN_SPAN);
    reservation = NULL;
    n_extra = 0;
    pn_mem.mem1 = pn_mem.mem2 = NULL;
    sigaction(SIGSEGV, &previous_segv, NULL);
    sigaction(SIGBUS, &previous_bus, NULL);
}

/* ---- reserva lwarx/stwcx ---------------------------------------------- */
void pn_reservation_store(CPUState* c, u32 ea) {
    /* el Gekko reserva un bloque de caché de 32 bytes; las vistas con y sin
     * caché y la física son la misma memoria */
    if (((c->reserve_addr ^ ea) & (PN_CANON_MASK & ~31u)) == 0) c->reserve_valid = false;
}

/* ---- gather pipe por defecto -------------------------------------------
 * El GX real (runtime/gx) reemplaza pn_gp_flush con el suyo vía
 * pn_gp_set_sink(); este solo evita que un test se salga del búfer. */
#define PN_GP_BYTES (64u * 1024u)
static uint8_t gp_storage[PN_GP_BYTES + 64u];
PnGatherPipe pn_gp = {gp_storage, gp_storage + PN_GP_BYTES, gp_storage};
static void (*gp_sink)(const uint8_t*, size_t);

void pn_gp_set_sink(void (*sink)(const uint8_t*, size_t)) { gp_sink = sink; }

PnGpStats pn_gp_stats;

void pn_gp_flush(void) {
    size_t n = (size_t)(pn_gp.wp - pn_gp.start);
    if (n) pn_gp_stats.flushes++;
    if (n && gp_sink) gp_sink(pn_gp.start, n);
    pn_gp.wp = pn_gp.start;
}

/* ---- MMIO débil: runtime/hw lo reemplaza ------------------------------- */
__attribute__((weak)) uint32_t pn_mmio_read(uint32_t ea, unsigned size) {
    (void)size;
    fprintf(stderr, "pn_mmio: lectura sin dueño en %08X\n", ea);
    return 0;
}
__attribute__((weak)) void pn_mmio_write(uint32_t ea, uint32_t value, unsigned size) {
    fprintf(stderr, "pn_mmio: escritura sin dueño en %08X = %08X (%u)\n", ea, value, size);
}

/* ---- callbacks de cpu.c de DolRecomp ---------------------------------- */
static u64 ext_read(CPUState* cpu, u32 ea, u8 size) {
    (void)cpu;
    if (PN_IS_MMIO(ea)) return pn_mmio_read(ea, size);
    u64 v = 0;
    for (unsigned i = 0; i < size; i++) v = (v << 8) | pn_host(ea)[i];
    return v;
}
static void ext_write(CPUState* cpu, u32 ea, u64 value, u8 size) {
    if (PN_IS_MMIO(ea)) {
        if (size == 8) {
            pn_w32(cpu, ea, (u32)(value >> 32));
            pn_w32(cpu, ea + 4, (u32)value);
        } else if (ea == PN_GATHER_PIPE) {
            u32 v = (u32)value;
            pn_gp_put(size == 1 ? v : size == 2 ? __builtin_bswap16((u16)v) : __builtin_bswap32(v), size);
        } else {
            pn_mmio_write(ea, (u32)value, size);
        }
        return;
    }
    for (unsigned i = 0; i < size; i++) pn_host(ea)[i] = (u8)(value >> (8u * (size - 1u - i)));
}

/* ---- dcbst, dcbf, dcbi, icbi ------------------------------------------------
 * DolRecomp no las traduce: emite ppc_fallback_instruction(ctx, raw, cia) y
 * sale de la función. Sin manejador, cpu.c lanza una excepción de programa
 * (vector 0x700): cualquier DCFlushRange/ICInvalidateRange del SDK cortaba el
 * arranque antes del primer cuadro. Aquí la RAM es coherente (no hay caché que
 * vaciar), pero:
 *   - dcbst/dcbf: barrera, porque el hilo de la GPU lee la RAM del juego;
 *   - dcbi: sin efecto en una memoria coherente;
 *   - icbi: el despachador olvida ese bloque de 32 bytes (código reescrito).
 * El emisor C también delega mfspr/mtspr de registros que no trata
 * en línea. Dejar a DolRecomp comprobar los privilegios y el número. */
PnCacheOpStats pn_cacheop_stats;
__attribute__((weak)) void pn_lookup_invalidate(uint32_t ea, uint32_t len) { (void)ea; (void)len; }

/* Bucles de caché del SDK (0.2.43). DCFlushRange, DCInvalidateRange,
 * DCStoreRange e ICInvalidateRange son
 *     dcbX 0,rB ; addi rB,rB,32 ; bdnz -8
 * y cada dcbX sale de la función recompilada y vuelve al despachador: en el
 * registro de 0.2.42 eran ~47 millones de salidas (casi 1 de cada 4
 * despachos), y en el vídeo THP aún más. Si el bucle tiene esa forma, se hace
 * de una vez: rB avanza a la última vuelta, CTR queda en 1 y la última vuelta
 * (addi + bdnz) la ejecuta el código recompilado como siempre: mismo
 * resultado que el bucle entero. */
PnCacheLoopStats pn_cacheloop_stats;
static u32 be32_at(u32 ea) {
    const uint8_t* p = pn_host(ea);
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}
static void cache_loop_skip(CPUState* c, u32 raw, u32 cia, int is_icbi) {
    if (PN_IS_MMIO(cia) || c->ctr < 2u) return;
    u32 ra = (raw >> 16) & 31u, rb = (raw >> 11) & 31u;
    u32 add = be32_at(cia + 4u), br = be32_at(cia + 8u);
    if (br != 0x4200FFF8u) return; /* bdnz a la instrucción de caché */
    if ((add >> 26) != 14u || (add & 0xFFFFu) != 32u) return; /* addi rX,rX,32 */
    u32 rd = (add >> 21) & 31u, rs = (add >> 16) & 31u;
    if (rd != rs || rd == 0u) return;
    if (!(rd == rb && ra != rb) && !(rd == ra && ra != 0u && ra != rb)) return;
    u32 n = c->ctr - 1u;
    if (is_icbi) {
        u32 ea = (ra ? c->gpr[ra] : 0u) + c->gpr[rb];
        pn_lookup_invalidate(ea & ~31u, (n + 1u) * 32u);
    }
    c->gpr[rd] += 32u * n;
    c->ctr = 1u;
    c->downcount -= (s64)(3u * n);
    pn_cacheloop_stats.loops++;
    pn_cacheloop_stats.lines += n;
}

static void instruction_fallback(CPUState* c, u32 raw, u32 cia) {
    u32 op = raw >> 26, xo = (raw >> 1) & 0x3FFu, ra = (raw >> 16) & 31u, rb = (raw >> 11) & 31u;
    u32 ea = (ra ? c->gpr[ra] : 0u) + c->gpr[rb];
    if (op == 31) {
        switch (xo) {
        case 339: /* mfspr */
        case 467: { /* mtspr */
            if (raw & 1u) break; /* Rc reservado */
            u16 spr = (u16)(ra | (rb << 5));
            u32 reg = (raw >> 21) & 31u;
            /* Broadway (Wii) añade HID4 (1011) y IBAT4-7/DBAT4-7 (560-575), que
             * la tabla de Gekko de DolRecomp no conoce: el OSInit de Wii escribe
             * HID4 y el juego caía en 0x700 (SOUP01, 803A247C). Aquí son
             * registros de guardar y leer, en modo supervisor. */
            if (pn_mem.console == PN_CONSOLE_WII && (spr == 1011u || (spr >= 560u && spr <= 575u)) &&
                c->spr_read && c->spr_write) {
                if (c->msr & 0x4000u) { /* MSR[PR]: usuario */
                    ppc_program_exception(c, PPC_PROGRAM_PRIV, cia);
                    return;
                }
                if (xo == 339) c->gpr[reg] = c->spr_read(c, spr, cia);
                else c->spr_write(c, spr, c->gpr[reg], cia);
                c->pc = cia + 4u;
                return;
            }
            if (xo == 339) {
                u32 value = ppc_mfspr(c, spr, cia);
                if (!c->exception) c->gpr[reg] = value;
            } else {
                ppc_mtspr(c, spr, c->gpr[reg], cia);
            }
            if (!c->exception) c->pc = cia + 4u;
            return;
        }
        case 54:  pn_cacheop_stats.dcbst++; __atomic_thread_fence(__ATOMIC_SEQ_CST); cache_loop_skip(c, raw, cia, 0); c->pc = cia + 4u; return;
        case 86:  pn_cacheop_stats.dcbf++;  __atomic_thread_fence(__ATOMIC_SEQ_CST); cache_loop_skip(c, raw, cia, 0); c->pc = cia + 4u; return;
        case 470: pn_cacheop_stats.dcbi++;  cache_loop_skip(c, raw, cia, 0); c->pc = cia + 4u; return;
        case 982: pn_cacheop_stats.icbi++;  pn_lookup_invalidate(ea & ~31u, 32u); cache_loop_skip(c, raw, cia, 1); c->pc = cia + 4u; return;
        default: break;
        }
    }
    pn_cacheop_stats.unknown++;
    ppc_program_exception(c, PPC_PROGRAM_ILLEGAL, cia);
}

/* Prepara un CPUState de DolRecomp sobre nuestra memoria. No uses cpu_init
 * ni cpu_free de DolRecomp: harían malloc/free de la RAM. */
void pn_cpu_attach(CPUState* cpu) {
    memset(cpu, 0, sizeof(*cpu));
    /* cpu.c resuelve 0x80.../0xC0... como ram + desplazamiento: con la
     * vista física es la misma memoria que usa el código en línea */
    cpu->ram = PN_BASE;
    cpu->ram_size = PN_MEM1_SIZE;
    if (pn_mem.console == PN_CONSOLE_WII) {
        cpu->mem2 = PN_BASE + 0x10000000u;
        cpu->mem2_size = PN_MEM2_SIZE;
    }
    cpu->external_read = ext_read;
    cpu->external_write = ext_write;
    cpu->hid2 = PPC_HID2_PSE | PPC_HID2_LSQE; /* lo que deja el IPL/apploader */
    cpu->instruction_fallback = instruction_fallback;
}
