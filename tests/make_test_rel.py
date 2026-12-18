#!/usr/bin/env python3
"""Genera RELs sintéticos (sin datos de Nintendo) para probar el kit.

Módulo 1 (a_first.rel):
  código: mflr r0 ; stw r0,4(r1) ; lis r3,datos@ha ; addi r3,r3,datos@l ;
          bl módulo2 ; lwz r0,4(r1) ; mtlr r0 ; blr ; b 0x80003100 (al DOL, no se ejecuta:
          prueba que un REL24 al DOL queda a menos de 32 MiB)
  datos:  .long código_módulo1 ; .long 0x80003100 (DOL)
Módulo 2 (b_second.rel): li r3,7 ; blr
Pocket Native GC/Wii — GPL-3.0-or-later."""
import struct
import sys
from pathlib import Path

R_ADDR32, R_ADDR16_LO, R_ADDR16_HA, R_REL24 = 1, 4, 6, 10


def rel(module_id, code, data, bss_size, imports, epilog=None):
    """imports: {módulo: [(tipo, sección_donde_escribe, desplazamiento, sección_destino, sumando)]}"""
    hdr, nsec = 0x4C, 4
    sec_info = hdr
    code_off = sec_info + nsec * 8
    data_off = code_off + len(code)
    imp_off = data_off + len(data)
    fix_size = imp_off
    order = sorted(imports.items(), key=lambda kv: (kv[0] == 0, kv[0]))
    imp_size = 8 * len(order)
    rel_off = imp_off + imp_size
    rel_blob, imp_blob = b"", b""
    for mod, entries in order:
        imp_blob += struct.pack(">II", mod, rel_off + len(rel_blob))
        cur, pos = None, 0
        for typ, wsec, off, tsec, add in sorted(entries, key=lambda e: (e[1], e[2])):
            if wsec != cur:
                rel_blob += struct.pack(">HBBI", 0, 202, wsec, 0)
                cur, pos = wsec, 0
            rel_blob += struct.pack(">HBBI", off - pos, typ, tsec, add)
            pos = off
        rel_blob += struct.pack(">HBBI", 0, 203, 0, 0)
    secs = [(0, 0), (code_off | 1, len(code)), (data_off, len(data)), (0, bss_size)]
    h = struct.pack(">IIIIIIII", module_id, 0, 0, nsec, sec_info, 0, 0, 3)
    h += struct.pack(">IIII", bss_size, rel_off, imp_off, imp_size)
    h += struct.pack(">BBBB", 1, 1, 0, 3)
    h += struct.pack(">III", 0, len(code) - 4 if epilog is None else epilog, 0)
    h += struct.pack(">III", 8, 8, fix_size)
    assert len(h) == hdr
    body = b"".join(struct.pack(">II", o, s) for o, s in secs)
    return h + body + code + data + imp_blob + rel_blob


def main(out, pad=0, many=2):
    """pad: bytes de relleno en los datos del módulo 2, para forzar que el kit
    elija la ventana baja (debajo de 0x80000000) con una base no alineada a página."""
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    code1 = struct.pack(">9I", 0x7C0802A6, 0x90010004, 0x3C600000, 0x38630000,
                        0x48000001, 0x80010004, 0x7C0803A6, 0x4E800020, 0x48000000)
    data1 = struct.pack(">II", 0, 0)
    m1 = rel(1, code1, data1, 0x20, {
        1: [(R_ADDR16_HA, 1, 10, 2, 0), (R_ADDR16_LO, 1, 14, 2, 0), (R_ADDR32, 2, 0, 1, 0)],
        2: [(R_REL24, 1, 16, 1, 0)],
        0: [(R_ADDR32, 2, 4, 0, 0x80003100), (R_REL24, 1, 32, 0, 0x80003100)],
    }, epilog=28)
    m2 = rel(2, struct.pack(">II", 0x38600007, 0x4E800020), struct.pack(">I", 0x11223344) + b"\0" * pad, 0x10, {})
    (out / "a_first.rel").write_bytes(m1)
    (out / "b_second.rel").write_bytes(m2)
    # --many N: N-2 módulos más, pequeños (como los 636 de Skyward Sword)
    for i in range(3, many + 1):
        code = struct.pack(">II", 0x38600000 | (i & 0x7FFF), 0x4E800020)  # li r3,i ; blr
        (out / f"m{i:04d}.rel").write_bytes(rel(i, code, struct.pack(">I", i), 0x10, {}))
    # un DOL de 4 MiB de código (0x80003100-0x80403100) para elegir la base
    dol = bytearray(0x100)
    struct.pack_into(">I", dol, 0, 0x100)
    struct.pack_into(">I", dol, 0x48, 0x80003100)
    struct.pack_into(">I", dol, 0x90, 0x400000)
    struct.pack_into(">I", dol, 0xE0, 0x80003100)
    (out.parent / "main.dol").write_bytes(bytes(dol) + b"\0" * 0x400000)
    print(f"RELs sintéticos en {out}")


if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "/tmp/pn_rels", int(sys.argv[2], 0) if len(sys.argv) > 2 else 0,
         int(sys.argv[3], 0) if len(sys.argv) > 3 else 2)
