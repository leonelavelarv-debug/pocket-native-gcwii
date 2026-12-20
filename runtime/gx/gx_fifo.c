/* gx_fifo.c — el procesador de comandos (CP) de Flipper/Hollywood.
 *
 * Pocket Native GC/Wii — GPL-3.0-or-later.
 * Formato de comandos según YAGCD y la documentación pública de libogc.
 *
 * Los comandos llegan como bytes big-endian. Un comando puede quedar
 * partido entre dos vaciados del gather pipe; lo que sobra se guarda en
 * `carry` y se completa con la siguiente entrega. Como el gather pipe se
 * vacía cada 64 KiB, casi todo se procesa directamente sin copiar.
 */
#include "gx.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

GxState gx;
static GxBackend backend;

static uint8_t* carry;
static size_t carry_len, carry_cap;
static uint8_t* vbuf; /* vértices decodificados */
static size_t vbuf_cap;
static int dl_depth;

static inline uint16_t be16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }
static inline uint32_t be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void noop_draw(const GxDraw* d) { (void)d; }
static void noop_void(void) {}
static void noop_bp(uint32_t r, uint32_t o) { (void)r; (void)o; }

void gx_init(const GxBackend* b) {
    memset(&gx, 0, sizeof(gx));
    gx.bp_mask = 0xFFFFFFu;
    gx.dirty = GX_DIRTY_ALL;
    backend.draw = b && b->draw ? b->draw : noop_draw;
    backend.efb_copy = b && b->efb_copy ? b->efb_copy : noop_void;
    backend.bp_written = b && b->bp_written ? b->bp_written : noop_bp;
    backend.sync_point = b && b->sync_point ? b->sync_point : noop_void;
    carry_len = 0;
}

/* ---- registros --------------------------------------------------------- */
void gx_load_cp(uint8_t reg, uint32_t v) {
    switch (reg & 0xF0) {
    /* 0.2.43: solo se marca sucio si el valor cambia; reenviar lo mismo (muy
     * común) ya no corta el lote de dibujos ni vuelve a subir los uniformes */
    case 0x30: if (gx.cp_matindex_a != v) { gx.cp_matindex_a = v; gx.dirty |= GX_DIRTY_MATRICES; } return;
    case 0x40: if (gx.cp_matindex_b != v) { gx.cp_matindex_b = v; gx.dirty |= GX_DIRTY_MATRICES; } return;
    case 0x50: gx.cp_vcd_lo = v; gx.dirty |= GX_DIRTY_VTXFMT; return;
    case 0x60: gx.cp_vcd_hi = v; gx.dirty |= GX_DIRTY_VTXFMT; return;
    case 0x70: gx.cp_vat_a[reg & 7] = v; gx.dirty |= GX_DIRTY_VTXFMT; return;
    case 0x80: gx.cp_vat_b[reg & 7] = v; gx.dirty |= GX_DIRTY_VTXFMT; return;
    case 0x90: gx.cp_vat_c[reg & 7] = v; gx.dirty |= GX_DIRTY_VTXFMT; return;
    case 0xA0: gx.cp_array_base[reg & 15] = v & 0x3FFFFFFFu; return;
    case 0xB0: gx.cp_array_stride[reg & 15] = v & 0xFFu; return;
    default: return;
    }
}

void gx_load_xf(uint16_t addr, const uint32_t* values, unsigned count) {
    for (unsigned i = 0; i < count; i++, addr++) {
        uint32_t v = values[i];
        if (addr < 0x800) {
            uint32_t was;
            memcpy(&was, &gx.xf_mem[addr], 4);
            if (was == v) continue;
            memcpy(&gx.xf_mem[addr], &v, 4);
            gx.dirty |= addr < 0x600 ? GX_DIRTY_MATRICES : GX_DIRTY_LIGHTS;
        } else if (addr >= 0x1000 && addr < 0x1100) {
            if (gx.xf_regs[addr - 0x1000] == v) continue;
            gx.xf_regs[addr - 0x1000] = v;
            unsigned r = addr - 0x1000;
            if (r >= 0x1A && r <= 0x1F) gx.dirty |= GX_DIRTY_VIEWPORT;
            else if (r >= 0x20 && r <= 0x26) gx.dirty |= GX_DIRTY_VIEWPORT;
            else if (r >= 0x18 && r <= 0x19) gx.dirty |= GX_DIRTY_MATRICES;
            else gx.dirty |= GX_DIRTY_TEXGEN | GX_DIRTY_LIGHTS;
        }
    }
}

static void tlut_load(void) {
    uint32_t src = (gx.bp[0x64] & 0x1FFFFFu) << 5;
    uint32_t tmem = (gx.bp[0x65] & 0x3FFu) << 9;
    uint32_t bytes = ((gx.bp[0x65] >> 10) & 0x7FFu) * 32u;
    if (tmem + bytes > sizeof(gx.tmem)) bytes = (uint32_t)sizeof(gx.tmem) - tmem;
    const uint8_t* p = gx_guest_ptr(src);
    if (p) memcpy(gx.tmem + tmem, p, bytes);
    gx.tlut_gen++;
    gx.dirty |= GX_DIRTY_TEXTURES;
}

void gx_load_bp(uint32_t value) {
    uint32_t reg = value >> 24;
    uint32_t data = value & 0xFFFFFFu;
    if (reg == 0xFE) {
        gx.bp_mask = data;
        return;
    }
    uint32_t old = gx.bp[reg];
    gx.bp[reg] = (old & ~gx.bp_mask) | (data & gx.bp_mask);
    gx.bp_mask = 0xFFFFFFu;

    const int same = gx.bp[reg] == old;
    switch (reg) {
    case 0x00: if (!same) gx.dirty |= GX_DIRTY_TEV | GX_DIRTY_PE | GX_DIRTY_TEXGEN; break;
    case 0x20: case 0x21: case 0x59: if (!same) gx.dirty |= GX_DIRTY_SCISSOR; break;
    case 0x40: case 0x41: case 0x42: case 0x43: if (!same) gx.dirty |= GX_DIRTY_PE; break;
    case 0x45: gx.draw_done = 1; gx_draw_done_seen++; backend.sync_point(); break;
    case 0x47: /* PE_TOKEN: solo el valor */
    case 0x48: /* PE_TOKEN_INT: valor + interrupción si está habilitada */
        gx.pe_token = data & 0xFFFFu;
        gx.token_hit = 1;
        gx.token_irq = reg == 0x48;
        backend.sync_point();
        break;
    case 0x52: backend.efb_copy(); break;
    case 0x65: tlut_load(); break;
    case 0x66: /* TEXINVALIDATE: cada escritura cuenta, aunque se repita */
        gx.tex_gen++;
        gx.dirty |= GX_DIRTY_TEXTURES;
        break;
    default:
        if (same) break;
        if ((reg >= 0x28 && reg <= 0x2F) || (reg >= 0xC0 && reg <= 0xFD) || (reg >= 0x10 && reg <= 0x1F))
            gx.dirty |= GX_DIRTY_TEV;
        else if (reg >= 0x80 && reg <= 0xBB)
            gx.dirty |= GX_DIRTY_TEXTURES;
        else if (reg >= 0x30 && reg <= 0x3F)
            gx.dirty |= GX_DIRTY_TEXGEN;
        break;
    }
    backend.bp_written(reg, old);
}

/* LOAD_INDX_A..D: copia filas de una tabla en RAM a memoria XF. */
static void load_indexed(unsigned which, uint32_t v) {
    unsigned index = v >> 16, size = ((v >> 12) & 0xF) + 1, addr = v & 0xFFF;
    uint32_t base = gx.cp_array_base[12 + which], stride = gx.cp_array_stride[12 + which];
    const uint8_t* p = gx_guest_ptr(base + index * stride);
    if (!p) return;
    uint32_t words[16];
    for (unsigned i = 0; i < size; i++) words[i] = be32(p + 4 * i);
    gx_load_xf((uint16_t)addr, words, size);
}

/* ---- dibujo ------------------------------------------------------------- */
uint64_t gx_vtx_sampled_ns, gx_vtx_sampled_calls;
static unsigned vtx_tick;
static void draw(uint8_t cmd, unsigned count, const uint8_t* src, size_t bytes) {
    unsigned vat = cmd & 7u;
    const GxHostFormat* fmt = gx_host_format(vat);
    size_t need = (size_t)count * fmt->stride;
    if (need > vbuf_cap) {
        vbuf_cap = need + need / 2 + 4096;
        vbuf = realloc(vbuf, vbuf_cap);
        if (!vbuf) { vbuf_cap = 0; return; }
    }
    size_t used;
    if (__builtin_expect((++vtx_tick & 15u) == 0, 0)) { /* 1 de cada 16: cuánto cuesta leer vértices */
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        used = gx_decode_vertices(vat, src, count, vbuf);
        clock_gettime(CLOCK_MONOTONIC, &b);
        gx_vtx_sampled_ns += (uint64_t)(b.tv_sec - a.tv_sec) * 1000000000ull + (uint64_t)b.tv_nsec - (uint64_t)a.tv_nsec;
        gx_vtx_sampled_calls++;
    } else {
        used = gx_decode_vertices(vat, src, count, vbuf);
    }
    (void)bytes;
    (void)used;
    GxDraw d = {.primitive = cmd & 0xF8u, .vat = (uint8_t)vat, .count = (uint16_t)count, .fmt = fmt, .vertices = vbuf};
    gx.prims++;
    gx.verts += count;
    backend.draw(&d);
}

/* Procesa todos los comandos completos de [p, p+n). Devuelve los bytes
 * consumidos (menos que n si el último comando está incompleto). */
static size_t parse(const uint8_t* p, size_t n) {
    size_t i = 0;
    while (i < n) {
        uint8_t cmd = p[i];
        size_t left = n - i;
        switch (cmd) {
        case 0x00: /* NOP */
        case 0x48: /* invalidar caché de vértices */
            i += 1;
            continue;
        case 0x08: /* LOAD_CP_REG */
            if (left < 6) return i;
            gx_load_cp(p[i + 1], be32(p + i + 2));
            i += 6;
            continue;
        case 0x10: { /* LOAD_XF_REG */
            if (left < 5) return i;
            uint32_t h = be32(p + i + 1);
            unsigned count = (h >> 16) + 1, addr = h & 0xFFFF;
            if (left < 5 + 4u * count) return i;
            uint32_t words[64];
            for (unsigned done = 0; done < count;) {
                unsigned chunk = count - done > 64 ? 64 : count - done;
                for (unsigned k = 0; k < chunk; k++) words[k] = be32(p + i + 5 + 4 * (done + k));
                gx_load_xf((uint16_t)(addr + done), words, chunk);
                done += chunk;
            }
            i += 5 + 4u * count;
            continue;
        }
        case 0x20: case 0x28: case 0x30: case 0x38: /* LOAD_INDX_A..D */
            if (left < 5) return i;
            load_indexed((cmd - 0x20u) >> 3, be32(p + i + 1));
            i += 5;
            continue;
        case 0x40: /* CALL_DL */
            if (left < 9) return i;
            gx_run_display_list(be32(p + i + 1), be32(p + i + 5));
            i += 9;
            continue;
        case 0x44: /* desconocido (lo usan algunos SDK), 1 byte */
            i += 1;
            continue;
        case 0x61: /* LOAD_BP_REG */
            if (left < 5) return i;
            gx_load_bp(be32(p + i + 1));
            i += 5;
            continue;
        default:
            if (cmd >= 0x80 && cmd < 0xC0) {
                if (left < 3) return i;
                unsigned count = be16(p + i + 1);
                size_t vsize = gx_vertex_size(cmd & 7u);
                size_t bytes = (size_t)count * vsize;
                if (left < 3 + bytes) return i;
                if (count) draw(cmd, count, p + i + 3, bytes);
                i += 3 + bytes;
                continue;
            }
            /* comando desconocido: el hardware real se colgaría; aquí se
             * descarta un byte para resincronizar y se avisa una vez */
            {
                static int warned;
                if (!warned++) fprintf(stderr, "gx: comando desconocido %02X\n", cmd);
            }
            i += 1;
            continue;
        }
    }
    return i;
}

volatile unsigned long long gx_draw_done_seen;

/* Para el latido: bytes esperando a completar un comando y cuál es. Si un
 * dibujo pide más bytes de los que llegan (tamaño de vértice mal calculado),
 * el analizador se queda esperando y se traga lo que venga detrás (por
 * ejemplo el BP 0x45 de GXDrawDone). Se lee desde otro hilo: es una pista. */
void gx_fifo_state(size_t* pending, unsigned* cmd, size_t* need) {
    size_t n = carry_len;
    *pending = n;
    *cmd = n ? carry[0] : 0;
    *need = 0;
    if (n >= 3 && carry[0] >= 0x80 && carry[0] < 0xC0)
        *need = 3 + (size_t)be16(carry + 1) * gx_vertex_size(carry[0] & 7u);
}

void gx_fifo_feed(const uint8_t* data, size_t size) {
    if (carry_len == 0) {
        size_t used = parse(data, size);
        if (used == size) return;
        data += used;
        size -= used;
    }
    /* añadir al resto pendiente */
    if (carry_len + size > carry_cap) {
        carry_cap = (carry_len + size) * 2 + 4096;
        carry = realloc(carry, carry_cap);
        if (!carry) { carry_cap = carry_len = 0; return; }
    }
    memcpy(carry + carry_len, data, size);
    carry_len += size;
    size_t used = parse(carry, carry_len);
    memmove(carry, carry + used, carry_len - used);
    carry_len -= used;
}

void gx_run_display_list(uint32_t address, uint32_t size) {
    if (dl_depth > 4) return; /* el hardware no anida más que eso */
    const uint8_t* p = gx_guest_ptr(address & 0x3FFFFFFFu);
    if (!p) return;
    dl_depth++;
    parse(p, size); /* una lista siempre trae comandos completos */
    dl_depth--;
}
