// SPDX-License-Identifier: GPL-2.0-or-later
const CHUNK = 64 * 1024;
export const STREAM_SLOT_VERSION = 1;
export const isStateFile = name => typeof name === 'string' &&
  /^[a-f0-9]{8}(?:-[a-f0-9]{4}){3}-[a-f0-9]{12}\.gcs$/.test(name);
export const makeStateFile = () => `${crypto.randomUUID()}.gcs`;

export async function stateDirectory(storage = navigator.storage) {
  if (typeof storage?.getDirectory !== 'function') {
    throw new Error('This browser does not support disk-backed snapshots. Use the game’s own Save menu.');
  }
  return (await storage.getDirectory()).getDirectoryHandle('gcw-states-v1', { create: true });
}

export function stateFileIO(handles, heap, scratch = new Uint8Array(CHUNK)) {
  return (file, mode, offset, ptr, size) => {
    const handle = handles[file];
    if (!handle) return 0;
    if (mode === 2) return +(handle.getSize() === offset);
    if (mode === 3) { handle.truncate(offset); handle.flush(); return 1; }
    if (mode !== 0 && mode !== 1) return 0;
    const bytes = heap();
    ptr >>>= 0;
    offset >>>= 0;
    size >>>= 0;
    if (ptr > bytes.length || size > bytes.length - ptr) return 0;
    let done = 0;
    while (done < size) {
      const n = Math.min(scratch.length, size - done);
      const chunk = scratch.subarray(0, n);
      const at = offset + done;
      if (mode === 1) chunk.set(bytes.subarray(ptr + done, ptr + done + n));
      const count = mode === 1 ? handle.write(chunk, { at }) : handle.read(chunk, { at });
      if (!Number.isInteger(count) || count <= 0 || count > n) return 0;
      if (mode === 0) bytes.set(chunk.subarray(0, count), ptr + done);
      done += count;
    }
    return 1;
  };
}

export async function openStateOperation(directory, mode, filename, makeTemporary = makeStateFile) {
  if (!isStateFile(filename) || !['save', 'load'].includes(mode)) throw new Error('Invalid save slot file.');
  const opened = [];
  const discard = [];
  if (mode === 'save') discard.push(filename);
  let closed = false;
  async function finish(success) {
    if (closed) return;
    closed = true;
    let error;
    for (const handle of opened) {
      try { handle.close(); } catch (e) { error ||= e; }
    }
    for (const name of discard) {
      if (!error && success && name === filename) continue;
      try { await directory.removeEntry(name); } catch { /* never touch the previous slot */ }
    }
    if (error) throw error;
  }
  try {
    const file = await directory.getFileHandle(filename, { create: mode === 'save' });
    opened.push(await file.createSyncAccessHandle());
    if (mode === 'load') {
      const undo = makeTemporary();
      discard.push(undo);
      const temporary = await directory.getFileHandle(undo, { create: true });
      opened.push(await temporary.createSyncAccessHandle());
    }
    return { handles: opened, finish };
  } catch (e) {
    await finish(false).catch(() => {});
    throw e;
  }
}
