#!/bin/sh
# Configures the Dolphin core for WebAssembly (interpreter-only, headless, threads). Run via build.sh.
set -e
cd "$(dirname "$0")"
EMSDK_DIR="${EMSDK_DIR:-../ds-webgpu/vendor/emsdk}"
. "$EMSDK_DIR/emsdk_env.sh" >/dev/null 2>&1
emcmake cmake -S vendor/dolphin -B build -DCMAKE_BUILD_TYPE=Release \
 "-DCMAKE_PROJECT_dolphin-emu_INCLUDE=$PWD/cmake/inject.cmake" \
 -DENABLE_GENERIC=ON -DENABLE_HEADLESS=ON -DENABLE_QT=OFF -DENABLE_NOGUI=OFF -DENABLE_CLI_TOOL=OFF -DENABLE_TESTS=OFF \
 -DENABLE_X11=OFF -DENABLE_EGL=OFF -DUSE_UPNP=OFF -DENABLE_ALSA=OFF -DENABLE_PULSEAUDIO=OFF -DENABLE_CUBEB=OFF -DENABLE_LLVM=OFF \
 -DENABLE_VULKAN=OFF -DUSE_DISCORD_PRESENCE=OFF -DUSE_MGBA=OFF -DENABLE_AUTOUPDATE=OFF -DUSE_RETRO_ACHIEVEMENTS=OFF -DENABLE_ANALYTICS=OFF \
 -DENCODE_FRAMEDUMPS=OFF -DENABLE_SDL=OFF -DUSE_SYSTEM_LIBS=OFF \
 -Ddatadir=/dolphin-data -DCMAKE_C_FLAGS="-pthread" -DCMAKE_CXX_FLAGS="-pthread"
