// SPDX-License-Identifier: GPL-2.0-or-later
// gc-webgpu: block of memory shared between the emulator threads (C++) and the page (JavaScript,
// which sees the same WebAssembly memory as a SharedArrayBuffer). Keep in sync with web/shared.js.
#pragma once
#include <atomic>
#include <cstdint>

namespace gcw
{
enum PadInput
{
  PAD_A, PAD_B, PAD_X, PAD_Y, PAD_Z, PAD_START, PAD_L, PAD_R,
  PAD_DUP, PAD_DDOWN, PAD_DLEFT, PAD_DRIGHT,
  PAD_MUP, PAD_MDOWN, PAD_MLEFT, PAD_MRIGHT,
  PAD_CUP, PAD_CDOWN, PAD_CLEFT, PAD_CRIGHT,
  PAD_LANALOG, PAD_RANALOG,  // analog trigger travel 0..1 (L/R above are the digital click)
  PAD_COUNT
};

constexpr uint32_t SW_FB_MAX_W = 768, SW_FB_MAX_H = 576;

struct Shared
{
  // page -> core
  float pad[32];                       // 0: one value 0..1 per PadInput
  // core -> page
  std::atomic<uint32_t> sw_seq;        // 128: bumped after each software-renderer frame is stored
  uint32_t sw_w, sw_h;                 // 132, 136
  uint32_t sw_ptr[2];                  // 140: two RGBA buffers; frame n is in sw_ptr[n & 1]
  std::atomic<uint32_t> core_state;    // 148: Core::State, or 100 = no game
  float fps, vps, speed;               // 152, 156, 160 (speed: 1.0 = full speed)
  std::atomic<uint32_t> host_alive;    // 164: incremented by the host loop
  double emu_seconds;                 // 168: emulated time since boot (speed = d(emu)/d(wall))
  // WebGPU backend: the core writes drawing commands into a ring of 32-bit words, the page replays them
  uint32_t cmd_ptr, cmd_words;         // 176, 180: address and size (in words) of the ring
  std::atomic<uint32_t> cmd_w, cmd_r;  // 184, 188: write / read position in words
  std::atomic<uint32_t> frames_sent;   // 192: pictures the core has asked the page to show
  std::atomic<uint32_t> frames_done;   // 196: pictures the page has shown
  uint32_t gpu_caps;                   // 200: page -> core, bit 0 = dual-source blending available
  // Comparison view: with lockstep set the core shows one picture, then waits for the page's go-ahead,
  // so two instances (WebGPU and Software) can be compared on exactly the same frame.
  std::atomic<uint32_t> lockstep;      // 204: page -> core
  std::atomic<uint32_t> sw_ack;        // 208: page -> core, last software frame number taken
  std::atomic<uint32_t> abort_wait;    // 212: page -> core while a game is being stopped: do not wait
  // 216..228: WebAssembly translator statistics (core -> page)
  std::atomic<uint32_t> jit_blocks;        // 216: blocks translated so far
  std::atomic<uint32_t> jit_modules;       // 220: WebAssembly modules instantiated
  std::atomic<uint32_t> jit_inline_ops;    // 224: instructions translated to WebAssembly
  std::atomic<uint32_t> jit_fallback_ops;  // 228: instructions left as interpreter calls
  uint32_t jit_off;                    // 232: page -> core, translator features to switch off (testing):
                                       //      bit 0 direct RAM access, bit 1 block chaining, bit 2 psq fast path
  // 236..248: translator counters (testing): slow-path reads, slow-path writes, interpreter calls, C++ dispatches
  uint32_t jit_cnt[4];
  // 252/256: profiling markers, what the CPU / GPU thread is doing right now (sampled by the page)
  //   cpu: 1 game code, 2 scheduler (CoreTiming), 3 waiting for GPU, 4 interpreter call, 5 MMU helper,
  //        6 translating;  gpu: 1 draw, 2 texture, 3 ring full (waiting for page), 4 frame throttle
  volatile uint32_t ph_cpu;
  volatile uint32_t ph_gpu;
  uint32_t dbg_mod_ptr, dbg_mod_len;  // 260/264: last translated module (debugging)
  uint32_t dbg_pc_ptr, dbg_ram_ptr;   // 268/272: address of the emulated pc / of emulated RAM (profiling)
  // 276/280: controller 1 as Dolphin sees it (sticks x/y, c-stick x/y | triggers L/R, buttons)
  uint32_t pad_seen_sticks, pad_seen_rest;
  uint32_t chain_stats[2];  // 284/288 (profiling): block ends that returned to C++ because time ran out / the lookup missed
  uint32_t dump_pc;         // 292 (debugging): when the block starting here is translated, its function goes to dbg_mod_ptr/len
};
static_assert(sizeof(Shared) == 296);

constexpr int CPU_CORE_WASM_TRANSLATOR = 6;  // our own CPU core id (see WasmJit.cpp)

extern Shared g_shared;
void PresentSoftwareFrame(const uint8_t* rgba, uint32_t stride_px, uint32_t x, uint32_t y,
                          uint32_t w, uint32_t h);
void RegisterWebPad();
void RegisterWebGPUBackend();
}  // namespace gcw
