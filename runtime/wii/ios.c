/* ios.c — IOS de Wii en alto nivel (HLE) por la interfaz IPC de Hollywood.
 *
 * Pocket Native GC/Wii — GPL-3.0-or-later.
 * Protocolo de IPC, dispositivos y formatos según WiiBrew (documentación
 * pública: "IOS", "/dev/di", "/dev/fs", "/dev/es", "SYSCONF", "setting.txt").
 *
 * En la Wii real, el PowerPC no toca el disco, la NAND ni el Bluetooth: le
 * pide todo a IOS (un núcleo ARM aparte) escribiendo la dirección de una
 * petición en HW_IPC_PPCMSG. Aquí esas peticiones se atienden en C, en el
 * mismo hilo del CPU, sin ARM ni cifrado:
 *   /dev/di   lecturas de la partición de juego ya extraída (sin AES)
 *   /dev/fs   + rutas de NAND -> carpeta nand/ del juego (partidas)
 *   /dev/es   ID del título y poco más
 *   /dev/stm  eventos de energía (eventhook nunca responde, como en la consola)
 *   Bluetooth acepta y nunca responde: los mandos van por los ganchos de KPAD
 */
#define _GNU_SOURCE
#include "ios.h"
#include "../cpu/pn_mem.h"
#include "../hw/hw.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

/* ---- memoria del invitado ------------------------------------------------- */
static uint32_t R32(uint32_t a) { const uint8_t* p = pn_host(a); return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static void W32(uint32_t a, uint32_t v) { uint8_t* p = pn_host(a); p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void W64(uint32_t a, uint64_t v) { W32(a, (uint32_t)(v >> 32)); W32(a + 4, (uint32_t)v); }
static void guest_str(uint32_t a, char* out, size_t cap) {
    size_t i = 0;
    for (; i + 1 < cap; i++) { out[i] = (char)*pn_host(a + (uint32_t)i); if (!out[i]) break; }
    out[i] = 0;
}

/* ---- registros de Hollywood ------------------------------------------------- */
enum { X1 = 1, Y2 = 2, Y1 = 4, X2 = 8, IY1 = 0x10, IY2 = 0x20 };
#define IRQ_IPC 0x40000000u
static uint32_t ppcmsg, armmsg, ctrl, irq_flag, irq_mask;
static uint32_t hw_regs[0x100];

static char nand[1024];
static char game_id[8];
static int lang;

/* respuestas pendientes (dirección de la petición) */
#define QCAP 64
static uint32_t replies[QCAP];
static int q_head, q_count;
static int reply_in_flight;

static void update_irq(void) {
    if (irq_flag & irq_mask & IRQ_IPC) hw_raise(PI_INT_WII_IPC);
    else hw_lower(PI_INT_WII_IPC);
}
/* La interrupción de IPC es de nivel (como en Dolphin): mientras haya una
 * respuesta (Y1) o un acuse (Y2) sin reconocer y su habilitación (IY1/IY2)
 * esté puesta, la bandera vuelve a encenderse aunque el PPC la borre. Antes
 * solo se encendía al entregar: si la siguiente respuesta llegaba entre el
 * acuse de Y1 y el borrado de la bandera del manejador, quedaba esperando
 * para siempre (dos peticiones asíncronas seguidas, como la copia de
 * rels.arc a la NAND de Skyward Sword). */
static unsigned long long ipc_x1, ipc_delivered, ipc_raised, ipc_cleared;
/* registro detallado de los registros de IPC durante la copia de rels.arc */
static unsigned ipc_focus;
static void ipc_level(void) {
    uint32_t before = irq_flag;
    if (((ctrl & Y1) && (ctrl & IY1)) || ((ctrl & Y2) && (ctrl & IY2))) irq_flag |= IRQ_IPC;
    if ((irq_flag & IRQ_IPC) && !(before & IRQ_IPC)) ipc_raised++;
    update_irq();
}
void ios_debug_line(char* out, size_t n) {
    snprintf(out, n, "ipc: ctrl %02X bandera %X máscara %X | cola %d en vuelo %d | órdenes %llu entregas %llu"
                     " interrupciones %llu borradas %llu",
             (unsigned)ctrl, (unsigned)irq_flag, (unsigned)irq_mask, q_count, reply_in_flight, ipc_x1, ipc_delivered,
             ipc_raised, ipc_cleared);
}
int ios_irq_pending(void) { return (irq_flag & irq_mask & IRQ_IPC) != 0; }

/* ---- descriptores -------------------------------------------------------------- */
enum { D_FREE, D_DI, D_FS, D_ES, D_STM_IMM, D_STM_EVT, D_NULL_HOLD, D_FILE, D_BT };
typedef struct Fd {
    int kind; FILE* f; char host[1200]; long size; int written, error, stale;
    int bad; uint32_t bad_from, bad_to, covered; /* tramo fallido pendiente y cuánto se rehízo */
} Fd;

/* estado del Bluetooth (ver "Bluetooth: un controlador HCI mínimo") */
#define BT_EVQ 32
static uint8_t bt_ev[BT_EVQ][260];
static unsigned bt_ev_len[BT_EVQ], bt_ev_head, bt_ev_count;
static uint32_t bt_intr[8];
static unsigned bt_intr_count;

/* Archivos con escrituras fallidas (SD llena, E/S).
 * Un juego guarda en un temporal y luego lo renombra sobre la partida: si el
 * temporal quedó a medias, ese Rename tiene que fallar y la partida anterior
 * quedarse como estaba, aunque el juego no mire el resultado del Write.
 * La marca recuerda el TRAMO que falló [desde, hasta) y solo se borra cuando
 * escrituras correctas lo cubren entero (antes bastaba con cerrar tras una
 * escritura buena de 1 byte) o cuando el archivo se borra o se crea de nuevo.
 * Vive junto al archivo, en <archivo>.pnbad: sobrevive a un reinicio y no
 * tiene límite de entradas. ReadDir no la enseña al juego. */
#define BAD_SUFFIX ".pnbad"
static void bad_path(const char* host, char* out, size_t n) { snprintf(out, n, "%s" BAD_SUFFIX, host); }
static int sync_parent(const char* file);
static int bad_load(const char* host, uint32_t* from, uint32_t* to) {
    char bp[1300], line[48], canonical[48];
    bad_path(host, bp, sizeof bp);
    FILE* f = fopen(bp, "r");
    *from = 0;
    *to = UINT32_MAX; /* estado desconocido: solo se recupera al recrear */
    if (!f) return errno != ENOENT;
    size_t n = fread(line, 1, sizeof line - 1, f);
    int complete = !ferror(f) && feof(f);
    line[n] = 0;
    if (fclose(f)) complete = 0;
    unsigned long long a, b;
    /* Incluso "0 1" puede ser la escritura cortada de "0 1024\n". */
    if (complete && sscanf(line, "%10llu %10llu", &a, &b) == 2 &&
        a < b && b < UINT32_MAX &&
        snprintf(canonical, sizeof canonical, "%llu %llu\n", a, b) == (int)n &&
        !memcmp(line, canonical, n)) {
        *from = (uint32_t)a;
        *to = (uint32_t)b;
    }
    return 1;
}

/* Antes de tocar los datos dejar una marca de transacción en curso. Si se
 * corta la corriente, un archivo vacío o una línea sin terminar NO demuestra
 * cuánto faltaba. La longitud del temporal puede estar truncada también. */
static int bad_store(const char* host, int bad, uint32_t from, uint32_t to) {
    char bp[1300];
    bad_path(host, bp, sizeof bp);
    if (!bad) {
        if (unlink(bp)) return errno == ENOENT;
        return sync_parent(bp);
    }
    FILE* f = fopen(bp, "w");
    if (!f) return 0;
    int ok = to == UINT32_MAX || fprintf(f, "%u %u\n", from, to) > 0;
    if (fflush(f) || fsync(fileno(f))) ok = 0;
    if (fclose(f)) ok = 0;
    return sync_parent(bp) && ok;
}
/* La memoria conserva el intervalo exacto si solo cupo parte de la marca. */
#define BAD_MEM 32
static struct { char host[1200]; uint32_t from, to; int used; } bad_mem[BAD_MEM];
static void bad_mem_set(const char* host, int bad, uint32_t from, uint32_t to) {
    int slot = -1;
    for (int i = 0; i < BAD_MEM; i++) {
        if (bad_mem[i].used && strcmp(bad_mem[i].host, host) == 0) { slot = i; break; }
        if (!bad_mem[i].used && slot < 0) slot = i;
    }
    if (slot < 0) slot = 0;
    if (!bad) { if (bad_mem[slot].used && strcmp(bad_mem[slot].host, host) == 0) bad_mem[slot].used = 0; return; }
    snprintf(bad_mem[slot].host, sizeof bad_mem[slot].host, "%s", host);
    bad_mem[slot].from = from; bad_mem[slot].to = to; bad_mem[slot].used = 1;
}
static int bad_get(const char* host, uint32_t* from, uint32_t* to) {
    for (int i = 0; i < BAD_MEM; i++)
        if (bad_mem[i].used && strcmp(bad_mem[i].host, host) == 0) { *from = bad_mem[i].from; *to = bad_mem[i].to; return 1; }
    return bad_load(host, from, to);
}
static int bad_mark(const char* host, int bad, uint32_t from, uint32_t to) {
    int ok = bad_store(host, bad, from, to);
    if (!ok && !bad) bad_mem_set(host, 1, 0, UINT32_MAX);
    else bad_mem_set(host, bad, from, to);
    return ok;
}
static int poison_has(const char* host) { uint32_t a, b; return bad_get(host, &a, &b); }
static int ends_with(const char* s, const char* suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && strcmp(s + a - b, suf) == 0;
}

static Fd fds[32];

/* IPC se procesa en serie. Solo un descriptor puede validar cada operación
 * de escritura. Una apertura anterior a un fallo pierde ese derecho. */
static int other_writer(const char* path, const Fd* self) {
    for (int i = 0; i < 32; i++) {
        Fd* f = &fds[i];
        if (f != self && f->kind == D_FILE && f->written && !strcmp(path, f->host)) return 1;
    }
    return 0;
}
static void retire_others(const char* path, const Fd* self) {
    for (int i = 0; i < 32; i++) {
        Fd* f = &fds[i];
        if (f != self && f->kind == D_FILE && !strcmp(path, f->host)) f->stale = 1;
    }
}

static int new_fd(int kind) {
    for (int i = 0; i < 32; i++) if (fds[i].kind == D_FREE) { memset(&fds[i], 0, sizeof fds[i]); fds[i].kind = kind; return i; }
    return -22; /* IPC_EMAX */
}

static int nand_path(const char* guest, char* host, size_t cap) {
    if (guest[0] != '/' || strstr(guest, "..") || ends_with(guest, BAD_SUFFIX)) return -1;
    snprintf(host, cap, "%s%s", nand, guest);
    return 0;
}
static void mkdirs_for(const char* file) {
    char tmp[1200];
    snprintf(tmp, sizeof tmp, "%s", file);
    for (char* p = tmp + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
}

/* ---- SYSCONF y setting.txt -------------------------------------------------------- */
typedef struct { const char* name; int type; uint32_t value; unsigned len; } Item;
unsigned ios_build_sysconf(uint8_t* out, int language) {
    /* tipos: 1 arreglo grande, 2 arreglo chico, 3 byte, 4 short, 5 long, 7 bool */
    const Item items[] = {
        {"IPL.LNG", 3, (uint32_t)language, 0}, {"IPL.AR", 3, 0, 0}, {"IPL.PGS", 3, 0, 0},
        {"IPL.E60", 3, 1, 0}, {"IPL.SND", 3, 1, 0}, {"IPL.SSV", 3, 0, 0}, {"IPL.CB", 5, 0, 0},
        {"IPL.CD", 7, 1, 0}, {"IPL.EULA", 7, 1, 0}, {"IPL.UPT", 3, 2, 0}, {"IPL.DH", 3, 0, 0},
        {"IPL.INC", 3, 8, 0}, {"IPL.FRC", 5, 0x28, 0}, {"IPL.IDL", 2, 0, 2}, {"IPL.NIK", 2, 0, 0x16},
        {"IPL.SADR", 1, 0, 0x1007}, {"IPL.PC", 2, 0, 0x4A},
        {"BT.SENS", 5, 3, 0}, {"BT.BAR", 3, 0, 0}, {"BT.SPKV", 3, 0x58, 0}, {"BT.MOT", 3, 1, 0},
        {"BT.DINF", 1, 0, 0x461}, {"BT.CDIF", 1, 0, 0x205},
        {"DEV.BTM", 3, 0, 0}, {"DEV.VIM", 3, 0, 0}, {"DEV.CTC", 3, 0, 0}, {"DEV.DSM", 3, 0, 0},
        {"NET.CTPC", 5, 0, 0}, {"NET.WCFG", 5, 1, 0},
        /* "¿ya se vio el vídeo de Wii MotionPlus?": sin esto Skyward Sword
         * (Mpls::tryLaunchMovie) hace OSExecl("/sys/mpls_movie/player.dol"),
         * que no existe aquí, y la consola acaba reiniciándose */
        {"MPLS.MOVIE", 7, 1, 0},
    };
    const unsigned n = sizeof items / sizeof items[0];
    memset(out, 0, 0x4000);
    memcpy(out, "SCv0", 4);
    out[4] = (uint8_t)(n >> 8); out[5] = (uint8_t)n;
    unsigned pos = 6 + 2 * (n + 1);
    for (unsigned i = 0; i < n; i++) {
        out[6 + 2 * i] = (uint8_t)(pos >> 8); out[7 + 2 * i] = (uint8_t)pos;
        const Item* it = &items[i];
        unsigned nl = (unsigned)strlen(it->name);
        out[pos++] = (uint8_t)((it->type << 5) | (nl - 1));
        memcpy(out + pos, it->name, nl);
        pos += nl;
        switch (it->type) {
        /* arreglos: longitud - 1 y los datos, sin byte nulo detrás (el SDK,
         * SCInit/ParseConfBuf, comprueba que cada entrada empiece justo donde
         * acaba la anterior; con el nulo de más rechazaba el archivo entero y
         * el juego veía todos los ajustes por defecto) */
        case 1: out[pos++] = (uint8_t)((it->len - 1) >> 8); out[pos++] = (uint8_t)(it->len - 1);
            if (!strcmp(it->name, "IPL.SADR")) out[pos] = 110; /* España */
            pos += it->len; break;
        case 2: out[pos++] = (uint8_t)(it->len - 1); pos += it->len; break;
        case 3: case 7: out[pos++] = (uint8_t)it->value; break;
        case 4: out[pos++] = (uint8_t)(it->value >> 8); out[pos++] = (uint8_t)it->value; break;
        default: for (int s = 24; s >= 0; s -= 8) out[pos++] = (uint8_t)(it->value >> s); break;
        }
    }
    out[6 + 2 * n] = (uint8_t)(pos >> 8); out[7 + 2 * n] = (uint8_t)pos;
    memcpy(out + 0x3FFC, "SCed", 4);
    return 0x4000;
}

/* El mismo recorrido que hace el SDK al leer SYSCONF: tabla de
 * desplazamientos y entradas seguidas, sin huecos. 1 si lo aceptaría. */
int ios_sysconf_valid(const uint8_t* b, size_t size) {
    if (size != 0x4000 || memcmp(b, "SCv0", 4) || memcmp(b + 0x3FFC, "SCed", 4)) return 0;
    unsigned n = (b[4] << 8) | b[5], off = 6 + 2 * (n + 1);
    for (unsigned i = 0; i <= n; i++) {
        unsigned want = (b[6 + 2 * i] << 8) | b[7 + 2 * i];
        if (want != off || off >= size) return 0;
        if (i == n) break;
        unsigned type = b[off] >> 5, nl = (b[off] & 31u) + 1u, d = off + 1 + nl, len;
        switch (type) {
        case 3: case 7: len = 1; break;
        case 4: len = 2; break;
        case 5: len = 4; break;
        case 6: len = 8; break;
        case 2: len = 1 + b[d] + 1u; break;
        case 1: len = 2 + ((b[d] << 8) | b[d + 1]) + 1u; break;
        default: return 0;
        }
        off = d + len;
    }
    return 1;
}

static void write_if_missing(const char* guest, const void* data, size_t size) {
    char host[1200];
    if (nand_path(guest, host, sizeof host)) return;
    struct stat st;
    if (stat(host, &st) == 0) return;
    mkdirs_for(host);
    FILE* f = fopen(host, "wb");
    if (f) { fwrite(data, 1, size, f); fclose(f); }
}

static void make_default_nand(void) {
    static uint8_t sc[0x4000];
    ios_build_sysconf(sc, lang);
    write_if_missing("/shared2/sys/SYSCONF", sc, sizeof sc);
    /* Un SYSCONF de una versión anterior (mal formado o sin MPLS.MOVIE) se
     * rehace: lo escribió el runtime, no una consola. */
    char host[1200];
    if (!nand_path("/shared2/sys/SYSCONF", host, sizeof host)) {
        FILE* f = fopen(host, "rb");
        if (f) {
            static uint8_t old[0x4000];
            size_t n = fread(old, 1, sizeof old, f);
            fclose(f);
            if (!ios_sysconf_valid(old, n) || !memmem(old, n, "MPLS.MOVIE", 10)) {
                f = fopen(host, "wb");
                if (f) { fwrite(sc, 1, sizeof sc, f); fclose(f); }
            }
        }
    }
    /* setting.txt: texto cifrado con un XOR rotatorio (clave 0x73B5DBFA) */
    const char* pal = "AREA=EUR\r\nMODEL=RVL-001(EUR)\r\nDVD=0\r\nMPCH=0x7FFE\r\nCODE=LEH\r\nSERNO=000000000\r\nVIDEO=PAL\r\nGAME=EU\r\n";
    const char* usa = "AREA=USA\r\nMODEL=RVL-001(USA)\r\nDVD=0\r\nMPCH=0x7FFE\r\nCODE=LU\r\nSERNO=000000000\r\nVIDEO=NTSC\r\nGAME=US\r\n";
    const char* jpn = "AREA=JPN\r\nMODEL=RVL-001(JPN)\r\nDVD=0\r\nMPCH=0x7FFE\r\nCODE=LJ\r\nSERNO=000000000\r\nVIDEO=NTSC\r\nGAME=JP\r\n";
    const char* txt = game_id[3] == 'P' ? pal : game_id[3] == 'J' ? jpn : usa;
    uint8_t st[0x100] = {0};
    uint32_t key = 0x73B5DBFAu;
    for (unsigned i = 0; i < sizeof st; i++) {
        uint8_t c = i < strlen(txt) ? (uint8_t)txt[i] : 0;
        st[i] = c ^ (uint8_t)key;
        key = (key << 1) | (key >> 31);
    }
    write_if_missing("/title/00000001/00000002/data/setting.txt", st, sizeof st);
}

void ios_init(const char* nand_dir, const char* id, int language) {
    snprintf(nand, sizeof nand, "%s", nand_dir);
    snprintf(game_id, sizeof game_id, "%.6s", id);
    lang = language;
    memset(bad_mem, 0, sizeof bad_mem); /* como tras apagar: solo queda lo que está en disco */
    mkdir(nand, 0755);
    for (int i = 0; i < 32; i++)
        if (fds[i].kind == D_FILE && fds[i].f) fclose(fds[i].f);
    memset(fds, 0, sizeof fds);
    ppcmsg = armmsg = ctrl = irq_flag = irq_mask = 0;
    q_head = q_count = 0;
    reply_in_flight = 0;
    memset(hw_regs, 0, sizeof hw_regs);
    hw_regs[0x194 / 4] = 0xFFFFFFFFu; /* HW_RESETS: nada en reset */
    bt_ev_head = bt_ev_count = bt_intr_count = 0;
    make_default_nand();
}

/* ---- /dev/fs --------------------------------------------------------------------- */
#define FS_EEXIST (-105)
#define FS_ENOENT (-106)
#define FS_ENOSPC (-108)
#define FS_EUNKNOWN (-117)

/* vuelca a la SD el directorio que contiene el archivo (la entrada nueva) */
static int sync_parent(const char* file) {
    char dir[1300];
    snprintf(dir, sizeof dir, "%s", file);
    char* slash = strrchr(dir, '/');
    if (!slash) return 0;
    *slash = 0;
    int d = open(dir[0] ? dir : "/", O_RDONLY);
    if (d < 0) return 0;
    int ok = fsync(d) == 0;
    return close(d) == 0 && ok;
}
/* Renombrado seguro para los guardados.
 * Nunca se borra el destino antes de tener el origen: rename() de POSIX
 * reemplaza de forma atómica (también en vfat y exfat de Linux). Si el
 * sistema de archivos se niega a reemplazar, el destino viejo se aparta
 * como .pnbak y se restaura si el cambio falla. Así sobrevive siempre la
 * versión anterior o la nueva completa. */
static int nand_rename(const char* from, const char* to) {
    struct stat st;
    if (stat(from, &st) != 0) return FS_ENOENT; /* el destino queda intacto */
    if (other_writer(from, NULL) || other_writer(to, NULL) || poison_has(from)) {
        fprintf(stderr, "nand: no se publica %s: su escritura falló (se conserva el destino)\n", from);
        return FS_ENOSPC;
    }
    mkdirs_for(to);
    if (rename(from, to) == 0) {
        retire_others(from, NULL);
        retire_others(to, NULL);
        bad_mark(to, 0, 0, 0);
        sync_parent(to);
        return 0;
    }
    if (errno != EEXIST && errno != ENOTEMPTY && errno != EPERM && errno != EACCES) return FS_EUNKNOWN;
    char bak[1300];
    snprintf(bak, sizeof bak, "%s.pnbak", to);
    remove(bak);
    if (rename(to, bak) != 0) return FS_EUNKNOWN;
    if (rename(from, to) != 0) {
        rename(bak, to); /* deshacer: el guardado anterior vuelve a su sitio */
        return FS_EUNKNOWN;
    }
    remove(bak);
    retire_others(from, NULL);
    retire_others(to, NULL);
    bad_mark(to, 0, 0, 0);
    sync_parent(to);
    return 0;
}

static int fs_ioctl(uint32_t cmd, uint32_t in, uint32_t out, uint32_t outlen) {
    char p[80], host[1200];
    switch (cmd) {
    case 3: /* CreateDir */
    case 9: /* CreateFile */
        guest_str(in + 6, p, 64);
        if (nand_path(p, host, sizeof host)) return -101;
        if (access(host, F_OK) == 0) return FS_EEXIST;
        mkdirs_for(host);
        if (cmd == 3) return mkdir(host, 0755) == 0 ? 0 : -101;
        { FILE* f = fopen(host, "wb"); if (!f) return -101; fclose(f); }
        bad_mark(host, 0, 0, 0); /* archivo nuevo: no hereda marcas */
        return 0;
    case 5: return 0; /* SetAttr */
    case 6: { /* GetAttr */
        guest_str(in, p, 64);
        if (nand_path(p, host, sizeof host) || access(host, F_OK) != 0) return FS_ENOENT;
        if (outlen >= 0x4C) {
            W32(out, 0x1000); *pn_host(out + 4) = 0; *pn_host(out + 5) = 1;
            for (int i = 0; i < 64; i++) *pn_host(out + 6 + (uint32_t)i) = (uint8_t)p[i];
            *pn_host(out + 0x46) = 3; *pn_host(out + 0x47) = 3; *pn_host(out + 0x48) = 1; *pn_host(out + 0x49) = 0;
        }
        return 0;
    }
    case 7: /* Delete */
        guest_str(in, p, 64);
        if (nand_path(p, host, sizeof host)) return -101;
        if (other_writer(host, NULL)) return FS_ENOSPC;
        if (remove(host) != 0) return FS_ENOENT;
        retire_others(host, NULL);
        bad_mark(host, 0, 0, 0);
        return 0;
    case 8: { /* Rename */
        char p2[80], host2[1200];
        guest_str(in, p, 64);
        guest_str(in + 64, p2, 64);
        if (nand_path(p, host, sizeof host) || nand_path(p2, host2, sizeof host2)) return -101;
        return nand_rename(host, host2);
    }
    case 13: return 0; /* Shutdown */
    default: return 0;
    }
}

static int fs_ioctlv(uint32_t cmd, unsigned nin, unsigned nio, uint32_t vec) {
    char p[80], host[1200];
    uint32_t a0 = R32(vec), l0 = R32(vec + 4);
    (void)l0;
    if (cmd == 4) { /* ReadDir */
        guest_str(a0, p, 64);
        if (nand_path(p, host, sizeof host)) return -101;
        DIR* d = opendir(host);
        if (!d) return FS_ENOENT;
        uint32_t names = 0, count_out;
        uint32_t max = 0xFFFFFFFFu;
        if (nin >= 2 && nio >= 2) { max = R32(R32(vec + 8)); names = R32(vec + 16); count_out = R32(vec + 24); }
        else count_out = R32(vec + 8 * nin);
        uint32_t n = 0, w = 0;
        struct dirent* e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.') continue;
            if (ends_with(e->d_name, BAD_SUFFIX) || ends_with(e->d_name, ".pnbak")) continue; /* del runtime */
            if (names && n < max) {
                size_t l = strlen(e->d_name);
                for (size_t i = 0; i <= l; i++) *pn_host(names + w + (uint32_t)i) = (uint8_t)e->d_name[i];
                w += (uint32_t)l + 1;
            }
            n++;
        }
        closedir(d);
        W32(count_out, names && n > max ? max : n);
        return 0;
    }
    if (cmd == 12) { /* GetUsage */
        if (nin + nio >= 3) { W32(R32(vec + 8), 16); W32(R32(vec + 16), 8); }
        return 0;
    }
    return 0;
}

/* ---- /dev/di ------------------------------------------------------------------------ */
static int di_ioctl(uint32_t cmd, uint32_t in, uint32_t out, uint32_t outlen) {
    switch (cmd) {
    case 0x70: { /* ReadDiskID */
        uint8_t id[0x20];
        disc_read(0, id, sizeof id);
        for (unsigned i = 0; i < 0x20 && i < outlen; i++) *pn_host(out + i) = id[i];
        memcpy(pn_host(0x80000000u), id, 0x20);
        return 1;
    }
    case 0x71: { /* Read (partición, desplazamiento en palabras) */
        uint32_t len = R32(in + 4);
        uint64_t off = (uint64_t)R32(in + 8) << 2;
        if (len > outlen) len = outlen;
        return disc_read(off, pn_host(out), len) == 0 ? 1 : 2;
    }
    case 0x8D: /* lectura sin cifrar del disco crudo: no existe en la carpeta extraída */
        memset(pn_host(out), 0, outlen);
        return 1;
    case 0xE0: /* RequestError */
        if (outlen >= 4) W32(out, 0);
        return 1;
    case 0x88: case 0x7A: /* estado de la tapa: cerrada, con disco */
        if (outlen >= 4) W32(out, 0);
        return 1;
    default: /* reset, seek, parar motor, borrar interrupción, audio: nada que hacer */
        return 1;
    }
}

/* ---- /dev/es ------------------------------------------------------------------------ */
static uint64_t title_id(void) {
    return 0x0001000000000000ull | ((uint64_t)(uint8_t)game_id[0] << 24) | ((uint64_t)(uint8_t)game_id[1] << 16) |
           ((uint64_t)(uint8_t)game_id[2] << 8) | (uint8_t)game_id[3];
}
static int es_ioctlv(uint32_t cmd, unsigned nin, unsigned nio, uint32_t vec) {
    uint32_t out0 = nio ? R32(vec + 8 * nin) : 0, len0 = nio ? R32(vec + 8 * nin + 4) : 0;
    switch (cmd) {
    case 0x20: /* GetTitleID */
        if (len0 >= 8) W64(out0, title_id());
        return 0;
    case 0x1D: { /* GetDataDir */
        char dir[40];
        uint64_t t = title_id();
        snprintf(dir, sizeof dir, "/title/%08x/%08x/data", (unsigned)(t >> 32), (unsigned)t);
        for (unsigned i = 0; i <= strlen(dir) && i < len0; i++) *pn_host(out0 + i) = (uint8_t)dir[i];
        return 0;
    }
    default:
        if (out0 && len0) memset(pn_host(out0), 0, len0 > 0x100 ? 0x100 : len0);
        return 0;
    }
}

/* ---- Bluetooth: un controlador HCI mínimo ----------------------------------------------
 * La pila Bluetooth del SDK (BTE/WUD) arranca el módulo con órdenes HCI por
 * /dev/usb/oh1/57e/305 (USB: ioctlv 0 = mensaje de control con la orden,
 * 2 = interrupción, por donde vuelven los eventos, 1 = datos ACL) y no da
 * el dispositivo por listo (BTA_DmIsDeviceUp) hasta recibir respuesta a cada
 * una. Antes nada respondía: Skyward Sword se quedaba esperando a WPAD para
 * siempre. Aquí cada orden recibe su "Command Complete" (o "Command Status"
 * si es asíncrona) con valores como los de Dolphin; no hay mandos
 * conectados por Bluetooth: la entrada del juego va por KPAD (ganchos). */
static void queue_reply(uint32_t a);

static void bt_push(const uint8_t* ev, unsigned len) {
    if (bt_ev_count >= BT_EVQ || len > sizeof bt_ev[0]) return;
    unsigned i = (bt_ev_head + bt_ev_count++) % BT_EVQ;
    memcpy(bt_ev[i], ev, len);
    bt_ev_len[i] = len;
}

/* entrega eventos a las peticiones de interrupción que esperan */
static void bt_flush(void) {
    while (bt_ev_count && bt_intr_count) {
        uint32_t a = bt_intr[0];
        memmove(bt_intr, bt_intr + 1, --bt_intr_count * sizeof bt_intr[0]);
        uint32_t vec = R32(a + 0x18), nin = R32(a + 0x10);
        uint32_t buf = R32(vec + 8 * nin), cap = R32(vec + 8 * nin + 4);
        unsigned i = bt_ev_head;
        unsigned n = bt_ev_len[i] < cap ? bt_ev_len[i] : cap;
        if (buf) memcpy(pn_host(buf), bt_ev[i], n);
        bt_ev_head = (bt_ev_head + 1) % BT_EVQ;
        bt_ev_count--;
        W32(a + 4, n);
        W32(a + 8, 7);
        W32(a + 0, 8);
        queue_reply(a);
    }
}

static void bt_command_complete(uint16_t op, const uint8_t* params, unsigned n) {
    uint8_t ev[260] = {0x0E, (uint8_t)(3 + n), 1, (uint8_t)op, (uint8_t)(op >> 8)};
    if (n > sizeof ev - 5) n = sizeof ev - 5;
    memcpy(ev + 5, params, n);
    bt_push(ev, 5 + n);
}

static void bt_hci_command(const uint8_t* cmd, unsigned len) {
    if (len < 3) return;
    uint16_t op = (uint16_t)(cmd[0] | (cmd[1] << 8));
    uint8_t p[260] = {0}; /* p[0] = estado 0: éxito */
    unsigned n = 1;
    switch (op) {
    case 0x1001: { /* Read Local Version Information */
        const uint8_t v[] = {0, 0x03, 0x40, 0x0A, 0x03, 0x0F, 0x00, 0x09, 0x41};
        memcpy(p, v, sizeof v); n = sizeof v; break;
    }
    case 0x1003: { /* Read Local Supported Features */
        const uint8_t v[] = {0, 0xFF, 0xFF, 0x8D, 0xFE, 0x9B, 0xF9, 0x00, 0x80};
        memcpy(p, v, sizeof v); n = sizeof v; break;
    }
    case 0x1005: { /* Read Buffer Size: ACL 339 bytes x 10, SCO 64 x 0 */
        const uint8_t v[] = {0, 0x53, 0x01, 64, 10, 0, 0, 0};
        memcpy(p, v, sizeof v); n = sizeof v; break;
    }
    case 0x1009: { /* Read BD_ADDR */
        const uint8_t v[] = {0, 0x11, 0x02, 0x19, 0x79, 0x00, 0xFF};
        memcpy(p, v, sizeof v); n = sizeof v; break;
    }
    case 0x0C14: /* Read Local Name */
        memcpy(p + 1, "Wii", 4); n = 1 + 248; break;
    case 0x0C0D: /* Read Stored Link Key: máximo y leídas */
        p[1] = 0xFF; n = 5; break;
    case 0x0C12: n = 3; break;          /* Delete Stored Link Key: borradas */
    case 0x0C11: n = 2; break;          /* Write Stored Link Key: escritas */
    case 0x0C19: case 0x0C1B: case 0x0C1D: case 0x0C23: case 0x0C45: case 0x0C46: case 0x0C47:
        n = 2; break;                   /* lecturas de un byte */
    case 0x0C25: case 0x0C2D: n = 3; break;
    default: break;
    }
    if ((op >> 10) == 0x01 && op != 0x0402) {
        /* orden de enlace (OGF 1): "Command Status" y, si es una búsqueda,
         * "Inquiry Complete" sin ningún dispositivo */
        uint8_t st[] = {0x0F, 4, 0, 1, (uint8_t)op, (uint8_t)(op >> 8)};
        bt_push(st, sizeof st);
        if (op == 0x0401) { uint8_t done[] = {0x01, 1, 0}; bt_push(done, sizeof done); }
    } else {
        bt_command_complete(op, p, n);
    }
}

static int32_t bt_ioctlv(uint32_t a, uint32_t ic, uint32_t nin, uint32_t nio, uint32_t vec) {
    if (ic == 0 && nin >= 5 && nio >= 1) { /* mensaje de control: una orden HCI */
        uint32_t buf = R32(vec + 8 * nin), len = R32(vec + 8 * nin + 4);
        if (buf && len) {
            uint8_t cmd[260];
            unsigned k = len < sizeof cmd ? len : sizeof cmd;
            memcpy(cmd, pn_host(buf), k);
            bt_hci_command(cmd, k);
        }
        /* el evento sale en el siguiente tick, después de esta respuesta,
         * como en la consola (primero termina la transferencia USB) */
        return (int32_t)len;
    }
    if (ic == 2 && nio >= 1) { /* interrupción: espera el siguiente evento */
        if (bt_intr_count < 8) bt_intr[bt_intr_count++] = a;
        bt_flush();
        return INT32_MIN;      /* respondida aparte (bt_flush) */
    }
    return INT32_MIN;          /* ACL: sin dispositivos, nunca llega nada */
}

/* ---- una petición -------------------------------------------------------------------- */
static int open_device(const char* path, uint32_t mode) {
    if (!strcmp(path, "/dev/di")) return new_fd(D_DI);
    if (!strcmp(path, "/dev/fs")) return new_fd(D_FS);
    if (!strcmp(path, "/dev/es")) return new_fd(D_ES);
    if (!strcmp(path, "/dev/stm/immediate")) return new_fd(D_STM_IMM);
    if (!strcmp(path, "/dev/stm/eventhook")) return new_fd(D_STM_EVT);
    if (!strcmp(path, "/dev/usb/oh1/57e/305")) return new_fd(D_BT); /* el módulo Bluetooth */
    if (!strncmp(path, "/dev/usb/oh1", 12)) return new_fd(D_NULL_HOLD);
    if (!strncmp(path, "/dev/", 5)) return -6; /* red, SD, teclado...: no existen */
    /* archivo de la NAND */
    char host[1200];
    if (nand_path(path, host, sizeof host)) return FS_ENOENT;
    FILE* f = fopen(host, mode & 2 ? "r+b" : "rb");
    {
        /* partidas y archivos de la NAND que el juego abre (las primeras 100) */
        static unsigned nand_logged;
        if (nand_logged < 100u) {
            nand_logged++;
            fprintf(stderr, "nand: abre %s (%s) -> %s\n", path, mode & 2 ? "escritura" : "lectura",
                    f ? "existe" : "no existe");
        }
    }
    if (!f) return FS_ENOENT;
    int fd = new_fd(D_FILE);
    if (fd < 0) { fclose(f); return fd; }
    fds[fd].f = f;
    snprintf(fds[fd].host, sizeof fds[fd].host, "%s", host);
    fseek(f, 0, SEEK_END);
    fds[fd].size = ftell(f);
    fseek(f, 0, SEEK_SET);
    return fd;
}

/* devuelve 0 si la petición queda retenida (sin respuesta) */
static int handle_req(uint32_t a);

/* Registro de las primeras peticiones al IOS: qué abre el juego, qué ioctl
 * usa y qué se le contesta. Es lo primero que mirar cuando el SDK se rinde
 * (reinicio, OSFatal) sin decir por qué. */
void (*ios_on_nand_write)(void);
static unsigned trace_left = 160;
static int handle(uint32_t a) {
    uint32_t cmd = R32(a), fdn = R32(a + 8);
    char what[160] = "";
    static const char* kinds[] = {"libre", "di", "fs", "es", "stm/imm", "stm/evt", "retenido", "archivo", "bt"};
    if (trace_left) {
        if (cmd == 1) {
            char path[128];
            guest_str(R32(a + 0x0C), path, sizeof path);
            snprintf(what, sizeof what, "open %s", path);
        } else {
            const char* k = fdn < 32 && fds[fdn].kind < 9 ? kinds[fds[fdn].kind] : "?";
            if (cmd == 6 || cmd == 7)
                snprintf(what, sizeof what, "%s %s 0x%X", cmd == 6 ? "ioctl" : "ioctlv", k, (unsigned)R32(a + 0x0C));
            else
                snprintf(what, sizeof what, "%s %s",
                         cmd == 2 ? "close" : cmd == 3 ? "read" : cmd == 4 ? "write" : cmd == 5 ? "seek" : "?", k);
        }
    }
    /* antes de atender: qué archivo es (close libera el descriptor) */
    static unsigned nand_ops_left = 400;
    char nwhat[200] = "";
    if (nand_ops_left && fdn < 32 && (fds[fdn].kind == D_FILE || (fds[fdn].kind == D_FS && cmd == 6))) {
        const char* host = fds[fdn].host;
        size_t nl = strlen(nand);
        const char* g = strncmp(host, nand, nl) == 0 ? host + nl : host;
        if (fds[fdn].kind == D_FS) {
            uint32_t ic = R32(a + 0x0C), in = R32(a + 0x10);
            char p[80] = "";
            if (ic == 3 || ic == 9 || ic == 5) guest_str(in + 6, p, 64);
            else if (ic == 6 || ic == 7 || ic == 8) guest_str(in, p, 64);
            if (ic != 2 && ic != 11 && ic != 13)
                snprintf(nwhat, sizeof nwhat, "fs ioctl %u %s", (unsigned)ic, p);
        } else if (cmd == 3 || cmd == 4)
            snprintf(nwhat, sizeof nwhat, "%s %s 0x%X bytes en +0x%lX", cmd == 3 ? "lee" : "escribe", g,
                     (unsigned)R32(a + 0x10), fds[fdn].f ? ftell(fds[fdn].f) : -1L);
        else if (cmd == 5)
            snprintf(nwhat, sizeof nwhat, "seek %s %d desde %u", g, (int)R32(a + 0x0C), (unsigned)R32(a + 0x10));
        else if (cmd == 2)
            snprintf(nwhat, sizeof nwhat, "cierra %s", g);
        else if (cmd == 6)
            snprintf(nwhat, sizeof nwhat, "ioctl %u %s", (unsigned)R32(a + 0x0C), g);
    }
    int r = handle_req(a);
    {
        /* toda respuesta con error, aunque ya no se registren las peticiones */
        static unsigned errs_left = 60;
        int32_t res = (int32_t)R32(a + 4);
        if (r && res < 0 && !trace_left && !nwhat[0] && errs_left) {
            errs_left--;
            fprintf(stderr, "ios: error %d en orden %u (fd %u, tipo %d, ioctl 0x%X)\n", (int)res, (unsigned)cmd,
                    (unsigned)fdn, fdn < 32 ? fds[fdn].kind : -1, (unsigned)R32(a + 0x0C));
        }
    }
    if (nwhat[0] && !strncmp(nwhat, "escribe", 7)) {
        static int armed;
        if (!armed) {
            armed = 1;
            ipc_focus = 300;
            if (ios_on_nand_write) ios_on_nand_write();
        }
    }
    if (nwhat[0]) {
        nand_ops_left--;
        fprintf(stderr, "nand: %s -> %d\n", nwhat, r ? (int)(int32_t)R32(a + 4) : 0);
        if (!nand_ops_left) fprintf(stderr, "nand: (no se registran más operaciones)\n");
    }
    if (trace_left) {
        trace_left--;
        if (r) fprintf(stderr, "ios: %s fd %u -> %d\n", what, (unsigned)fdn, (int)(int32_t)R32(a + 4));
        else fprintf(stderr, "ios: %s fd %u -> retenida\n", what, (unsigned)fdn);
        if (!trace_left) fprintf(stderr, "ios: (no se registran más peticiones)\n");
    }
    return r;
}

static int handle_req(uint32_t a) {
    uint32_t cmd = R32(a), fdn = R32(a + 8);
    int32_t result = 0;
    Fd* fd = fdn < 32 ? &fds[fdn] : NULL;
    switch (cmd) {
    case 1: { /* open */
        char path[128];
        guest_str(R32(a + 0x0C), path, sizeof path);
        result = open_device(path, R32(a + 0x10));
        break;
    }
    case 2: /* close */
        if (fd && fd->kind == D_FILE && fd->f) {
            /* un guardado no está a salvo hasta llegar a la SD */
            int failed = fd->written && (fflush(fd->f) || fsync(fileno(fd->f)));
            if (fclose(fd->f)) failed = 1;
            fd->f = NULL;
            if (fd->stale) {
                if (fd->error || failed) result = FS_ENOSPC;
            } else if (fd->written) {
                if (failed) {
                    fd->error = fd->bad = 1;
                    fd->bad_from = 0;
                    fd->bad_to = UINT32_MAX;
                }
                if (fd->error) retire_others(fd->host, fd);
                if (!bad_mark(fd->host, fd->bad, fd->bad_from, fd->bad_to) || fd->error)
                    result = FS_ENOSPC;
            } else if (failed) result = FS_ENOSPC;
        }
        if (fd) fd->kind = D_FREE;
        break;
    case 3: case 4: /* read / write */
        if (fd && fd->kind == D_FILE && fd->f) {
            uint32_t buf = R32(a + 0x0C), len = R32(a + 0x10);
            if (cmd == 3) result = (int32_t)fread(pn_host(buf), 1, len, fd->f);
            else {
                if (fd->stale || other_writer(fd->host, fd)) {
                    fd->stale = fd->error = 1;
                    result = FS_ENOSPC;
                    break;
                }
                if (!len) { result = fd->error ? FS_ENOSPC : 0; break; }
                int ready = !fd->error;
                if (!fd->written) {
                    /* Tomar el estado vigente al escribir y reservar la marca
                     * ANTES de modificar el temporal, una vez por apertura. */
                    fd->bad = bad_get(fd->host, &fd->bad_from, &fd->bad_to);
                    fd->covered = fd->bad_from;
                    fd->written = 1;
                    ready = bad_store(fd->host, 1, 0, UINT32_MAX);
                }
                long at = ftell(fd->f);
                uint32_t pos = at < 0 ? 0u : (uint32_t)at;
                int invalid = at < 0 || (uint64_t)at + len >= UINT32_MAX;
                size_t w = ready && !invalid ? fwrite(pn_host(buf), 1, len, fd->f) : 0;
                if (w < len || fflush(fd->f) != 0 || ferror(fd->f)) {
                    /* SD llena o error de E/S: no fingir que se escribió. El error
                     * queda en el descriptor hasta cerrar, y el tramo queda marcado
                     * en disco ya (por si se corta la corriente). */
                    fd->error = 1;
                    retire_others(fd->host, fd);
                    uint32_t end = invalid ? UINT32_MAX : pos + len;
                    if (!fd->bad) { fd->bad = 1; fd->bad_from = pos; fd->bad_to = end; }
                    else { if (pos < fd->bad_from) fd->bad_from = pos; if (end > fd->bad_to) fd->bad_to = end; }
                    fd->covered = fd->bad_from;
                    bad_mark(fd->host, 1, fd->bad_from, fd->bad_to);
                    result = FS_ENOSPC;
                } else {
                    result = fd->error ? FS_ENOSPC : (int32_t)w;
                    /* ¿esta escritura rehace el tramo pendiente, sin dejar huecos? */
                    if (fd->bad && fd->bad_to != UINT32_MAX && !fd->error && pos <= fd->covered && pos + (uint32_t)w > fd->covered) {
                        fd->covered = pos + (uint32_t)w;
                        if (fd->covered >= fd->bad_to) fd->bad = 0;
                    }
                }
                long now_at = ftell(fd->f);
                if (now_at > fd->size) fd->size = now_at;
            }
        } else result = -4;
        break;
    case 5: /* seek */
        if (fd && fd->kind == D_FILE && fd->f) {
            int wh = (int)R32(a + 0x10);
            fseek(fd->f, (long)(int32_t)R32(a + 0x0C), wh == 0 ? SEEK_SET : wh == 1 ? SEEK_CUR : SEEK_END);
            result = (int32_t)ftell(fd->f);
        } else result = -4;
        break;
    case 6: { /* ioctl */
        uint32_t ic = R32(a + 0x0C), in = R32(a + 0x10), out = R32(a + 0x18), outlen = R32(a + 0x1C);
        if (!fd) { result = -4; break; }
        switch (fd->kind) {
        case D_DI: result = di_ioctl(ic, in, out, outlen); break;
        case D_FS: result = fs_ioctl(ic, in, out, outlen); break;
        case D_FILE:
            if (ic == 11 && outlen >= 8) { /* GetFileStats: tamaño real, también tras escribir */
                struct stat st;
                fflush(fd->f);
                if (fstat(fileno(fd->f), &st) == 0) fd->size = (long)st.st_size;
                W32(out, (uint32_t)fd->size);
                W32(out + 4, (uint32_t)ftell(fd->f));
            }
            result = 0;
            break;
        case D_STM_EVT: case D_NULL_HOLD: return 0; /* retenida */
        default: result = 0; break;
        }
        break;
    }
    case 7: { /* ioctlv */
        uint32_t ic = R32(a + 0x0C), nin = R32(a + 0x10), nio = R32(a + 0x14), vec = R32(a + 0x18);
        if (!fd) { result = -4; break; }
        switch (fd->kind) {
        case D_FS: result = fs_ioctlv(ic, nin, nio, vec); break;
        case D_ES: result = es_ioctlv(ic, nin, nio, vec); break;
        case D_DI:
            if (ic == 0x8B) { /* OpenPartition: la extracción ya es la partición */
                result = 1;
                if (nio >= 1) {
                    uint32_t tmd = R32(vec + 8 * nin), tl = R32(vec + 8 * nin + 4);
                    /* el TMD de verdad si la extracción lo trae: el SDK lee
                     * de ahí el IOS que pide el juego */
                    if (tmd && tl) {
                        memset(pn_host(tmd), 0, tl);
                        disc_tmd(pn_host(tmd), tl);
                    }
                }
            } else result = 1;
            break;
        case D_NULL_HOLD: return 0;
        case D_BT: {
            int32_t r = bt_ioctlv(a, ic, nin, nio, vec);
            if (r == INT32_MIN) return 0; /* retenida (o ya respondida en la cola) */
            result = r;
            break;
        }
        default: result = 0; break;
        }
        break;
    }
    default: result = -4; break;
    }
    W32(a + 4, (uint32_t)result);
    W32(a + 8, cmd);
    W32(a + 0, 8); /* IPC_REPLY */
    return 1;
}

static void queue_reply(uint32_t a) {
    if (q_count < QCAP) replies[(q_head + q_count++) % QCAP] = a;
    else fprintf(stderr, "ios: cola de respuestas llena, se pierde la de %08X\n", (unsigned)a);
}

/* hay respuestas o eventos por entregar: el reloj no debe saltar */
int ios_busy(void) { return q_count || reply_in_flight || (bt_ev_count && bt_intr_count) || ios_irq_pending(); }

int ios_tick(void) {
    bt_flush();
    /* como Dolphin (IsReady): la siguiente respuesta solo sale cuando el PPC
     * terminó con la anterior y con el acuse (Y1, Y2 y la bandera limpios) */
    if (!reply_in_flight && q_count && !(ctrl & (Y1 | Y2)) && !(irq_flag & IRQ_IPC)) {
        ipc_delivered++;
        if (ipc_focus) {
            ipc_focus--;
            fprintf(stderr, "ipc: entrega %08X (orden %u, resultado %d)\n", (unsigned)replies[q_head],
                    (unsigned)R32(replies[q_head] + 8), (int)(int32_t)R32(replies[q_head] + 4));
        }
        armmsg = replies[q_head];
        q_head = (q_head + 1) % QCAP;
        q_count--;
        ctrl |= Y1;
        reply_in_flight = 1;
        ipc_level();
    }
    return ios_irq_pending();
}

/* ---- MMIO ----------------------------------------------------------------------------- */
uint32_t ios_hw_read(unsigned off, unsigned size) {
    uint32_t v;
    switch (off & ~3u) {
    case 0x00: v = ppcmsg; break;
    case 0x04: v = ctrl; break;
    case 0x08: v = armmsg; break;
    case 0x30: v = irq_flag; break;
    case 0x34: v = irq_mask; break;
    case 0x10: { static uint32_t t; v = (t += 64); break; } /* HW_TIMER: siempre avanza */
    default: v = hw_regs[(off & 0x3FF) / 4]; break;
    }
    unsigned sh = (4 - size - (off & 3)) * 8;
    return size == 4 ? v : (v >> sh) & ((1u << (8 * size)) - 1u);
}

void ios_hw_write(unsigned off, uint32_t value, unsigned size) {
    if (size != 4) { /* los registros de IPC se escriben con stw; lo demás se guarda */
        hw_regs[(off & 0x3FF) / 4] = value;
        return;
    }
    switch (off) {
    case 0x00: ppcmsg = value; break;
    case 0x04: {
        if (ipc_focus) {
            ipc_focus--;
            fprintf(stderr, "ipc: ctrl <- %02X (antes %02X, bandera %X, cola %d)\n", (unsigned)value, (unsigned)ctrl,
                    (unsigned)irq_flag, q_count);
        }
        if (value & X1) ipc_x1++;
        if (value & Y1) { ctrl &= ~(uint32_t)Y1; reply_in_flight = 0; }
        if (value & Y2) ctrl &= ~(uint32_t)Y2;
        ctrl = (ctrl & ~(uint32_t)(IY1 | IY2)) | (value & (IY1 | IY2));
        if (value & X2) reply_in_flight = 0;
        if (value & X1) {
            /* acuse inmediato; la respuesta llega en el siguiente tick */
            ctrl |= Y2;
            if (handle(ppcmsg)) queue_reply(ppcmsg);
        }
        ipc_level();
        break;
    }
    case 0x30:
        if (value & irq_flag & IRQ_IPC) ipc_cleared++;
        irq_flag &= ~value;
        ipc_level();
        if (ipc_focus) {
            ipc_focus--;
            fprintf(stderr, "ipc: bandera <- borrar %08X (queda %X, ctrl %02X)\n", (unsigned)value, (unsigned)irq_flag,
                    (unsigned)ctrl);
        }
        break;
    case 0x34: irq_mask = value; ipc_level(); break;
    default: hw_regs[(off & 0x3FF) / 4] = value; break;
    }
}
