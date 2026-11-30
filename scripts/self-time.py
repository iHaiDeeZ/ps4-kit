#!/usr/bin/env python3
"""Every sample of one thread in a burst profile (profile_N.txt), by function.

    self-time.py <profile_N.txt> <the ELF that ran it> <part of the thread's name> [--top N] [--inclusive]

profile.py's named file lists only each thread's biggest stacks; in a flat profile (a recompiled game's threads)
those can be a tenth of the samples. This adds up all of them: by the stack's first frame in the eboot (self time),
or with --inclusive by every function on the stack. A kernel wait at the top counts as "(waiting in the kernel)".
Names are link names from llvm-nm (recompiled guest functions are __fast__sub_XXXXXXXX / __imp__sub_XXXXXXXX).
"""
import bisect
import collections
import re
import subprocess
import sys

NM = "llvm-nm-21"


def symbols(elf):
    out = subprocess.run([NM, "--defined-only", "--print-size", "--numeric-sort", elf], capture_output=True,
                         text=True).stdout
    funcs, text_start = [], 0
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[2] == "__text_start":
            text_start = int(parts[0], 16)
        if len(parts) == 4 and parts[2] in "tTwW":
            funcs.append((int(parts[0], 16), parts[3]))
    funcs.sort()
    return funcs, text_start


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    profile, elf, want = sys.argv[1:4]
    top = int(sys.argv[sys.argv.index("--top") + 1]) if "--top" in sys.argv else 30
    inclusive = "--inclusive" in sys.argv
    funcs, text_start = symbols(elf)
    starts = [f[0] for f in funcs]

    def name_of(a):
        i = bisect.bisect_right(starts, a + text_start) - 1
        return funcs[i][1] if i >= 0 else f"?{a:#x}"

    counts = collections.Counter()
    total = 0
    on = False
    for line in open(profile, encoding="utf-8", errors="replace"):
        if line.startswith("thread "):
            on = want in line
            continue
        if not on:
            continue
        m = re.match(r"\s*(\d+)\s+(.*)", line)
        if not m:
            continue
        n = int(m.group(1))
        frames = [f.strip() for f in m.group(2).split("<")]
        total += n
        if frames[0].endswith(" wait"):
            counts["(waiting in the kernel)"] += n
            continue
        if inclusive:
            seen = set()
            for f in frames:
                fm = re.match(r"elf (0x[0-9a-f]+)", f)
                if fm:
                    nm = name_of(int(fm.group(1), 16))
                    if nm not in seen:
                        seen.add(nm)
                        counts[nm] += n
            continue
        fm = re.match(r"elf (0x[0-9a-f]+)", frames[0])
        counts[name_of(int(fm.group(1), 16)) if fm else frames[0].split("+")[0]] += n
    print(f"{want}: {total} samples ({'inclusive' if inclusive else 'self'})")
    for nm, n in counts.most_common(top):
        print(f"  {100.0 * n / max(total, 1):5.1f}%  {nm[:120]}")


if __name__ == "__main__":
    main()
