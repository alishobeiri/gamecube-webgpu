// SPDX-License-Identifier: GPL-2.0-or-later
// gc-webgpu audio: starts playback of the emulator's sound on the page. Browsers only allow
// sound after the user has clicked or pressed a key, so playback starts on the first such input.
let ctx = null, node = null, pending = null;

async function connect(buffer, ring) {
  if (!ctx) {
    ctx = new AudioContext({ sampleRate: 48000, latencyHint: 'interactive' });
    await ctx.audioWorklet.addModule(new URL('./audio-worklet.js', import.meta.url));
    node = new AudioWorkletNode(ctx, 'gc-audio', { numberOfInputs: 0, outputChannelCount: [2] });
    node.connect(ctx.destination);
  }
  node.port.postMessage({ buffer, ring });
  globalThis.__gcAudio = { ctx, buffer, ring };  // for checking playback from the console
  if (ctx.state !== 'running') await ctx.resume().catch(() => {});
}

// Called once the emulator's memory is known. `ring` is the address returned by gc_audio().
export function attachAudio(buffer, ring) {
  pending = { buffer, ring };
  const start = () => {
    if (!pending) return;
    const p = pending; pending = null;
    connect(p.buffer, p.ring).catch((e) => console.warn('audio:', e));
  };
  if (ctx) { start(); return; }
  for (const ev of ['pointerdown', 'keydown', 'drop']) addEventListener(ev, start, { once: true, capture: true });
}

export function setMuted(muted) { if (ctx) (muted ? ctx.suspend() : ctx.resume()).catch(() => {}); }
