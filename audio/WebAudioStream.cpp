// SPDX-License-Identifier: GPL-2.0-or-later
// gc-webgpu audio: a Dolphin sound output that puts the mixed game audio (48 kHz, 16-bit stereo)
// into a ring buffer in the shared WebAssembly memory. The page plays it with an AudioWorklet
// (audio/audio.js, audio/audio-worklet.js). Hooked in by wrapping AudioCommon::InitSoundStream at
// link time, so Dolphin's own files stay untouched.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <thread>

#include <emscripten/emscripten.h>

#include "AudioCommon/AudioCommon.h"
#include "AudioCommon/SoundStream.h"
#include "Core/System.h"

namespace
{
constexpr uint32_t RATE = 48000;
constexpr uint32_t RING_FRAMES = 16384;   // power of two; about 340 ms
constexpr uint32_t TARGET_FRAMES = 4096;  // keep about 85 ms queued ahead of the speakers
constexpr uint32_t CHUNK = 256;

// Read by the page; layout must match audio/audio.js.
struct AudioRing
{
  uint32_t data_ptr;             // 0: int16 stereo frames, RING_FRAMES of them
  uint32_t frames;               // 4: RING_FRAMES
  uint32_t rate;                 // 8: samples per second
  std::atomic<uint32_t> w;       // 12: frames written (core), wraps
  std::atomic<uint32_t> r;       // 16: frames read (page), wraps
  std::atomic<uint32_t> active;  // 20: 1 while a game produces sound
  uint32_t reserved[2];
};
alignas(16) int16_t s_data[RING_FRAMES * 2];
AudioRing s_ring{};

class WebAudioStream final : public SoundStream
{
public:
  ~WebAudioStream() override { SetRunning(false); }
  bool Init() override
  {
    GetMixer()->SetSampleRate(RATE);
    s_ring.w.store(s_ring.r.load());  // start with an empty queue
    return true;
  }
  bool SetRunning(bool running) override
  {
    if (running == m_running.load())
      return true;
    m_running.store(running);
    if (running)
    {
      m_thread = std::thread([this] { Loop(); });
    }
    else if (m_thread.joinable())
    {
      m_thread.join();
    }
    s_ring.active.store(running ? 1 : 0);
    return true;
  }

private:
  void Loop()
  {
    using Clock = std::chrono::steady_clock;
    uint32_t last_r = s_ring.r.load();
    auto last_r_time = Clock::now(), last_drop = Clock::now();
    while (m_running.load())
    {
      const uint32_t w = s_ring.w.load(), r = s_ring.r.load();
      const uint32_t queued = w - r;
      const auto now = Clock::now();
      if (r != last_r)
      {
        last_r = r;
        last_r_time = now;
      }
      else if (now - last_r_time > std::chrono::milliseconds(200))
      {
        // The page is not playing (no click yet, tab muted or in the background): keep taking
        // sound from the mixer at real-time pace and throw it away, so Dolphin's queue does not
        // overflow and playback starts with current sound rather than a stale backlog.
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(now - last_drop).count();
        uint32_t due = static_cast<uint32_t>(std::min<int64_t>(us * RATE / 1000000, CHUNK * 8));
        last_drop = now;
        while (due > 0)
        {
          const uint32_t n = std::min(due, CHUNK);
          GetMixer()->Mix(m_scratch, n);
          due -= n;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        continue;
      }
      last_drop = now;
      if (queued < TARGET_FRAMES)
      {
        uint32_t n = std::min(TARGET_FRAMES - queued, CHUNK);
        const uint32_t pos = w & (RING_FRAMES - 1);
        n = std::min(n, RING_FRAMES - pos);  // stop at the end of the ring; the rest next round
        GetMixer()->Mix(&s_data[pos * 2], n);
        s_ring.w.store(w + n);
        continue;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
  }
  int16_t m_scratch[CHUNK * 2];
  std::atomic<bool> m_running{false};
  std::thread m_thread;
};
}  // namespace

extern "C" EMSCRIPTEN_KEEPALIVE AudioRing* gc_audio()
{
  s_ring.data_ptr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(s_data));
  s_ring.frames = RING_FRAMES;
  s_ring.rate = RATE;
  return &s_ring;
}

// Linked with -Wl,--wrap=_ZN11AudioCommon15InitSoundStreamERN4Core6SystemE (cmake/targets.cmake):
// every boot gets our output instead of the configured desktop one.
extern "C" void __wrap__ZN11AudioCommon15InitSoundStreamERN4Core6SystemE(Core::System& system)
{
  auto stream = std::make_unique<WebAudioStream>();
  stream->Init();
  system.SetSoundStream(std::move(stream));
}
