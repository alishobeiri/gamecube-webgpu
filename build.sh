#!/bin/bash
# gc-webgpu: configure (first time) and build. Output: web/dolphin.js + web/dolphin.wasm, testrom/*.dol
set -e
cd "$(dirname "$0")"
[ -f build/Makefile ] || ./configure.sh
source "${EMSDK_DIR:-vendor/emsdk}/emsdk_env.sh" >/dev/null 2>&1
cmake --build build -j"${JOBS:-12}" --target gcweb
python3 tools/mkdol.py
