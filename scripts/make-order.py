#!/usr/bin/env python3
"""A hot-function link order from the kit's burst profiles, for ld.lld's --symbol-ordering-file.

    make-order.py <out.txt> <profile_N.txt> <the ELF that ran it> [<profile> <elf>]...

A recompiled game's eboot can have 50 MB of text, and a busy frame runs code from all over it: the Jaguar's 32 KB
instruction cache, its 2 MB L2 and its TLBs keep missing. Linking the sampled functions next to each other, hottest
first, packs the code a frame runs into a few MB.

- Every frame of every sampled stack counts: a function's own samples weigh 4, the time it is on the stack 1.
  Stacks that end in a kernel wait ("... wait" at the top) are left out: a blocked thread runs no code.
- Recompiled guest functions bring their wrappers along (sub_X with __fast__sub_X and __imp__sub_X).
- Names are link names (llvm-nm without demangling), so the file keeps working for later builds as long as the
  functions keep their names; lld skips names it does not find.

In the port's CMakeLists (the kit links with ld.lld directly, so no -Wl,):

    target_link_options(<app> PRIVATE "--symbol-ordering-file=${CMAKE_CURRENT_SOURCE_DIR}/order/hot-order.txt"
                        --no-warn-symbol-ordering)

The generated code needs -ffunction-sections, and the kit's link script's `*(.text .text.*)` (no SORT) lets lld
order the sections. Gears of War 2 v00.05: 6,379 symbols, ~8 MB of a ~50 MB text, from one fight's profile
(iHaiDeeZ/Gears-of-War-2-PS4). Make a new order after big changes, from a profile of the build that ran.
"""
import bisect
import collections
import re
import subprocess
import sys

NM = "llvm-nm-21"


def symbols(elf):
    """Sorted (address, size, name) of the ELF's functions, and .text's start (the profile's addresses are relative)."""
    out = subprocess.run([NM, "--defined-only", "--print-size", "--numeric-sort", elf], capture_output=True,
                         text=True).stdout
    funcs, text_start = [], 0
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[2] == "__text_start":
            text_start = int(parts[0], 16)
        if len(parts) != 4 or parts[2] not in "tTwW":
            continue
        funcs.append((int(parts[0], 16), int(parts[1], 16), parts[3]))
    funcs.sort()
    return funcs, text_start


def weigh(profile, elf, weights):
    funcs, text_start = symbols(elf)
    starts = [f[0] for f in funcs]
    misses = 0
    for line in open(profile, encoding="utf-8", errors="replace"):
        m = re.match(r"\s*(\d+)\s+(.*)", line)
        if not m or "elf 0x" not in m.group(2):
            continue
        count = int(m.group(1))
        frames = [f.strip() for f in m.group(2).split("<")]
        if frames and frames[0].endswith(" wait"):
            continue
        seen = set()
        for depth, frame in enumerate(frames):
            fm = re.match(r"elf (0x[0-9a-f]+)", frame)
            if not fm:
                continue
            a = int(fm.group(1), 16) + text_start
            i = bisect.bisect_right(starts, a) - 1
            if i < 0 or a >= funcs[i][0] + max(funcs[i][1], 1) + 64:
                misses += 1
                continue
            name = funcs[i][2]
            if name in seen and depth:
                continue  # recursion: once a stack
            seen.add(name)
            weights[name] += count * (4 if depth == 0 else 1)
    return misses


def main():
    if len(sys.argv) < 4 or len(sys.argv) % 2:
        sys.exit(__doc__)
    out = sys.argv[1]
    weights = collections.Counter()
    for profile, elf in zip(sys.argv[2::2], sys.argv[3::2]):
        misses = weigh(profile, elf, weights)
        print(f"{profile}: {len(weights)} functions so far ({misses} addresses outside any symbol)")
    order, listed = [], set()
    for name, _ in weights.most_common():
        m = re.fullmatch(r"(?:__fast__|__imp__)?(sub_[0-9A-F]{8})", name)
        group = [name] if not m else [f"__fast__{m.group(1)}", f"__imp__{m.group(1)}", m.group(1)]
        for n in group:
            if n not in listed:
                listed.add(n)
                order.append(n)
    with open(out, "w", newline="\n") as f:
        f.write("\n".join(order) + "\n")
    print(f"{out}: {len(order)} symbols ({len(weights)} sampled functions)")


if __name__ == "__main__":
    main()
