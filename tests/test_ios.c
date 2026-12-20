/* IOS HLE: IPC con acuse y respuesta, /dev/di, NAND por /dev/fs, /dev/es,
 * SYSCONF. Pocket Native GC/Wii — GPL-3.0-or-later. */
#define _GNU_SOURCE
#include "ios.h"
#include "hw.h"
#include "pn_cpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FALLA %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint32_t R(uint32_t a) { const uint8_t* p = pn_host(a); return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static void W(uint32_t a, uint32_t v) { uint8_t* p = pn_host(a); p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static uint32_t raised;
void hw_raise(uint32_t c) { raised |= c; }
void hw_lower(uint32_t c) { raised &= ~c; }

/* disco falso: bytes = índice & 0xFF */
int disc_read(uint64_t off, void* dst, uint32_t size) { for (uint32_t i = 0; i < size; i++) ((uint8_t*)dst)[i] = (uint8_t)(off + i); return 0; }
uint32_t disc_tmd(void* dst, uint32_t max) { (void)dst; (void)max; return 0; } /* sin TMD en la prueba */

/* manda una petición y espera respuesta como lo haría el SO */
#define REQ 0x10100000u
static int32_t ipc(void) {
    ios_hw_write(0x34, 0x40000000u, 4);  /* máscara de IPC */
    ios_hw_write(0x00, REQ, 4);
    ios_hw_write(0x04, 0x31, 4);         /* X1 + IY1 + IY2 */
    CHECK(ios_hw_read(0x04, 4) & 2);     /* acuse Y2 */
    ios_hw_write(0x04, 0x32, 4);         /* reconocer Y2 */
    ios_hw_write(0x30, 0x40000000u, 4);
    ios_tick();
    CHECK(ios_hw_read(0x04, 4) & 4);     /* respuesta Y1 */
    CHECK(ios_hw_read(0x08, 4) == REQ);
    CHECK(raised & PI_INT_WII_IPC);
    ios_hw_write(0x04, 0x34 | 8, 4);     /* reconocer Y1 + X2 */
    ios_hw_write(0x30, 0x40000000u, 4);
    CHECK(R(REQ) == 8);
    return (int32_t)R(REQ + 4);
}
static void put_str(uint32_t a, const char* s) { memcpy(pn_host(a), s, strlen(s) + 1); }

static int ipc_open(const char* path) {
    put_str(0x10105300u, path);
    W(REQ, 1); W(REQ + 12, 0x10105300u); W(REQ + 16, 3);
    return ipc();
}
static int ipc_write(int fd, unsigned n) {
    put_str(0x10106100u, "PROGRESO");
    W(REQ, 4); W(REQ + 8, fd); W(REQ + 12, 0x10106100u); W(REQ + 16, n);
    return ipc();
}
static int ipc_close(int fd) {
    W(REQ, 2); W(REQ + 8, fd);
    return ipc();
}
static void test_recovery(void) {
    const char* mark = "/tmp/pn_nand/tmp/save.tmp.pnbad";
    const char* tmp = "/tmp/pn_nand/tmp/save.tmp";
    const char* dst = "/tmp/pn_nand/tmp/save.dat";
    struct rlimit old, lim;
    CHECK(!getrlimit(RLIMIT_FSIZE, &old));
    lim = old;
    lim.rlim_cur = 2;
    signal(SIGXFSZ, SIG_IGN);
    for (int i = 0; i < 4; i++) {
        FILE* f = fopen(dst, "wb");
        CHECK(f != NULL);
        if (!f) return;
        fputs("ANTERIOR", f); fclose(f);
        f = fopen(tmp, "wb");
        CHECK(f != NULL);
        if (!f) return;
        fclose(f);
        unlink(mark);
        ios_init("/tmp/pn_nand", "SOUP01", 4);
        int stale = i == 1 ? ipc_open("/tmp/save.tmp") : -1;
        int fd = ipc_open("/tmp/save.tmp");
        CHECK(fd >= 0);
        if (i == 2) CHECK(mkdir(mark, 0755) == 0); /* no se puede reservar la marca */
        CHECK(!setrlimit(RLIMIT_FSIZE, &lim));
        CHECK(ipc_write(fd, 8) == -108);
        if (i != 0) CHECK(!setrlimit(RLIMIT_FSIZE, &old));
        CHECK(ipc_close(fd) == -108);
        CHECK(!setrlimit(RLIMIT_FSIZE, &old));
        if (i == 1) { /* otro descriptor ya abierto al fallar */
            CHECK(stale >= 0 && ipc_write(stale, 1) == -108);
            CHECK(ipc_close(stale) == -108);
        } else if (i == 2) {
            struct stat st;
            CHECK(!stat(tmp, &st) && st.st_size == 0);
        } else {
            if (i == 3) { /* dos números válidos pero sin terminador */
                f = fopen(mark, "w");
                CHECK(f != NULL);
                if (f) { fputs("0 2", f); fclose(f); }
            }
            ios_init("/tmp/pn_nand", "SOUP01", 4);
            fd = ipc_open("/tmp/save.tmp");
            CHECK(fd >= 0 && ipc_write(fd, 2) == 2 && ipc_close(fd) == 0);
        }
        int fs = ipc_open("/dev/fs");
        put_str(0x10104100u, "/tmp/save.tmp");
        put_str(0x10104140u, "/tmp/save.dat");
        W(REQ, 6); W(REQ + 8, fs); W(REQ + 12, 8); W(REQ + 16, 0x10104100u); W(REQ + 20, 128);
        CHECK(ipc() == -108);
        f = fopen(dst, "rb");
        char data[9] = {0};
        CHECK(f && fread(data, 1, 9, f) == 8 && !memcmp(data, "ANTERIOR", 8));
        if (f) fclose(f);
        if (i == 2) CHECK(rmdir(mark) == 0);
    }
}

int main(void) {
    if (system("rm -rf /tmp/pn_nand") != 0) return 2;
    if (pn_mem_init(PN_CONSOLE_WII)) return 2;
    ios_init("/tmp/pn_nand", "SOUP01", 4);

    /* Dos peticiones asíncronas seguidas: la segunda respuesta llega entre el
     * acuse de Y1 y el borrado de la bandera del manejador: no debe perderse.
     * Se entrega después del borrado, y la interrupción es de nivel. */
    {
        const uint32_t A = 0x10100100u, B = 0x10100200u;
        put_str(0x10105400u, "/dev/fs");
        uint32_t reqs[2] = {A, B};
        ios_hw_write(0x34, 0x40000000u, 4);
        for (int i = 0; i < 2; i++) {
            memset(pn_host(reqs[i]), 0, 0x40);
            W(reqs[i], 1); W(reqs[i] + 12, 0x10105400u); W(reqs[i] + 16, 0);
            ios_hw_write(0x00, reqs[i], 4);
            ios_hw_write(0x04, 0x31, 4);       /* X1 + IY1 + IY2 */
            ios_hw_write(0x04, 0x32, 4);       /* reconocer Y2 */
            ios_hw_write(0x30, 0x40000000u, 4);
        }
        ios_tick();
        CHECK(ios_hw_read(0x08, 4) == A && ios_irq_pending());
        ios_hw_write(0x04, 0x34 | 8, 4);       /* el manejador reconoce Y1 + X2 */
        ios_tick();                            /* bandera aún puesta: B espera (como Dolphin) */
        CHECK(ios_hw_read(0x08, 4) == A);
        ios_hw_write(0x30, 0x40000000u, 4);    /* el manejador borra la bandera */
        CHECK(!ios_irq_pending());
        ios_tick();                            /* ahora sí llega B, con su interrupción */
        CHECK(ios_hw_read(0x08, 4) == B);
        CHECK(ios_irq_pending());
        CHECK(raised & PI_INT_WII_IPC);
        /* nivel: si el PPC borra la bandera sin reconocer Y1, vuelve a encenderse */
        ios_hw_write(0x30, 0x40000000u, 4);
        CHECK(ios_irq_pending());
        ios_hw_write(0x04, 0x34 | 8, 4);
        ios_hw_write(0x30, 0x40000000u, 4);
        CHECK(!ios_irq_pending());
        for (int i = 0; i < 2; i++) { W(REQ, 2); W(REQ + 8, R(reqs[i] + 4)); ipc(); }
    }

    /* /dev/di: abrir y leer 16 bytes desde 0x1000 (desplazamiento en palabras) */
    put_str(0x10101000u, "/dev/di");
    memset(pn_host(REQ), 0, 0x40);
    W(REQ, 1); W(REQ + 0x0C, 0x10101000u); W(REQ + 0x10, 0);
    int32_t di = ipc();
    CHECK(di >= 0);
    W(0x10102000u, 0x71000000u); W(0x10102004u, 16); W(0x10102008u, 0x1000 >> 2);
    memset(pn_host(REQ), 0, 0x40);
    W(REQ, 6); W(REQ + 8, (uint32_t)di); W(REQ + 0x0C, 0x71); W(REQ + 0x10, 0x10102000u); W(REQ + 0x14, 0x20);
    W(REQ + 0x18, 0x10103000u); W(REQ + 0x1C, 16);
    CHECK(ipc() == 1);
    CHECK(*pn_host(0x10103000u) == 0x00 && *pn_host(0x10103005u) == 0x05);

    /* /dev/fs: crear archivo de partida, escribirlo, leerlo */
    put_str(0x10101100u, "/dev/fs");
    memset(pn_host(REQ), 0, 0x40);
    W(REQ, 1); W(REQ + 0x0C, 0x10101100u);
    int32_t fs = ipc();
    CHECK(fs >= 0);
    memset(pn_host(0x10104000u), 0, 0x4C);
    put_str(0x10104006u, "/title/00010000/534f5550/data/wiiking2.sav");
    memset(pn_host(REQ), 0, 0x40);
    W(REQ, 6); W(REQ + 8, (uint32_t)fs); W(REQ + 0x0C, 9); W(REQ + 0x10, 0x10104000u); W(REQ + 0x14, 0x4C);
    CHECK(ipc() == 0);
    memset(pn_host(REQ), 0, 0x40);
    W(REQ, 6); W(REQ + 8, (uint32_t)fs); W(REQ + 0x0C, 9); W(REQ + 0x10, 0x10104000u); W(REQ + 0x14, 0x4C);
    CHECK(ipc() == -105); /* ya existe */
    put_str(0x10105000u, "/title/00010000/534f5550/data/wiiking2.sav");
    memset(pn_host(REQ), 0, 0x40);
    W(REQ, 1); W(REQ + 0x0C, 0x10105000u); W(REQ + 0x10, 3);
    int32_t f = ipc();
    CHECK(f >= 0);
    put_str(0x10106000u, "Hylia");
    memset(pn_host(REQ), 0, 0x40);
    W(REQ, 4); W(REQ + 8, (uint32_t)f); W(REQ + 0x0C, 0x10106000u); W(REQ + 0x10, 6);
    CHECK(ipc() == 6);
    memset(pn_host(REQ), 0, 0x40);
    W(REQ, 5); W(REQ + 8, (uint32_t)f); W(REQ + 0x0C, 0); W(REQ + 0x10, 0);
    CHECK(ipc() == 0);
    memset(pn_host(0x10107000u), 0, 8);
    memset(pn_host(REQ), 0, 0x40);
    W(REQ, 3); W(REQ + 8, (uint32_t)f); W(REQ + 0x0C, 0x10107000u); W(REQ + 0x10, 6);
    CHECK(ipc() == 6 && strcmp((char*)pn_host(0x10107000u), "Hylia") == 0);
    /* GetFileStats tras escribir: el tamaño es el real, no el de la apertura */
    memset(pn_host(0x10107100u), 0xEE, 8);
    memset(pn_host(REQ), 0, 0x40);
    W(REQ, 6); W(REQ + 8, (uint32_t)f); W(REQ + 0x0C, 11); W(REQ + 0x18, 0x10107100u); W(REQ + 0x1C, 8);
    CHECK(ipc() == 0);
    CHECK(R(0x10107100u) == 6);
    memset(pn_host(REQ), 0, 0x40);
    W(REQ, 2); W(REQ + 8, (uint32_t)f);
    CHECK(ipc() == 0);

    /* Rename con origen ausente: error y el guardado anterior SIGUE ahí */
    memset(pn_host(0x10104100u), 0, 0x80);
    put_str(0x10104100u, "/tmp/wiiking2.tmp");
    put_str(0x10104140u, "/title/00010000/534f5550/data/wiiking2.sav");
    memset(pn_host(REQ), 0, 0x40);
    W(REQ, 6); W(REQ + 8, (uint32_t)fs); W(REQ + 0x0C, 8); W(REQ + 0x10, 0x10104100u); W(REQ + 0x14, 0x80);
    CHECK(ipc() == -106);
    {
        FILE* sv = fopen("/tmp/pn_nand/title/00010000/534f5550/data/wiiking2.sav", "rb");
        char b[8] = {0};
        CHECK(sv != NULL);
        if (sv) { CHECK(fread(b, 1, 6, sv) == 6); fclose(sv); }
        CHECK(strcmp(b, "Hylia") == 0);
    }
    /* Rename de un temporal real sobre un guardado existente: queda el nuevo completo */
    {
        if (system("mkdir -p /tmp/pn_nand/tmp && printf 'Skyloft' > /tmp/pn_nand/tmp/wiiking2.tmp") != 0) failures++;
        memset(pn_host(REQ), 0, 0x40);
        W(REQ, 6); W(REQ + 8, (uint32_t)fs); W(REQ + 0x0C, 8); W(REQ + 0x10, 0x10104100u); W(REQ + 0x14, 0x80);
        CHECK(ipc() == 0);
        FILE* sv = fopen("/tmp/pn_nand/title/00010000/534f5550/data/wiiking2.sav", "rb");
        char b[16] = {0};
        CHECK(sv != NULL);
        if (sv) { CHECK(fread(b, 1, sizeof b - 1, sv) == 7); fclose(sv); }
        CHECK(strcmp(b, "Skyloft") == 0);
        CHECK(access("/tmp/pn_nand/tmp/wiiking2.tmp", F_OK) != 0);
        CHECK(access("/tmp/pn_nand/title/00010000/534f5550/data/wiiking2.sav.pnbak", F_OK) != 0);
    }

    /* Temporal truncado (SD llena): Write y Close fallan, y el Rename posterior
     * NO puede publicarlo. Se fuerza con el límite de tamaño de archivo del
     * proceso (como la segunda auditoría), sin tocar una SD. */
    {
        if (system("printf '' > /tmp/pn_nand/tmp/wiiking2.tmp") != 0) failures++;
        memset(pn_host(0x10105200u), 0, 0x40);
        put_str(0x10105200u, "/tmp/wiiking2.tmp");
        memset(pn_host(REQ), 0, 0x40);
        W(REQ, 1); W(REQ + 0x0C, 0x10105200u); W(REQ + 0x10, 3);
        int32_t t = ipc();
        CHECK(t >= 0);
        struct rlimit old, lim;
        getrlimit(RLIMIT_FSIZE, &old);
        lim = old;
        lim.rlim_cur = 2;
        signal(SIGXFSZ, SIG_IGN);
        setrlimit(RLIMIT_FSIZE, &lim);
        put_str(0x10106100u, "Eldin!!");
        memset(pn_host(REQ), 0, 0x40);
        W(REQ, 4); W(REQ + 8, (uint32_t)t); W(REQ + 0x0C, 0x10106100u); W(REQ + 0x10, 8);
        CHECK(ipc() == -108);                 /* antes: 8 */
        memset(pn_host(REQ), 0, 0x40);
        W(REQ, 2); W(REQ + 8, (uint32_t)t);
        CHECK(ipc() == -108);                 /* antes: 0 */
        setrlimit(RLIMIT_FSIZE, &old);
        memset(pn_host(REQ), 0, 0x40);
        W(REQ, 6); W(REQ + 8, (uint32_t)fs); W(REQ + 0x0C, 8); W(REQ + 0x10, 0x10104100u); W(REQ + 0x14, 0x80);
        CHECK(ipc() == -108);                 /* antes: 0 y la partida quedaba en 2 bytes */
        FILE* sv = fopen("/tmp/pn_nand/title/00010000/534f5550/data/wiiking2.sav", "rb");
        char b[16] = {0};
        CHECK(sv != NULL);
        if (sv) { CHECK(fread(b, 1, sizeof b - 1, sv) == 7); fclose(sv); }
        CHECK(strcmp(b, "Skyloft") == 0);     /* la partida anterior, íntegra */
        /* reintento PARCIAL (solo el primer byte, sin error): el tramo fallido
         * [0, 8) no está cubierto, así que sigue sin poder publicarse. Antes
         * el cierre limpio borraba la marca y la partida quedaba en 2 bytes. */
        memset(pn_host(REQ), 0, 0x40);
        W(REQ, 1); W(REQ + 0x0C, 0x10105200u); W(REQ + 0x10, 3);
        t = ipc();
        memset(pn_host(REQ), 0, 0x40);
        W(REQ, 4); W(REQ + 8, (uint32_t)t); W(REQ + 0x0C, 0x10106100u); W(REQ + 0x10, 1);
        CHECK(ipc() == 1);
        memset(pn_host(REQ), 0, 0x40);
        W(REQ, 2); W(REQ + 8, (uint32_t)t);
        CHECK(ipc() == 0);
        /* la marca está en disco: sobrevive a reiniciar IOS (apagar la consola) */
        CHECK(access("/tmp/pn_nand/tmp/wiiking2.tmp.pnbad", F_OK) == 0);
        ios_init("/tmp/pn_nand", "SOUP01", 4);
        memset(pn_host(REQ), 0, 0x40);
        W(REQ, 1); W(REQ + 0x0C, 0x10101100u);
        fs = ipc();
        CHECK(fs >= 0);
        memset(pn_host(REQ), 0, 0x40);
        W(REQ, 6); W(REQ + 8, (uint32_t)fs); W(REQ + 0x0C, 8); W(REQ + 0x10, 0x10104100u); W(REQ + 0x14, 0x80);
        CHECK(ipc() == -108);                 /* antes: 0 y la partida quedaba en "PR" */
        sv = fopen("/tmp/pn_nand/title/00010000/534f5550/data/wiiking2.sav", "rb");
        memset(b, 0, sizeof b);
        if (sv) { CHECK(fread(b, 1, sizeof b - 1, sv) == 7); fclose(sv); }
        CHECK(strcmp(b, "Skyloft") == 0);
        /* el juego reintenta con espacio: escribe bien, cierra bien y ahora sí publica */
        if (system("printf '' > /tmp/pn_nand/tmp/wiiking2.tmp") != 0) failures++;
        memset(pn_host(REQ), 0, 0x40);
        W(REQ, 1); W(REQ + 0x0C, 0x10105200u); W(REQ + 0x10, 3);
        t = ipc();
        memset(pn_host(REQ), 0, 0x40);
        W(REQ, 4); W(REQ + 8, (uint32_t)t); W(REQ + 0x0C, 0x10106100u); W(REQ + 0x10, 8);
        CHECK(ipc() == 8);
        memset(pn_host(REQ), 0, 0x40);
        W(REQ, 2); W(REQ + 8, (uint32_t)t);
        CHECK(ipc() == 0);
        memset(pn_host(REQ), 0, 0x40);
        W(REQ, 6); W(REQ + 8, (uint32_t)fs); W(REQ + 0x0C, 8); W(REQ + 0x10, 0x10104100u); W(REQ + 0x14, 0x80);
        CHECK(ipc() == 0);
        sv = fopen("/tmp/pn_nand/title/00010000/534f5550/data/wiiking2.sav", "rb");
        memset(b, 0, sizeof b);
        if (sv) { CHECK(fread(b, 1, sizeof b - 1, sv) == 8); fclose(sv); }
        CHECK(memcmp(b, "Eldin!!", 8) == 0);
    }

    /* un archivo que no existe */
    put_str(0x10105100u, "/title/00010000/534f5550/data/nada.bin");
    memset(pn_host(REQ), 0, 0x40);
    W(REQ, 1); W(REQ + 0x0C, 0x10105100u); W(REQ + 0x10, 1);
    CHECK(ipc() == -106);
    /* SYSCONF por defecto existe en la NAND y tiene IPL.LNG = 4 (español) */
    FILE* sc = fopen("/tmp/pn_nand/shared2/sys/SYSCONF", "rb");
    CHECK(sc != NULL);
    if (sc) {
        uint8_t b[0x4000];
        CHECK(fread(b, 1, sizeof b, sc) == sizeof b);
        fclose(sc);
        CHECK(memcmp(b, "SCv0", 4) == 0 && memcmp(b + 0x3FFC, "SCed", 4) == 0);
        unsigned first = (b[6] << 8) | b[7];
        CHECK(b[first] == ((3 << 5) | 6) && memcmp(b + first + 1, "IPL.LNG", 7) == 0 && b[first + 8] == 4);
        /* Recorrido del SDK (ParseConfBuf/UnpackItem del SDK decompilado):
         * cada entrada empieza donde acaba la anterior. Antes había un byte
         * nulo de más tras cada arreglo y el SDK rechazaba el archivo. */
        unsigned n = (b[4] << 8) | b[5], off = 6 + 2 * (n + 1), bad = 0;
        for (unsigned i = 0; i < n; i++) {
            unsigned want = (b[6 + 2 * i] << 8) | b[7 + 2 * i];
            if (want != off) { bad++; break; }
            unsigned type = b[off] & 0xE0, nl = (b[off] & 0x1F) + 1, d = off + 1 + nl, item;
            if (type == 0x20) item = 2 + ((b[d] << 8) | b[d + 1]) + 1;      /* grande */
            else if (type == 0x40) item = 1 + b[d] + 1;                      /* chico */
            else item = type == 0x80 ? 2 : type == 0xA0 ? 4 : type == 0xC0 ? 8 : 1;
            off = d + item;
        }
        CHECK(!bad && (unsigned)((b[6 + 2 * n] << 8) | b[7 + 2 * n]) == off);
        CHECK(ios_sysconf_valid(b, sizeof b));
        /* MPLS.MOVIE = 1 (bool): si no, Skyward Sword lanza el vídeo de MotionPlus */
        const uint8_t* m = memmem(b, sizeof b, "MPLS.MOVIE", 10);
        CHECK(m && m[-1] == ((7 << 5) | 9) && m[10] == 1);
    }
    /* un SYSCONF viejo, sin MPLS.MOVIE, se rehace al arrancar */
    sc = fopen("/tmp/pn_nand/shared2/sys/SYSCONF", "r+b");
    if (sc) {
        uint8_t b[0x4000] = {0};
        memcpy(b, "SCv0", 4);
        fwrite(b, 1, sizeof b, sc);
        fclose(sc);
        ios_init("/tmp/pn_nand", "SOUP01", 4);
        sc = fopen("/tmp/pn_nand/shared2/sys/SYSCONF", "rb");
        CHECK(sc && fread(b, 1, sizeof b, sc) == sizeof b);
        if (sc) fclose(sc);
        CHECK(memmem(b, sizeof b, "MPLS.MOVIE", 10) != NULL);
        /* y uno con MPLS.MOVIE pero mal formado (0.2.18) también */
        uint8_t bad18[0x4000];
        memcpy(bad18, b, sizeof bad18);
        unsigned first = (bad18[6] << 8) | bad18[7];
        bad18[6] = (uint8_t)((first + 1) >> 8); bad18[7] = (uint8_t)(first + 1);
        CHECK(!ios_sysconf_valid(bad18, sizeof bad18));
        sc = fopen("/tmp/pn_nand/shared2/sys/SYSCONF", "wb");
        if (sc) { fwrite(bad18, 1, sizeof bad18, sc); fclose(sc); }
        ios_init("/tmp/pn_nand", "SOUP01", 4);
        sc = fopen("/tmp/pn_nand/shared2/sys/SYSCONF", "rb");
        CHECK(sc && fread(b, 1, sizeof b, sc) == sizeof b);
        if (sc) fclose(sc);
        CHECK(ios_sysconf_valid(b, sizeof b));
    }

    /* /dev/es: GetTitleID por ioctlv */
    put_str(0x10101200u, "/dev/es");
    memset(pn_host(REQ), 0, 0x40);
    W(REQ, 1); W(REQ + 0x0C, 0x10101200u);
    int32_t es = ipc();
    W(0x10108000u, 0x10109000u); W(0x10108004u, 8);
    memset(pn_host(REQ), 0, 0x40);
    W(REQ, 7); W(REQ + 8, (uint32_t)es); W(REQ + 0x0C, 0x20); W(REQ + 0x10, 0); W(REQ + 0x14, 1); W(REQ + 0x18, 0x10108000u);
    CHECK(ipc() == 0);
    CHECK(R(0x10109000u) == 0x00010000u && R(0x10109004u) == 0x534F5550u);

    /* Bluetooth: se abre, pero un ioctl queda retenido (sin respuesta) */
    put_str(0x10101300u, "/dev/usb/oh1/57e/305");
    memset(pn_host(REQ), 0, 0x40);
    W(REQ, 1); W(REQ + 0x0C, 0x10101300u);
    int32_t bt = ipc();
    CHECK(bt >= 0);
    memset(pn_host(REQ), 0, 0x40);
    W(REQ, 7); W(REQ + 8, (uint32_t)bt);
    ios_hw_write(0x00, REQ, 4);
    ios_hw_write(0x04, 0x31, 4);
    ios_hw_write(0x04, 0x32, 4);
    ios_tick();
    CHECK(!(ios_hw_read(0x04, 4) & 4));
    ios_hw_write(0x04, 0x08, 4); /* esa queda retenida: soltar el turno */

    /* Bluetooth: la orden HCI Reset por mensaje de control recibe su
     * "Command Complete" en la petición de interrupción que esperaba. Antes
     * nada respondía y la pila del SDK (BTA_DmIsDeviceUp) nunca arrancaba. */
    const uint32_t IREQ = 0x10107000u, IVEC = 0x10107100u, EVBUF = 0x10107200u;
    memset(pn_host(IREQ), 0, 0x40);
    W(IVEC, 0x10107180u); W(IVEC + 4, 1); W(IVEC + 8, 0x10107184u); W(IVEC + 12, 2);
    W(IVEC + 16, EVBUF); W(IVEC + 20, 64);
    W(IREQ, 7); W(IREQ + 8, (uint32_t)bt); W(IREQ + 0x0C, 2); W(IREQ + 0x10, 2); W(IREQ + 0x14, 1);
    W(IREQ + 0x18, IVEC);
    ios_hw_write(0x00, IREQ, 4);
    ios_hw_write(0x04, 0x31, 4);
    ios_hw_write(0x04, 0x32, 4);
    ios_tick();
    CHECK(!(ios_hw_read(0x04, 4) & 4));                 /* sin eventos: espera */
    const uint32_t CVEC = 0x10107300u, CMD = 0x10107400u;
    for (int i = 0; i < 6; i++) { W(CVEC + 8 * i, 0x10107380u + 4 * i); W(CVEC + 8 * i + 4, i < 2 || i == 5 ? 1 : 2); }
    W(CVEC + 48, CMD); W(CVEC + 52, 3);
    pn_host(CMD)[0] = 0x03; pn_host(CMD)[1] = 0x0C; pn_host(CMD)[2] = 0; /* HCI Reset */
    memset(pn_host(REQ), 0, 0x40);
    W(REQ, 7); W(REQ + 8, (uint32_t)bt); W(REQ + 0x0C, 0); W(REQ + 0x10, 6); W(REQ + 0x14, 1); W(REQ + 0x18, CVEC);
    CHECK(ipc() == 3);
    ios_tick();
    CHECK(ios_hw_read(0x04, 4) & 4);
    CHECK(ios_hw_read(0x08, 4) == IREQ && R(IREQ + 4) == 6);
    const uint8_t want[] = {0x0E, 4, 1, 0x03, 0x0C, 0};
    CHECK(memcmp(pn_host(EVBUF), want, sizeof want) == 0);
    ios_hw_write(0x04, 0x34 | 8, 4);

    test_recovery();
    pn_mem_shutdown();
    if (failures) return 1;
    puts("IOS HLE: IPC, /dev/di, NAND, SYSCONF, /dev/es, HCI Bluetooth OK");
    return 0;
}
