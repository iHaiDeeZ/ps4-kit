"""Shared by the Xbox 360 image tools (scripts/x360/): a ReXGlue port's dumped guest image and its function list.

The image is the code generator's dump of the loaded executable (ReXGlue with MP3-PS4's dump-image patch: the
REX_DUMP_IMAGE environment variable names the file; base 0x82000000). The function entries come from the generated
register file (its SetFunction(0x8.......) lines, e.g. generated/default/<game>_register.cpp). A symbols file is
optional: tab-separated "0xADDRESS<TAB>name" lines ('#' comments), or "-" for none.
"""
import bisect
import re

BASE = 0x82000000


class Image:
    def __init__(self, image_path, register_path, symbols_path="-"):
        self.data = open(image_path, "rb").read()
        self.starts = sorted(int(m.group(1), 16) for m in
                             re.finditer(r"SetFunction\(0x([0-9A-Fa-f]{8})", open(register_path).read()))
        if not self.starts:
            raise SystemExit(f"{register_path}: no SetFunction(0x...) lines")
        # The code range: the first function to a little past the last one (its size is not in the register file),
        # inside the image.
        self.code = self.starts[0]
        self.code_end = min(BASE + len(self.data), self.starts[-1] + 0x4000)
        self.names = {}
        if symbols_path and symbols_path != "-":
            for line in open(symbols_path, encoding="utf-8"):
                if line.startswith("#") or "\t" not in line:
                    continue
                c = line.rstrip("\n").split("\t")
                try:
                    self.names[int(c[0], 16)] = c[1]
                except ValueError:
                    pass

    def func_of(self, address):
        i = bisect.bisect_right(self.starts, address) - 1
        return self.starts[i] if i >= 0 else 0

    def func_end(self, start):
        i = bisect.bisect_right(self.starts, start)
        return self.starts[i] if i < len(self.starts) else self.code_end

    def label(self, f):
        return f"sub_{f:08X}" + (f" [{self.names[f]}]" if f in self.names else "")

    def words(self, start=None, end=None):
        """(address, big-endian word) over [start, end), the code range by default."""
        import struct
        start = self.code if start is None else start
        end = self.code_end if end is None else end
        for o in range(start - BASE, end - BASE, 4):
            yield BASE + o, struct.unpack_from(">I", self.data, o)[0]
