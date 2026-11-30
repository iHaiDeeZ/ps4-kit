#!/usr/bin/env python3
"""Xbox 360 image tools (ReXGlue ports): the code that builds a PM4 type-3 packet header with a given opcode.

    pm4-packets.py <image.bin> <register.cpp> <symbols|-> <opcode hex>...

Looks for lis rX,0xC0nn followed within eight instructions by ori rX,rX,0xOP00 (how the XDK's D3D runtime writes its
packet headers) and lists the functions. Useful opcodes: 5b EVENT_WRITE_ZPD (occlusion queries), 23 VIZ_QUERY,
46 EVENT_WRITE, 22 DRAW_INDX, 36 DRAW_INDX_2, 2d SET_CONSTANT, 55 SET_CONSTANT2, 2f LOAD_ALU_CONSTANT.

Gears of War 2: one function writes EVENT_WRITE_ZPD (sub_82993080), reached only from Unreal's occlusion-test pass -
which xenia-canary's "AO Upscaling Fix" turns into an immediate return, so with that patch on the game never culls
behind walls (the command processor's [cp2] line counts 0 occlusion query events a frame).
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from x360common import Image  # noqa: E402


def main():
    if len(sys.argv) < 5:
        sys.exit(__doc__)
    img = Image(*sys.argv[1:4])
    ops = [int(o, 16) for o in sys.argv[4:]]
    hits = {o: [] for o in ops}
    lis = {}
    for at, w in img.words():
        op = w >> 26
        if op == 15 and ((w >> 16) & 31) == 0:  # lis rD, imm
            lis[(w >> 21) & 31] = (at, w & 0xFFFF)
            continue
        if op == 24:  # ori rA, rS, imm
            rs, imm = (w >> 21) & 31, w & 0xFFFF
            if rs in lis and at - lis[rs][0] <= 32 and (lis[rs][1] >> 14) == 3 and (imm & 0xFF) == 0:
                opcode = imm >> 8
                if opcode in hits:
                    hits[opcode].append((at, img.func_of(at), (lis[rs][1] & 0x3FFF) + 1))
    for opc in ops:
        print(f"== opcode {opc:#04x}: {len(hits[opc])} header builds")
        funcs = {}
        for at, f, count in hits[opc]:
            funcs.setdefault(f, []).append((at, count))
        for f, lst in sorted(funcs.items()):
            print(f"   {img.label(f)}: " + ", ".join(f"{a:08X} ({c} dwords)" for a, c in lst))


if __name__ == "__main__":
    main()
