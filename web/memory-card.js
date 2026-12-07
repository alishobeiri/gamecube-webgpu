// SPDX-License-Identifier: GPL-2.0-or-later
// Dolphin's GameCube card files live in MEMFS. Mirror completed writes to browser
// storage; the emulator's next worker gets the files back before it can boot.
const DB_NAME = 'gcw-memory-cards';
const STORE = 'files';

export function isCardFile(path) {
  if (typeof path !== 'string' || !path.startsWith('/user/GC/')) return false;
  if (path.split('/').slice(1).some(part => !part || part === '.' || part === '..')) return false;
  return /(?:\.gci|\.raw|\/MC_SYSTEM_AREA)$/i.test(path);
}

function openCards(indexedDB) {
  return new Promise((resolve, reject) => {
    const request = indexedDB.open(DB_NAME, 1);
    request.onupgradeneeded = () => request.result.createObjectStore(STORE);
    request.onsuccess = () => resolve(request.result);
    request.onerror = () => reject(request.error);
    request.onblocked = () => reject(new Error('memory-card database is blocked'));
  });
}

// Wait for commit, not just a successful individual request. A quota error
// or aborted transaction must never be shown as a durable save.
function transaction(db, mode, run) {
  const tx = db.transaction(STORE, mode);
  const done = new Promise((resolve, reject) => {
    tx.oncomplete = () => resolve();
    tx.onabort = () => reject(tx.error || new Error('memory-card transaction aborted'));
  });
  try {
    run(tx.objectStore(STORE));
  } catch (error) {
    tx.abort();
    return done.catch(() => {}).then(() => { throw error; });
  }
  return done;
}

export async function restoreMemoryCard(FS, indexedDB, { writable, saved, failed }) {
  const db = await openCards(indexedDB);
  db.onversionchange = () => db.close();
  let restoreError;
  await transaction(db, 'readonly', store => {
    const request = store.openCursor();
    request.onsuccess = () => {
      const cursor = request.result;
      if (!cursor) return;
      const path = cursor.key;
      if (isCardFile(path) && cursor.value instanceof Uint8Array) {
        try {
          FS.mkdirTree(path.slice(0, path.lastIndexOf('/')));
          FS.writeFile(path, cursor.value);
        } catch (error) {
          restoreError ||= error;
        }
      }
      if (!restoreError) cursor.continue();
    };
  });
  if (restoreError) { db.close(); throw restoreError; }

  // Compare mode boots two cores, but only the primary should write to disk.
  if (!writable) { db.close(); return async () => {}; }

  const close = FS.close.bind(FS);
  const rename = FS.rename.bind(FS);
  const unlink = FS.unlink.bind(FS);
  const pending = new Set();
  function mirror(oldPath, newPath) {
    const remove = isCardFile(oldPath);
    const write = isCardFile(newPath);
    if (!remove && !write) return;
    try {
      const bytes = write ? FS.readFile(newPath) : null;
      const writeback = transaction(db, 'readwrite', store => {
        if (remove) store.delete(oldPath);
        if (write) store.put(bytes, newPath);
      });
      pending.add(writeback);
      writeback.then(saved, failed).finally(() => pending.delete(writeback));
    } catch (error) {
      failed(error);
    }
  }

  FS.close = stream => {
    const path = (stream.flags & 3) && FS.isFile(stream.node?.mode) ? FS.getPath(stream.node) : null;
    const result = close(stream);
    mirror(null, path);
    return result;
  };
  FS.rename = (oldPath, newPath) => {
    const result = rename(oldPath, newPath);
    // Dolphin renames deleted saves to *.gci.deleted; don't resurrect them on boot.
    mirror(oldPath, newPath);
    return result;
  };
  FS.unlink = path => {
    const result = unlink(path);
    mirror(path, null);
    return result;
  };
  return () => Promise.all(pending);
}
