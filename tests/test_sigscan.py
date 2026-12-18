#!/usr/bin/env python3
"""Prueba de pnwii.py sigscan con un DOL y una base de firmas sintéticos."""
import importlib.util
import os
import struct
import sys
import tempfile

here = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("pnwii", os.path.join(here, "..", "kit", "pnwii.py"))
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)

os.chdir(tempfile.mkdtemp())
base = 0x80003100


def bl(frm, to):
    return 0x48000001 | ((to - frm) & 0x03FFFFFC)


f1 = [0x38A00000, 0x7C0802A6, 0x4E800020]
f2 = [0x38600000, 0x38800001, 0x7C632214, 0x4E800020]
f3 = [0x38C00000, 0x4E800020]
a0 = base; a1 = a0 + 16; a2 = a1 + 16; a3 = a2 + 16
words = [bl(a0, a1), bl(a0 + 4, a2), bl(a0 + 8, a3), 0x4E800020] + f1 + [0] + f2 + f3
text = b"".join(struct.pack(">I", w) for w in words)
dol = bytearray(0x100)
struct.pack_into(">I", dol, 0, 0x100); struct.pack_into(">I", dol, 0x48, base)
struct.pack_into(">I", dol, 0x90, len(text)); struct.pack_into(">I", dol, 0xE0, base)
open("main.dol", "wb").write(bytes(dol) + text)
db = struct.pack("<I", 1) + struct.pack("<II", m.dolphin_checksum(f1), 12) + b"OSLink \tos.a OSLink.o".ljust(128, b"\0")
open("db.dsy", "wb").write(db)
open("us.txt", "w").write(
    f"OSLink = .text:0x{a1 - 0x1000:08X}; // type:function size:0xC\n"
    f"KPADReadEx = .text:0x{a3 - 0x1000:08X}; // type:function size:0x8\n"
    f"WPADProbe = .text:0x{a2 - 0x1000:08X}; // type:function size:0x40\n")
rc = m.sigscan("main.dol", "db.dsy", "us.txt", ["OSLink", "KPADReadEx", "WPADProbe"], "hooks.conf", "hooks.txt")
conf = open("hooks.conf").read()
assert f"OSLink 0x{a1:08X}" in conf, conf
assert f"KPADReadEx 0x{a3:08X}" in conf, conf
assert "WPADProbe" not in conf and rc == 3
assert m.dolphin_checksum([0x38A00000]) == m.dolphin_checksum([0x38A00005])
assert m.dolphin_checksum([0x38A00000]) != m.dolphin_checksum([0x3CA00000])
# un mapa de Dolphin manda sobre todo
open("d.map", "w").write(".text section layout\n  00000000 000040 80003120 4 WPADProbe \tWPAD.o\n")
m.sigscan("main.dol", "db.dsy", "us.txt", ["WPADProbe"], "h2.conf", "h2.txt", "d.map")
assert "WPADProbe 0x80003120" in open("h2.conf").read()
print("sigscan OK")
