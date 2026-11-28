# gc-webgpu

A GameCube emulator that runs in the browser: the [Dolphin](https://dolphin-emu.org) emulator core
compiled to WebAssembly, a WebGPU renderer written for this project, and a PowerPC → WebAssembly
translator CPU core. Local experiment only — nothing here is deployed or published.

## Licence

Dolphin is licensed **GPL-2.0-or-later**; its licence files are kept untouched in
`vendor/dolphin/COPYING` and `vendor/dolphin/LICENSES/`. Everything written for this project
(`src/`, `web/`, `tools/`, `cmake/`, `index.html`) is also **GPL-2.0-or-later**, so the combined
program is GPL-compatible. Dolphin source: commit `44a1e006d172b426c489581ee1c362b82438438d`,
cloned unmodified. **No vendor patches are needed** (`patches/` is empty): everything is done with a
force-included header (`src/compat.h`), CMake options (`cmake/`), and two linker wraps.

This port is maintained separately from upstream Dolphin. No games, BIOS/IPL dumps or other downloads are included. The two test programs in
`testrom/` are generated from scratch by `tools/mkdol.py`.

## Build and run

Needs the Emscripten SDK 7.0.1 that already sits in `../ds-webgpu/vendor/emsdk` (used in place, not
modified), CMake and Python 3.

```bash
./configure.sh
```

```bash
./build.sh
```

Run `python3 tools/serve.py` from the repository root. The server adds the cross-origin isolation
headers that WebAssembly threads need. Open
`http://localhost:8772/`. Use a browser with WebGPU (tested in a Chromium-based browser).

On the page: drop a `.dol`, `.elf`, `.iso`, `.gcm` or `.rvz` file (or use "Open file…"), or press
"Built-in test scene". Keyboard: X=A, Z=B, S=X, A=Y, D=Z, Enter=Start, Q/W=L/R, arrows = control
stick, IJKL = C-stick, TFGH = D-pad; every pad button is also clickable on the page.
URL options for testing: `?demo`, `?bench`, `renderer=webgpu|software|compare|none`,
`cpu=0|5|6`, `ir=1..4`, `uncap`, `dual`.

## How it is put together

- **Threads, not single-core.** The build uses WebAssembly threads (pthreads). Dolphin starts
  several threads and blocks on them; a single-threaded build would have needed deep changes to
  Dolphin. The price is that the page must be served with COOP/COEP headers. The page reads the
  emulator's shared memory directly (controller state, software frames, the WebGPU command stream).
- **Boot** is without the IPL (Dolphin's high-level boot); DSP is high-level; audio is off.
- **WebGPU renderer** (`src/WebGPUBackend.cpp`, `web/gpu.js`, `web/shaders.js`): a Dolphin video
  backend that sends draw state, vertices, decoded textures and the TEV/transform settings through
  a ring buffer in shared memory to the page, which draws with WebGPU. It uses the **"ubershader"**
  approach: one hand-written WGSL vertex + pixel shader that reads Dolphin's settings blocks and
  evaluates TEV stages in a loop. Chosen over generating a shader per material because Dolphin's
  generators emit GLSL (which would need translating to WGSL at run time) and because it needs only
  a dozen pipelines, so there is no shader-compile stutter. Costs some GPU time per pixel.
- **WebAssembly translator** (`src/WasmJit.cpp`): blocks first run through interpreter functions;
  hot blocks are translated in batches into one WebAssembly module, instantiated on the CPU thread
  and called through the function table. Integer, branch, load/store, and common floating point and
  paired-single instructions are translated; everything else calls the interpreter. Idle loops are
  skipped (also by the cached interpreter; the plain interpreter cannot).

## What works (tested, in a Chromium-based browser on an Apple GPU)

- Stage 1: the built-in homebrew-style test program shows its picture through Dolphin's Software
  renderer; fps and speed are shown; keyboard and on-screen pad reach the program; loading through
  the file button, a fetched file, and a synthetic drop event.
- Stage 2: the same scene through WebGPU. The page reports the adapter (`apple / metal-3`,
  hardware, not a fallback) and the renderer reported 0 WebGPU errors. Covered by the test scene:
  TEV stages incl. konst colours and indirect textures, alpha test, blending, depth, fog, texture
  formats I4/I8/IA4/IA8/RGB565/RGB5A3/RGBA8/CI4/CI8/CMPR (decoded by Dolphin), EFB copy to
  texture, XFB presentation, lines/points, internal resolution 1×–4× (3× checked: 1920×1584).
- "Compare both" runs two cores frame-locked and counts differing pixels against the Software
  renderer: about **6.5 %** of pixels differ by more than 16/255, almost all on sharp colour edges
  (the Software reference goes through the console's YUV video-out conversion, WebGPU presents RGB)
  plus line/point thickness. ~97 % differ by at least 1/255 for the same YUV reason.
- Stage 3: the translator runs both test programs with a correct picture; 94 % of the instructions
  in hot blocks were translated, the rest fall back.

## Measured speed (100 % = a real GameCube; uncapped, 8-second samples, a Mac with an Apple GPU)

| Test program | Interpreter | Cached interpreter | WebAssembly translator |
|---|---|---|---|
| `gxbench.dol` (CPU-heavy: full Mandelbrot every frame), no picture | 5.0 % | 29.2 % | 85.4 % |
| `gxtest.dol` (light scene, mostly idle), no picture | 6.9 % | 124.7 % | 387 % |
| `gxbench.dol` with WebGPU picture | — | — | 90 % (52.6 fps) |

Software renderer with the interpreter: about 6 %, ~2 fps. These replace the earlier guesses
(5–20 % interpreter, 30–70 % translator). They are for small test programs, not games.

## What does not work / is missing

- No GPU read-back: EFB peeks/pokes, EFB copies to RAM and bounding box are not supported, so
  effects that read the picture back will be wrong.
- Logic ops are approximated with blending; lines and points are always 1 pixel wide; no
  anti-aliasing, no anisotropic filtering, no stereo, no post-processing, no custom textures.
- Translator floating point is simplified: FPSCR flags are not updated, multiply-add is not fused,
  NaN details differ. Blocks are not linked to each other; memory access goes through helper calls.
- No sound, no memory cards/saves, no save states, one controller.

## Not verified

- **No commercial game and no third-party homebrew was run** (nothing was downloaded); only the
  two generated test programs. Real software will hit paths these do not.
- Disc images (`.iso/.gcm/.rvz`): files are mounted so they are read on demand from the dropped
  file, but no disc image was available to test.
- A real mouse drag-and-drop (only a synthetic drop event), the "graphics on its own thread"
  option, Firefox/Safari, non-Apple GPUs, and the translator with FP-heavy real software.
