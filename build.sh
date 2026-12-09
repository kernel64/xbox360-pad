#!/usr/bin/env bash
# Builds build/xbox360_pad.uf2. Toolchain locations can be overridden from the environment.
set -euo pipefail
cd "$(dirname "$0")"

: "${PICO_SDK_PATH:=E:/tools/pico/pico-sdk}"
: "${PICO_TOOLCHAIN_PATH:=E:/tools/pico/arm-gcc-14.2}"
: "${picotool_DIR:=E:/tools/pico/picotool}"
: "${pioasm_DIR:=E:/tools/pico/sdk-tools/pioasm}"
export PICO_SDK_PATH PICO_TOOLCHAIN_PATH picotool_DIR pioasm_DIR

# CMake does not track an OPTIONAL include that was missing at configure time,
# so reconfigure when wifi.local.cmake appears or changes.
if [ ! -f build/build.ninja ] || { [ -f wifi.local.cmake ] && [ wifi.local.cmake -nt build/CMakeCache.txt ]; }; then
    cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -Dpioasm_DIR="$pioasm_DIR" -Dpicotool_DIR="$picotool_DIR"
fi
cmake --build build
ls -l build/xbox360_pad.uf2
# Wi-Fi updates stage the image in the upper half of the 2 MB flash.
size=$(stat -c %s build/xbox360_pad.bin)
if [ "$size" -ge 1048576 ]; then echo "error: firmware is $size bytes, over-the-air updates need < 1 MB" >&2; exit 1; fi
