# ps4-kit

A shared foundation for homebrew PS4 ports: a toolchain, a runtime, a Vulkan driver, a display
presenter and packaging scripts, maintained in one place instead of as a separate copy inside every
port.

ps4-kit builds on the open-source [OpenOrbis](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain)
toolchain. It uses no official Sony SDK.

## Features

- **Toolchain:** clang 21 and libc++ 21 on top of the OpenOrbis C runtime (musl), tuned for the PS4's
  CPU (AMD Jaguar, `-march=btver2`). Includes a CMake toolchain file and a libc header overlay.
- **Runtime:**
  - a dlmalloc heap with blocking locks, per-thread arenas and overflow heaps;
  - thread-safe stdio;
  - a file layer: `*at` calls, a working directory, path cleanup;
  - DNS, plus SMB and NFS shares under `/net`;
  - lazily backed thread stacks;
  - thread priorities by name, and round-robin scheduling;
  - a starvation guard.
- **Diagnostics:**
  - a crash log;
  - a sampling profiler and a hot-function profiler;
  - thread dumps;
  - the kernel's view of every thread (running, ready, or what it sleeps on).

  Every diagnostic can be switched off.
- **Vulkan:** Mesa 26.0.8 with RADV on the PS4's GPU (GCN 1.1, Liverpool), carried as a series of
  37 PS4 patches, plus a Vulkan swapchain on VideoOut.
- **Direct3D:**
  - Direct3D 12 through vkd3d, with a DXGI swap chain on VideoOut.
  - `D3DCompile`, backed by bytecode from Microsoft's compiler.
  - An experimental Direct3D 9 subset.
- **Packaging:** builds `eboot.bin` and a `.pkg`, and uploads to a console over FTP.

## Status

Newer ports (Conker: Live & Reloaded, Tekken Tag 2, Etterna, Godot, Space Cadet Pinball) build on
ps4-kit. It merges the separate copies that had grown inside twelve earlier ports (CEMUPS4, Conker,
March33, Resonance, SMW, SSBU, Sonic, Vita3K/HENkaku, rcps3, xemu-ps4, G-Diffuser, PS2/DawnStation),
keeping each copy's fixes. Those ports still carry their own copies. `docs/merge-notes/` records
where each piece came from, and what each port needs to set when it moves over.

## Repository layout

| Path | Contents |
|---|---|
| `ps4-kit.cmake` | CMake entry points: `ps4_kit_app`, `ps4_kit_link_mesa`, `ps4_kit_link_vkd3d`, `ps4_kit_link_d3d9` |
| `toolchain/` | Toolchain file, `env.sh`, libc header overlay, sysroot and libc++ build scripts |
| `runtime/` | Runtime sources. Public API: `ps4_kit.h`, `ps4_kit_diag.h`, `ps4_kit_io.h` |
| `gpu/` | `build-mesa.sh` and `mesa-patches/`; Vulkan WSI (`ps4_vk_wsi.*`); Direct3D 12 (`build-vkd3d.sh`, `ps4_d3d12.*`); `ps4_d3dcompile.c`; Direct3D 9 (`ps4_d3d9.*`, `d3d9-shaders/`) |
| `scripts/` | Build-tree setup, packaging, upload, crash-log and profile tools, `d3dcompile-helper.py` |
| `samples/kit-test/` | Self-test and benchmarks that run on the console; also the template for a new port |
| `samples/d3d9-test/` | Sample client for the Direct3D 9 layer |
| `docs/` | Platform notes and per-port findings |

## Requirements

- **Build host:** Linux or WSL 2. Building inside WSL's own file system is much faster than building
  on a Windows drive.
- **Toolchain:**
  - OpenOrbis from PacBrew, at `/opt/pacbrew/ps4/openorbis` (override with `OPENORBIS`);
  - clang, lld and llvm 21;
  - CMake, Ninja and `glslangValidator`;
  - Python 3.
- **Console:** a PS4 that runs homebrew and has an FTP server (port 2121 by default; override with
  `PS4_FTP_PORT`).

## Getting started

Set up the build tree once, build the Mesa driver, then build the sample:

```bash
bash ~/ps4-kit/scripts/seed-build-tree.sh      # once: creates ~/ps4kit-build, the ~/ps4-kit link and the sysroot
bash ~/ps4-kit/gpu/build-mesa.sh               # RADV static libraries in ~/ps4kit-build/build/mesa
KIT_TEST_VERSION=00.01 bash ~/ps4-kit/samples/kit-test/build.sh
```

How `seed-build-tree.sh` gets the sysroot:
- **Default:** it copies the sysroot from an existing tree; `SEED_SYSROOT` names which one.
- **Building it from source:** run `toolchain/prepare-sysroot.sh` and `toolchain/build-libcxx.sh`.

Upload the package to the console:

```bash
scripts/upload.sh out/PS4Kit-Test-v00.01.pkg <console-ip>
```

On Windows, run `upload.sh` from Git Bash rather than from WSL: the console has been seen to undo
uploads sent from inside WSL.

## Using ps4-kit in a port

```cmake
include(~/ps4-kit/ps4-kit.cmake)

add_executable(app ...)
ps4_kit_link_mesa(app)   # if the app renders with Vulkan
ps4_kit_app(app)         # runtime objects, linker wraps, eboot.bin
```

Configure with `-DCMAKE_TOOLCHAIN_FILE=~/ps4-kit/toolchain/ps4-kit-toolchain.cmake`, or use the
`ps4_cmake` helper from `toolchain/env.sh`.

Heap and diagnostics settings are documented in the runtime headers. Profilers start disabled.

## Platform notes

These pitfalls of the PS4 toolchain and system shaped the kit's design. Keep them in mind when
changing it or porting onto it.

- **Undefined weak symbols break the eboot.** A weak symbol that nothing defines becomes an import,
  and `create-fself` rejects the eboot with "missing module for symbol". Hooks therefore get weak
  no-op definitions, not weak declarations.
- **`--wrap` leaves imports behind.**
  - The wrapped name stays an import. So functions that no linked system library exports
    (`mkdirat`, `renameat`, `faccessat`, `readlinkat`) are defined outright instead of wrapped.
  - If nothing in the program calls a wrapped function, `__real_<name>` also stays an import. So
    wraps of libc functions are linked with `--undefined=<name>`, which pulls in the libc member.
- **Include order:** libc++'s include flags must come before the libc overlay's.
- **stdio is not thread-safe by default.**
  - musl enables its per-`FILE` locks only in its own `pthread_create`, and PS4 threads come from
    libkernel, so those locks never turn on.
  - Unbuffered streams such as stderr write through a buffer on the printing thread's stack, so
    concurrent prints corrupt each other's stacks.
  - `runtime/ps4_stdio.cpp` wraps every stdio output call in one recursive lock. Ports must keep
    these wraps, and must not print through `*_unlocked` calls from several threads.
  - The `snprintf` family writes to a stack-local `FILE` and does not take the lock.
- **A signal handler that parks or ends its thread** (a suspended or killed guest thread) asks `ps4_hold_signal(sig)`
  first: inside the heap or stdio the thread may hold a lock of the whole process. The signal is then sent again as the
  thread leaves. Host test: `tests/signals`.
- **All 8 render backends (Mesa patch 0036) are not measured yet.** Before it, the raster setup reached
  4 of them. `RADV_PS4_RASTER=0` brings the old setup back; see
  [`docs/raster-setup.md`](docs/raster-setup.md).
- **The GPU's buffers and the app's own direct memory come from one pool.** An app with its own memory manager
  there can define `uint64_t ac_ps4_reclaim_memory(uint64_t size)` (Mesa patch 0037): RADV calls it before a buffer
  allocation fails, on any thread; it must not call Vulkan. Release what is held but unused, return the bytes, and
  the allocation is tried again. Without one, nothing changes.
- **Scheduling is strictly by priority.**
  - Priorities run from 256 (highest) to 767 (lowest); the default is 700.
  - Threads of the same priority get no time slices: a busy thread keeps its core until it blocks.
  - A starved thread is never boosted. Busy-wait loops written for Windows can therefore occupy
    every core while the thread they wait on is ready but never runs.
  - `ps4_kit_start_starvation_guard` reads the kernel's thread state each period, and raises the
    priority of any thread left ready without a core for too long.
  - A guard reaches the threads of its own process only (`rtprio_thread` finds no others). An app that runs
    processes of its own calls `ps4_kit_start_guard` in each: a starved thread shares the cores at the program's
    normal priority until its work is done. Host tests: `tests/guard`.
  - `ps4_kstate_report` writes that state into a freeze report without using signals, stdio or the
    heap.

## License

ps4-kit is released under the MIT License; see [`LICENSE`](LICENSE). The Mesa patches are covered by
Mesa's MIT license, and `runtime/third_party/dlmalloc` keeps Doug Lea's notice.

This project is not affiliated with or endorsed by Sony Interactive Entertainment. "PlayStation" and
"PS4" are trademarks of Sony Interactive Entertainment Inc.
