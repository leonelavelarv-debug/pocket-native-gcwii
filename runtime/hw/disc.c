/* disc.c — lectura del disco del juego.
 *
 * Pocket Native GC/Wii — GPL-3.0-or-later.
 *
 * Dos formas:
 *  - Imagen ISO/GCM de GameCube sin comprimir: se lee directo.
 *  - Carpeta extraída con Dolphin ("Extraer disco completo"), de GameCube
 *    o de la partición de juego de Wii (DATA/): sys/boot.bin, sys/main.dol,
 *    sys/fst.bin y files/. Una lectura por desplazamiento de disco se
 *    traduce al archivo que la contiene usando la FST.
 * RVZ, WBFS, CISO e ISO de Wii (cifradas) se convierten en la PC con el kit.
 */
#define _GNU_SOURCE
#include "hw.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

typedef struct Span {
    uint64_t offset;
    uint32_t size;
    char* path;
    int warned; /* ya se avisó de que falta o está corto */
} Span;

static FILE* iso;
static Span* spans;
static unsigned nspans;
static char game_id[7];
static char root[1024];
static int wii_shift;

static uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

static uint8_t* slurp(const char* path, size_t* size) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t* d = malloc((size_t)n + 1);
    if (d && fread(d, 1, (size_t)n, f) != (size_t)n) { free(d); d = NULL; }
    fclose(f);
    if (size) *size = (size_t)n;
    return d;
}

static void add_span(uint64_t off, uint32_t size, const char* path) {
    spans = realloc(spans, (nspans + 1) * sizeof *spans);
    spans[nspans].offset = off;
    spans[nspans].size = size;
    spans[nspans].path = strdup(path);
    nspans++;
}

static int span_cmp(const void* a, const void* b) {
    const Span* x = a; const Span* y = b;
    return x->offset < y->offset ? -1 : x->offset > y->offset;
}

/* Recorre la FST: cada entrada es de 12 bytes; los directorios dicen dónde
 * termina su contenido. Construye "files/ruta/al/archivo" por cada archivo. */
static void walk_fst(const uint8_t* fst, size_t fst_size) {
    uint32_t count = be32(fst + 8);
    if ((size_t)count * 12 > fst_size) return;
    const char* names = (const char*)fst + count * 12;
    char path[2048];
    uint32_t dir_end[64];
    size_t dir_len[64];
    int depth = 0;
    snprintf(path, sizeof path, "%s/files", root);
    size_t base_len = strlen(path);
    dir_len[0] = base_len;
    dir_end[0] = count;
    for (uint32_t i = 1; i < count; i++) {
        while (depth > 0 && i >= dir_end[depth]) depth--;
        const uint8_t* e = fst + 12 * i;
        uint32_t name_off = be32(e) & 0xFFFFFF;
        int is_dir = e[0] != 0;
        path[dir_len[depth]] = 0;
        size_t len = strlen(path);
        snprintf(path + len, sizeof path - len, "/%s", names + name_off);
        if (is_dir) {
            if (depth < 63) {
                depth++;
                dir_end[depth] = be32(e + 8);
                dir_len[depth] = strlen(path);
            }
        } else {
            add_span((uint64_t)be32(e + 4) << wii_shift, be32(e + 8), path);
        }
    }
}

int disc_open(const char* p) {
    struct stat st;
    if (stat(p, &st) != 0) return -1;
    if (S_ISREG(st.st_mode)) {
        iso = fopen(p, "rb");
        if (!iso) return -1;
        uint8_t h[0x20];
        if (fread(h, 1, sizeof h, iso) != sizeof h) return -1;
        if (be32(h + 0x18) == 0x5D1C9EA3u) {
            fprintf(stderr, "disc: ISO de Wii cifrada. Extrae la partición con Dolphin o con el kit.\n");
            return -1;
        }
        memcpy(game_id, h, 6);
        return 0;
    }
    /* carpeta: aceptar tanto la raíz de la extracción como DATA/ */
    snprintf(root, sizeof root, "%s", p);
    char probe[1100];
    snprintf(probe, sizeof probe, "%s/sys/boot.bin", root);
    if (stat(probe, &st) != 0) {
        snprintf(root, sizeof root, "%s/DATA", p);
        snprintf(probe, sizeof probe, "%s/sys/boot.bin", root);
        if (stat(probe, &st) != 0) return -1;
    }
    size_t n;
    uint8_t* boot = slurp(probe, &n);
    if (!boot || n < 0x440) return -1;
    memcpy(game_id, boot, 6);
    wii_shift = be32(boot + 0x18) == 0x5D1C9EA3u ? 2 : 0;
    uint64_t dol_off = (uint64_t)be32(boot + 0x420) << wii_shift, fst_off = (uint64_t)be32(boot + 0x424) << wii_shift;
    free(boot);
    char path[1100];
    snprintf(path, sizeof path, "%s/sys/boot.bin", root); add_span(0, 0x440, path);
    snprintf(path, sizeof path, "%s/sys/bi2.bin", root); add_span(0x440, 0x2000, path);
    snprintf(path, sizeof path, "%s/sys/apploader.img", root);
    if (stat(path, &st) == 0) add_span(0x2440, (uint32_t)st.st_size, path);
    snprintf(path, sizeof path, "%s/sys/main.dol", root);
    if (stat(path, &st) != 0 || st.st_size < 0x100) {
        /* sin DOL no hay juego: antes quedaba un hueco de ceros y se "arrancaba" en PC 0 */
        fprintf(stderr, "disco: falta %s (¿extracción incompleta?)\n", path);
        return -1;
    }
    add_span(dol_off, (uint32_t)st.st_size, path);
    snprintf(path, sizeof path, "%s/sys/fst.bin", root);
    uint8_t* fst = slurp(path, &n);
    if (!fst) return -1;
    add_span(fst_off, (uint32_t)n, path);
    walk_fst(fst, n);
    free(fst);
    qsort(spans, nspans, sizeof *spans, span_cmp);
    return 0;
}

static const Span* last_span;
static unsigned files_logged;
unsigned long long disc_reads, disc_bytes;
int disc_read(uint64_t off, void* dst, uint32_t size) {
    disc_reads++;
    disc_bytes += size;
    if (iso) {
        if (fseeko(iso, (off_t)off, SEEK_SET) != 0) return -1;
        return fread(dst, 1, size, iso) == size ? 0 : -1;
    }
    uint8_t* out = dst;
    int failed = 0;
    while (size) {
        /* el último tramo que empieza antes de off */
        unsigned lo = 0, hi = nspans;
        while (lo < hi) { unsigned mid = (lo + hi) / 2; if (spans[mid].offset <= off) lo = mid + 1; else hi = mid; }
        if (lo == 0) { memset(out, 0, size); return -1; }
        Span* s = &spans[lo - 1];
        if (off < s->offset + s->size && s != last_span) {
            /* qué archivo del disco lee el juego: si la carga se queda en
             * negro, el último de la lista es donde se atascó */
            last_span = s;
            if (files_logged < 400u) {
                const char* rel = strstr(s->path, "/files/");
                fprintf(stderr, "disco: %s\n", rel ? rel + 7 : s->path);
                if (++files_logged == 400u) fprintf(stderr, "disco: (no se registran más archivos)\n");
            }
        }
        if (off >= s->offset + s->size) { /* hueco entre archivos: ceros */
            uint64_t next = lo < nspans ? spans[lo].offset : off + size;
            uint32_t gap = (uint32_t)((next - off) < size ? (next - off) : size);
            memset(out, 0, gap);
            out += gap; off += gap; size -= gap;
            continue;
        }
        uint32_t take = (uint32_t)(s->offset + s->size - off);
        if (take > size) take = size;
        FILE* f = fopen(s->path, "rb");
        size_t got = 0;
        if (f) {
            if (fseeko(f, (off_t)(off - s->offset), SEEK_SET) == 0) got = fread(out, 1, take, f);
            fclose(f);
        }
        if (got < take) {
            /* el FST dice que el archivo tiene más bytes: la extracción está
             * incompleta o dañada. Antes se rellenaba con ceros y se daba por
             * buena; ahora se avisa (una vez por archivo) y la lectura falla,
             * así el juego muestra su error de disco en vez de datos basura. */
            if (!s->warned) {
                fprintf(stderr, "disco: %s %s (faltan bytes en +0x%llX, el FST espera %u)\n", s->path,
                        f ? "está corto" : "no existe", (unsigned long long)(off - s->offset + got), s->size);
                s->warned = 1;
            }
            memset(out + got, 0, take - got);
            failed = 1;
        }
        out += take; off += take; size -= take;
    }
    return failed ? -1 : 0;
}

const char* disc_game_id(void) { return game_id; }

/* Tamaño del archivo que empieza exactamente en off (carpeta extraída), o
 * lo que queda de la imagen desde off (ISO). -1 si no se sabe. Sirve para
 * comprobar que lo que declara una cabecera cabe en lo que hay de verdad. */
int64_t disc_extent(uint64_t off) {
    if (iso) {
        struct stat st;
        if (fstat(fileno(iso), &st) != 0 || (uint64_t)st.st_size < off) return -1;
        return (int64_t)((uint64_t)st.st_size - off);
    }
    for (unsigned i = 0; i < nspans; i++)
        if (spans[i].offset == off) return spans[i].size;
    return -1;
}

/* IOS que pide el juego: el TMD de la partición (system_version en 0x184,
 * 0x00000001_000000NN = IOSNN). Dolphin lo deja en DATA/tmd.bin al extraer.
 * 0 si no hay TMD legible (ISO o carpeta sin él). */
uint32_t disc_tmd_ios(void) {
    if (iso || !root[0]) return 0;
    char path[1100];
    snprintf(path, sizeof path, "%s/tmd.bin", root);
    size_t n = 0;
    uint8_t* tmd = slurp(path, &n);
    uint32_t ios = 0;
    if (tmd && n >= 0x18C && be32(tmd + 0x184) == 1u) ios = be32(tmd + 0x188);
    free(tmd);
    return ios < 256u ? ios : 0;
}

/* Copia el TMD de la partición (DATA/tmd.bin) en dst; devuelve los bytes
 * copiados, 0 si no hay. */
uint32_t disc_tmd(void* dst, uint32_t max) {
    if (iso || !root[0]) return 0;
    char path[1100];
    snprintf(path, sizeof path, "%s/tmd.bin", root);
    size_t n = 0;
    uint8_t* tmd = slurp(path, &n);
    uint32_t k = tmd ? (uint32_t)(n < max ? n : max) : 0;
    if (k) memcpy(dst, tmd, k);
    free(tmd);
    return k;
}

void disc_close(void) {
    if (iso) fclose(iso);
    iso = NULL;
    for (unsigned i = 0; i < nspans; i++) free(spans[i].path);
    free(spans);
    spans = NULL;
    nspans = 0;
}
