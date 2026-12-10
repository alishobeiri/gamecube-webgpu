import assert from 'node:assert/strict';
import test from 'node:test';
import { indexedDB } from 'fake-indexeddb';
import { removeSlotFile, removeSlotRecord, slotIdentity } from '../web/state-slots.js';

const key = 'game.iso|123|1';
const neighbor = 'game.iso|123|2';
const otherGame = 'other.iso|123|1';
const stream = (suffix = 'a') => ({ version: 1, game: 'game.iso', size: 99, time: 123, file: `${suffix.repeat(8)}-aaaa-aaaa-aaaa-aaaaaaaaaaaa.gcs` });
const legacy = { game: 'game.iso', time: 123, data: new Uint8Array([7, 8, 9]) };

const dbFor = () => new Promise((resolve, reject) => {
  const r = indexedDB.open(crypto.randomUUID(), 1);
  r.onupgradeneeded = () => r.result.createObjectStore('states');
  r.onsuccess = () => resolve(r.result);
  r.onerror = () => reject(r.error);
});
const op = (db, mode, run) => new Promise((resolve, reject) => {
  const tx = db.transaction('states', mode);
  const req = run(tx.objectStore('states'));
  tx.oncomplete = () => resolve(req.result);
  tx.onabort = () => reject(tx.error);
});

test('deletes just the exact stream slot, then cleans its OPFS file after commit', async () => {
  const db = await dbFor(), v = stream();
  await op(db, 'readwrite', s => { s.put(v, key); s.put(legacy, neighbor); return s.put(legacy, otherGame); });
  const removed = await removeSlotRecord(db, key, slotIdentity(v));
  assert.deepEqual(removed, { file: v.file });
  const deleted = [];
  await removeSlotFile(removed.file, async () => ({ async removeEntry(name) {
    assert.equal(await op(db, 'readonly', s => s.get(key)), undefined);
    deleted.push(name);
  } }));
  assert.deepEqual(deleted, [v.file]);
  assert.deepEqual(await op(db, 'readonly', s => s.get(neighbor)), legacy);
  assert.deepEqual(await op(db, 'readonly', s => s.get(otherGame)), legacy);
  db.close();
});

test('never deletes a save replaced after confirmation, even at the same timestamp', async () => {
  const db = await dbFor(), replacement = stream('b');
  await op(db, 'readwrite', s => s.put(replacement, key));
  assert.equal(await removeSlotRecord(db, key, slotIdentity(stream())), null);
  assert.deepEqual(await op(db, 'readonly', s => s.get(key)), replacement);
  db.close();
});

test('legacy deletion never reads an OPFS path and repeated deletion is a no-op', async () => {
  const db = await dbFor();
  await op(db, 'readwrite', s => s.put(legacy, key));
  const removed = await removeSlotRecord(db, key, slotIdentity(legacy));
  assert.deepEqual(removed, {});
  await removeSlotFile(removed.file, async () => assert.fail('opened OPFS for a legacy slot'));
  await removeSlotFile('../memory-card.raw', async () => assert.fail('opened OPFS with invalid path'));
  assert.equal(await removeSlotRecord(db, key, slotIdentity(legacy)), null);
  db.close();
});

test('missing files are harmless but real cleanup failures surface', async () => {
  const fail = name => async () => ({ removeEntry() { throw new DOMException('', name); } });
  await removeSlotFile(stream().file, fail('NotFoundError'));
  await assert.rejects(removeSlotFile(stream().file, fail('NoModificationAllowedError')), { name: 'NoModificationAllowedError' });
});
