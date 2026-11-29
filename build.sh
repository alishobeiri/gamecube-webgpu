#!/bin/bash
# gc-webgpu: configure (first time) and build. Output: web/dolphin.js + web/dolphin.wasm, testrom/*.dol
set -e
cd "$(dirname "$0")"
# apply our small Dolphin changes (patches/*.patch) to a clean checkout; a tree with local edits is
# left alone (regenerate with: git -C vendor/dolphin diff > patches/<name>.patch)
if git -C vendor/dolphin diff --quiet; then
  for p in patches/*.patch; do git -C vendor/dolphin apply "../../$p"; done
fi
[ -f build/Makefile ] || ./configure.sh
source "${EMSDK_DIR:-vendor/emsdk}/emsdk_env.sh" >/dev/null 2>&1
cmake --build build -j"${JOBS:-12}" --target gcweb
python3 tools/mkdol.py
