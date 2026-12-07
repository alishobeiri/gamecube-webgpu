// SPDX-License-Identifier: GPL-2.0-or-later
// gc-webgpu: the Web Worker that hosts the Emscripten runtime of the Dolphin core.
// It never blocks: Dolphin's own threads run in further workers and call back here for file access.
// Dropped files are mounted with WORKERFS, so disc images are read from disk on demand
// (File.slice + FileReaderSync) instead of being copied into WebAssembly memory.
import createDolphin from './dolphin.js';
import { restoreMemoryCard } from './memory-card.js';
import { CORE_STATE, HOST_ALIVE } from './shared.js';

let M = null;
let mountCount = 0;
let lastMount = null;
let waitForCardWrites = async () => {};
let pendingBoots = 0;
const post = (m, transfer) => self.postMessage(m, transfer || []);

function command(text) {
  const p = M.stringToNewUTF8(text);
  M._gc_command(p);
  M._free(p);
}

// Wait until StopCore has flushed the emulated card and destroyed the card
// device. Its final file closes can schedule additional IndexedDB writes.
async function stopAndFlush(id) {
  try {
    const read = offset => Atomics.load(new Uint32Array(M.wasmMemory.buffer), (M._gc_shared() + offset) >> 2);
    command('stop');
    const deadline = Date.now() + 8000;
    const waitUntil = async condition => {
      while (!condition()) {
        if (Date.now() >= deadline) throw new Error('the emulator did not stop in time');
        await new Promise(resolve => setTimeout(resolve, 50));
      }
    };
    // A boot can be queued while CORE_STATE still says "no game". Wait for
    // the boot receipt, then for a fresh host sample and the stopped state.
    await waitUntil(() => pendingBoots === 0);
    const hostBefore = read(HOST_ALIVE);
    const nextSample = Date.now() + 300;   // host publishes CORE_STATE every 250ms
    await waitUntil(() => Date.now() >= nextSample &&
      ((read(HOST_ALIVE) - hostBefore) >>> 0) >= 2 && read(CORE_STATE) === 100);
    await waitForCardWrites();
    post({ t: 'fsdata', id, data: null });
  } catch (error) {
    post({ t: 'fsdata', id, data: error?.message || String(error) });
  }
}

function unmountLast() {
  if (!lastMount) return;
  try { M.FS.unmount(lastMount); M.FS.rmdir(lastMount); } catch (e) { /* still open: leave it */ }
  lastMount = null;
}

self.onmessage = (e) => {
  const m = e.data;
  if (!M) return;
  if (m.t === 'cmd') {
    command(m.text);
  } else if (m.t === 'stop-and-flush') {
    stopAndFlush(m.id);
  } else if (m.t === 'fsread') {            // hand a file from the emulator's file system to the page (save states)
    let data = null;
    try { data = M.FS.readFile(m.path); } catch (err) {}
    post({ t: 'fsdata', id: m.id, data });
  } else if (m.t === 'fswrite') {
    M.FS.writeFile(m.path, new Uint8Array(m.data));
    post({ t: 'fsdata', id: m.id, data: null });
  } else if (m.t === 'fsrm') {
    try { M.FS.unlink(m.path); } catch (err) {}
    post({ t: 'fsdata', id: m.id, data: null });
  } else if (m.t === 'file') {            // a File/Blob from drag-and-drop or the file picker
    command('stop');
    const dir = '/drop' + (mountCount++);
    M.FS.mkdir(dir);
    // 'stop' is queued and handled before 'boot', so the previous image is closed by then; the old
    // mount itself is only removed on the drop after next to stay clear of that race.
    const old = lastMount;
    M.FS.mount(M.WORKERFS, { blobs: [{ name: m.name, data: m.file }] }, dir);
    lastMount = dir;
    pendingBoots++;
    command('boot ' + dir + '/' + m.name);
    if (old) setTimeout(() => { try { M.FS.unmount(old); M.FS.rmdir(old); } catch (err) {} }, 3000);
  }
};

// The page picks the memory size (phones get less); it can still grow up to 1 GiB if a game needs it.
// Safari on iPhone reserves a shared memory's whole maximum up front and kills the tab if that is too
// much, so phones get a fixed size (maximum = initial, no growth).
const q = new URL(self.location.href).searchParams;
const memMiB = Math.max(320, Math.min(1024, +q.get('mem') || 640));
const maxMiB = q.get('grow') === '0' ? memMiB : 1024;
const wasmMemory = new WebAssembly.Memory({ initial: memMiB * 16, maximum: maxMiB * 16, shared: true });

post({ t: 'log', s: `[startup] shared memory ${memMiB} MiB (max ${maxMiB}) created; loading the emulator…` });
createDolphin({
  wasmMemory,
  print: (s) => post({ t: 'log', s }),
  printErr: (s) => post({ t: 'log', s, err: true }),
  onNotify: (kind, text) => {
    if (pendingBoots > 0 && (kind === 'booted' || kind === 'error')) pendingBoots--;
    post({ t: 'notify', kind, text });
  },
  onAbort: (what) => post({ t: 'log', s: 'ABORT ' + what + '\n' + new Error().stack, err: true }),
}).then(async (mod) => {
  const failed = (error) => post({ t: 'card-error', s: error?.message || String(error) });
  try {
    waitForCardWrites = await restoreMemoryCard(mod.FS, self.indexedDB, {
      writable: q.get('cardWriter') !== '0',
      saved: () => post({ t: 'card-saved' }),
      failed,
    });
  } catch (error) {
    failed(error);
  }
  M = mod;
  post({ t: 'log', s: '[startup] emulator loaded' });
  post({ t: 'memory', buffer: M.wasmMemory.buffer, shared: M._gc_shared(), audio: M._gc_audio() });
}).catch((err) => post({ t: 'fatal', s: String(err && err.stack || err) }));
