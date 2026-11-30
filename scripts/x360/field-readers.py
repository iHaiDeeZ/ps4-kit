#!/usr/bin/env python3
"""Xbox 360 image tools (ReXGlue ports): the code that loads or stores a global's field at a fixed address.

    field-readers.py <image.bin> <register.cpp> <symbols|-> <addr>...

A register counts as holding a constant after lis (high half) and lis + addi/ori; a load or store through it whose
displacement lands on one of the addresses is a hit. Branches and calls forget every register.

Use it to check a decompiled struct offset before the port writes there: Gears of War 2's settings loader gave field
offsets from the settings DATA, which starts 4 bytes into the global (a vtable pointer first), and three versions of
the port wrote every option 4 bytes low - "motion blur off" switched off the lightmaps. The absolute address the
game's own code reads (here: only the motion blur effect read data + 0x28) settles it.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from x360common import Image  # noqa: E402

LOADS = {32: "lwz", 33: "lwzu", 34: "lbz", 40: "lhz", 42: "lha", 48: "lfs", 50: "lfd"}
STORES = {36: "stw", 37: "stwu", 38: "stb", 44: "sth", 52: "stfs", 54: "stfd"}


def main():
    if len(sys.argv) < 5:
        sys.exit(__doc__)
    img = Image(*sys.argv[1:4])
    targets = [int(a, 16) for a in sys.argv[4:]]
    hits = {t: [] for t in targets}
    val = {}
    for at, w in img.words():
        op = w >> 26
        rd, ra, imm = (w >> 21) & 31, (w >> 16) & 31, w & 0xFFFF
        simm = imm - 0x10000 if imm & 0x8000 else imm
        if op == 15 and ra == 0:  # lis
            val[rd] = (imm << 16) & 0xFFFFFFFF
            continue
        if op == 14 and ra != 0 and ra in val:  # addi
            val[rd] = (val[ra] + simm) & 0xFFFFFFFF
            continue
        if op == 24 and rd in val:  # ori rA,rS,imm (rS in bits 21-25)
            val[ra] = val[rd] | imm
            continue
        if op in LOADS or op in STORES:
            if ra in val:
                a = (val[ra] + simm) & 0xFFFFFFFF
                if a in hits:
                    hits[a].append((at, LOADS.get(op) or STORES.get(op)))
            if op in LOADS and op < 48:
                val.pop(rd, None)
            continue
        if op in (16, 18) or (op == 19 and ((w >> 1) & 0x3FF) in (16, 528)):
            val.clear()
            continue
        if op in (7, 8, 10, 11, 12, 13, 20, 21, 23, 25, 26, 27, 28, 29, 31):  # writes a register: forget it
            val.pop(ra if op in (20, 21, 23, 25, 26, 27, 28, 29) else rd, None)
            if op == 31:
                val.pop(ra, None)
    for t in targets:
        print(f"== {t:08X}: {len(hits[t])} accesses")
        for at, kind in hits[t]:
            print(f"   {at:08X} {kind:5s} in {img.label(img.func_of(at))}")


if __name__ == "__main__":
    main()
