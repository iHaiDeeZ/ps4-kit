#!/usr/bin/env python3
"""Microsoft's HLSL compiler for a PS4 app's D3DCompile (gpu/ps4_d3dcompile.c). serve and compile need
Windows Python (d3dcompiler_47.dll is Windows' own); pack runs anywhere.

  py d3dcompile-helper.py serve <console address> [--port 9333] [--out DIR] [--lanes 4]
      Connects to the app on the console (again whenever it starts) with --lanes connections and
      compiles what it sends. Every request is kept (DIR/src/<key>.req), every result too
      (DIR/dxbc/<key>.dxbc; what the compiler refused: DIR/fail/<key>.txt). Runs until stopped.
  py d3dcompile-helper.py compile DIR [FOLDER_OR_REQ...]
      Compiles saved requests: DIR/src/*.req, or the given ones (e.g. a console's src folder pulled).
  py d3dcompile-helper.py pack DIR OUT
      Every DIR/dxbc/*.dxbc d3dcompiler_47 made, in one file for the package (ps4_d3dcompile_setup's pack).

Formats (little-endian), the same as ps4_d3dcompile.c's:
  request  u32 "D3CQ", u32 body size, u64 key, u64 check, body: u32 version, flags1, flags2, include,
           profile size, entry size, macros size, source size, name size; profile, entry, macros
           ("name\\0definition\\0" each), source, name. key = FNV-1a 64 of the body, check = the same
           over the body backwards.
  answer   u32 "D3CA", u32 HRESULT, u32 bytecode size, u32 message size, bytecode, message
  .dxbc    u32 "PDXB", u8 1, u8 compiler ('M'), u16 0, u32 size, u32 0, u64 key, u64 check, bytecode
  pack     "PDXBPAK1", u32 count, u32 0, count x {u64 key, u64 check, u32 offset, u32 size} by key, bytecode
"""
import argparse
import ctypes
import glob
import os
import socket
import struct
import sys
import threading
import time

HELLO = 0x48433344
REQ = 0x51433344
ANS = 0x41433344
PROTOCOL = 1
FILE_MAGIC = 0x42584450
REQ_HEAD = struct.Struct("<IIQQ")
BODY_HEAD = struct.Struct("<9I")
ANS_HEAD = struct.Struct("<IIII")
FILE_HEAD = struct.Struct("<IBBHIIQQ")
PACK_ENTRY = struct.Struct("<QQII")
MASK = 0xFFFFFFFFFFFFFFFF


def fnv1a(data, backwards=False):
    h = 0xCBF29CE484222325
    for b in (reversed(data) if backwards else data):
        h = ((h ^ b) * 0x100000001B3) & MASK
    return h


class Macro(ctypes.Structure):
    _fields_ = [("Name", ctypes.c_char_p), ("Definition", ctypes.c_char_p)]


_compiler = None


def compiler():
    global _compiler
    if _compiler is None:
        dll = ctypes.WinDLL("d3dcompiler_47.dll")
        f = dll.D3DCompile
        f.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_void_p, ctypes.c_void_p,
                      ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint, ctypes.c_uint,
                      ctypes.POINTER(ctypes.c_void_p), ctypes.POINTER(ctypes.c_void_p)]
        f.restype = ctypes.c_long
        _compiler = f
    return _compiler


def blob_bytes(blob):
    """An ID3DBlob's bytes; the blob released."""
    if not blob:
        return b""
    vtable = ctypes.cast(ctypes.cast(blob, ctypes.POINTER(ctypes.c_void_p))[0], ctypes.POINTER(ctypes.c_void_p))
    release = ctypes.WINFUNCTYPE(ctypes.c_ulong, ctypes.c_void_p)(vtable[2])
    pointer = ctypes.WINFUNCTYPE(ctypes.c_void_p, ctypes.c_void_p)(vtable[3])
    size = ctypes.WINFUNCTYPE(ctypes.c_size_t, ctypes.c_void_p)(vtable[4])
    data = ctypes.string_at(pointer(blob), size(blob))
    release(blob)
    return data


def parse_body(body):
    version, flags1, flags2, include, pz, ez, mz, sz, nz = BODY_HEAD.unpack_from(body, 0)
    if version != PROTOCOL:
        raise ValueError(f"request version {version}")
    o = BODY_HEAD.size
    fields = []
    for n in (pz, ez, mz, sz, nz):
        fields.append(body[o:o + n])
        o += n
    if o != len(body):
        raise ValueError("request size mismatch")
    profile, entry, macros, source, name = fields
    pairs = []
    parts = macros.split(b"\0")
    for i in range(0, len(parts) - 1, 2):
        pairs.append((parts[i], parts[i + 1]))
    return dict(flags1=flags1, flags2=flags2, include=include, profile=profile, entry=entry, macros=pairs,
                source=source, name=name)


def compile_body(body):
    """(HRESULT as u32, bytecode, messages, the request's fields)."""
    r = parse_body(body)
    macros = None
    if r["macros"]:
        macros = (Macro * (len(r["macros"]) + 1))()
        for i, (n, d) in enumerate(r["macros"]):
            macros[i].Name = n
            macros[i].Definition = d
    code = ctypes.c_void_p()
    errors = ctypes.c_void_p()
    source = ctypes.create_string_buffer(r["source"], len(r["source"]))
    hr = compiler()(ctypes.cast(source, ctypes.c_void_p), len(r["source"]), r["name"] or None,
                    ctypes.cast(macros, ctypes.c_void_p) if macros is not None else None, None,
                    r["entry"] or None, r["profile"] or None, r["flags1"], r["flags2"],
                    ctypes.byref(code), ctypes.byref(errors))
    out = blob_bytes(code.value)
    message = blob_bytes(errors.value).rstrip(b"\0")
    return hr & 0xFFFFFFFF, out, message, r


def write_atomic(path, data):
    temp = f"{path}.{threading.get_ident()}.tmp"
    with open(temp, "wb") as f:
        f.write(data)
    os.replace(temp, path)


def keep_result(out, key, check, hr, code, message):
    if hr < 0x80000000 and code:
        write_atomic(os.path.join(out, "dxbc", f"{key:016x}.dxbc"),
                     FILE_HEAD.pack(FILE_MAGIC, 1, ord("M"), 0, len(code), 0, key, check) + code)
        failed = os.path.join(out, "fail", f"{key:016x}.txt")
        if os.path.exists(failed):
            os.remove(failed)
    else:
        write_atomic(os.path.join(out, "fail", f"{key:016x}.txt"),
                     f"hr {hr:#x}\n".encode() + message + b"\n")


def make_dirs(out):
    for sub in ("src", "dxbc", "fail"):
        os.makedirs(os.path.join(out, sub), exist_ok=True)


def label(r):
    name = r["name"].decode(errors="replace")
    return f"{r['profile'].decode(errors='replace')} {r['entry'].decode(errors='replace')}" + (f" {name}" if name else "")


_print_lock = threading.Lock()
_counts = {"ok": 0, "failed": 0}


def say(text):
    with _print_lock:
        print(time.strftime("%H:%M:%S"), text, flush=True)


def recv_all(s, n):
    data = bytearray()
    while len(data) < n:
        chunk = s.recv(n - len(data))
        if not chunk:
            raise ConnectionError("closed")
        data += chunk
    return bytes(data)


def lane(index, host, port, out):
    announced = False
    while True:
        try:
            s = socket.create_connection((host, port), timeout=3)
        except OSError:
            if not announced:
                say(f"lane {index}: waiting for the app on {host}:{port}")
                announced = True
            time.sleep(1)
            continue
        announced = False
        try:
            s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            s.settimeout(10)
            s.sendall(struct.pack("<II", HELLO, PROTOCOL))
            magic, version = struct.unpack("<II", recv_all(s, 8))
            if magic != HELLO or version != PROTOCOL:
                say(f"lane {index}: {host}:{port} is not a D3DCompile app (or another version)")
                s.close()
                time.sleep(5)
                continue
            s.settimeout(None)
            say(f"lane {index}: connected")
            while True:
                magic, size, key, check = REQ_HEAD.unpack(recv_all(s, REQ_HEAD.size))
                if magic != REQ:
                    raise ConnectionError(f"not a request ({magic:#x})")
                body = recv_all(s, size)
                if fnv1a(body) != key or fnv1a(body, True) != check:
                    say(f"lane {index}: request {key:016x}: the hashes differ from the console's: its cache keys "
                        "will not match a pack")
                write_atomic(os.path.join(out, "src", f"{key:016x}.req"), REQ_HEAD.pack(magic, size, key, check) + body)
                t0 = time.perf_counter()
                try:
                    hr, code, message, r = compile_body(body)
                    what = label(r)
                except Exception as e:  # a malformed request: answer with an error
                    hr, code, message, what = 0x80004005, b"", str(e).encode(), "?"
                ms = (time.perf_counter() - t0) * 1000
                keep_result(out, key, check, hr, code, message)
                s.sendall(ANS_HEAD.pack(ANS, hr, len(code), len(message)) + code + message)
                with _print_lock:
                    _counts["ok" if hr < 0x80000000 and code else "failed"] += 1
                    total = _counts["ok"] + _counts["failed"]
                if hr < 0x80000000 and code:
                    say(f"lane {index}: {what} {key:016x}: {len(code)} bytes in {ms:.0f} ms ({total} so far)")
                else:
                    first = message.decode(errors="replace").strip().splitlines()[:3]
                    say(f"lane {index}: {what} {key:016x}: FAILED hr {hr:#x}: " + " | ".join(first))
        except (OSError, ConnectionError, struct.error) as e:
            say(f"lane {index}: disconnected ({e})")
            try:
                s.close()
            except OSError:
                pass
            time.sleep(1)


def serve(args):
    out = os.path.abspath(args.out)
    make_dirs(out)
    compiler()
    say(f"d3dcompiler_47 helper for {args.console}:{args.port}, {args.lanes} lanes, keeping everything in {out}")
    threads = [threading.Thread(target=lane, args=(i, args.console, args.port, out), daemon=True)
               for i in range(args.lanes)]
    for t in threads:
        t.start()
    try:
        while True:
            time.sleep(3600)
    except KeyboardInterrupt:
        say(f"stopped: {_counts['ok']} compiled, {_counts['failed']} failed")


def compile_saved(args):
    out = os.path.abspath(args.dir)
    make_dirs(out)
    files = []
    for item in args.items or [os.path.join(out, "src")]:
        files += sorted(glob.glob(os.path.join(item, "*.req"))) if os.path.isdir(item) else [item]
    ok = failed = 0
    for path in files:
        data = open(path, "rb").read()
        magic, size, key, check = REQ_HEAD.unpack_from(data, 0)
        body = data[REQ_HEAD.size:REQ_HEAD.size + size]
        if magic != REQ or len(body) != size or fnv1a(body) != key or fnv1a(body, True) != check:
            print(f"{path}: not a whole request")
            failed += 1
            continue
        target = os.path.join(out, "src", f"{key:016x}.req")
        if os.path.abspath(path) != target:
            write_atomic(target, data[:REQ_HEAD.size + size])
        hr, code, message, r = compile_body(body)
        keep_result(out, key, check, hr, code, message)
        if hr < 0x80000000 and code:
            ok += 1
        else:
            failed += 1
            print(f"{key:016x} {label(r)}: hr {hr:#x}: {message.decode(errors='replace').strip()[:300]}")
    print(f"{ok} compiled, {failed} failed -> {os.path.join(out, 'dxbc')}")


def pack(args):
    entries = {}
    for path in sorted(glob.glob(os.path.join(args.dir, "dxbc", "*.dxbc"))):
        data = open(path, "rb").read()
        magic, version, comp, _, size, _, key, check = FILE_HEAD.unpack_from(data, 0)
        if magic != FILE_MAGIC or version != 1 or comp != ord("M") or len(data) != FILE_HEAD.size + size:
            print(f"{path}: skipped (not d3dcompiler_47's, or cut short)")
            continue
        entries[key] = (check, data[FILE_HEAD.size:])
    keys = sorted(entries)
    offset = 16 + PACK_ENTRY.size * len(keys)
    index = bytearray()
    blobs = bytearray()
    for key in keys:
        check, code = entries[key]
        pad = (-(offset + len(blobs))) % 16
        blobs += b"\0" * pad
        index += PACK_ENTRY.pack(key, check, offset + len(blobs), len(code))
        blobs += code
    data = b"PDXBPAK1" + struct.pack("<II", len(keys), 0) + bytes(index) + bytes(blobs)
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    write_atomic(args.out, data)
    print(f"{len(keys)} shaders, {len(data) >> 10} KiB -> {args.out}")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="command", required=True)
    s = sub.add_parser("serve")
    s.add_argument("console")
    s.add_argument("--port", type=int, default=9333)
    s.add_argument("--out", default="d3dcompile")
    s.add_argument("--lanes", type=int, default=4)
    c = sub.add_parser("compile")
    c.add_argument("dir")
    c.add_argument("items", nargs="*")
    k = sub.add_parser("pack")
    k.add_argument("dir")
    k.add_argument("out")
    args = p.parse_args()
    if sys.platform != "win32" and args.command != "pack":
        sys.exit("d3dcompiler_47.dll is Windows': run this with Windows Python (py)")
    {"serve": serve, "compile": compile_saved, "pack": pack}[args.command](args)


if __name__ == "__main__":
    main()
