// SPDX-License-Identifier: GPL-2.0-or-later
import { isStateFile, stateDirectory, STREAM_SLOT_VERSION } from './state-files.js';

export const slotLockAvailable = () => typeof navigator.locks?.request === 'function';
export const withStateSlot = (key, run) => slotLockAvailable()
  ? navigator.locks.request('gcw-state-slot:' + key, run)
  : run();

export function slotIdentity(value) {
  if (!value) return null;
  // New writes have a unique file name. Legacy writes have no file name and
  // can only be replaced by uniquely identified writes in this build.
  return JSON.stringify([value.version, value.file, value.time, value.game, value.size]);
}

export async function removeSlotRecord(db, key, expected) {
  return new Promise((resolve, reject) => {
    const tx = db.transaction('states', 'readwrite');
    const states = tx.objectStore('states');
    const request = states.get(key);
    let removed = null;
    request.onsuccess = () => {
      const value = request.result;
      if (value && slotIdentity(value) === expected) {
        states.delete(key);
        removed = value.version === STREAM_SLOT_VERSION && isStateFile(value.file)
          ? { file: value.file } : {};
      }
    };
    tx.oncomplete = () => resolve(removed);
    tx.onabort = () => reject(tx.error || new Error('Browser storage cancelled the deletion.'));
  });
}

export async function removeSlotFile(name, directory = stateDirectory) {
  // No legacy payload, unrecognized file name, or memory-card path is touched.
  if (!isStateFile(name)) return;
  try { await (await directory()).removeEntry(name); }
  catch (e) { if (e.name !== 'NotFoundError') throw e; }
}
