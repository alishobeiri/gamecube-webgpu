// SPDX-License-Identifier: GPL-2.0-or-later
// The Power gesture and the worker's shared memory can arrive in either order.
let ctx = null, node = null, latest = null;
let requested = false, muted = false, lastGesture = null;

function reset(context, error) {
  if (ctx !== context) return;
  if (error) console.warn('audio:', error);
  node?.disconnect();
  ctx = node = null;
  delete globalThis.__gcAudio;
  if (context.state !== 'closed') context.close().catch(() => {});
}

function bindLatest() {
  if (!node) return;
  try { node.port.postMessage(latest); }
  catch (error) { reset(ctx, error); return; }
  if (latest) globalThis.__gcAudio = { ctx, ...latest }; // useful for playback diagnostics
  else delete globalThis.__gcAudio;
}

async function prepare(context) {
  try {
    await context.audioWorklet.addModule(new URL('./audio-worklet.js', import.meta.url));
    if (ctx !== context || context.state === 'closed') return;
    node = new AudioWorkletNode(context, 'gc-audio', { numberOfInputs: 0, outputChannelCount: [2] });
    node.onprocessorerror = () => reset(context, new Error('AudioWorklet processor stopped'));
    node.connect(context.destination);
    bindLatest();
  } catch (error) {
    reset(context, error); // keep the latest ring; the next trusted gesture can retry
  }
}

// Call synchronously in the real Power gesture, even when boot itself is queued.
export function unlockAudio(event) {
  if (!event?.isTrusted || muted || lastGesture === event) return;
  lastGesture = event;
  requested = true;
  if (ctx?.state === 'closed') reset(ctx);
  try {
    const create = !ctx;
    if (create) {
      const Context = globalThis.AudioContext || globalThis.webkitAudioContext;
      if (!Context) return;
      ctx = new Context({ sampleRate: 48000, latencyHint: 'interactive' });
    }
    // Start resume inside the gesture, not after addModule or worker boot.
    if (ctx.state !== 'running') ctx.resume().catch(() => {});
    if (create) void prepare(ctx);
  } catch (error) {
    if (ctx) reset(ctx, error);
    else console.warn('audio:', error);
  }
}

// Called by the first emulator worker when its memory is known.
export function attachAudio(buffer, ring) {
  if (!buffer || !Number.isInteger(ring) || ring <= 0 || ring % 4 || ring + 32 > buffer.byteLength) return;
  latest = { buffer, ring };
  bindLatest();
}

// Stop reading a renderer's old memory while its replacement is starting.
export function detachAudio(buffer) {
  if (latest?.buffer !== buffer) return;
  latest = null;
  bindLatest();
}

// Also cover direct boot, browser suspension/interruption, and setup failure.
function retryOnGesture(event) {
  if ((requested || latest) && (!node || ctx?.state !== 'running')) unlockAudio(event);
}
for (const name of ['click', 'pointerup', 'keydown', 'drop'])
  addEventListener(name, retryOnGesture, true);

export function setMuted(value) {
  muted = value;
  if (ctx && ctx.state !== 'closed') (muted ? ctx.suspend() : ctx.resume()).catch(() => {});
}
