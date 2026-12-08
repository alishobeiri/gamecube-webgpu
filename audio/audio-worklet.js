// SPDX-License-Identifier: GPL-2.0-or-later
// gc-webgpu audio: AudioWorklet that plays 16-bit stereo frames from the emulator's ring buffer
// in shared WebAssembly memory (layout: audio/WebAudioStream.cpp).
class GcAudio extends AudioWorkletProcessor {
  constructor() {
    super();
    this.ring = null;
    this.port.onmessage = (e) => {
      if (!e.data) { this.ring = this.u32 = this.data = null; return; }
      const { buffer, ring } = e.data;
      const u32 = new Uint32Array(buffer, ring, 8);
      this.data = new Int16Array(buffer, u32[0], u32[1] * 2);
      this.frames = u32[1];
      this.u32 = u32;
      this.ring = ring;
    };
  }
  process(_inputs, outputs) {
    const out = outputs[0], L = out[0], R = out[1] || out[0];
    if (!this.ring) return true;
    const w = Atomics.load(this.u32, 3);
    let r = Atomics.load(this.u32, 4);
    const avail = (w - r) >>> 0;
    const n = Math.min(avail, L.length), mask = this.frames - 1;
    for (let i = 0; i < n; i++, r++) {
      const p = (r & mask) * 2;
      L[i] = this.data[p] / 32768;
      R[i] = this.data[p + 1] / 32768;
    }
    for (let i = n; i < L.length; i++) { L[i] = 0; R[i] = 0; }  // ran dry: silence, no click loop
    Atomics.store(this.u32, 4, r >>> 0);
    return true;
  }
}
registerProcessor('gc-audio', GcAudio);
