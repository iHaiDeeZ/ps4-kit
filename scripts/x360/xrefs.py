#!/usr/bin/env python3
"""Xbox 360 image tools (ReXGlue ports): who builds an address, who calls a function, what a function builds.

    xrefs.py <image.bin> <register.cpp> <symbols|-> data <addr>...     code that builds the address (lis + addi/ori)
    xrefs.py <image.bin> <register.cpp> <symbols|-> calls <addr>...    bl / b to the address
    xrefs.py <image.bin> <register.cpp> <symbols|-> consts <func>...   every address a function builds, in order

A constant counts when a lis and an addi/ori on that register build it with no branch in between (the usual MSVC
Xenon pattern). Found Gears of War 2's depth pre-pass, its settings object and its occlusion-test pass this way
(iHaiDeeZ/Gears-of-War-2-PS4, docs/DEVELOPMENT.md). See x360common.py for the inputs.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from x360common import Image  # noqa: E402


def constants(img, start, end):
    """(instruction address, value) of every lis + addi/ori constant in [start, end)."""
    out, hi = [], {}
    for at, w in img.words(start, end):
        op = w >> 26
        if op == 15 and ((w >> 16) & 31) == 0:  # lis rD,imm
            hi[(w >> 21) & 31] = ((w & 0xFFFF) << 16) & 0xFFFFFFFF
        elif op in (14, 24):  # addi rD,rA,imm / ori rA,rS,imm
            ra = (w >> 16) & 31 if op == 14 else (w >> 21) & 31
            rd = (w >> 21) & 31 if op == 14 else (w >> 16) & 31
            if ra in hi and ra != 0:
                imm = w & 0xFFFF
                v = (hi[ra] + (imm - 0x10000 if (op == 14 and imm & 0x8000) else imm)) & 0xFFFFFFFF
                out.append((at, v))
                if rd != ra:
                    hi.pop(rd, None)
        elif op == 18 or (op == 19 and ((w >> 1) & 0x3FF) in (16, 528)):  # b/bl, bclr/bcctr
            hi.clear()
        elif op in (32, 34, 40, 42) and ((w >> 21) & 31) in hi:  # a load into a tracked register: gone
            hi.pop((w >> 21) & 31, None)
    return out


def main():
    if len(sys.argv) < 6:
        sys.exit(__doc__)
    img = Image(*sys.argv[1:4])
    mode = sys.argv[4]
    targets = [int(a, 16) for a in sys.argv[5:]]
    if mode == "consts":
        starts = set(img.starts)
        for f in targets:
            print(f"== {img.label(f)}")
            for at, v in constants(img, f, img.func_end(f)):
                kind = "code " + img.label(v) if v in starts else ""
                print(f"   {at:08X}: {v:08X} {kind}")
        return
    hits = {t: [] for t in targets}
    if mode == "data":
        for at, v in constants(img, None, None):
            if v in hits:
                hits[v].append(at)
    elif mode == "calls":
        for at, w in img.words():
            if w >> 26 == 18:
                li = w & 0x03FFFFFC
                if li & 0x02000000:
                    li -= 0x04000000
                t = (li if (w & 2) else at + li) & 0xFFFFFFFF
                if t in hits:
                    hits[t].append(at)
    else:
        sys.exit(f"unknown mode {mode}")
    for t in targets:
        print(f"== {t:08X} {img.label(t) if t in img.names else ''}: {len(hits[t])} references")
        for at in hits[t]:
            print(f"   {at:08X} in {img.label(img.func_of(at))}")


if __name__ == "__main__":
    main()
