# Performance notes

These measurements follow the development of the browser port. A speed of 100% means the emulator kept pace with a GameCube. The synthetic benchmarks used uncapped eight-second samples on a Mac with an Apple GPU. The game measurements below describe their own scenes and sampling conditions.

## Early benchmarks

| Test program | Interpreter | Cached interpreter | WebAssembly translator |
|---|---|---|---|
| `gxbench.dol` (CPU-heavy: full Mandelbrot every frame), no picture | 5.0 % | 29.2 % | 85.4 % |
| `gxtest.dol` (light scene, mostly idle), no picture | 6.9 % | 124.7 % | 387 % |
| `gxbench.dol` with WebGPU picture | — | — | 90 % (52.6 fps) |

Software renderer with the interpreter: about 6 %, ~2 fps. These replace the earlier guesses
(5–20 % interpreter, 30–70 % translator). They are for small test programs, not games.

## Super Smash Bros. Melee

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

## Super Mario Strikers

Ninth round. It reads and writes memory through addresses outside the usual
0x80000000 RAM window (Dolphin's fake VMEM at 0x7E000000 and its own BAT mappings), ~10 million
accesses per second, each of which went through a C++ call. Loads and stores that miss the RAM
window now translate the address through Dolphin's data BAT table in generated code and use RAM,
fake VMEM or the locked L1 cache (0xE0000000) directly (`?jitoff=32768` / `16384` turn these off).
Slow accesses 10 M/s -> 0; in a match the CPU thread went from ~9 % spare to ~40 % spare (60 fps).
