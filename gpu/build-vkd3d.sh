#!/usr/bin/env bash
# vkd3d (D3D12 on Vulkan, WineHQ's, LGPL-2.1) for the PS4: the static libraries ps4_kit_link_vkd3d links,
# for ports of D3D12 renderers onto the kit's RADV (gpu/ps4_d3d12.c adds D3D12CreateDevice on RADV and
# a DXGI swap chain on VideoOut).
#
#   libvkd3d.a        the D3D12 implementation (libs/vkd3d) + vkd3d-common's blob.c
#   libvkd3d-utils.a  D3DCreateBlob, D3DCompile2, D3DReflect, D3D12SerializeRootSignature, ... (its
#                     D3D12CreateDevice and D3DCompile renamed vkd3d_utils_*: ps4_d3d12.c's device and
#                     ps4_d3dcompile.c's D3DCompile are the ones)
#   libvkd3d-shader.a DXBC/HLSL -> SPIR-V, prebuilt: the archive SSBU/TTT2 built from the same source
#                     (its HLSL parsers need bison/flex output and SPIR-V headers the kit doesn't carry)
#
# Source: vkd3d 2.1 at ~/ps4kit-build/src/vkd3d-2.1 (VKD3D_TARBALL=<vkd3d-2.1.tar.*>: unpacked there when
# missing). Output: ~/ps4kit-build/build/vkd3d.
#
#   gpu/build-vkd3d.sh
#
# vkd3d's TRACE and WARN messages are compiled out (VKD3D_NO_TRACE_MESSAGES, VKD3D_NO_DEBUG_MESSAGES):
# they cost a getenv-checked call on every D3D12 call. ERR and FIXME stay (to stderr).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
source "$HERE/../toolchain/env.sh"
SRC="${VKD3D_SRC:-$PSB/src/vkd3d-2.1}"
OUT="${PS4_VKD3D_BUILD:-$PSB/build/vkd3d}"
SHADER_LIB="${VKD3D_SHADER_LIB:-$PSB/build/vkd3d-prebuilt/vkd3d-build/libvkd3d-shader.a}"
MESA_SRC="${PS4_MESA_SRC:-$PSB/src/mesa}"
need "$PS4_CC" "$PS4_AR"

if [ ! -d "$SRC/libs/vkd3d" ]; then
    [ -n "${VKD3D_TARBALL:-}" ] || { echo "vkd3d source missing at $SRC (set VKD3D_TARBALL to a vkd3d-2.1 tarball)" >&2; exit 1; }
    mkdir -p "$(dirname "$SRC")"
    tar -xf "$VKD3D_TARBALL" -C "$(dirname "$SRC")" vkd3d-2.1
fi
[ -f "$SHADER_LIB" ] || { echo "libvkd3d-shader.a missing ($SHADER_LIB; VKD3D_SHADER_LIB=...)" >&2; exit 1; }
[ -f "$MESA_SRC/include/vulkan/vulkan.h" ] || { echo "Vulkan headers missing ($MESA_SRC/include)" >&2; exit 1; }

mkdir -p "$OUT/include" "$OUT/obj"
cat > "$OUT/include/config.h" <<'CONFIG'
/* vkd3d 2.1 on the PS4 (ps4-kit gpu/build-vkd3d.sh) */
#define HAVE_ATOMIC_EXCHANGE_N 1
#define HAVE_BUILTIN_ADD_OVERFLOW 1
#define HAVE_BUILTIN_CLZ 1
#define HAVE_BUILTIN_CTZ 1
#define HAVE_BUILTIN_POPCOUNT 1
#define HAVE_INTTYPES_H 1
#define HAVE_STDINT_H 1
#define HAVE_STDIO_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1
#define HAVE_SYNC_ADD_AND_FETCH 1
#define HAVE_SYNC_BOOL_COMPARE_AND_SWAP 1
#define HAVE_PTHREAD_H 1
#define HAVE_STRINGS_H 1
#define HAVE_SYS_STAT_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_UNISTD_H 1
#define HAVE_WCHAR_H 1
#define PACKAGE_NAME "vkd3d"
#define PACKAGE_VERSION "2.1"
#define PACKAGE_STRING "vkd3d 2.1"
#define PACKAGE_BUGREPORT ""
#define PACKAGE_TARNAME "vkd3d"
#define PACKAGE_URL ""
#define VERSION "2.1"
#define SONAME_LIBVULKAN "libvulkan.so.1"
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
CONFIG
echo '#define VKD3D_VCS_ID " (ps4-kit)"' > "$OUT/include/vkd3d_version.h"

# shellcheck disable=SC2206
CFLAGS=($PS4_BASE_FLAGS -O2 -std=gnu11 -DVKD3D_NO_TRACE_MESSAGES -DVKD3D_NO_DEBUG_MESSAGES
        -I"$OUT/include" -I"$SRC/include" -I"$SRC/include/private" -I"$MESA_SRC/include"
        -Wno-everything)

compile() {   # <archive> <defines> <sources...>
    local lib="$1" defs="$2"; shift 2
    local objs=() pids=()
    mkdir -p "$OUT/obj/$lib"
    for c in "$@"; do
        local o="$OUT/obj/$lib/$(basename "${c%.c}").o"
        # shellcheck disable=SC2086
        "$PS4_CC" "${CFLAGS[@]}" $defs -I"$SRC/$(dirname "$c")" -c "$SRC/$c" -o "$o" &
        pids+=($!); objs+=("$o")
    done
    local failed=0
    for p in "${pids[@]}"; do wait "$p" || failed=1; done
    [ $failed = 0 ] || { echo "$lib: compile failed" >&2; exit 1; }
    for o in "${objs[@]}"; do
        for sym in $RENAME; do "llvm-objcopy-$CLANG_VER" --redefine-sym "$sym=vkd3d_utils_$sym" "$o"; done
        for pair in ${REDIRECT:-}; do "llvm-objcopy-$CLANG_VER" --redefine-sym "$pair" "$o"; done
    done
    rm -f "$OUT/$lib"
    "$PS4_AR" rcs "$OUT/$lib" "${objs[@]}"
    echo "$lib: ${#objs[@]} objects"
}

# vkd3d names its threads through vkd3d-common's vkd3d_set_thread_name, which (in the prebuilt shader library,
# no pthread_setname_np configured) names nothing: libvkd3d's calls go to ps4_d3d12.c's ps4_vkd3d_set_thread_name
# instead (the kernel's name for each thread; its fence workers at the kit's boost priority).
RENAME="" REDIRECT="vkd3d_set_thread_name=ps4_vkd3d_set_thread_name" compile libvkd3d.a "-DLIBVKD3D_SOURCE" \
    libs/vkd3d/cache.c libs/vkd3d/command.c libs/vkd3d/device.c libs/vkd3d/resource.c libs/vkd3d/state.c \
    libs/vkd3d/utils.c libs/vkd3d/vkd3d_main.c libs/vkd3d-common/blob.c
# (its D3D12CreateDevice loads Vulkan with dlopen, its D3DCompile is vkd3d's HLSL compiler only: renamed in
# the objects; ps4_d3d12.c and ps4_d3dcompile.c define the real ones)
RENAME="D3D12CreateDevice D3DCompile" compile libvkd3d-utils.a "-DLIBVKD3D_UTILS_SOURCE" \
    libs/vkd3d-utils/reflection.c libs/vkd3d-utils/vkd3d_utils_main.c
cp "$SHADER_LIB" "$OUT/libvkd3d-shader.a"
echo "-> $OUT"
