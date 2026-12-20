#!/usr/bin/env python3
"""pnwii.py — herramientas del kit para juegos de Wii (Pocket Native GC/Wii).

  u8        extrae un archivo U8 (.arc), comprimido o no con Yaz0
  relbase   elige dónde van los RELs (a menos de 32 MiB del DOL)
  relpack   reubica cada REL a su dirección fija (la que le dio DolRecomp)
            y los junta en rels.bin para el runtime
  relglue   escribe el C que une los RELs recompilados con el runtime
  sigscan   encuentra funciones del SDK (OSLink, KPADReadEx...) en un DOL
            sin símbolos: firmas de Dolphin + desplazamiento contra los
            símbolos de la versión de EE. UU. (zeldaret/ss, CC0)

GPL-3.0-or-later. No trae datos de ningún juego: todo se lee de tu disco.
"""
import argparse
from collections import Counter
import re
import struct
import sys
from pathlib import Path


# ------------------------------------------------------------------ Yaz0 / U8
def yaz0(data):
    if data[:4] != b"Yaz0":
        return data
    size = struct.unpack(">I", data[4:8])[0]
    out = bytearray()
    src = 16
    while len(out) < size:
        code = data[src]
        src += 1
        for bit in range(7, -1, -1):
            if len(out) >= size:
                break
            if code & (1 << bit):
                out.append(data[src])
                src += 1
            else:
                b1, b2 = data[src], data[src + 1]
                src += 2
                dist = ((b1 & 0x0F) << 8 | b2) + 1
                n = b1 >> 4
                if n == 0:
                    n = data[src] + 0x12
                    src += 1
                else:
                    n += 2
                for _ in range(n):
                    out.append(out[-dist])
    return bytes(out)


def u8_extract(arc, out):
    data = yaz0(Path(arc).read_bytes())
    magic, root, hsize, _ = struct.unpack(">IIII", data[:16])
    if magic != 0x55AA382D:
        sys.exit(f"{arc}: no es un archivo U8")
    count = struct.unpack(">I", data[root + 8:root + 12])[0]
    strings = root + count * 12
    out = Path(out)
    stack = [(count, out)]
    written = 0
    for i in range(1, count):
        while stack and i >= stack[-1][0]:
            stack.pop()
        t_name, off, size = struct.unpack(">III", data[root + 12 * i:root + 12 * i + 12])
        is_dir = t_name >> 24
        name_off = t_name & 0xFFFFFF
        end = data.index(b"\0", strings + name_off)
        name = data[strings + name_off:end].decode("ascii", "replace")
        parent = stack[-1][1] if stack else out
        if is_dir:
            (parent / name).mkdir(parents=True, exist_ok=True)
            stack.append((size, parent / name))
        else:
            parent.mkdir(parents=True, exist_ok=True)
            (parent / name).write_bytes(yaz0(data[off:off + size]))
            written += 1
    print(f"u8: {written} archivos en {out}")


# ------------------------------------------------------------------ RELs
class Rel:
    def __init__(self, path, base):
        self.path = Path(path)
        self.data = bytearray(yaz0(self.path.read_bytes()))
        d = self.data
        (self.id, _, _, self.nsec, self.sec_info, _, _, self.version) = struct.unpack(">IIIIIIII", d[0:32])
        (self.bss_size, self.rel_off, self.imp_off, self.imp_size) = struct.unpack(">IIII", d[32:48])
        self.bss_align = struct.unpack(">I", d[0x44:0x48])[0] if len(d) >= 0x48 and self.version >= 2 else 4
        self.fix_size = struct.unpack(">I", d[0x48:0x4C])[0] if self.version >= 3 else len(d)
        if not self.fix_size or self.fix_size > len(d):
            self.fix_size = len(d)
        self.base = base
        self.sections = []  # (desplazamiento en archivo o None si bss, tamaño, dirección)
        bss = align(base + self.fix_size, self.bss_align or 4)
        for s in range(self.nsec):
            raw, size = struct.unpack(">II", d[self.sec_info + 8 * s:self.sec_info + 8 * s + 8])
            off = raw & ~1
            if size and off == 0 and not (raw & 1):
                self.sections.append((None, size, bss))
                bss = align(bss + size, self.bss_align or 4)
            else:
                self.sections.append((off, size, base + off if size else 0))


def align(v, a):
    return (v + a - 1) & ~(a - 1) if a > 1 else v


def relocate(mod, modules):
    d = mod.data
    for i in range(mod.imp_size // 8):
        imp_mod, rel_off = struct.unpack(">II", d[mod.imp_off + 8 * i:mod.imp_off + 8 * i + 8])
        target = modules.get(imp_mod) if imp_mod else None
        if imp_mod and target is None:
            print(f"  aviso: el módulo {mod.id} importa del {imp_mod}, que no está")
            continue
        pos, cur, k = 0, 0, rel_off
        while True:
            off, typ, sec, add = struct.unpack(">HBBI", d[k:k + 8])
            k += 8
            if typ == 203:  # R_DOLPHIN_END
                break
            if typ == 202:  # R_DOLPHIN_SECTION
                cur, pos = sec, 0
                continue
            pos += off
            if typ == 201:  # R_DOLPHIN_NOP
                continue
            S = add if imp_mod == 0 else target.sections[sec][2] + add
            foff = mod.sections[cur][0] + pos
            P = mod.sections[cur][2] + pos
            if typ == 1:  # ADDR32
                struct.pack_into(">I", d, foff, S & 0xFFFFFFFF)
            elif typ == 2:  # ADDR24
                ins = struct.unpack(">I", d[foff:foff + 4])[0]
                struct.pack_into(">I", d, foff, (ins & 0xFC000003) | (S & 0x03FFFFFC))
            elif typ == 3:  # ADDR16
                struct.pack_into(">H", d, foff, S & 0xFFFF)
            elif typ == 4:  # ADDR16_LO
                struct.pack_into(">H", d, foff, S & 0xFFFF)
            elif typ == 5:  # ADDR16_HI
                struct.pack_into(">H", d, foff, (S >> 16) & 0xFFFF)
            elif typ == 6:  # ADDR16_HA
                struct.pack_into(">H", d, foff, ((S + 0x8000) >> 16) & 0xFFFF)
            elif typ in (7, 8, 9):  # ADDR14
                ins = struct.unpack(">I", d[foff:foff + 4])[0]
                struct.pack_into(">I", d, foff, (ins & 0xFFFF0003) | (S & 0xFFFC))
            elif typ == 10:  # REL24
                ins = struct.unpack(">I", d[foff:foff + 4])[0]
                struct.pack_into(">I", d, foff, (ins & 0xFC000003) | ((S - P) & 0x03FFFFFC))
            elif typ in (11, 12, 13):  # REL14
                ins = struct.unpack(">I", d[foff:foff + 4])[0]
                struct.pack_into(">I", d, foff, (ins & 0xFFFF0003) | ((S - P) & 0xFFFC))
            else:
                print(f"  aviso: tipo de reubicación {typ} sin soporte en el módulo {mod.id}")


def parse_bases(log):
    bases = {}
    for line in Path(log).read_text(errors="replace").splitlines():
        m = re.search(r"module (\d+): (.+?) -> base 0x([0-9A-Fa-f]+)", line)
        if m:
            bases[m.group(2).strip()] = int(m.group(3), 16)
    return bases


def relpack(log, out):
    bases = parse_bases(log)
    if not bases:
        sys.exit("relpack: el registro de DolRecomp no tiene líneas 'module N: ... -> base'")
    modules = {}
    for path, base in bases.items():
        r = Rel(path, base)
        modules[r.id] = r
    for r in modules.values():
        relocate(r, modules)
    with open(out, "wb") as f:
        f.write(b"PNRL" + struct.pack(">I", len(modules)))
        order = sorted(modules.values(), key=lambda r: r.id)
        for r in order:
            f.write(struct.pack(">7I", r.id, r.base, r.fix_size, r.bss_size, r.bss_align or 4, r.fix_size, 0))
        for r in order:
            f.write(bytes(r.data[:r.fix_size]))
    lo = min(r.base for r in modules.values())
    hi = max(align(r.base + r.fix_size, r.bss_align or 4) + r.bss_size for r in modules.values())
    print(f"relpack: {len(modules)} RELs, {lo:08X}-{hi:08X} ({(hi - lo) >> 20} MiB de direcciones), {out}")


def relids(src):
    """IDs de módulo, ordenados: de una carpeta de .rel (recursiva) o de un
    rels.bin. El kit compara los dos conjuntos: los recuentos pueden coincidir
    y aun así faltar o sobrar módulos."""
    p = Path(src)
    ids = []
    if p.is_dir():
        for f in sorted(p.rglob("*.rel")):
            with open(f, "rb") as h:
                ids.append(struct.unpack(">I", h.read(4))[0])
    else:
        d = p.read_bytes()
        if d[:4] != b"PNRL":
            sys.exit(f"relids: {src} no es un rels.bin")
        n = struct.unpack(">I", d[4:8])[0]
        if len(d) < 8 + 28 * n:
            sys.exit(f"relids: {src} está truncado")
        ids = [struct.unpack(">I", d[8 + 28 * i:12 + 28 * i])[0] for i in range(n)]
        need = 8 + 28 * n + sum(struct.unpack(">I", d[8 + 28 * i + 20:8 + 28 * i + 24])[0] for i in range(n))
        if len(d) < need:
            sys.exit(f"relids: {src} está truncado ({len(d)} de {need} bytes)")
    for i in sorted(ids):
        print(i)


def relbase(dol, rel_dir, align_to):
    """Dirección para el primer REL: todos deben quedar a menos de 32 MiB del
    código del DOL (alcance de un bl, REL24) y fuera de la RAM del juego.
    Preferimos justo encima de MEM1 (0x81800000); si no caben, justo debajo
    de 0x80000000. Mismo orden y espaciado que DolRecomp."""
    secs, _ = dol_text(dol)
    d0 = min(a for a, _ in secs)
    d1 = max(a + len(b) for a, b in secs)
    paths = sorted(str(p) for p in Path(rel_dir).rglob("*.rel"))
    total = 0
    for p in paths:
        data = yaz0(Path(p).read_bytes())
        bss = struct.unpack(">I", data[0x20:0x24])[0]
        total = align(total + len(data) + bss, align_to)
    reach = 0x02000000 - 0x100
    hi_end = d0 + reach
    if 0x81800000 + total <= hi_end:
        base = 0x81800000
    else:
        base = (0x80000000 - total - 0x10000) & ~(align_to - 1)
        if base < d1 - reach:
            sys.exit(f"relbase: {len(paths)} RELs ocupan {total / 1048576:.1f} MiB y no caben a 32 MiB del DOL "
                     f"({d0:08X}-{d1:08X})")
    print(f"relbase: {len(paths)} RELs, {total / 1048576:.1f} MiB, DOL {d0:08X}-{d1:08X} -> base {base:08X}",
          file=sys.stderr)
    print(f"0x{base:08X}")


def relglue(generated_rels, out_dir):
    """Un .c por REL (cada generated.h define su propia búsqueda) y una tabla."""
    root = Path(generated_rels)
    out = Path(out_dir)
    out.mkdir(parents=True, exist_ok=True)
    table = []
    for d in sorted(p for p in root.iterdir() if (p / "generated.h").exists()):
        chunks = sorted((d / "chunks").glob("chunk_*.c"))
        addrs = [int(m.group(1), 16) for c in chunks for m in [re.search(r"_([0-9A-F]{8})\.c$", c.name)] if m]
        if not addrs:
            continue
        name = re.sub(r"[^A-Za-z0-9_]", "_", d.name)
        (out / f"rel_{name}.c").write_text(
            f'#include "{d.name}/generated.h"\n#include "pn_run.h"\n'
            f"PnFunction pn_rel_find_{name}(u32 a) {{ return (PnFunction)dolrecomp_find_original(a); }}\n")
        table.append((name, min(addrs)))
    lines = ['#include "pn_run.h"']
    lines += [f"PnFunction pn_rel_find_{n}(u32 a);" for n, _ in table]
    lines.append("typedef struct { u32 start; PnFunction (*find)(u32); } PnRelFind;")
    lines.append("const PnRelFind pn_rel_table[] = {")
    lines += [f"    {{0x{a:08X}u, pn_rel_find_{n}}}," for n, a in sorted(table, key=lambda t: t[1])]
    lines.append("};")
    lines.append(f"const unsigned pn_rel_count = {len(table)};")
    (out / "rel_table.c").write_text("\n".join(lines) + "\n")
    print(f"relglue: {len(table)} RELs enlazados")


# ------------------------------------------------------------------ firmas
def dol_text(path):
    d = Path(path).read_bytes()
    secs = []
    for i in range(7):
        off, addr, size = (struct.unpack(">I", d[4 * i:4 * i + 4])[0], struct.unpack(">I", d[0x48 + 4 * i:0x4C + 4 * i])[0],
                           struct.unpack(">I", d[0x90 + 4 * i:0x94 + 4 * i])[0])
        if size:
            secs.append((addr, d[off:off + size]))
    entry = struct.unpack(">I", d[0xE0:0xE4])[0]
    return secs, entry


def dolphin_checksum(words):
    """Suma de firmas como la de Dolphin (HashSignatureDB): solo los códigos
    de operación, no los operandos, que cambian entre compilaciones."""
    s = 0
    for ins in words:
        op = ins & 0xFC000000
        op2 = op3 = 0
        aux = op >> 26
        if aux == 4:
            op2 = ins & 0x3F
            if op2 in (0, 8, 16, 21, 22):
                op3 = ins & 0x7C0
        elif aux in (7, 8, 10, 11, 12, 13, 14, 15):
            op2 = ins & 0x03FF0000
        elif aux in (19, 31, 63):
            op2 = ins & 0x7FF
        elif aux == 59:
            op2 = ins & 0x3F
            if op2 < 16:
                op3 = ins & 0x7C0
        elif 32 <= aux < 56:
            op2 = ins & 0x03FF0000
        s = ((s << 17) & 0xFFFE0000) | ((s >> 15) & 0x0001FFFF)
        s ^= (op | op2 | op3)
    return s


def find_functions(secs, entry):
    starts = {entry}
    for base, data in secs:
        starts.add(base)
        for i in range(0, len(data) - 3, 4):
            ins = struct.unpack(">I", data[i:i + 4])[0]
            if ins >> 26 == 18 and ins & 1:  # bl
                li = ins & 0x03FFFFFC
                if li & 0x02000000:
                    li -= 0x04000000
                tgt = (li if ins & 2 else base + i + li) & 0xFFFFFFFF
                starts.add(tgt)
    funcs = {}
    for base, data in secs:
        local = sorted(s for s in starts if base <= s < base + len(data))
        for k, s in enumerate(local):
            end = local[k + 1] if k + 1 < len(local) else base + len(data)
            while end > s and data[end - base - 4:end - base] == b"\0\0\0\0":
                end -= 4
            words = [struct.unpack(">I", data[o:o + 4])[0] for o in range(s - base, end - base, 4)]
            funcs[s] = words
    return funcs


def load_db(path):
    d = Path(path).read_bytes()
    n = struct.unpack("<I", d[:4])[0]
    db = {}
    for i in range(n):
        off = 4 + 136 * i
        cs, size = struct.unpack("<II", d[off:off + 8])
        name = d[off + 8:off + 136].split(b"\0")[0].decode("latin-1").split("\t")[0].strip()
        db.setdefault((cs, size), set()).add(name)
    return db


def load_symbols(path):
    syms = {}
    for line in Path(path).read_text().splitlines():
        m = re.match(r"(\S+) = \.(?:text|init):0x([0-9A-Fa-f]+); // type:function size:0x([0-9A-Fa-f]+)", line)
        if m:
            syms[m.group(1)] = (int(m.group(2), 16), int(m.group(3), 16))
    return syms


def sigscan(dol, db_path, us_symbols, wanted, out_conf, out_hooks, dolphin_map=None):
    secs, entry = dol_text(dol)
    funcs = find_functions(secs, entry)
    found = {}
    how = {}
    if dolphin_map:  # un mapa exportado por Dolphin manda
        for line in Path(dolphin_map).read_text(errors="replace").splitlines():
            p = line.split()
            if len(p) >= 5 and re.fullmatch(r"[0-9a-fA-F]{8}", p[2]) and p[4] in wanted:
                found[p[4]] = int(p[2], 16)
                how[p[4]] = "mapa de Dolphin"
    db = load_db(db_path)
    matched = {}
    for addr, words in funcs.items():
        names = db.get((dolphin_checksum(words), 4 * len(words)))
        if names and len(names) == 1:
            matched[next(iter(names))] = addr
    for w in wanted:
        if w not in found and w in matched:
            found[w], how[w] = matched[w], "firma de Dolphin"
    us = load_symbols(us_symbols) if us_symbols else {}
    anchors = sorted((us[n][0], a - us[n][0]) for n, a in matched.items() if n in us)
    for w in wanted:
        if w in found or w not in us or not anchors:
            continue
        name = w
        uaddr, usize = us[w]
        near = sorted(anchors, key=lambda t: abs(t[0] - uaddr))[:12]
        def fits(cand):
            # mismo tamaño, o la función siguiente no es destino de bl y el
            # tamaño de EE. UU. termina justo en un blr / b / bctr
            w = funcs.get(cand)
            if not w or 4 * len(w) < usize:
                return False
            if 4 * len(w) == usize:
                return True
            if name in NATIVE:  # hacerla en nativo exige la función exacta
                return False
            last = w[usize // 4 - 1]
            return last == 0x4E800020 or last == 0x4E800420 or (last >> 26 == 18 and not last & 1)
        for _, delta in near:
            cand = uaddr + delta
            if fits(cand):
                found[w], how[w] = cand, f"desplazamiento {delta:+#x} desde la versión de EE. UU."
                break
    # una dirección tiene que caer, alineada, dentro del código del DOL
    for w in list(found):
        a = found[w]
        if a & 3 or not any(sa <= a < sa + len(sd) for sa, sd in secs):
            print(f"  aviso: {w} en {a:08X} está fuera del código del DOL; se descarta")
            del found[w]
    with open(out_conf, "w") as f:
        for w in wanted:
            if w in found:
                f.write(f"{w} 0x{found[w]:08X}\n")
    with open(out_hooks, "w") as f:
        for w in wanted:
            if w in found:
                f.write(f"{found[w]:08X}\n")
    print(f"sigscan: {len(funcs)} funciones, {len(matched)} reconocidas por firma, {len(anchors)} anclas")
    for w in wanted:
        print(f"  {w:20s} {'%08X' % found[w] if w in found else 'NO ENCONTRADA':>14s}  {how.get(w, '')}")
    missing = [w for w in wanted if w not in found and w not in NATIVE]
    if missing:
        print("  Faltan funciones: en Dolphin, Símbolos > Generar símbolos desde > Base de datos de firmas,"
              " luego Guardar mapa de símbolos, y pasa el .map con --dolphin-map.")
    # 0 = todas, 3 = faltan algunas. Una excepción de Python sale con 1: así el
    # kit distingue "faltan funciones" de "el escáner falló" (base corrupta...).
    return 0 if not missing else SIGSCAN_MISSING


SIGSCAN_MISSING = 3

WANTED = ["OSLink", "OSLinkFixed", "OSUnlink", "KPADReadEx", "KPADRead", "WPADProbe", "KPADGetMplsStatus", "WPADControlMotor"]
# 0.2.44: funciones que el runtime hace en nativo (runtime/hle/hle_native.c).
# Son opcionales: si alguna no aparece, se ejecuta la del juego como siempre.
NATIVE = ["memcpy", "memset",
          "PSMTXIdentity", "PSMTXCopy", "PSMTXConcat", "PSMTXConcatArray", "PSMTXInverse", "PSMTXInvXpose",
          "PSMTXRotRad", "PSMTXRotTrig", "PSMTXRotAxisRad", "PSMTXTrans", "PSMTXTransApply", "PSMTXScale",
          "PSMTXScaleApply", "PSMTXQuat", "PSMTXMultVec", "PSMTXMultVecArray", "PSMTXMultVecSR",
          "PSMTXMultVecArraySR",
          "PSVECAdd", "PSVECSubtract", "PSVECScale", "PSVECNormalize", "PSVECSquareMag", "PSVECMag",
          "PSVECDotProduct", "PSVECCrossProduct", "PSVECSquareDistance", "PSVECDistance",
          "AXFXReverbStdExpCallback", "AXFXReverbStdExpCallbackDpl2", "AXFXReverbHiExpCallback",
          "AXFXReverbHiExpCallbackDpl2", "AXFXChorusExpCallback", "AXFXChorusExpCallbackDpl2",
          "AXFXDelayExpCallback", "AXFXDelayExpCallbackDpl2"]
WANTED = WANTED + NATIVE


def check_hooks(directory, dol):
    """Contrastar las firmas y las llamadas emitidas antes de publicar el DOL."""
    root = Path(directory)
    try:
        required = {int(line, 16) for line in (root / "hooks.txt").read_text().splitlines() if line.strip()}
        names = {int(addr, 16): name for name, addr in
                 (line.split() for line in (root / "hooks.conf").read_text().splitlines() if line.strip())}
    except (OSError, ValueError) as e:
        sys.exit(f"error: archivos de ganchos incompletos ({e})")
    if required != names.keys():
        sys.exit("error: hooks.txt y hooks.conf no coinciden")
    calls = Counter()
    call = re.compile(rb"if\s*\(\s*dolrecomp_host_hook\s*\(\s*ctx\s*,\s*0x([0-9a-fA-F]+)u\s*\)")
    chunks = list(Path(dol).rglob("chunks/*.c"))
    if not chunks:
        sys.exit("error: faltan los bloques C del DOL")
    for chunk in chunks:
        data = chunk.read_bytes()
        if b"dolrecomp_host_hook" in data:
            calls.update(int(addr, 16) for addr in call.findall(data))
    if calls != Counter(required):
        for addr in sorted(required.union(calls)):
            if calls[addr] != int(addr in required):
                print(f"  {addr:08X} {names.get(addr, '?')} llamadas={calls[addr]}", file=sys.stderr)
        sys.exit("error: los ganchos del C generado no coinciden. Regenera el DOL sin --solo-runtime")
    print(f">> ganchos verificados en el C del DOL: {len(required)}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    a = sub.add_parser("u8"); a.add_argument("arc"); a.add_argument("out")
    a = sub.add_parser("relpack"); a.add_argument("dolrecomp_log"); a.add_argument("out")
    a = sub.add_parser("relglue"); a.add_argument("generated_rels"); a.add_argument("out_dir")
    a = sub.add_parser("relids"); a.add_argument("src")
    a = sub.add_parser("relbase"); a.add_argument("dol"); a.add_argument("rel_dir"); a.add_argument("--align", default="0x100")
    a = sub.add_parser("checkhooks"); a.add_argument("directory"); a.add_argument("dol")
    a = sub.add_parser("sigscan")
    a.add_argument("dol"); a.add_argument("db"); a.add_argument("--us-symbols"); a.add_argument("--dolphin-map")
    a.add_argument("--conf", required=True); a.add_argument("--hooks", required=True)
    a.add_argument("--want", default=",".join(WANTED))
    args = ap.parse_args()
    if args.cmd == "checkhooks":
        check_hooks(args.directory, args.dol)
    elif args.cmd == "u8":
        u8_extract(args.arc, args.out)
    elif args.cmd == "relpack":
        relpack(args.dolrecomp_log, args.out)
    elif args.cmd == "relglue":
        relglue(args.generated_rels, args.out_dir)
    elif args.cmd == "relids":
        relids(args.src)
    elif args.cmd == "relbase":
        relbase(args.dol, args.rel_dir, int(args.align, 0))
    else:
        sys.exit(sigscan(args.dol, args.db, args.us_symbols, args.want.split(","), args.conf, args.hooks, args.dolphin_map))


if __name__ == "__main__":
    main()
