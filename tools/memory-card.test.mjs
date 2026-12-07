import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import test from 'node:test';
import { IDBFactory } from 'fake-indexeddb';
import createDolphin from '../web/dolphin.js';
import { isCardFile, restoreMemoryCard } from '../web/memory-card.js';

const wasm = await WebAssembly.compile(await readFile(new URL('../web/dolphin.wasm', import.meta.url)));
const card = '/user/GC/USA/Card A/example.gci';
const raw = '/user/GC/MemoryCardA.USA.raw';
const state = '/savestate.sav';
const original = Uint8Array.of(0xca, 0xfe);
const updated = Uint8Array.of(0xbe, 0xef);

const closeImport = new WeakMap();
async function newFS() {
  let fdClose;
  const mod = await createDolphin({
    noInitialRun: true,
    wasmMemory: new WebAssembly.Memory({ initial: 640 * 16, maximum: 1024 * 16, shared: true }),
    instantiateWasm(imports, receive) {
      fdClose = imports.wasi_snapshot_preview1.fd_close;
      receive(new WebAssembly.Instance(wasm, imports), wasm);
    },
  });
  closeImport.set(mod.FS, fdClose);
  return mod.FS;
}

function writeCoreFile(FS, path, bytes) {
  FS.mkdirTree(path.slice(0, path.lastIndexOf('/')));
  // Use the actual bundled WASM runtime’s fd_close import (fclose reaches
  // this on the filesystem worker after Emscripten proxies the syscall).
  const stream = FS.open(path, 'w');
  FS.write(stream, bytes, 0, bytes.length);
  assert.equal(closeImport.get(FS)(stream.fd), 0);
}

test('persists memory cards, but not emulator snapshots, across fresh WASM instances', async () => {
  const db = new IDBFactory();
  const statuses = [];
  const primary = { writable: true, saved: () => statuses.push('saved'), failed: assert.fail };
  const first = await newFS();
  const wait = await restoreMemoryCard(first, db, primary);
  writeCoreFile(first, card, original);
  writeCoreFile(first, raw, updated);
  writeCoreFile(first, state, original);
  assert.deepEqual(statuses, [], 'success must wait for transaction commit');
  await wait();
  assert.deepEqual(statuses, ['saved', 'saved']);

  const second = await newFS();
  const wait2 = await restoreMemoryCard(second, db, primary);
  assert.deepEqual(second.readFile(card), original);
  assert.deepEqual(second.readFile(raw), updated);
  assert.throws(() => second.readFile(state));

  second.rename(card, card + '.deleted');
  second.unlink(raw);
  await wait2();
  const third = await newFS();
  await restoreMemoryCard(third, db, { ...primary, writable: false });
  assert.throws(() => third.readFile(card));
  assert.throws(() => third.readFile(raw));
});

test('comparison core restores existing cards but cannot overwrite the primary', async () => {
  const db = new IDBFactory();
  const status = { saved() {}, failed: assert.fail };
  const main = await newFS();
  const wait = await restoreMemoryCard(main, db, { ...status, writable: true });
  writeCoreFile(main, card, original);
  await wait();
  const compare = await newFS();
  await restoreMemoryCard(compare, db, { ...status, writable: false });
  assert.deepEqual(compare.readFile(card), original);
  writeCoreFile(compare, card, updated);
  const after = await newFS();
  await restoreMemoryCard(after, db, { ...status, writable: false });
  assert.deepEqual(after.readFile(card), original);
});

test('limits restoration to GameCube memory-card files within the user directory', () => {
  for (const path of [card, raw, '/user/GC/JPN/Card A/MC_SYSTEM_AREA'])
    assert.ok(isCardFile(path), path);
  for (const path of [state, '/user/GC/../outside.gci', '/user/GC//bad.gci', card + '.deleted', '/user/GC/config.ini'])
    assert.ok(!isCardFile(path), path);
});

test('storage abort is reported and never marked saved', async () => {
  const idb = new IDBFactory();
  const db = {
    open(...args) {
      const req = idb.open(...args);
      req.addEventListener('success', () => {
        const transaction = req.result.transaction.bind(req.result);
        req.result.transaction = (store, mode) => {
          const tx = transaction(store, mode);
          if (mode === 'readwrite') queueMicrotask(() => tx.abort());
          return tx;
        };
      });
      return req;
    },
  };
  const FS = await newFS();
  const errors = [];
  const wait = await restoreMemoryCard(FS, db, {
    writable: true,
    saved: () => assert.fail('aborted transaction reported as durable'),
    failed: e => errors.push(e),
  });
  writeCoreFile(FS, card, original);
  await assert.rejects(wait(), /aborted/i);
  assert.equal(errors.length, 1);
  const after = await newFS();
  await restoreMemoryCard(after, idb, { writable: false });
  assert.throws(() => after.readFile(card));
});
