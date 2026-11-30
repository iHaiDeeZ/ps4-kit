#!/usr/bin/env python3
"""Xbox 360 image tools (ReXGlue ports): disassemble guest PowerPC from the dumped image (capstone).

    disasm.py <image.bin> <address> [instructions, default 64] [--calls]

--calls prints only the branches-and-link, each with the four instructions before it (how its arguments are set
up). Needs python3-capstone (`pip install capstone`). See x360common.py for the image.
"""
import os
import sys

import capstone

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from x360common import BASE  # noqa: E402


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    data = open(sys.argv[1], "rb").read()
    at = int(sys.argv[2], 16)
    count = int(sys.argv[3]) if len(sys.argv) > 3 and not sys.argv[3].startswith("--") else 64
    md = capstone.Cs(capstone.CS_ARCH_PPC, capstone.CS_MODE_32 | capstone.CS_MODE_BIG_ENDIAN)
    md.skipdata = True
    lines = [(i.mnemonic, f"{i.address:08X}  {i.mnemonic:8s} {i.op_str}")
             for i in md.disasm(data[at - BASE:at - BASE + 4 * count], at)]
    if "--calls" not in sys.argv:
        print("\n".join(text for _, text in lines))
        return
    for n, (mnemonic, _) in enumerate(lines):
        if mnemonic in ("bl", "bctrl"):
            print("\n".join(text for _, text in lines[max(0, n - 4):n + 1]))
            print("--")


if __name__ == "__main__":
    main()
