// SPDX-License-Identifier: GPL-2.0-or-later
// gc-webgpu: the Web Worker that hosts the Emscripten runtime of the Dolphin core.
// It never blocks: Dolphin's own threads run in further workers and call back here for file access.
// Dropped files are mounted with WORKERFS, so disc images are read from disk on demand
// (File.slice + FileReaderSync) instead of being copied into WebAssembly memory.
import createDolphin from './dolphin.js';

let M = null;
let mountCount = 0;
let lastMount = null;
const post = (m, transfer) => self.postMessage(m, transfer || []);

function command(text) {
  const p = M.stringToNewUTF8(text);
  M._gc_command(p);
  M._free(p);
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
  onNotify: (kind, text) => post({ t: 'notify', kind, text }),
  onAbort: (what) => post({ t: 'log', s: 'ABORT ' + what + '\n' + new Error().stack, err: true }),
}).then((mod) => {
  M = mod;
  post({ t: 'log', s: '[startup] emulator loaded' });
  post({ t: 'memory', buffer: M.wasmMemory.buffer, shared: M._gc_shared(), audio: M._gc_audio() });
}).catch((err) => post({ t: 'fatal', s: String(err && err.stack || err) }));
