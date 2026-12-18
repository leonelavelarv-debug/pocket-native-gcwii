/* Mide el bucle de memoria del fixture de DolRecomp (suma 1000 palabras
 * con lwzu) con la memoria de DolRecomp y con la de Pocket Native.
 * Pocket Native GC/Wii — GPL-3.0-or-later. */
#include <stdio.h>
#include <time.h>
#include "cpu/cpu.h"
#ifdef PN
#include "pn_mem.h"
void pn_cpu_attach(CPUState* cpu);
#endif

void func_80004040(CPUState* ctx);

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

int main(void) {
    CPUState cpu;
#ifdef PN
    if (pn_mem_init(PN_CONSOLE_GAMECUBE)) return 1;
    pn_cpu_attach(&cpu);
#else
    if (!cpu_init(&cpu)) return 1;
#endif
    for (u32 i = 0; i < 1000; ++i) mem_write32(&cpu, 0x80001000u + i * 4u, i);
    const int reps = 20000;
    double t0 = now();
    u64 guest_loads = 0;
    for (int r = 0; r < reps; r++) {
        cpu.pc = 0x80004040u;
        cpu.lr = 0x81234564u;
        cpu.gpr[3] = 1000;
        cpu.gpr[5] = 0x80001000u;
        while (cpu.pc != cpu.lr) {
            cpu.downcount = 1 << 30;
            func_80004040(&cpu);
        }
        guest_loads += 1000;
    }
    double dt = now() - t0;
    printf("%s: %.2f ns por lwzu del invitado (%.1f M/s)\n",
#ifdef PN
           "pocket-native",
#else
           "dolrecomp   ",
#endif
           dt * 1e9 / (double)guest_loads, guest_loads / dt / 1e6);
    return 0;
}
