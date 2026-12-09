// SPDX-License-Identifier: GPL-2.0-or-later
// gc-webgpu page: starts one emulator instance (or two, for the comparison view), shows the picture,
// feeds the controller, and reports speed.
import * as S from './shared.js';
import { isStateFile, makeStateFile, STREAM_SLOT_VERSION } from './state-files.js';
import { removeSlotFile, removeSlotRecord, slotIdentity, slotLockAvailable, withStateSlot } from './state-slots.js';
import { emulatorMemoryBudget } from './memory-budget.js';
import { attachAudio, detachAudio } from '../audio/audio.js';
import { initGPU, GpuRenderer } from './gpu.js';
import './analytics.js';
const track = (e, p) => window.gcwTrack?.(e, { game: window.gcwGameLabel || 'own game', ...p });

const $ = (id) => document.getElementById(id);
const params = new URLSearchParams(location.search);
const logEl = $('log');
let snapshotBusy = false;
function log(s) {
  logEl.textContent += s + '\n';
  if (/\[startup\]|booted|WebGPU adapter/.test(s)) setTimeout(() => window.saveReport?.(), 0);
  if (logEl.textContent.length > 20000) logEl.textContent = logEl.textContent.slice(-15000);
  logEl.scrollTop = logEl.scrollHeight;
}

// ------------------------------------------------------------------ controller
// Three sources feed controller port 1: the keyboard, the on-screen buttons and a game controller
// (Gamepad API). Each source keeps its own values; the emulator gets the larger of them per input.
const KEYS = {   // keyboard code -> pad input
  KeyX: 'A', KeyZ: 'B', KeyS: 'X', KeyA: 'Y', KeyD: 'Z', Enter: 'Start', KeyQ: 'L', KeyW: 'R',
  ArrowUp: 'MU', ArrowDown: 'MD', ArrowLeft: 'ML', ArrowRight: 'MR',
  KeyI: 'CU', KeyK: 'CD', KeyJ: 'CL', KeyL: 'CR',
  KeyT: 'DU', KeyG: 'DD', KeyF: 'DL', KeyH: 'DR',
};
const LABELS = { A: 'A', B: 'B', X: 'X', Y: 'Y', Z: 'Z', Start: 'Start', L: 'L', R: 'R',
  MU: 'Stick ↑', MD: 'Stick ↓', ML: 'Stick ←', MR: 'Stick →', CU: 'C ↑', CD: 'C ↓', CL: 'C ←', CR: 'C →',
  DU: 'D-pad ↑', DD: 'D-pad ↓', DL: 'D-pad ←', DR: 'D-pad →' };
const keyName = (code) => code.replace('Key', '').replace('Arrow', '').replace('Enter', '⏎');
const N = S.PAD_INPUTS.length;
const idx = Object.fromEntries(S.PAD_INPUTS.map((n, i) => [n, i]));
const fromKeys = new Float32Array(N), fromTouch = new Float32Array(N), fromPad = new Float32Array(N);
const padState = new Float32Array(N);
const padButtons = {};
function commit() {
  for (let i = 0; i < N; i++) padState[i] = Math.max(fromKeys[i], fromTouch[i], fromPad[i]);
  for (const [n, b] of Object.entries(padButtons)) b.classList.toggle('on', padState[idx[n]] > 0.3);
  for (const inst of instances) inst.writePad();
}
function setTouch(name, v) {
  fromTouch[idx[name]] = v;
  if (name === 'L' || name === 'R') fromTouch[idx[name + 'A']] = v;  // a full press is full travel too
  commit();
}
{
  const pad = $('pad');
  const groups = [['Buttons', ['A', 'B', 'X', 'Y', 'Z', 'Start', 'L', 'R']], ['Control stick', ['ML', 'MU', 'MD', 'MR']],
    ['C-stick', ['CL', 'CU', 'CD', 'CR']], ['D-pad', ['DL', 'DU', 'DD', 'DR']]];
  for (const [title, names] of groups) {
    const sep = document.createElement('div'); sep.className = 'sep'; sep.textContent = title; pad.appendChild(sep);
    for (const n of names) {
      const b = document.createElement('button');
      const key = Object.keys(KEYS).find((k) => KEYS[k] === n);
      b.innerHTML = `${LABELS[n]}<small>${keyName(key)}</small>`;
      b.title = `${LABELS[n]} — keyboard: ${keyName(key)}`;
      b.addEventListener('pointerdown', (e) => { e.preventDefault(); b.setPointerCapture(e.pointerId); setTouch(n, 1); });
      const up = () => setTouch(n, 0);
      b.addEventListener('pointerup', up); b.addEventListener('pointercancel', up); b.addEventListener('lostpointercapture', up);
      padButtons[n] = b; pad.appendChild(b);
    }
  }
}

// Keyboard. Opposite directions: the key pressed last wins (no cancelling out), so quick turnarounds
// work. Hold Shift for a half tilt of both sticks (walking, tilt attacks, precise aiming).
const held = new Map();  // pad input -> time it was pressed
let shift = false;
function keyboardToPad() {
  fromKeys.fill(0);
  const amount = shift ? 0.5 : 1;
  const axis = (neg, pos) => {
    const a = held.get(neg), b = held.get(pos);
    if (a === undefined && b === undefined) return;
    if (b === undefined || (a !== undefined && a > b)) fromKeys[idx[neg]] = amount; else fromKeys[idx[pos]] = amount;
  };
  axis('ML', 'MR'); axis('MU', 'MD'); axis('CL', 'CR'); axis('CU', 'CD');
  for (const n of held.keys()) {
    if (/^[MC][UDLR]$/.test(n)) continue;
    fromKeys[idx[n]] = 1;
    if (n === 'L' || n === 'R') fromKeys[idx[n + 'A']] = 1;
  }
  commit();
}
addEventListener('keydown', (e) => {
  if ($('settings-panel').open) return;
  if (e.key === 'Shift') { shift = true; keyboardToPad(); return; }
  const n = KEYS[e.code];
  if (n && !e.metaKey && !e.ctrlKey) {
    e.preventDefault();
    if (!e.repeat) {
      held.set(n, performance.now());
      keyboardToPad();
      if (!e.altKey) dispatchEvent(new Event('gcw:physical-input'));
    }
  }
});
addEventListener('keyup', (e) => {
  if (e.key === 'Shift') { shift = false; keyboardToPad(); return; }
  const n = KEYS[e.code];
  if (n) { e.preventDefault(); held.delete(n); keyboardToPad(); }
});
addEventListener('blur', () => { held.clear(); shift = false; fromTouch.fill(0); keyboardToPad(); });

// Game controllers (standard mapping: Xbox / PlayStation / Switch Pro layout). Buttons by position:
// bottom = A, left = B, right = X, top = Y; RB / LB = Z; LT / RT = analog L / R (click at 90 %);
// Start / Options = Start; left stick = control stick; right stick = C-stick; D-pad = D-pad.
const DEAD = 0.12;
function stick(x, y, l, r, u, d) {
  const m = Math.hypot(x, y);
  if (m < DEAD) return;
  const k = Math.min(1, (m - DEAD) / (1 - DEAD)) / m;  // radial dead zone, rescaled to full range
  x *= k; y *= k;
  fromPad[idx[l]] = Math.max(0, -x); fromPad[idx[r]] = Math.max(0, x);
  fromPad[idx[u]] = Math.max(0, -y); fromPad[idx[d]] = Math.max(0, y);
}
let padName = '';
function pollGamepads() {
  const gp = [...(navigator.getGamepads?.() || [])].find((g) => g && g.connected);
  const name = gp ? gp.id.replace(/\s*\(.*\)\s*/g, ' ').trim() : '';
  if (name !== padName) { padName = name; $('padinfo').textContent = name ? `Game controller: ${name}` : ''; }
  if (!gp) { if (fromPad.some((v) => v)) { fromPad.fill(0); commit(); } return; }
  const prev = fromPad.slice();
  fromPad.fill(0);
  const b = (i) => gp.buttons[i] ? gp.buttons[i].value : 0;
  const on = (i) => (gp.buttons[i] && gp.buttons[i].pressed ? 1 : 0);
  fromPad[idx.A] = on(0); fromPad[idx.B] = on(2); fromPad[idx.X] = on(1); fromPad[idx.Y] = on(3);
  fromPad[idx.Z] = Math.max(on(4), on(5)); fromPad[idx.Start] = on(9);
  fromPad[idx.LA] = b(6); fromPad[idx.RA] = b(7);
  fromPad[idx.L] = b(6) > 0.9 ? 1 : 0; fromPad[idx.R] = b(7) > 0.9 ? 1 : 0;
  fromPad[idx.DU] = on(12); fromPad[idx.DD] = on(13); fromPad[idx.DL] = on(14); fromPad[idx.DR] = on(15);
  stick(gp.axes[0] || 0, gp.axes[1] || 0, 'ML', 'MR', 'MU', 'MD');
  stick(gp.axes[2] || 0, gp.axes[3] || 0, 'CL', 'CR', 'CU', 'CD');
  // React to a new mapped press, not just connecting a controller or minor stick drift.
  if (fromPad.some((v, i) => v > 0.25 && prev[i] <= 0.25))
    dispatchEvent(new Event('gcw:physical-input'));
  for (let i = 0; i < N; i++) if (fromPad[i] !== prev[i]) { commit(); break; }
}
// Poll often (not only per animation frame) so input is not tied to the page's refresh rate.
setInterval(pollGamepads, 4);
addEventListener('gamepadconnected', pollGamepads);
addEventListener('gamepaddisconnected', pollGamepads);

// ------------------------------------------------------------------ emulator instance
const instances = [];
class Instance {
  constructor(backend, label) {
    this.backend = backend;          // 'software' | 'webgpu'
    this.label = label;
    this.ready = false; this.heap = null; this.shared = 0; this.lastSeq = 0; this.frames = 0;
    const view = document.createElement('div'); view.className = 'view';
    this.canvas = document.createElement('canvas'); this.canvas.width = 640; this.canvas.height = 480;
    const tag = document.createElement('div'); tag.className = 'tag'; tag.textContent = label;
    view.append(this.canvas, tag); $('views').appendChild(view); this.view = view;
    const wurl = new URL('./host-worker.js', import.meta.url);
    const budget = emulatorMemoryBudget({
      coarse: matchMedia('(pointer:coarse)').matches,
      userAgent: navigator.userAgent, platform: navigator.platform, maxTouchPoints: navigator.maxTouchPoints,
      override: params.has('mem') ? +params.get('mem') : undefined,
    });
    wurl.searchParams.set('mem', String(budget.initialMiB));
    wurl.searchParams.set('cardWriter', instances.length ? '0' : '1');
    if (budget.fixed) wurl.searchParams.set('grow', '0');
    this.worker = new Worker(wurl, { type: 'module' });
    this.readyPromise = new Promise((res) => { this._res = res; });
    this.worker.onmessage = (e) => this.onMessage(e.data);
    this.worker.onerror = (e) => log(`[${label}] worker error: ${e.message}`);
  }
  onMessage(m) {
    if (m.t === 'fsdata') { const r = this.fsWait?.[m.id]; if (r) { delete this.fsWait[m.id]; r(m.data); } return; }
    if (m.t === 'card-saved') { notice('In-game save stored in this browser.'); return; }
    if (m.t === 'card-error') {
      log(`[${this.label}] Memory-card storage error: ${m.s}`);
      notice('Could not access browser storage for in-game saves. Progress may not survive closing this page.');
      return;
    }
    if (m.t === 'log') { if (!/^\s*$/.test(m.s)) log(`[${this.label}] ${m.s}`); }
    else if (m.t === 'fatal') { log(`[${this.label}] FATAL ${m.s}`); $('info').textContent = 'The emulator core failed to start: ' + m.s; }
    else if (m.t === 'memory') {
      this.heap = m.buffer; this.shared = m.shared;
      this.u8 = new Uint8Array(m.buffer); this.u32 = new Uint32Array(m.buffer); this.i32 = new Int32Array(m.buffer); this.f32 = new Float32Array(m.buffer);
      if (m.audio && instances[0] === this) attachAudio(m.buffer, m.audio);  // sound from the first picture only
      this.maybeReady();
    } else if (m.t === 'notify') {
      if (m.kind === 'ready') { this.coreReady = true; this.maybeReady(); }
      else if (m.kind === 'title') this.title = m.text;
      else log(`[${this.label}] ${m.kind}: ${m.text}`);
      if (m.kind === 'error' || m.kind === 'alert') $('info').textContent = m.text;
    }
  }
  maybeReady() { if (this.heap && this.coreReady && !this.ready) { this.ready = true; this._res(); } }
  cmd(text) { this.worker.postMessage({ t: 'cmd', text }); }
  // read / write / remove a file in the emulator's in-memory file system (save states)
  fs(t, path, data, mode) {
    const id = (this.fsId = (this.fsId || 0) + 1);
    return new Promise((res) => { (this.fsWait ||= {})[id] = res; this.worker.postMessage({ t, id, path, data, mode }); });
  }
  async diskState(mode, path) {
    let timer;
    try {
      const result = await Promise.race([this.fs('disk-state', path, null, mode),
        new Promise((_, reject) => { timer = setTimeout(() => reject(new Error('The emulator did not answer. Reopen the game before trying again.')), 75000); })]);
      if (!result?.ok) throw new Error(result?.error || 'The emulator did not finish the snapshot.');
      return result;
    } finally { clearTimeout(timer); }
  }
  removeDiskState(path) { this.worker.postMessage({ t: 'disk-remove', path }); }
  writePad() { if (this.ready) this.f32.set(padState, (this.shared + S.PAD) >> 2); }
  boot(file, name) {
    this.cmd('set backend ' + ({ webgpu: 'WebGPU', software: 'Software Renderer', none: 'Null' })[this.backend]);
    this.cmd('set cpu ' + $('cpu').value);
    this.cmd('set dualcore ' + ($('dual').checked ? 1 : 0));
    this.cmd('set ir ' + $('ir').value);
    this.cmd('set speed ' + ($('uncap').checked ? 0 : 1));
    Atomics.store(this.u32, (this.shared + S.JIT_OFF) >> 2, params.has('jitoff') ? Number(params.get('jitoff')) : defaultJitOff());
    this.meas = null; this.speedAvg = null; this.pending = null;
    // release a core that is waiting for a frame go-ahead, so it can stop
    this.releaseFrameWait();
    this.worker.postMessage({ t: 'file', file, name });
  }
  releaseFrameWait() {
    Atomics.store(this.u32, (this.shared + S.ABORT_WAIT) >> 2, 1);
    Atomics.notify(this.i32, (this.shared + S.SW_ACK) >> 2); Atomics.notify(this.i32, (this.shared + S.FRAMES_DONE) >> 2);
  }
  stopAndFlush() {
    if (!this.ready) return Promise.resolve();
    this.releaseFrameWait();
    let timeout;
    const deadline = new Promise(resolve => {
      timeout = setTimeout(() => resolve('the emulator did not confirm the save'), 10000);
    });
    return Promise.race([this.fs('stop-and-flush'), deadline]).finally(() => clearTimeout(timeout));
  }
  stat(off) { return this.f32[(this.shared + off) >> 2]; }
  shown() { return this.gpu ? this.gpu.stats.frames : this.frames; }
  state() { return Atomics.load(this.u32, (this.shared + S.CORE_STATE) >> 2); }
  // Software renderer output: copy the newest finished frame out of shared memory.
  drawSoftware() {
    const seq = Atomics.load(this.u32, (this.shared + S.SW_SEQ) >> 2);
    if (seq === this.lastSeq) return false;
    this.lastSeq = seq; this.frames++;
    const w = this.u32[(this.shared + S.SW_W) >> 2], h = this.u32[(this.shared + S.SW_H) >> 2];
    const ptr = this.u32[((this.shared + S.SW_PTR) >> 2) + (seq & 1)];
    if (!w || !h) return false;
    if (!this.ctx2d) this.ctx2d = this.canvas.getContext('2d', { willReadFrequently: true });
    if (this.canvas.width !== w || this.canvas.height !== h) { this.canvas.width = w; this.canvas.height = h; this.image = null; }
    if (!this.image) this.image = this.ctx2d.createImageData(w, h);
    this.image.data.set(this.u8.subarray(ptr, ptr + w * h * 4));
    this.ctx2d.putImageData(this.image, 0, 0);
    if (comparing()) { this.pending = this.image; this.pendingSeq = seq; compareStep(); }
    return true;
  }
  // WebGPU renderer: created once the core's memory is visible; tells the core what the GPU can do.
  async setupGpu() {
    const gpu = await initGPU();
    this.u32[(this.shared + S.GPU_CAPS) >> 2] = gpu.dualSrc ? 1 : 0;
    this.gpu = new GpuRenderer(gpu, this.canvas, this.heap, this.shared, (m) => log(`[${this.label}] ${m}`));
    this.gpuInfo = gpu.info;
    if (comparing()) this.gpu.onPresent = () => {   // keep a copy of the picture, hold the core until it is compared
      if (!this.cap) { this.cap = document.createElement('canvas'); this.cap.width = 640; this.cap.height = 480; this.cap2d = this.cap.getContext('2d', { willReadFrequently: true }); }
      this.cap2d.drawImage(this.canvas, 0, 0, 640, 480);
      this.pending = this.cap2d.getImageData(0, 0, 640, 480);
      compareStep();
    };
  }
  destroy() { if (this.heap) detachAudio(this.heap); if (this.gpu) this.gpu.destroy(); this.worker.terminate(); this.view.remove(); }
}

// iPhone and iPad browsers (all of them run Safari's engine) crash on the translator's block chaining
// (WebAssembly tail calls), so it is off there; ?jitoff=N overrides. Measured on iOS 27.2.
function isIOS() { return /iPhone|iPad|iPod/.test(navigator.userAgent) || (navigator.platform === 'MacIntel' && navigator.maxTouchPoints > 1); }
function defaultJitOff() { return isIOS() ? 2 : 0; }

// Emulator memory: 640 MiB on computers, 384 MiB (fixed) on phones and tablets (whose browsers kill tabs that
// take too much); ?mem=N overrides.

// ------------------------------------------------------------------ comparison view
// Both instances run in lockstep: each shows frame N and waits. When both pictures are here they are
// compared pixel by pixel, the result is shown, and both are released to draw frame N+1.
const comparing = () => $('renderer').value === 'compare';
const cmp = { frames: 0, last: null };
function compareStep() {
  const g = instances.find((i) => i.backend === 'webgpu'), s = instances.find((i) => i.backend === 'software');
  if (!g || !s || !g.pending || !s.pending) return;
  const a = g.pending.data, b = s.pending.data, w = s.pending.width, h = s.pending.height;
  let dc = $('diffcanvas');
  if (!dc) {
    const view = document.createElement('div'); view.className = 'view'; dc = document.createElement('canvas'); dc.id = 'diffcanvas';
    const tag = document.createElement('div'); tag.className = 'tag'; tag.textContent = 'Difference (brighter = more different)';
    view.append(dc, tag); $('views').appendChild(view);
  }
  if (dc.width !== w || dc.height !== h) { dc.width = w; dc.height = h; }
  const ctx = dc.getContext('2d'), out = ctx.createImageData(w, h), o = out.data;
  let any = 0, big = 0, max = 0, sum = 0;
  const same = g.pending.width === w && g.pending.height === h;
  if (same) for (let i = 0; i < a.length; i += 4) {
    const d = Math.max(Math.abs(a[i] - b[i]), Math.abs(a[i + 1] - b[i + 1]), Math.abs(a[i + 2] - b[i + 2]));
    if (d) { any++; if (d > 16) big++; if (d > max) max = d; sum += d; }
    const v = Math.min(255, d * 4); o[i] = v; o[i + 1] = d > 16 ? 0 : v; o[i + 2] = d > 16 ? 0 : v; o[i + 3] = 255;
  }
  ctx.putImageData(out, 0, 0);
  const n = w * h;
  cmp.frames++;
  cmp.last = { frame: cmp.frames, pixels: n, differing: any, clearlyDifferent: big, maxDifference: max, meanDifference: sum / n };
  $('diff').textContent = same ? `Frame ${cmp.frames}: ${big.toLocaleString()} of ${n.toLocaleString()} pixels (${(100 * big / n).toFixed(2)}%) clearly differ from the Software renderer (more than 16/255 in a channel); ${any.toLocaleString()} (${(100 * any / n).toFixed(1)}%) differ at all; largest difference ${max}/255.` : 'The two pictures have different sizes; nothing compared.';
  g.pending = null; s.pending = null;
  g.gpu.ack();
  Atomics.store(s.u32, (s.shared + S.SW_ACK) >> 2, s.pendingSeq); Atomics.notify(s.i32, (s.shared + S.SW_ACK) >> 2);
}

// ------------------------------------------------------------------ page logic
let current = null;   // { file, name }
function wantedBackends() {
  const r = $('renderer').value;
  return r === 'compare' ? ['webgpu', 'software'] : [r];
}
let startGeneration = 0;
async function start() {
  if (snapshotBusy) return;
  const generation = ++startGeneration;
  if (instances.length) {
    const errors = (await Promise.all(instances.map(i => i.stopAndFlush()))).filter(Boolean);
    if (generation !== startGeneration) return;
    if (errors.length) { notice('Could not restart while saving: ' + errors.join('; ')); return; }
  }
  for (const i of instances) i.destroy();
  instances.length = 0;
  const names = { webgpu: 'WebGPU', software: 'Software renderer', none: 'No picture' };
  for (const b of wantedBackends()) instances.push(new Instance(b, names[b]));
  $('info').textContent = 'Loading the emulator core…';
  await Promise.all(instances.map((i) => i.readyPromise));
  if (generation !== startGeneration) return;
  try {
    for (const i of instances) if (i.backend === 'webgpu') await i.setupGpu();
    if (generation !== startGeneration) return;
  } catch (e) {
    if (generation !== startGeneration) return;
    log(String(e.stack || e));
    if ($('renderer').value === 'webgpu') return fallBack('WebGPU could not be started (' + e.message + ').');
    $('info').textContent = 'WebGPU could not be started: ' + e.message + ' — choose the Software picture instead.';
    return;
  }
  const g = instances.find((i) => i.gpuInfo);
  $('gpuinfo').textContent = g ? `WebGPU adapter: ${[g.gpuInfo.vendor, g.gpuInfo.architecture, g.gpuInfo.device, g.gpuInfo.description].filter(Boolean).join(' / ') || 'unnamed'}${g.gpuInfo.isFallbackAdapter ? ' (SOFTWARE FALLBACK)' : ' (hardware)'}` : '';
  $('info').textContent = current ? '' : 'Ready. Open a file or start the built-in test.';
  $('diffcanvas')?.parentElement.remove(); $('diff').textContent = ''; cmp.frames = 0; cmp.last = null;
  for (const i of instances) { Atomics.store(i.u32, (i.shared + S.LOCKSTEP) >> 2, comparing() ? 1 : 0); i.writePad(); if (current) i.boot(current.file, current.name); }
  if (current) $('drop').style.display = 'none';
}
function load(file, name) {
  if (snapshotBusy) { notice('Wait for the snapshot to finish before opening a game.'); return; }
  current = { file, name };
  if (!started) { started = true; start(); }   // first game: start the emulator now (it boots `current`)
  setTimeout(refreshSlots, 0);
  $('drop').style.display = 'none';
  $('info').textContent = 'Starting ' + name + '…';
  for (const i of instances) if (i.ready) i.boot(file, name);
}
async function loadUrl(url) {
  const r = await fetch(url);
  if (!r.ok) { $('info').textContent = `Could not fetch ${url}`; return; }
  load(await r.blob(), url.split('/').pop());
}
$('file').addEventListener('change', (e) => { const f = e.target.files[0]; if (f) load(f, f.name); e.target.value = ''; });
addEventListener('dragover', (e) => { e.preventDefault(); document.body.classList.add('drag'); });
addEventListener('dragleave', () => document.body.classList.remove('drag'));
addEventListener('drop', (e) => { e.preventDefault(); document.body.classList.remove('drag'); const f = e.dataTransfer.files[0]; if (f) load(f, f.name); });
for (const id of ['renderer']) $(id).addEventListener('change', start);
for (const id of ['cpu', 'dual', 'ir']) $(id).addEventListener('change', () => { if (current) load(current.file, current.name); });
$('uncap').addEventListener('change', () => { for (const i of instances) i.cmd('set speed ' + ($('uncap').checked ? 0 : 1)); });

// ---- save states: Dolphin's own snapshots, kept in this browser's IndexedDB per game and slot ----
const saves = {
  db: null,
  open() {
    return (this.db ||= new Promise((res, rej) => {
      const r = indexedDB.open('gcw-saves', 1);
      r.onupgradeneeded = () => r.result.createObjectStore('states');
      r.onsuccess = () => res(r.result); r.onerror = () => rej(r.error);
    }));
  },
  async op(mode, fn) {
    const db = await this.open();
    return new Promise((res, rej) => { const tx = db.transaction('states', mode); const r = fn(tx.objectStore('states')); tx.oncomplete = () => res(r?.result); tx.onerror = () => rej(tx.error); });
  },
  key(slot) { return `${current.name}|${current.file.size}|${slot}`; },
  async swap(key, next) {
    const db = await this.open();
    return new Promise((resolve, reject) => {
      const tx = db.transaction('states', 'readwrite');
      const store = tx.objectStore('states');
      const before = store.get(key);
      before.onsuccess = () => store.put(next, key);
      tx.oncomplete = () => resolve(before.result);
      tx.onabort = () => reject(tx.error || new Error('Browser storage cancelled the save.'));
    });
  },
};
const gameInstance = () => instances.find((i) => i.backend !== 'software') || instances[0];
const slotEvents = typeof BroadcastChannel === 'function' ? new BroadcastChannel('gcw-state-slots') : null;
slotEvents?.addEventListener('message', () => refreshSlots());
let refreshSlotGeneration = 0;
let deletionCandidate = null;
let selectedSlot = null;
async function refreshSlots() {
  const generation = ++refreshSlotGeneration;
  const on = !!(current && /\.(iso|gcm|rvz|gcz|ciso|wia|dol|elf)$/i.test(current.name));
  $('save').disabled = $('loadst').disabled = !on || snapshotBusy;
  const selection = $('slot').value, gameRecord = current;
  selectedSlot = null;
  $('delete-state').disabled = true;
  for (const o of $('slot').options) {
    const slot = o.value;
    let label = 'Slot ' + slot;
    if (on) {
      try {
        const key = saves.key(slot);
        const v = await saves.op('readonly', (st) => st.get(key));
        if (generation !== refreshSlotGeneration || gameRecord !== current) return;
        if (v) {
          const date = Number.isFinite(v.time) ? new Date(v.time).toLocaleString([], { dateStyle: 'short', timeStyle: 'short' }) : '';
          if (date) label += ' · ' + date;
          if (slot === selection) selectedSlot = { slot, key, time: date, game: gameRecord.name, identity: slotIdentity(v) };
        } else label += ' · empty';
      } catch {}
    }
    if (generation !== refreshSlotGeneration || gameRecord !== current) return;
    o.textContent = label;
  }
  $('delete-state').disabled = !selectedSlot || snapshotBusy || !slotLockAvailable();
}
// Save/Load are serialized. Slots only point to immutable, flushed OPFS files.
const say = (t) => { $('info').textContent = t; notice(t); };
function setSnapshotBusy(on) {
  snapshotBusy = on;
  $('save').disabled = $('loadst').disabled = on;
  $('delete-state').disabled = on;
  $('slot').disabled = on;
  $('eject').disabled = on;
  if (!on) refreshSlots();
}
async function saveState() {
  const i = gameInstance();
  if (!i?.ready || i.state() !== 2 || !current || snapshotBusy) return;
  const slot = $('slot').value, key = saves.key(slot), game = current.name;
  const file = makeStateFile();
  setSnapshotBusy(true); say(`Saving to slot ${slot}…`);
  let committed = false;
  try {
    await withStateSlot(key, async () => {
      const result = await i.diskState('save', file);
      const previous = await saves.swap(key, { file, size: result.size, time: Date.now(), game, version: STREAM_SLOT_VERSION });
      committed = true;
      if (previous?.version === STREAM_SLOT_VERSION && isStateFile(previous.file)) {
        try { await removeSlotFile(previous.file); } catch { /* the new save is already committed */ }
      }
      slotEvents?.postMessage('changed');
      say(`Saved to slot ${slot} (${(result.size / 1048576).toFixed(1)} MB, kept in this browser).`);
    });
  } catch (e) {
    say('Could not save: ' + e.message);
  } finally {
    if (!committed) i.removeDiskState(file);
    setSnapshotBusy(false);
  }
}
async function loadState() {
  const i = gameInstance();
  if (!i?.ready || i.state() !== 2 || !current || snapshotBusy) return;
  const slot = $('slot').value, key = saves.key(slot);
  setSnapshotBusy(true);
  try {
    await withStateSlot(key, async () => {
      const v = await saves.op('readonly', (st) => st.get(key));
      if (!v) { say(`Slot ${slot} is empty for this game.`); return; }
      say(`Loading slot ${slot}…`);
      if (v.version === STREAM_SLOT_VERSION && isStateFile(v.file)) {
        for (const inst of instances) await inst.diskState('load', v.file);
      } else if (v.data) {
        // Older releases stored Dolphin-format compressed bytes directly in IndexedDB.
        // Read them without migration. Loading those files needs the
        // legacy decoder's extra memory; use desktop Chrome for them if needed.
        for (const inst of instances) {
          await inst.fs('fswrite', '/loadstate.sav', v.data);
          inst.cmd('loadstate /loadstate.sav');
        }
      } else {
        throw new Error('This save format is not supported by the current build.');
      }
      say(`Loaded slot ${slot} (saved ${new Date(v.time).toLocaleString()}).`);
    });
  } catch (e) {
    say('Could not load: ' + e.message);
  } finally {
    setSnapshotBusy(false);
  }
}
function clearDeleteConfirmation() {
  deletionCandidate = null;
  $('delete-state-confirm').hidden = true;
  $('delete-state').hidden = false;
}
function deleteStatus(message) {
  $('delete-state-status').textContent = message;
  $('delete-state-status').hidden = !message;
}
$('settings-panel').addEventListener('close', () => {
  clearDeleteConfirmation();
  deleteStatus('');
});
$('delete-state').addEventListener('click', () => {
  if (!current || !selectedSlot || snapshotBusy || selectedSlot.key !== saves.key($('slot').value)) return;
  deletionCandidate = selectedSlot;
  const { game, slot, time } = deletionCandidate;
  $('delete-state-target').textContent = `${game}, slot ${slot}${time ? ' (' + time + ')' : ''}`;
  deleteStatus('');
  $('delete-state').hidden = true;
  $('delete-state-confirm').hidden = false;
  $('delete-state-cancel').focus();
});
$('delete-state-cancel').addEventListener('click', () => {
  clearDeleteConfirmation();
  $('delete-state').focus();
});
$('delete-state-submit').addEventListener('click', async () => {
  const selected = deletionCandidate;
  if (!selected || !current || snapshotBusy || !slotLockAvailable() || selected.key !== saves.key($('slot').value)) return;
  clearDeleteConfirmation();
  setSnapshotBusy(true);
  try {
    await withStateSlot(selected.key, async () => {
      const removed = await removeSlotRecord(await saves.open(), selected.key, selected.identity);
      if (!removed) {
        deleteStatus('This slot changed. Review the current save before trying again.');
        return;
      }
      slotEvents?.postMessage('changed');
      try {
        await removeSlotFile(removed.file);
        deleteStatus(`Deleted slot ${selected.slot}.`);
      } catch {
        // A file cleanup failure cannot leave a live pointer to a missing file.
        deleteStatus(`Deleted slot ${selected.slot}, but the browser could not reclaim its storage.`);
      }
    });
  } catch (e) {
    deleteStatus('Could not delete the save state: ' + e.message);
  } finally {
    setSnapshotBusy(false);
  }
});
$('save').addEventListener('click', saveState);
$('loadst').addEventListener('click', loadState);
$('slot').addEventListener('change', () => { clearDeleteConfirmation(); refreshSlots(); });
addEventListener('keydown', (e) => {
  if (e.defaultPrevented || e.metaKey || e.ctrlKey || e.altKey || e.shiftKey) return;
  const saving = e.code === 'F5';
  if (!saving && e.code !== 'F7') return;
  const inSettings = $('settings-panel').open;
  if (!inSettings && !current) return;
  // A blocked quick save must not fall through to the browser's page reload.
  e.preventDefault();
  const button = $(saving ? 'save' : 'loadst');
  if (!inSettings && !button.disabled && !e.repeat) (saving ? saveState : loadState)();
});

const STATE = { 0: 'stopped', 1: 'paused', 2: 'running', 3: 'stopping', 4: 'starting', 100: 'no game' };
let lastStats = 0;
// Speed is measured here, not taken from Dolphin's own counters: emulated seconds that passed per
// real second (100% = a real GameCube), and pictures actually put on the page per second.
function measure(i, now) {
  const emu = new DataView(i.heap).getFloat64(i.shared + S.EMU_SECONDS, true);
  const m = i.meas;
  if (m && emu >= m.emu && now > m.t) {
    const dt = (now - m.t) / 1000;
    i.speed = (emu - m.emu) / dt; i.fps = (i.shown() - m.frames) / dt;
    i.speedAvg = i.speedAvg == null ? i.speed : i.speedAvg * 0.8 + i.speed * 0.2;
  }
  i.meas = { emu, t: now, frames: i.shown() };
}
// If WebGPU starts but never shows a picture (some phones and older GPUs), switch to the software
// renderer, which works everywhere, and say so on the game screen.
let fellBack = false, gpuRunningSince = 0;
function notice(text) {
  let n = $('notice');
  if (!n) { n = document.createElement('div'); n.id = 'notice'; $('stage').appendChild(n); }
  n.textContent = text; n.classList.remove('gone'); clearTimeout(n.timer);
  n.timer = setTimeout(() => n.classList.add('gone'), 12000);
}
function fallBack(why) {
  if (fellBack || snapshotBusy) return;
  fellBack = true;
  log('Switching to the software renderer: ' + why);
  track('renderer_fallback', { reason: why });
  notice(why + ' Switched to the software renderer — slower, but it works on this device.');
  $('renderer').value = 'software';
  return start();
}
window.gcwNotice = notice;
$('eject').addEventListener('click', async () => {
  if (snapshotBusy) return;
  const button = $('eject');
  button.disabled = true;
  try {
    const errors = (await Promise.all(instances.map(i => i.stopAndFlush()))).filter(Boolean);
    if (errors.length) throw new Error(errors.join('; '));
    location.reload();
  } catch (error) {
    notice('Could not finish saving before going back: ' + error.message);
    button.disabled = false;
  }
});
function watchGpu(now) {
  const g = instances.find((i) => i.backend === 'webgpu' && i.gpu);
  if (!g || fellBack || g.state() !== 2) { gpuRunningSince = 0; return; }
  gpuRunningSince ||= now;
  const st = g.gpu.stats;
  if (now - gpuRunningSince > 7000 && !st.frames) fallBack(st.errors ? 'The graphics card reported errors and showed no picture.' : 'WebGPU showed no picture.');
}
let sampledFor = null, runningSince = 0;
function sampleSpeed(now) {   // one 'game_running' event per game, after 20 s of play
  const j = instances.find((i) => i.ready && i.state() === 2);
  if (!j || !current) { runningSince = 0; return; }
  runningSince ||= now;
  if (sampledFor === current || now - runningSince < 20000) return;
  sampledFor = current;
  const g = instances.find((i) => i.gpuInfo);
  track('game_running', { speed_pct: Math.round((j.speedAvg || 0) * 100), fps: Math.round(j.fps || 0), renderer: $('renderer').value,
    cpu: $('cpu').value, jitoff: params.has('jitoff') ? params.get('jitoff') : defaultJitOff(), memory_mib: j.heap.byteLength / 1048576,
    gpu_vendor: g?.gpuInfo?.vendor || '', gpu_architecture: g?.gpuInfo?.architecture || '', touch: matchMedia('(pointer:coarse)').matches });
}
function tick(now) {
  requestAnimationFrame(tick);
  sampleSpeed(now);
  watchGpu(now);
  for (const i of instances) {
    if (!i.ready) continue;
    if (i.backend === 'software') i.drawSoftware();
    else if (i.gpu) i.gpu.frame();
  }
  if (now - lastStats > 500) {
    lastStats = now;
    const parts = [];
    for (const i of instances) {
      if (!i.ready) continue;
      const st = i.state();
      measure(i, now);
      if (st === 2 && $('info').textContent.startsWith('Starting')) $('info').textContent = 'Running ' + (current?.name || '');
      parts.push(st === 2 ? `${instances.length > 1 ? i.label + ': ' : ''}<b>${(i.fps || 0).toFixed(1)}</b> fps · <b>${((i.speed || 0) * 100).toFixed(0)}%</b> speed` : STATE[st] || '');
    }
    $('stats').innerHTML = parts.join(' &nbsp;|&nbsp; ') || 'loading';
    const j = instances.find((i) => i.ready);
    if (j && $('cpu').value === '6') {
      const r = (o) => Atomics.load(j.u32, (j.shared + o) >> 2);
      const inl = r(S.JIT_INLINE), fb = r(S.JIT_FALLBACK);
      $('jitinfo').textContent = `Translator: ${r(S.JIT_BLOCKS)} hot blocks in ${r(S.JIT_MODULES)} WebAssembly modules; ${inl} instructions translated, ${fb} left to the interpreter (${inl + fb ? (100 * inl / (inl + fb)).toFixed(0) : 0}% translated)`;
    } else $('jitinfo').textContent = '';
  }
}
requestAnimationFrame(tick);

// URL switches: ?renderer=software|webgpu|compare, ?cpu=0|5|6, ?demo, ?bench, ?uncap, ?dual, ?ir=N
if (params.has('safe')) $('renderer').value = 'software';   // safe mode after a crash: no WebGPU
if (params.has('renderer')) $('renderer').value = params.get('renderer');
if (params.has('cpu')) $('cpu').value = params.get('cpu');
if (params.has('ir')) $('ir').value = params.get('ir');
if (params.has('uncap')) $('uncap').checked = true;
if (params.has('dual')) $('dual').checked = params.get('dual') !== '0';  // on by default; ?dual=0 turns it off
// Crash breadcrumbs: a phone that runs out of memory kills the tab without any error we could catch.
// Every 2 s the page saves a short report; a clean exit marks it closed. If the next visit finds an
// unclosed report, the intro offers to copy it and to try safe mode.
function crashReport() {
  const g = instances.find((i) => i.gpu), j = instances.find((i) => i.ready);
  const r = (o) => j ? Atomics.load(j.u32, (j.shared + o) >> 2) : 0;
  return {
    time: Date.now(), clean: false, query: location.search, jitoff: params.has('jitoff') ? params.get('jitoff') : defaultJitOff(), game: current?.name || '', renderer: $('renderer').value, cpu: $('cpu').value,
    memMiB: j ? j.heap.byteLength / 1048576 : 0, stats: $('stats').textContent, info: $('info').textContent,
    gpu: g ? JSON.stringify(g.gpu.stats) + ' ' + JSON.stringify(g.gpuInfo || {}) : '',
    jit: j ? `${r(S.JIT_BLOCKS)} blocks, ${r(S.JIT_MODULES)} modules` : '',
    ua: navigator.userAgent, screen: `${screen.width}x${screen.height}@${devicePixelRatio}`,
    deviceMemory: navigator.deviceMemory || '', log: logEl.textContent.slice(-2500),
  };
}
function saveReport() { if (current) try { localStorage.setItem('gcw-last', JSON.stringify(crashReport())); } catch { /* full or blocked */ } }
setInterval(saveReport, 2000);
window.saveReport = saveReport;
addEventListener('pagehide', () => { try { const l = JSON.parse(localStorage.getItem('gcw-last') || 'null'); if (l) { l.clean = true; localStorage.setItem('gcw-last', JSON.stringify(l)); } } catch { /* ignore */ } });

// Everything useful for a bug report, copied in one tap (phones have no developer console).
$('diagbtn').addEventListener('click', async () => {
  const g = instances.find((i) => i.gpuInfo), gs = g?.gpu?.stats || {};
  let adapter = 'none';
  try { const a = await navigator.gpu?.requestAdapter(); adapter = a ? JSON.stringify(a.info || {}) : 'no adapter'; } catch (e) { adapter = 'error: ' + e.message; }
  const text = [
    'gc-webgpu diagnostics ' + new Date().toISOString(),
    'Browser: ' + navigator.userAgent,
    'Screen: ' + screen.width + 'x' + screen.height + ' @' + devicePixelRatio + ', touch: ' + matchMedia('(pointer:coarse)').matches,
    'WebGPU: ' + (navigator.gpu ? 'present' : 'missing') + ', adapter: ' + adapter + ', crossOriginIsolated: ' + self.crossOriginIsolated,
    'Renderer: ' + $('renderer').value + ', CPU: ' + $('cpu').value + ', game: ' + (current?.name || 'none'),
    'GPU stats: ' + JSON.stringify(gs),
    'Speed: ' + $('stats').textContent + ' | ' + $('info').textContent,
    '--- log ---', logEl.textContent.slice(-6000),
  ].join('\n');
  try { await navigator.clipboard.writeText(text); $('diagbtn').textContent = '✓ Copied'; }
  catch { const w = open('', '_blank'); if (w) { w.document.body.innerText = text; } }
  setTimeout(() => { $('diagbtn').textContent = '📋 Copy diagnostics'; }, 2500);
});
// Testing aid on a local server only: ?autoload=<path> starts a game, ?report=<tag> sends status and log
// to the dev server every second (tools/serve.py stores it under _t/), for browsers without a console.
if (location.hostname === 'localhost' || location.hostname === '127.0.0.1') {
  if (params.has('report')) setInterval(() => fetch('/safari-' + params.get('report') + '.txt', { method: 'PUT',
    body: `t=${(performance.now() / 1000).toFixed(0)}s\nstats: ${$('stats').textContent}\njit: ${$('jitinfo').textContent}\ninfo: ${$('info').textContent}\n--- log ---\n${logEl.textContent.slice(-6000)}` }).catch(() => {}), 1000);
  if (params.has('autoload')) setTimeout(() => loadUrl(params.get('autoload')), 500);
}
window.gcw = { instances, S, load, loadUrl, cmp, setTouch, fallBack };   // for debugging from the console
// The console screen is the only way in: the emulator (and its memory) starts when a game is loaded,
// so phones never hold both the 3D scene and the emulator.
let started = false;
