import assert from 'node:assert/strict';
import test from 'node:test';
import { openStateOperation, stateFileIO } from '../web/state-files.js';

const primary = 'aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa.gcs';
const undo = 'bbbbbbbb-bbbb-bbbb-bbbb-bbbbbbbbbbbb.gcs';
const previous = 'cccccccc-cccc-cccc-cccc-cccccccccccc.gcs';

function filesystem() {
  const entries = new Map([[previous, { data: Uint8Array.of(9), closed: false }]]);
  return {
    entries,
    async getFileHandle(name, { create }) {
      if (!entries.has(name)) {
        if (!create) throw new Error('Missing file');
        entries.set(name, { data: new Uint8Array(0), closed: false });
      }
      const entry = entries.get(name);
      return { async createSyncAccessHandle() { return {
        getSize: () => entry.data.length,
        write(bytes, { at }) {
          assert.ok(!(bytes.buffer instanceof SharedArrayBuffer));
          const n = Math.min(23, bytes.length);
          if (entry.data.length < at + n) {
            const out = new Uint8Array(at + n); out.set(entry.data); entry.data = out;
          }
          entry.data.set(bytes.subarray(0, n), at);
          return n;
        },
        read(bytes, { at }) {
          const slice = entry.data.subarray(at, at + Math.min(17, bytes.length));
          bytes.set(slice); return slice.length;
        },
        truncate(size) { entry.data = entry.data.slice(0, size); },
        flush() { entry.flushed = true; },
        close() { entry.closed = true; },
      }; } };
    },
    async removeEntry(name) { entries.delete(name); },
  };
}

test('writes and reads bounded chunks, including partial disk operations', async () => {
  const disk = filesystem(), heap = new Uint8Array(new SharedArrayBuffer(16384));
  const expected = Uint8Array.from({length: 8200}, (_, i) => i & 255);
  heap.set(expected, 100);
  const output = await openStateOperation(disk, 'save', primary);
  const out = stateFileIO(output.handles, () => heap, new Uint8Array(97));
  assert.equal(out(0, 1, 0, 100, expected.length), 1);
  assert.equal(out(0, 3, expected.length, 0, 0), 1);
  await output.finish(true);
  assert.deepEqual(disk.entries.get(primary), { data: expected, closed: true, flushed: true });
  heap.fill(0);
  const input = await openStateOperation(disk, 'load', primary, () => undo);
  const read = stateFileIO(input.handles, () => heap, new Uint8Array(101));
  assert.equal(read(0, 0, 0, 300, expected.length), 1);
  assert.deepEqual(heap.slice(300, 300 + expected.length), expected);
  assert.equal(read(0, 2, expected.length, 0, 0), 1);
  assert.equal(read(0, 0, expected.length, 0, 1), 0);
  await input.finish(true);
  assert.ok(disk.entries.has(primary));
  assert.ok(!disk.entries.has(undo));
});

test('failed writes or failed load setup leave prior saved files intact', async () => {
  const disk = filesystem();
  const output = await openStateOperation(disk, 'save', primary);
  await output.finish(false);
  assert.ok(!disk.entries.has(primary));
  assert.deepEqual(disk.entries.get(previous).data, Uint8Array.of(9));
  await assert.rejects(openStateOperation(disk, 'load', primary), /Missing file/);
  assert.deepEqual(disk.entries.get(previous).data, Uint8Array.of(9));
});
