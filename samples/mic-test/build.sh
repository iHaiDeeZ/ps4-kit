#!/usr/bin/env bash
# Build mic-test and package it as out/MicTest-vXX.YY.pkg (title MICT00001). Run in WSL.
#   MIC_TEST_VERSION=00.01 samples/mic-test/build.sh [clean]
# Then, from Windows (Git Bash): scripts/upload.sh out/MicTest-vXX.YY.pkg <console-ip>
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
source "$HERE/../../toolchain/env.sh"
VERSION="${MIC_TEST_VERSION:-00.00}"
B="$PSB/build/mic-test"
[ "${1:-}" = clean ] && rm -rf "$B"
export PATH="$PSB/host-tools/bin:$PATH"
need cmake ninja

ps4_cmake -S "$HERE" -B "$B" -G Ninja -DMIC_TEST_VERSION="$VERSION" > "$PSB/logs/mic-test-configure.log" \
    || { tail -30 "$PSB/logs/mic-test-configure.log"; exit 1; }
ninja -C "$B" -j"$JOBS" > "$PSB/logs/mic-test-build.log" 2>&1 \
    || { grep -E "error|undefined" "$PSB/logs/mic-test-build.log" | head -40; exit 1; }

STAGE="$B/stage"
rm -rf "$STAGE"
mkdir -p "$STAGE/sce_sys"
cp "$B/mic_test_eboot/eboot.bin" "$STAGE/eboot.bin"
cp "$HERE/sce_sys/icon0.png" "$STAGE/sce_sys/"
PKG="$(NO_RIGHT_SPRX=1 bash "$PS4_KIT/scripts/make-pkg.sh" "$STAGE" MICT00001 "Mic Test" "$VERSION" MICTEST000 "$PSB/out" | tail -1)"
mkdir -p "$PS4_KIT/out"
NAME="MicTest-v$VERSION.pkg"
cp "$PKG" "$PS4_KIT/out/$NAME"
# Symbols of every packaged build: crash logs are symbolized against the exact binary.
cp "$B/mic_test_eboot/mic_test.oelf" "$PSB/oelf/mic-test-v$VERSION.oelf"
cp "$B/mic_test" "$PSB/oelf/mic-test-v$VERSION.elf"
ls -la "$PS4_KIT/out/$NAME"
