/* main.c — el programa que corre en la consola: ventana, hilos, controles.
 *
 * Pocket Native GC/Wii — GPL-3.0-or-later.
 *
 * Hilos (la H700 tiene 4 Cortex-A53):
 *   - hilo del CPU: el código recompilado del juego (pn_run);
 *   - hilo principal: GPU (gx_fifo + GLES) y eventos de SDL;
 *   - audio: el de SDL.
 * Entre CPU y GPU hay un anillo de bytes: el gather pipe lo llena y la GPU
 * lo vacía. Si la GPU se atrasa, el anillo se llena y el CPU espera: así
 * el juego nunca adelanta más de lo que la GPU puede dibujar.
 *
 * Uso: pocket-native-gcw <carpeta del juego | juego.iso> [--scale 0.5]
 *      [--wii] [--data carpeta] [--fps]
 */
#define _GNU_SOURCE
#include <SDL.h>
#include <GLES3/gl3.h>

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cpu/pn_cpu.h"
#include "cpu/pn_gp.h"
#include "cpu/pn_run_ext.h"
#include "cpu/pn_run.h"
#include "gx/gx.h"
#include "gx/gx_gles.h"
#include "hw/hw.h"
#include "hw/ax.h"
#include "hle/hle.h"
#include "wii/ios.h"

/* el juego recompilado (kit/ genera glue.c) */
PnFunction pn_game_find(u32 address);
void pn_gp_set_sink(void (*sink)(const uint8_t*, size_t));
void hw_fifo_advance(size_t bytes);
void hw_set_audio_sink(void (*sink)(const int16_t*, unsigned, unsigned));

/* Salida compartida entre hilos: se lee y escribe con atómicas de GCC (pn_run
 * la recibe como volatile int*, que no se puede cambiar sin recompilar los RELs). */
static volatile int quit;
#define QUIT_SET() __atomic_store_n(&quit, 1, __ATOMIC_RELEASE)
#define QUIT_GET() __atomic_load_n(&quit, __ATOMIC_ACQUIRE)
static int exit_status; /* 0 normal, 3 código sin recompilar, 5 rels.bin inservible, 6 excepción sin manejar */
static int wii_mode;
static uint64_t quit_hold_ns;
static SDL_Window* window;
static SDL_GameController* pad;
static SDL_AudioDeviceID audio;
static int show_fps;

/* ---- anillo CPU -> GPU ---------------------------------------------------- */
#define RING (16u << 20)
static uint8_t* ring;
static _Atomic size_t ring_w, ring_r; /* contadores que solo crecen */
static SDL_mutex* ring_lock;
static SDL_cond* ring_cond;

static void gp_sink(const uint8_t* p, size_t n) {
    if (hw_fifo_route(p, n)) return; /* lista de dibujo: a la RAM, no a la GPU */
    while (n) {
        size_t w = atomic_load_explicit(&ring_w, memory_order_relaxed);
        size_t free_bytes = RING - (w - atomic_load_explicit(&ring_r, memory_order_acquire));
        if (!free_bytes) { /* GPU atrasada: esperar */
            SDL_LockMutex(ring_lock);
            SDL_CondWaitTimeout(ring_cond, ring_lock, 2);
            SDL_UnlockMutex(ring_lock);
            if (QUIT_GET()) return;
            continue;
        }
        size_t chunk = n < free_bytes ? n : free_bytes;
        size_t at = w % RING, first = RING - at < chunk ? RING - at : chunk;
        memcpy(ring + at, p, first);
        memcpy(ring, p + first, chunk - first);
        atomic_store_explicit(&ring_w, w + chunk, memory_order_release);
        p += chunk;
        n -= chunk;
        SDL_CondSignal(ring_cond);
    }
}

int pn_gpu_busy(void) {
    return atomic_load_explicit(&ring_r, memory_order_acquire) != atomic_load_explicit(&ring_w, memory_order_relaxed);
}

/* ---- puente GX -> hardware (avisos de la GPU) --------------------------------- */
static const GxBackend* gles;
static void sync_point(void) {
    gles->sync_point();
    if (gx.draw_done) { gx.draw_done = 0; hw_pe_finish(); }
    if (gx.token_hit) { gx.token_hit = 0; if (gx.token_irq) hw_pe_token((uint16_t)gx.pe_token); else hw_pe_set_token((uint16_t)gx.pe_token); }
}
static GxBackend bridge;

/* gx_guest_ptr (qué memoria lee la GPU) está en runtime/gx/gx_guest.c */

/* ---- ritmo y audio --------------------------------------------------------------- */
static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static uint64_t next_frame_ns;
static double frame_ns = 1e9 / 59.94;
static atomic_uint vi_count;
static uint64_t fifo_bytes;
/* ---- perfil para el latido ------------------------------------------------------------
 * Dónde se va el tiempo: el hilo del CPU durmiendo (va sobrado), la GPU
 * analizando y dibujando, el intercambio de búferes, y las direcciones del
 * juego donde más a menudo está el CPU (muestras desde el hilo de la GPU). */
static volatile uint64_t prof_sleep_ns;
static uint64_t prof_gpu_ns, prof_swap_ns;
#define PROF_SLOTS 512u
static struct { uint32_t pc, n; } prof_pc[PROF_SLOTS];
static unsigned prof_samples;
static void prof_sample(uint32_t pc) {
    unsigned k = (pc >> 2) * 2654435761u >> 23, i;
    for (i = 0; i < 16; i++, k = (k + 1) & (PROF_SLOTS - 1)) {
        if (prof_pc[k].pc == pc) { prof_pc[k].n++; break; }
        if (!prof_pc[k].pc) { prof_pc[k].pc = pc; prof_pc[k].n = 1; break; }
    }
    prof_samples++;
}

static void vi_frame(void) {
    atomic_fetch_add_explicit(&vi_count, 1u, memory_order_relaxed);
    /* el CPU invitado no debe ir más rápido que la consola real */
    uint64_t now = now_ns();
    if (!next_frame_ns || now > next_frame_ns + 100000000ull) next_frame_ns = now;
    next_frame_ns += (uint64_t)frame_ns;
    if (next_frame_ns > now) {
        struct timespec ts = {0, (long)(next_frame_ns - now)};
        nanosleep(&ts, NULL);
        prof_sleep_ns += now_ns() - now;
    }
    /* la GPU solo presenta en copias a XFB; avisar que hay cuadro nuevo */
    SDL_CondSignal(ring_cond);
}

/* el juego elige 32 o 48 kHz; el dispositivo se abre una vez y, si no
 * coincide, SDL convierte (antes se ignoraba la tasa y 48 kHz sonaba lento) */
static int audio_freq = 32000;
/* Descartes por cola llena (no hay a quién dárselo a tiempo). Antes además
 * se recortaba cada DMA a 8192 cuadros: un bloque de 12288 perdía 4096
 * (128 ms a 32 kHz). Ahora se procesa en tramos y se cuenta lo descartado. */
static uint64_t audio_frames_in, audio_frames_dropped;
static void audio_sink(const int16_t* be, unsigned frames, unsigned rate) {
    if (!audio) return;
    static int16_t buf[2 * 4096];
    static int16_t out[2 * 8192];
    static SDL_AudioStream* conv;
    static unsigned conv_rate;
    audio_frames_in += frames;
    if (SDL_GetQueuedAudioSize(audio) >= (Uint32)audio_freq * 4u / 5u) { /* ya hay 200 ms en cola */
        audio_frames_dropped += frames;
        return;
    }
    int direct = (int)rate == audio_freq || !rate;
    if (!direct && (!conv || conv_rate != rate)) {
        if (conv) SDL_FreeAudioStream(conv);
        conv = SDL_NewAudioStream(AUDIO_S16LSB, 2, (int)rate, AUDIO_S16LSB, 2, audio_freq);
        conv_rate = rate;
        if (!conv) { audio_frames_dropped += frames; return; }
    }
    for (unsigned done = 0; done < frames;) {
        unsigned n = frames - done < 4096u ? frames - done : 4096u;
        /* el DMA de audio va en orden R, L (como el hardware y el ucode AX); SDL quiere L, R */
        for (unsigned i = 0; i < 2 * n; i++) {
            uint16_t v = (uint16_t)be[2 * done + (i ^ 1u)];
            buf[i] = (int16_t)((v >> 8) | (v << 8));
        }
        if (direct) SDL_QueueAudio(audio, buf, n * 4);
        else if (SDL_AudioStreamPut(conv, buf, (int)(n * 4)) == 0) {
            int got;
            while ((got = SDL_AudioStreamGet(conv, out, sizeof out)) > 0) SDL_QueueAudio(audio, out, (Uint32)got);
        }
        done += n;
    }
}

/* ---- controles de la RG35XX H --------------------------------------------------- */
/* Por etiqueta, no por posición: A (derecha) = A de GC, B (abajo) = B,
 * X (arriba) = X, Y (izquierda) = Y. L2/R2 = gatillos L/R, R1 = Z.
 * Stick izquierdo = stick, derecho = stick C. Select+Start = salir. */
static uint8_t axis8(Sint16 v) { int x = 128 + v / 256; return (uint8_t)(x < 0 ? 0 : x > 255 ? 255 : x); }
static void poll_pad(void) {
    if (!pad) return;
    PnPad p = {0};
    p.connected = 1;
#define B(btn) SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_##btn)
    if (B(B)) p.buttons |= PAD_A;      /* SDL B = botón derecho = "A" impresa */
    if (B(A)) p.buttons |= PAD_B;      /* SDL A = botón de abajo = "B" impresa */
    if (B(Y)) p.buttons |= PAD_X;
    if (B(X)) p.buttons |= PAD_Y;
    if (B(START)) p.buttons |= PAD_START;
    if (B(RIGHTSHOULDER)) p.buttons |= PAD_Z;
    if (B(DPAD_UP)) p.buttons |= PAD_UP;
    if (B(DPAD_DOWN)) p.buttons |= PAD_DOWN;
    if (B(DPAD_LEFT)) p.buttons |= PAD_LEFT;
    if (B(DPAD_RIGHT)) p.buttons |= PAD_RIGHT;
    if (B(BACK) && B(START)) QUIT_SET();
#undef B
    p.sx = axis8(SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX));
    p.sy = (uint8_t)(255 - axis8(SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY)));
    p.cx = axis8(SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_RIGHTX));
    p.cy = (uint8_t)(255 - axis8(SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_RIGHTY)));
    Sint16 lt = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
    Sint16 rt = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
    p.l = (uint8_t)(lt > 0 ? lt / 128 : 0);
    p.r = (uint8_t)(rt > 0 ? rt / 128 : 0);
    if (p.l > 200) p.buttons |= PAD_L;
    if (p.r > 200) p.buttons |= PAD_R;
    hw_set_pad(0, &p);
}

/* ---- controles de Wii (Skyward Sword y similares) ------------------------------
 * Stick izq. = Nunchuk; stick der. = espada (pose del Wiimote, moverlo rápido
 * es un tajo); A = A; B = B; X = escudo (sacudir Nunchuk); Y = sacudir
 * Wiimote (giro); L1 = Z; R1 = C; L2 mantenido = el stick der. mueve el
 * puntero; R2 = 1; L3 = 2; R3 = HOME; Select = -, Start = +;
 * Select+Start 1 s = salir. */
static float axisf(Sint16 v) { float f = (float)v / 32767.f; return f > 1.f ? 1.f : f < -1.f ? -1.f : (f > -0.12f && f < 0.12f ? 0.f : f); }
static void poll_wii(void) {
    if (!pad) return;
    PnWiiInput w = {0};
#define B(btn) SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_##btn)
    if (B(B)) w.buttons |= WB_A;
    if (B(A)) w.buttons |= WB_B;
    if (B(LEFTSHOULDER)) w.buttons |= WB_Z;
    if (B(RIGHTSHOULDER)) w.buttons |= WB_C;
    if (B(LEFTSTICK)) w.buttons |= WB_2;
    if (B(RIGHTSTICK)) w.buttons |= WB_HOME;
    if (B(DPAD_UP)) w.buttons |= WB_UP;
    if (B(DPAD_DOWN)) w.buttons |= WB_DOWN;
    if (B(DPAD_LEFT)) w.buttons |= WB_LEFT;
    if (B(DPAD_RIGHT)) w.buttons |= WB_RIGHT;
    int back = B(BACK), start = B(START);
    w.shake_nunchuk = B(Y);
    w.shake_remote = B(X);
#undef B
    if (back && start) {
        if (!quit_hold_ns) quit_hold_ns = now_ns();
        else if (now_ns() - quit_hold_ns > 1000000000ull) QUIT_SET();
    } else {
        quit_hold_ns = 0;
        if (back) w.buttons |= WB_MINUS;
        if (start) w.buttons |= WB_PLUS;
    }
    w.lx = axisf(SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX));
    w.ly = -axisf(SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY));
    w.rx = axisf(SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_RIGHTX));
    w.ry = -axisf(SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_RIGHTY));
    if (SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16000) w.pointer_mode = 1;
    if (SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16000) w.buttons |= WB_1;
    {
        /* los primeros botones pulsados: nombre SDL y lo que recibe el juego,
         * para comprobar la asignación de la consola */
        static unsigned prev_mask, logged;
        unsigned mask = 0;
        for (int i = 0; i < SDL_CONTROLLER_BUTTON_MAX && i < 32; i++)
            if (SDL_GameControllerGetButton(pad, (SDL_GameControllerButton)i)) mask |= 1u << i;
        unsigned down = mask & ~prev_mask;
        prev_mask = mask;
        for (int i = 0; i < 32 && down && logged < 40u; i++)
            if (down & (1u << i)) {
                logged++;
                const char* nm = SDL_GameControllerGetStringForButton((SDL_GameControllerButton)i);
                char names[96] = "";
                static const struct { unsigned bit; const char* n; } wb[] = {
                    {WB_A, " A"}, {WB_B, " B"}, {WB_1, " 1"}, {WB_2, " 2"}, {WB_PLUS, " +"}, {WB_MINUS, " -"},
                    {WB_HOME, " HOME"}, {WB_Z, " Z"}, {WB_C, " C"}, {WB_UP, " arriba"}, {WB_DOWN, " abajo"},
                    {WB_LEFT, " izq"}, {WB_RIGHT, " der"}};
                for (unsigned k = 0; k < sizeof wb / sizeof wb[0]; k++)
                    if (w.buttons & wb[k].bit) strncat(names, wb[k].n, sizeof names - strlen(names) - 1);
                fprintf(stderr, "entrada: botón SDL %s -> Wii%s%s%s\n", nm ? nm : "?", names[0] ? names : " (nada)",
                        w.shake_remote ? " +sacudir mando" : "", w.shake_nunchuk ? " +sacudir nunchuk" : "");
            }
    }
    hle_set_wii_input(&w);
}

static float envf(const char* name, float def) { const char* v = getenv(name); return v ? (float)atof(v) : def; }

/* ---- hilo del CPU ------------------------------------------------------------------ */
static CPUState cpu;
static PnGame game;
static int cpu_thread(void* arg) {
    (void)arg;
    PnRunResult r = pn_run(&cpu, &game, &quit);
    if (r == PN_RUN_MISS) {
        if (cpu.exception) {
            fprintf(stderr, "el juego saltó al vector de excepción %04X desde %08X (ver la línea pn_run de arriba)\n",
                    (unsigned)cpu.pc, (unsigned)cpu.srr0);
            exit_status = 6;
        } else if (!cpu.pc) {
            fprintf(stderr, "salto o retorno a dirección cero (LR %08X)\n", (unsigned)cpu.lr);
            exit_status = 3;
        } else {
            fprintf(stderr, "el juego llegó a código sin recompilar en %08X; ver misses.txt\n", (unsigned)cpu.pc);
            exit_status = 3;
        }
    }
    QUIT_SET();
    SDL_CondSignal(ring_cond);
    return 0;
}

/* Quién llamó: la cadena de marcos de la pila (EABI: [r1] = marco anterior,
 * [marco+4] = LR guardado). pc/r1 se leen desde otro hilo: es una pista. */
static void print_stack(void) {
    char trace[256];
    int at = snprintf(trace, sizeof trace, "pila: lr %08X", (unsigned)*(volatile u32*)&cpu.lr);
    u32 sp = *(volatile u32*)&cpu.gpr[1];
    for (int i = 0; i < 12 && at < (int)sizeof trace - 12; i++) {
        if ((sp & 0xF0000003u) != 0x80000000u || (sp & 0x0FFFFFFFu) >= 0x01800000u) break;
        const u8* f = pn_host(sp);
        u32 next = ((u32)f[0] << 24) | ((u32)f[1] << 16) | ((u32)f[2] << 8) | f[3];
        if (next <= sp || (next & 0xF0000003u) != 0x80000000u || (next & 0x0FFFFFFFu) >= 0x01800000u) break;
        const u8* l = pn_host(next + 4);
        u32 lr = ((u32)l[0] << 24) | ((u32)l[1] << 16) | ((u32)l[2] << 8) | l[3];
        at += snprintf(trace + at, sizeof trace - (size_t)at, " <- %08X", (unsigned)lr);
        sp = next;
    }
    fprintf(stderr, "%s\n", trace);
}

/* Hilos del SO del juego (cola de hilos activos en 0x800000DC; OSThread:
 * contexto con r1 en +4, LR en +0x84, SRR0 en +0x198; estado en +0x2C8,
 * prioridad en +0x2D0, siguiente activo en +0x2FC). Cuando todo duerme,
 * dice a qué espera cada uno. Estados: 1 listo, 2 corriendo, 4 esperando. */
static u32 g32(u32 a) {
    const u8* p = pn_host(a);
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}
static int guest_ram(u32 a) { return (a & 0xF0000003u) == 0x80000000u && (a & 0x0FFFFFFFu) < 0x01800000u; }
static void print_threads(void) {
    u32 t = g32(0x800000DCu), cur = g32(0x800000E4u);
    for (int n = 0; n < 16 && guest_ram(t); n++) {
        const u8* st = pn_host(t + 0x2C8u);
        unsigned state = (unsigned)((st[0] << 8) | st[1]);
        char line[300];
        int at = snprintf(line, sizeof line, "hilo %08X%s estado %u prio %d pc %08X lr %08X", (unsigned)t,
                          t == cur ? " (actual)" : "", state, (int)g32(t + 0x2D0u), (unsigned)g32(t + 0x198u),
                          (unsigned)g32(t + 0x84u));
        u32 sp = g32(t + 4u);
        for (int i = 0; i < 8 && guest_ram(sp) && at < (int)sizeof line - 12; i++) {
            u32 next = g32(sp);
            if (next <= sp || !guest_ram(next)) break;
            at += snprintf(line + at, sizeof line - (size_t)at, " <- %08X", (unsigned)g32(next + 4u));
            sp = next;
        }
        fprintf(stderr, "%s\n", line);
        t = g32(t + 0x2FCu);
    }
}

/* Latido en log.txt (cada 5 s; pasados 2 min, cada 30 s). Si el juego se
 * queda en negro o lo cierra la tecla de salida, dice dónde estaba el CPU y
 * si avanzaba. pc/lr se leen desde otro hilo: solo como pista. */
static void heartbeat(void) {
    static uint64_t t0, next;
    static unsigned long long last_disp;
    uint64_t t = now_ns();
    if (!t0) { t0 = t; next = t + 5000000000ull; return; }
    if (t < next) return;
    unsigned secs = (unsigned)((t - t0) / 1000000000ull);
    next = t + (secs < 120 ? 5000000000ull : 30000000000ull);
    unsigned long long d = *(volatile u64*)&pn_run_stats.dispatches;
    fprintf(stderr, "[%us] cpu pc %08X lr %08X | despachos %llu (+%llu) sin código %llu | VI %u | FIFO %llu KiB"
                    " | cuadros %u | copias EFB %u | esperas %llu\n",
            secs, (unsigned)*(volatile u32*)&cpu.pc, (unsigned)*(volatile u32*)&cpu.lr, d, d - last_disp,
            (unsigned long long)*(volatile u64*)&pn_run_stats.misses,
            atomic_load_explicit(&vi_count, memory_order_relaxed), (unsigned long long)(fifo_bytes >> 10),
            pn_gpu_stats.frames, pn_gpu_stats.efb_copies, (unsigned long long)pn_idle_skips);
    last_disp = d;
    {
        static unsigned long long prev_ops, prev_loops, prev_lines;
        unsigned long long ops = pn_cacheop_stats.dcbst + pn_cacheop_stats.dcbf + pn_cacheop_stats.dcbi + pn_cacheop_stats.icbi;
        unsigned long long lp = pn_cacheloop_stats.loops, ln = pn_cacheloop_stats.lines;
        fprintf(stderr, "  caché: salidas por dcbf/dcbi/dcbst/icbi %llu | bucles hechos de una vez %llu (%llu líneas saltadas)\n",
                ops - prev_ops, lp - prev_loops, ln - prev_lines);
        prev_ops = ops; prev_loops = lp; prev_lines = ln;
    }
    {
        static PnHleNativeStats prev;
        PnHleNativeStats n = pn_hle_native_stats;
        char top[256];
        unsigned shown = hle_hook_report(top, sizeof top);
        fprintf(stderr, "  nativas: matemáticas %llu | memoria %llu KiB | reverberación saltada %llu | a la del juego %llu%s%s\n",
                (unsigned long long)(n.math_calls - prev.math_calls), (unsigned long long)((n.mem_bytes - prev.mem_bytes) >> 10),
                (unsigned long long)(n.axfx_skipped - prev.axfx_skipped), (unsigned long long)(n.fallbacks - prev.fallbacks),
                shown ? " | más llamados: " : "", shown ? top : "");
        prev = n;
    }
    {
        /* qué dibuja la GPU en este intervalo (diferencias con el latido anterior) */
        static PnGpuStats prev;
        PnGpuStats now_s = pn_gpu_stats;
        fprintf(stderr, "  render: dibujos %u lotes %u | programas %u nuevos %u fallidos %u sin programa %u"
                        " | texturas subidas %u (%zu KiB en GPU) | copias %u\n",
                now_s.draws - prev.draws, now_s.batches - prev.batches, now_s.programs_compiled - prev.programs_compiled,
                now_s.programs_loaded - prev.programs_loaded, now_s.program_failures - prev.program_failures,
                now_s.draws_without_program - prev.draws_without_program, now_s.texture_uploads - prev.texture_uploads,
                now_s.texture_bytes >> 10, now_s.efb_copies - prev.efb_copies);
        unsigned frames_iv = now_s.frames - prev.frames, draws_iv = now_s.draws - prev.draws;
        prev = now_s;
        static unsigned long long r0, b0;
        unsigned long long r = disc_reads, b = disc_bytes;
        fprintf(stderr, "  disco: lecturas %llu (+%llu) | %llu KiB (+%llu)\n", r, r - r0, b >> 10, (b - b0) >> 10);
        if (wii_mode) {
            char ipc_line[256];
            ios_debug_line(ipc_line, sizeof ipc_line);
            uint32_t m, c, sr; uint64_t fin, blocked;
            hw_debug(&m, &c, &sr, &fin, &blocked);
            fprintf(stderr, "  %s | saltos impedidos %llu\n", ipc_line, (unsigned long long)blocked);
            /* audio: lo que mezcla el AX en HLE y lo que llega a SDL */
            static AxStats ap;
            static unsigned long long in0, drop0;
            AxStats an = *(volatile const AxStats*)ax_stats();
            unsigned q = audio ? SDL_GetQueuedAudioSize(audio) : 0;
            fprintf(stderr, "  audio: listas AX %llu | voces %llu (ms %llu) | muestras %llu | terminadas %llu"
                            " | pico %d | salidas %llu | malas %llu | sin act. %llu | no cuadran %llu | cadena rota %llu | a SDL %llu cuadros (descartados %llu) | cola %u ms\n",
                    (unsigned long long)(an.lists - ap.lists), (unsigned long long)(an.voices - ap.voices),
                    (unsigned long long)(an.voice_ms - ap.voice_ms), (unsigned long long)(an.samples - ap.samples),
                    (unsigned long long)(an.ended - ap.ended), (int)an.peak, (unsigned long long)(an.outputs - ap.outputs),
                    (unsigned long long)(an.bad_addr + an.unknown - ap.bad_addr - ap.unknown),
                    (unsigned long long)(an.shifted - ap.shifted), (unsigned long long)(an.implausible - ap.implausible),
                    (unsigned long long)(an.bad_chain - ap.bad_chain),
                    audio_frames_in - in0, audio_frames_dropped - drop0, audio_freq ? q / 4u * 1000u / (unsigned)audio_freq : 0u);
            ((AxStats*)ax_stats())->peak = 0;
            /* vídeo THP: el decodificador deja cada cuadro en la caché bloqueada y lo
             * copia a la RAM por DMA; las texturas I8 grandes son sus planos Y/U/V */
            static unsigned long long lin0;
            char tx[900];
            gx_debug_textures(tx, sizeof tx);
            unsigned long long out_n = pn_lc_dma_out_n, lin = pn_lc_dma_in;
            if (out_n || lin != lin0 || tx[0]) {
                /* los 4 MiB de destino con más copias */
                char mbs[160];
                int at = 0;
                for (int k = 0; k < 4; k++) {
                    unsigned best = 0, bi = 0;
                    for (unsigned i = 0; i < 0x140u; i++) if (pn_lc_dma_mb[i] > best) { best = pn_lc_dma_mb[i]; bi = i; }
                    if (!best) break;
                    at += snprintf(mbs + at, sizeof mbs - (size_t)at, " %03X:%u", bi, best);
                    pn_lc_dma_mb[bi] = 0;
                }
                mbs[at] = 0;
                memset(pn_lc_dma_mb, 0, sizeof pn_lc_dma_mb);
                fprintf(stderr, "  vídeo: DMA caché->RAM %llu [%08X-%08X] (origen a cero %llu; por MiB:%s) RAM->caché %llu"
                                " | I8 grandes:%s\n", out_n, (unsigned)pn_lc_dma_lo, (unsigned)pn_lc_dma_hi,
                        pn_lc_dma_zero, mbs, lin - lin0, tx[0] ? tx : " ninguna");
            }
            pn_lc_dma_out_n = 0; pn_lc_dma_lo = pn_lc_dma_hi = 0; pn_lc_dma_zero = 0;
            lin0 = lin;
            ap = an;
            in0 = audio_frames_in; drop0 = audio_frames_dropped;
        }
        r0 = r; b0 = b;
        /* casi nada que dibujar (pantalla negra, carga): a qué espera cada hilo */
        if (frames_iv && draws_iv < frames_iv * 4u) {
            static unsigned dumps;
            if (dumps < 12u) { dumps++; print_threads(); }
        }
    }
    {
        static uint64_t t_last;
        uint64_t span = t_last ? t - t_last : 5000000000ull;
        t_last = t;
        char top[400];
        int at = 0;
        for (int k = 0; k < 8; k++) {
            unsigned best = 0, bi = 0;
            for (unsigned i = 0; i < PROF_SLOTS; i++)
                if (prof_pc[i].n > best) { best = prof_pc[i].n; bi = i; }
            if (!best) break;
            at += snprintf(top + at, sizeof top - (size_t)at, " %08X:%u%%", (unsigned)prof_pc[bi].pc,
                           prof_samples ? best * 100u / prof_samples : 0u);
            prof_pc[bi].n = 0;
        }
        top[at] = 0;
        uint64_t tf, tb, tc, tp;
        unsigned nb;
        gx_debug_times(&tf, &tb, &tc, &tp, &nb);
        uint64_t trest = prof_gpu_ns > tf + tb + tc + tp ? prof_gpu_ns - tf - tb - tc - tp : 0;
        fprintf(stderr, "  perfil: cpu dormida %llu%% | gpu %llu%% (intercambio %llu%%) | pc:%s\n",
                (unsigned long long)(prof_sleep_ns * 100 / span), (unsigned long long)(prof_gpu_ns * 100 / span),
                (unsigned long long)(prof_swap_ns * 100 / span), top);
        fprintf(stderr, "  gpu en %%: leer FIFO y vértices %llu | estado %llu (%u cambios) | lotes GL %llu | copias EFB %llu"
                        " | a pantalla %llu | esperas del búfer %llu\n",
                (unsigned long long)(trest * 100 / span), (unsigned long long)(tb * 100 / span), nb,
                (unsigned long long)(tf * 100 / span), (unsigned long long)(tc * 100 / span),
                (unsigned long long)(tp * 100 / span), (unsigned long long)gx_debug_ring_waits());
        {
            static uint64_t prev_vns, prev_vcalls;
            uint64_t vns = gx_vtx_sampled_ns, vcalls = gx_vtx_sampled_calls;
            uint64_t vest = (vns - prev_vns) * 16u;
            prev_vns = vns; prev_vcalls = vcalls;
            uint64_t td, tu;
            unsigned uup, usame;
            gx_debug_times2(&td, &tu, &uup, &usame);
            static uint64_t prev_fast, prev_slow;
            uint64_t vf = gx_vtx_fast_calls - prev_fast, vs = gx_vtx_slow_calls - prev_slow;
            prev_fast = gx_vtx_fast_calls; prev_slow = gx_vtx_slow_calls;
            fprintf(stderr, "  gpu detalle en %%: leer vértices ~%llu (por columnas %llu%% de los dibujos) | uniformes %llu (subidos %u, iguales %u) | solo glDraw %llu\n",
                    (unsigned long long)(vest * 100 / span), (unsigned long long)(vf + vs ? vf * 100 / (vf + vs) : 0),
                    (unsigned long long)(tu * 100 / span), uup, usame, (unsigned long long)(td * 100 / span));
        }
        {
            static PnGpuStats pg;
            PnGpuStats g = pn_gpu_stats;
            fprintf(stderr, "  efb: reinterpretaciones %u | copias con formato %u (de profundidad %u) | lotes con operación lógica %u (copias del EFB para leer el destino %u)\n",
                    g.efb_reinterprets - pg.efb_reinterprets, g.efb_copy_converted - pg.efb_copy_converted,
                    g.efb_depth_copies - pg.efb_depth_copies, g.logic_draws - pg.logic_draws,
                    g.logic_scratch_copies - pg.logic_scratch_copies);
            pg = g;
        }
        prof_sleep_ns = prof_gpu_ns = prof_swap_ns = 0;
        memset(prof_pc, 0, sizeof prof_pc);
        prof_samples = 0;
    }
    if (!pn_gpu_stats.frames) {
        /* sin cuadros: el lado de la GPU y las interrupciones del PE (GXDrawDone
         * espera BP 0x45 -> PE finish -> interrupción del PI) */
        size_t pend, need;
        unsigned cmd;
        uint32_t mask, cause, pesr;
        uint64_t fin, blocked;
        gx_fifo_state(&pend, &cmd, &need);
        hw_debug(&mask, &cause, &pesr, &fin, &blocked);
        fprintf(stderr, "  gpu: esperando %zu bytes (cmd %02X, pide %zu) | BP45 %llu | PE finish %llu | PE_SR %04X"
                        " | PI máscara %08X causa %08X | saltos impedidos %llu | listas %llu bytes\n",
                pend, cmd, need, (unsigned long long)gx_draw_done_seen, (unsigned long long)fin, (unsigned)pesr,
                (unsigned)mask, (unsigned)cause, (unsigned long long)blocked,
                (unsigned long long)hw_fifo_dl_bytes());
    }
    /* sin ningún cuadro todavía: a los 15 y 45 s, dónde gira el juego aunque
     * el pc cambie (un bucle que espera algo del hardware) */
    if (!pn_gpu_stats.frames && (secs == 15u || secs == 45u)) {
        fprintf(stderr, "sin cuadros a los %us: pc %08X | ", secs, (unsigned)*(volatile u32*)&cpu.pc);
        print_stack();
        print_threads();
    }
    /* OSFatal del SDK: copia su mensaje al principio de la arena (0x81400000),
     * dibuja en el XFB con la fuente de la IPL y termina en PPCHalt. Aquí no se
     * ve (sin copias del EFB no hay cuadro), así que va al log: es la razón
     * por la que el juego se rindió. Una vez, si el CPU está quieto en el
     * mismo pc y no hubo ningún cuadro. */
    static u32 last_pc, still;
    static int reported;
    u32 pc = *(volatile u32*)&cpu.pc;
    still = pc == last_pc ? still + 1u : 0u;
    last_pc = pc;
    if (!reported && still >= 2u && !pn_gpu_stats.frames) {
        reported = 1;
        const u8* m = pn_host(0x81400000u);
        char text[512];
        unsigned n = 0, printable = 0;
        while (n < sizeof text - 1 && m[n]) {
            unsigned char ch = m[n];
            if (ch >= 0x20 || ch == '\n' || ch == '\t') printable++;
            text[n] = ch == '\n' ? ' ' : (char)ch;
            n++;
        }
        text[n] = 0;
        if (n >= 8 && printable == n)
            fprintf(stderr, "el juego se detuvo con un mensaje (OSFatal): \"%s\"\n", text);
        else
            fprintf(stderr, "el juego está detenido en %08X sin cuadros (sin mensaje de OSFatal legible)\n", pc);
        print_stack();
    }
}

static void present(void) {
    uint64_t t_swap = now_ns();
    SDL_GL_SwapWindow(window);
    prof_swap_ns += now_ns() - t_swap;
    if (show_fps) {
        static uint64_t t0; static unsigned frames;
        frames++;
        uint64_t t = now_ns();
        if (!t0) t0 = t;
        if (t - t0 >= 1000000000ull) {
            fprintf(stderr, "fps %u | dibujos %u lotes %u | shaders %u | texturas %zu KiB | despachos %llu\n", frames,
                    pn_gpu_stats.draws, pn_gpu_stats.batches, pn_gpu_stats.programs_compiled,
                    pn_gpu_stats.texture_bytes >> 10, (unsigned long long)pn_run_stats.dispatches);
            frames = 0; t0 = t;
            pn_gpu_stats.draws = pn_gpu_stats.batches = 0;
        }
    }
}

int main(int argc, char** argv) {
    const char* game_path = NULL;
    const char* data = getenv("PN_DATA");
    float scale = 1.0f;
    int wii = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--scale") && i + 1 < argc) scale = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--wii")) wii = wii_mode = 1;
        else if (!strcmp(argv[i], "--fps")) show_fps = 1;
        else if (!strcmp(argv[i], "--data") && i + 1 < argc) data = argv[++i];
        else game_path = argv[i];
    }
    if (!game_path) {
        fprintf(stderr, "uso: %s <carpeta del juego | juego.iso> [--scale 0.5] [--wii] [--fps] [--data dir]\n", argv[0]);
        return 1;
    }
    if (getenv("PN_SCALE")) scale = (float)atof(getenv("PN_SCALE"));

    if (disc_open(game_path)) { fprintf(stderr, "no se pudo abrir %s\n", game_path); return 1; }
    if (pn_mem_init(wii ? PN_CONSOLE_WII : PN_CONSOLE_GAMECUBE)) return 1;
    pn_cpu_attach(&cpu);
    PnBootInfo info;
    if (boot_game(&cpu, wii, &info)) { fprintf(stderr, "no se pudo arrancar el DOL\n"); return 1; }
    game.find = pn_game_find;
    game.entry_point = info.entry;
    game.text = info.text;
    game.text_size = info.text_size;
    game.text_base = info.text_base;
    pn_run_set_text_sections(info.secs, info.nsecs); /* alias por sección */
    char path[1024];
    if (data) { snprintf(path, sizeof path, "%s/misses.txt", data); pn_run_set_miss_log(path); }
    if (wii) {
        /* IOS (disco, NAND, SYSCONF), ganchos del SDK y RELs en dirección fija */
        snprintf(path, sizeof path, "%s/nand", data ? data : ".");
        ios_init(path, disc_game_id(), (int)envf("PN_LANG", 4)); /* 4 = español */
        snprintf(path, sizeof path, "%s/hooks.conf", data ? data : ".");
        if (hle_load_hooks(path) < 0) fprintf(stderr, "aviso: sin hooks.conf: no habrá RELs ni mando de Wii\n");
        snprintf(path, sizeof path, "%s/rels.bin", data ? data : ".");
        int nr = hle_load_rels(path);
        if (nr == HLE_RELS_MISSING) fprintf(stderr, "aviso: sin rels.bin (el juego no carga módulos)\n");
        else if (nr == HLE_RELS_BAD || nr == HLE_RELS_NOMAP) {
            /* antes avisaba y seguía: el juego caía después en un REL a medias */
            fprintf(stderr, nr == HLE_RELS_BAD ? "error: %s dañado o de otra versión del kit: recompila con el kit\n"
                                               : "error: no hay sitio en memoria para los RELs de %s\n", path);
            disc_close();
            return 5;
        }
        PnMplsTuning t = {envf("PN_MPLS_YAW", 0.9f), envf("PN_MPLS_PITCH", 0.7f), envf("PN_MPLS_FOLLOW", 0.45f),
                          envf("PN_MPLS_SCALE", 9.55f), {0, 1, 2}, {envf("PN_MPLS_SX", 1), envf("PN_MPLS_SY", 1), envf("PN_MPLS_SZ", 1)}};
        hle_set_mpls_tuning(&t);
    }

    /* ---- SDL: KMS/DRM en Knulli, GLES 3.0 ---- */
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_AUDIO) != 0) {
        fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return 1;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0); /* la pantalla no necesita profundidad: el EFB sí */
    SDL_DisplayMode dm;
    int w = 640, h = 480;
    if (SDL_GetCurrentDisplayMode(0, &dm) == 0) { w = dm.w; h = dm.h; }
    window = SDL_CreateWindow("Pocket Native GC/Wii", 0, 0, w, h, SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN);
    if (!window || !SDL_GL_CreateContext(window)) { fprintf(stderr, "GLES 3: %s\n", SDL_GetError()); return 1; }
    SDL_GL_SetSwapInterval(1);
    SDL_ShowCursor(SDL_DISABLE);
    for (int i = 0; i < SDL_NumJoysticks(); i++)
        if (SDL_IsGameController(i) && (pad = SDL_GameControllerOpen(i))) break;
    SDL_AudioSpec want = {.freq = 32000, .format = AUDIO_S16LSB, .channels = 2, .samples = 1024}, got;
    audio = SDL_OpenAudioDevice(NULL, 0, &want, &got, 0);
    if (audio) { audio_freq = got.freq; SDL_PauseAudioDevice(audio, 0); }

    PnGlesConfig gc = {.screen_w = w, .screen_h = h, .efb_scale = scale, .texture_cache_mb = 96, .present = present};
    if (data) { snprintf(path, sizeof path, "%s/shaders", data); gc.shader_cache_dir = strdup(path); }
    if (data) gc.capture_dir = strdup(data);
    gc.get_proc = SDL_GL_GetProcAddress;
#ifdef PN_PGO_GENERATE
    fprintf(stderr, "pgo: binario con contadores (más lento). El perfil se escribe al salir con Select + Start, en %s/perfil\n",
            data ? data : ".");
#endif
    if (data) {
        /* rastreo.txt: tramos "INICIO FIN" en hexadecimal, uno por línea */
        snprintf(path, sizeof path, "%s/rastreo.txt", data);
        FILE* tf = fopen(path, "r");
        int trace_after_nand = 0;
        if (tf) {
            char ln[128];
            while (fgets(ln, sizeof ln, tf)) {
                unsigned a0, b0;
                if (!strncmp(ln, "tras-nand", 9)) {
                    /* empezar en la primera escritura en la NAND */
                    trace_after_nand = 1;
                    continue;
                }
                if (sscanf(ln, "%x %x", &a0, &b0) == 2) {
                    pn_trace_add_range(a0, b0);
                    fprintf(stderr, "rastreo: tramo %08X-%08X\n", a0, b0);
                }
            }
            fclose(tf);
            if (trace_after_nand) {
                pn_trace_wait_arm();
                pn_trace_set_max(1500);
                ios_on_nand_write = pn_trace_arm;
                fprintf(stderr, "rastreo: espera a la primera escritura en la NAND\n");
            }
        }
    }
    if (gx_gles_init(&gc)) return 1;
    gles = gx_gles_backend();
    bridge = *gles;
    bridge.sync_point = sync_point;
    gx_init(&bridge);
    int pre = gx_gles_precache(NULL);
    if (pre) fprintf(stderr, "shaders precargados: %d\n", pre);

    ring = malloc(RING);
    ring_lock = SDL_CreateMutex();
    ring_cond = SDL_CreateCond();
    pn_gp_set_sink(gp_sink);
    hw_set_audio_sink(audio_sink);
    PnHwConfig hc = {.wii = wii, .pal = disc_game_id()[3] == 'P', .vi_frame = vi_frame};
    hw_init(&hc, &cpu);
    if (hc.pal) frame_ns = 1e9 / 50.0;

    SDL_Thread* t = SDL_CreateThread(cpu_thread, "pn-cpu", NULL);
    /* ---- bucle de la GPU ---- */
    while (!QUIT_GET()) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) if (e.type == SDL_QUIT) QUIT_SET();
        if (wii_mode) poll_wii(); else poll_pad();
        heartbeat();
        prof_sample(*(volatile u32*)&cpu.pc);
        size_t r = atomic_load_explicit(&ring_r, memory_order_relaxed);
        size_t wpos = atomic_load_explicit(&ring_w, memory_order_acquire);
        if (r == wpos) {
            SDL_LockMutex(ring_lock);
            SDL_CondWaitTimeout(ring_cond, ring_lock, 4);
            SDL_UnlockMutex(ring_lock);
            continue;
        }
        size_t at = r % RING, n = wpos - r;
        if (n > RING - at) n = RING - at; /* hasta el final del anillo; el resto en la vuelta */
        if (n > 256u << 10) n = 256u << 10; /* trozos de 256 KiB: los eventos no esperan */
        uint64_t t_gpu = now_ns();
        gx_fifo_feed(ring + at, n);
        prof_gpu_ns += now_ns() - t_gpu;
        fifo_bytes += n;
        atomic_store_explicit(&ring_r, r + n, memory_order_release);
        SDL_CondSignal(ring_cond);
    }
    SDL_CondSignal(ring_cond);
    SDL_WaitThread(t, NULL);
    gx_gles_shutdown();
    disc_close();
    SDL_Quit();
    if (audio_frames_dropped)
        fprintf(stderr, "audio: %llu de %llu cuadros descartados por cola llena\n",
                (unsigned long long)audio_frames_dropped, (unsigned long long)audio_frames_in);
    fprintf(stderr, "caché bloqueada: %llu DMA\n", pn_lc_dma_count);
    fprintf(stderr, "caché: dcbst %llu, dcbf %llu, dcbi %llu, icbi %llu\n", (unsigned long long)pn_cacheop_stats.dcbst,
            (unsigned long long)pn_cacheop_stats.dcbf, (unsigned long long)pn_cacheop_stats.dcbi,
            (unsigned long long)pn_cacheop_stats.icbi);
    fprintf(stderr, "dsp: %llu listas de audio AX (%llu mezcladas, %llu muestras de voces)\n",
            (unsigned long long)hw_dsp_lists(), (unsigned long long)ax_stats()->lists,
            (unsigned long long)ax_stats()->samples);
    fprintf(stderr, "gather pipe: sync %llu, mmio %llu, latencia %llu, entregas %llu\n",
            (unsigned long long)pn_gp_stats.sync, (unsigned long long)pn_gp_stats.mmio,
            (unsigned long long)pn_gp_stats.latency, (unsigned long long)pn_gp_stats.flushes);
    return exit_status;
}
