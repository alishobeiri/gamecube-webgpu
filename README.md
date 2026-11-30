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

This port is maintained separately from upstream Dolphin. No games, BIOS/IPL dumps or other
downloads are included. The two test programs in `testrom/` are generated from scratch by
`tools/mkdol.py`.

## Build and run

Needs the Emscripten SDK 7.0.1 in `vendor/emsdk` (git-ignored; or set `EMSDK_DIR`), CMake and Python 3.
Clone with `--recurse-submodules` to get Dolphin.

```bash
./configure.sh
```

```bash
./build.sh
```

Run the local server from the repository root.

```bash
python3 tools/serve.py
```

Open [http://localhost:8772/](http://localhost:8772/) in a browser with WebGPU support.
The server sends the cross-origin isolation headers that WebAssembly threads require.

On the page: drop a `.dol`, `.elf`, `.iso`, `.gcm` or `.rvz` file (or use "Open file…"), or press
"Built-in test scene". Keyboard: X=A, Z=B, S=X, A=Y, D=Z, Enter=Start, Q/W=L/R, arrows = control
stick, IJKL = C-stick, TFGH = D-pad; hold Shift for a half tilt of both sticks (walk, tilt
attacks); for opposite directions the key pressed last wins. Every pad button is also clickable.
A game controller (Gamepad API, standard mapping) works too: buttons by position (bottom A, left B,
right X, top Y), LB/RB = Z, analog triggers = analog L/R with the click at 90 % travel, left
stick = control stick, right stick = C-stick, 12 % radial dead zone; polled every 4 ms.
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
  skipped (also by the cached interpreter; the plain interpreter cannot). Speed-ups found by
  profiling a real game:
  - *direct RAM access*: loads/stores to `0x80000000…`/`0xC0000000…` inside main RAM read and write
    Dolphin's RAM buffer directly (with byte swapping); everything else goes through the MMU helpers;
    writes to the graphics FIFO (`0xCC008000`) go straight to Dolphin's gather pipe;
  - *block chaining*: a block ends by looking up the next block in Dolphin's fast block map and
    tail-calling it (`return_call_indirect`) while the time slice lasts, instead of returning to C++;
    if a browser rejects tail calls the translator retries without chaining;
  - `psq_l`/`psq_st` are specialised for the GQR format (float/u8/u16/s8/s16 + scale) seen when the
    block is translated, with a run-time check that falls back to the interpreter if it changes;
  - `dcbz`, `dcbst`, `dcbi`, `lmw`, `stmw`, `mfmsr`, the common case of `mtmsr` (only MSR.EE changes
    and no interrupt is pending), `fctiwz`, `ps_sum0/1`, `ps_muls0/1`, `ps_madds0/1` are translated.
  - *registers in locals*: within a block, GPRs, FPRs (ps0/ps1) and CR fields live in WebAssembly
    locals (two passes: find what a block uses, then load on entry / write back on exits and around
    interpreter calls);
  - *bigger blocks*: Dolphin's analyser follows unconditional branches and calls (and their returns)
    and continues past conditional branches, which leave the block only when taken;
  - hardware registers (`0xCC00xxxx`) go straight to Dolphin's MMIO handlers.
  `?jitoff=N` switches features off for comparison (bit 0 RAM, bit 1 chaining, bit 2 psq, bit 3 CR
  caching). The page also exposes thread activity markers (`ph_cpu`/`ph_gpu` in shared memory) for
  sampling where time goes.

## What works (tested, in a Chromium-based browser on an Apple GPU)

- Stage 1: the built-in homebrew-style test program shows its picture through Dolphin's Software
  renderer; fps and speed are shown; keyboard and on-screen pad reach the program (the buttons are bound in code,
  `ApplyPadMapping` in `src/main.cpp`: Dolphin ignored the written controller file and crossed the buttons over); loading through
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

Super Smash Bros. Melee, WebAssembly translator + WebGPU, speed capped at 100 %, 4–6-second samples
in the in-app browser pane (sample-to-sample spread is about ±10 points):

| Scene | Before the speed-ups (single thread) | After (graphics on its own thread, the default now) |
|---|---|---|
| Intro movie | 40–50 % | 84–97 % |
| Title screen | 23–35 % | 53–77 % |
| Character select | ~23 % | ~100 % |
| Match, Pokémon Stadium | 28–35 % | 72–105 % |
| Match, Hyrule Temple | — | 62–73 % |

After the second round (registers in locals, bigger blocks, FIFO/MMIO shortcuts): title screen
97–104 %, menus and character select 100 %, matches about 87–103 % on Pokémon Stadium and 76–88 %
on heavier stages (Brinstar Depths, Icicle Mountain); the CPU benchmark went from 85 % to 210 %
uncapped. In matches the CPU thread now spends ~97 % of its time in translated game code.

Third round (four-player VS matches against CPUs, Jungle Japes): 44–68 % before, 92–97 % after.
Changes: idle loops inside bigger blocks were no longer skipped (a block is now cut just before a
small inner loop so Dolphin's idle-loop detection sees it again); graphics FIFO writes are appended
to Dolphin's gather pipe buffer directly from generated code; and in blocks that do not branch back
to their own start, registers are loaded just before their first use and exits write back only what
has been written so far (`?jitoff=16` turns that off).

Fourth round: a repeatable benchmark (Dolphin save states replayed in the page; see `savestate` /
`loadstate` host commands) on a four-player brawl on Princess Peach's Castle: about 72–80 %. An
experimental region compiler (several blocks per WebAssembly function, joined by a `br_table`
dispatch) was added, off at first (now on by default, see the seventh round): it was correct but not faster then,
because exits from a region must write back every register any member may change. Batching FIFO
hand-overs and following more calls per block were also measured and gave no gain.

Fifth round, same replay: 72–80 % → 85–98 % (about 60 fps most of the time). Interpreter calls in the
brawl went from ~500,000/s to ~18,000/s: every remaining call had become expensive because cached
registers are written back and reloaded around it. Newly translated: `cror` and the other CR logic
ops, `dcbf` (direct helper that only invalidates translated code), `frsp`, `fsel`, `stfiwx`,
`frsqrte`/`fres` (Dolphin's bit-exact estimates, FPSCR not updated), `mfspr`/`mtspr` for registers
that are plain storage in Dolphin (LR, CTR, GQR0–7, SPRG0–3, SRR0/1, DAR, DSISR) and `mftb`. Loads
and stores based on r1/r2/r13 (stack and small-data areas, EABI) address RAM directly
(`?jitoff=64` turns that off).

The CPU benchmark (`gxbench.dol`, no picture) went from 57 % to 85 % with the new translator features
in the same session. The remaining time in matches is mostly outside the translated game code
(Dolphin's graphics command processing and our WebGPU command stream), not the interpreter.

Sixth round, graphics FIFO hand-over. Every 32 bytes the game sent to the graphics chip, Dolphin
updated the FIFO status, a shared counter and woke the graphics thread; on the results screen that
was ~16 % of the CPU thread (9 % in the brawl). Generated code now collects 256 bytes before handing
over, and Dolphin does that bookkeeping once per batch (`patches/dolphin-batched-gather-pipe.patch`,
applied by `build.sh`; the CPU loop and idle skips hand over anything left). Hand-over time 16 % -> 3 %
(results) and 9 % -> 2 % (brawl); results screen 56-60 % -> 65-72 %, brawl 70-71 % -> 74-79 % on the
same machine and run. `?jitoff=128` goes back to 32-byte hand-overs. The CPU thread now spends ~95 %
of its time in translated game code, spread thinly across many functions.

Seventh round. A/B tests now run in a separate Chrome driven over the DevTools protocol (one boot,
the translator options switched between state loads, several 6-second windows each; ±1 point).
The region compiler, measured that way, is faster now: results screen 72 % -> 79 %, brawl 80-87 % ->
87-90 %, so it is on by default (`?jitoff=32` turns it off); 4 blocks per region beat 8, 16 and 32.
Chain-miss counters are off unless `?jitoff=256` (they shared a cache line with the GPU thread's
marker). Profiling (`?jitoff=512` names translated functions after their block) shows ~93 % of the
CPU thread in translated code spread over ordinary integer code; byte swaps cost ~0.2 ns per access;
Chrome's baseline wasm compiler costs ~4 points on the long tail of warm blocks (not under our control).

Eighth round (same A/B setup). Region members now load registers lazily, like plain blocks: each
member loads a register just before its first use and writes back only what it changed when it is
left, and jumps between members stay inside the function (`br_table`). Before, entering a region
loaded every register any member might use and every exit wrote back everything any member might
change. Results screen 81 % -> 92 %, brawl 94 % -> 96-101 % (`?jitoff=8192` turns it off; regions
with a member that branches straight back to its own start keep the old scheme). Also: pending
external/decrementer interrupts no longer stop block chaining (they are only taken at the end of the
time slice anyway): returns to C++ went from ~905,000/s to ~32,000/s (+1-2 points; `?jitoff=4096`).
Measured and not kept: deeper call following in the analyser (2/4/8: same), skipping the FIFO
high-watermark early exit (same).

Ninth round, Super Mario Strikers. It reads and writes memory through addresses outside the usual
0x80000000 RAM window (Dolphin's fake VMEM at 0x7E000000 and its own BAT mappings), ~10 million
accesses per second, each of which went through a C++ call. Loads and stores that miss the RAM
window now translate the address through Dolphin's data BAT table in generated code and use RAM,
fake VMEM or the locked L1 cache (0xE0000000) directly (`?jitoff=32768` / `16384` turn these off).
Slow accesses 10 M/s -> 0; in a match the CPU thread went from ~9 % spare to ~40 % spare (60 fps).

Save states: **Save state / Load state** in the header (or F5 / F7), three slots per game. They are
Dolphin's own snapshots, stored in this browser's IndexedDB (database `gcw-saves`) under the game
file's name and size; nothing leaves the browser. A snapshot is about 20 MB.

## What does not work / is missing

- No GPU read-back: EFB peeks/pokes, EFB copies to RAM and bounding box are not supported, so
  effects that read the picture back will be wrong.
- Logic ops are approximated with blending; lines and points are always 1 pixel wide; no
  anti-aliasing, no anisotropic filtering, no stereo, no post-processing, no custom textures.
- Translator floating point is simplified: FPSCR flags are not updated, multiply-add is not fused,
  NaN details differ; `fctiwz` does not set FPSCR flags. Registers live in Dolphin's CPU state in
  memory (not cached in WebAssembly locals across instructions).
- Matches do not yet hold full speed on every stage (see the table above).
- No memory card file on disk (save data lives in browser memory and is lost on reload), no save
  states, one controller. Sound output is being added separately (`audio/`), not checked here.

## Not verified

- **One commercial disc, supplied by the user, was played** (Super Smash Bros. Melee, NKit image):
  boot, save data creation, intro, menus, character select and Classic-mode matches work with
  correct-looking graphics and controls. Other games are untested.
- A real mouse drag-and-drop (only a synthetic drop event), Firefox/Safari, non-Apple GPUs, and the translator with FP-heavy real software.
