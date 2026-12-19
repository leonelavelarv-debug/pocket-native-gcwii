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
# OSExceptionVector del SDK (ogws, src/revolution/OS/OS.c) en 0x800034C0, con
# `li r3, 0`; OSExceptionInit copia el tramo a cada vector cambiando ese 0.
# Luego tres manejadores: tabla[0] (r4=66), tabla[7] (r4=77), por defecto (r4=55).
def D(op, rt, ra, d): return (op << 26) | (rt << 21) | (ra << 16) | (d & 0xFFFF)
def rlw(rs, ra, sh, mb, me, rc=0): return (21 << 26) | (rs << 21) | (ra << 16) | (sh << 11) | (mb << 6) | (me << 1) | rc
vec = [spr_op(467, 272, 4), D(32, 4, 0, 0xC0), D(36, 3, 4, 12), spr_op(339, 272, 3), D(36, 3, 4, 16),
       D(36, 5, 4, 20), D(40, 3, 4, 0x1A2), D(24, 3, 3, 2), D(44, 3, 4, 0x1A2),
       (31 << 26) | (3 << 21) | (19 << 1), D(36, 3, 4, 0x80), spr_op(339, 8, 3), D(36, 3, 4, 0x84),
       spr_op(339, 9, 3), D(36, 3, 4, 0x88), spr_op(339, 1, 3), D(36, 3, 4, 0x8C),
       spr_op(339, 26, 3), D(36, 3, 4, 0x198), spr_op(339, 27, 3), D(36, 3, 4, 0x19C),
       (31 << 26) | (3 << 21) | (5 << 16) | (3 << 11) | (444 << 1), NOP,
       (31 << 26) | (3 << 21) | (83 << 1), D(24, 3, 3, 0x30), spr_op(467, 27, 3),
       0x38600000, D(32, 4, 0, 0xD4), rlw(5, 5, 0, 30, 30, 1), (16 << 26) | (4 << 21) | (2 << 16) | 20,
       D(15, 5, 0, 0x8000), D(14, 5, 5, 0x35A0), spr_op(467, 26, 5), 0x4C000064,
       rlw(3, 5, 2, 22, 29), D(32, 5, 5, 0x3000), spr_op(467, 26, 5), 0x4C000064]
words += vec + [NOP] * (40 - len(vec))
for value in [66, 77, 55]:
    words += [0x38800000 | value, 0x4E800020] + [NOP] * 6
# Bucle de espera en 0x800035C0: lwz r5,0(r3); cmpwi r5,0; beq -8; li r4,99; blr
words += [D(32, 5, 3, 0), 0x2C050000, (16 << 26) | (12 << 21) | (2 << 16) | (-8 & 0xFFFF),
          0x38800063, 0x4E800020] + [NOP] * 3
code = b"".join(struct.pack(">I", w) for w in words)
dol = bytearray(0x100)
struct.pack_into(">I", dol, 0, 0x100)
struct.pack_into(">I", dol, 0x48, 0x80003100)
struct.pack_into(">I", dol, 0x90, len(code))
struct.pack_into(">I", dol, 0xE0, 0x80003100)
open(sys.argv[1], "wb").write(bytes(dol) + code)
