#!/bin/bash
# gc-webgpu: configure (first time) and build. Output: web/dolphin.js + web/dolphin.wasm, testrom/*.dol
set -e
cd "$(dirname "$0")"
# apply our small Dolphin changes (patches/*.patch) once
for p in patches/*.patch; do
  git -C vendor/dolphin apply --reverse --check "../../$p" 2>/dev/null || git -C vendor/dolphin apply "../../$p"
done
[ -f build/Makefile ] || ./configure.sh
source "${EMSDK_DIR:-vendor/emsdk}/emsdk_env.sh" >/dev/null 2>&1
cmake --build build -j"${JOBS:-12}" --target gcweb
python3 tools/mkdol.py
