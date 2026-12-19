"""DOL de prueba para las instrucciones de caché (tercera auditoría, 18-12-2026).
Ocho rutinas de 32 bytes en 0x80003100: sync, eieio, isync, dcbz, dcbst, dcbf,
dcbi, icbi (las de caché con r3 como dirección), cada una seguida de
`li r4,42; blr`. Después, dos rutinas A (`li r4,1`) y B (`li r4,2`) para la
prueba de código copiado A -> B -> A.  Pocket Native GC/Wii — GPL-3.0-or-later."""
import struct, sys

def x31(xo, ra=0, rb=3):
    return (31 << 26) | (ra << 16) | (rb << 11) | (xo << 1)

OPS = [0x7C0004AC, 0x7C0006AC, 0x4C00012C, x31(1014), x31(54), x31(86), x31(470), x31(982)]
NOP = 0x60000000
words = []
for op in OPS:
    words += [op, 0x3880002A, 0x4E800020] + [NOP] * 5
words += [0x38800001, 0x4E800020] + [NOP] * 6  # A
words += [0x38800002, 0x4E800020] + [NOP] * 6  # B
# Los dos cuerpos solo se distinguen después del prefijo de 32 bytes.
for value in [10, 20]:
    words += [NOP]*8 + [0x38800000 | value, 0x4E800020] + [NOP]*6

def spr_op(xo, spr, reg):
    return (31 << 26) | (reg << 21) | ((spr & 31) << 16) | ((spr >> 5) << 11) | (xo << 1)

# Escritura seguida de lectura a través del fallback real del emisor.
for spr in [22, 272, 1008, 1017, 921, 528, 536, 19, 18]:
    words += [spr_op(467, spr, 3), spr_op(339, spr, 4), 0x4E800020] + [NOP]*5
for op in [spr_op(339, 287, 4), spr_op(467, 284, 3), spr_op(467, 285, 3), spr_op(339, 123, 4)]:
    words += [op, 0x4E800020] + [NOP]*6
# SPR de Broadway (HID4 e IBAT4U/DBAT7L): en Wii se guardan, en GameCube 0x700
for spr in [1011, 560, 575]:
    words += [spr_op(467, spr, 3), spr_op(339, spr, 4), 0x4E800020] + [NOP]*5
code = b"".join(struct.pack(">I", w) for w in words)
dol = bytearray(0x100)
struct.pack_into(">I", dol, 0, 0x100)
struct.pack_into(">I", dol, 0x48, 0x80003100)
struct.pack_into(">I", dol, 0x90, len(code))
struct.pack_into(">I", dol, 0xE0, 0x80003100)
open(sys.argv[1], "wb").write(bytes(dol) + code)
