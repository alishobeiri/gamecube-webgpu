# GameCube toolbar snapshots

The in-game memory card and the toolbar are separate. This change is only for
the toolbar. A toolbar slot points to an immutable OPFS file. The worker closes
and flushes the file before the IndexedDB slot transaction replaces its pointer.
A failed file write or a cancelled slot transaction does not replace the old slot.

The web core serializes to independently compressed, checksummed blocks, each
at most 256 KiB before compression. The host worker copies through at most
64 KiB of ordinary JS memory at a time. GPU texture serialization can still
stage one mip at a time (not the full texture cache). The loader validates the
file and uses a second temporary disk file for rollback if restoration fails.
New files have a web format marker and a Dolphin state-version/game identifier.
Old IndexedDB byte-array saves are left intact and still use the legacy loader.

## Verify on iPad Safari

1. Run `python3 tools/serve.py` for the build. Use an iPadOS 26 Safari
   simulator or a physical iPad; on a simulator Mac, localhost is reachable
   from Safari. Use `?safe&mem=384` for the controlled low-memory software test.
2. Boot Blockamok Remix or Crafti, wait for a visible frame, save in the toolbar
   and wait for the success notice. Go back to the game picker, reopen the same
   game, move to a different screen, and load the slot. Confirm that the saved
   state is restored and the game continues running.
3. Inspect `gcw-saves` only in the test browser. The record must contain a file
   name and size, not a `data` array. Verify that the same OPFS file survives
   a page reload. Do not clear existing user saves to run this check.
4. Repeat using native WebGPU on a physical iPad. The A16-model simulator
   exercises Safari and OPFS but is not a substitute for hardware/GPU testing.

Run `npm ci --prefix tools && npm test --prefix tools` for the old in-game card
tests, heap-budget cases, and bounded OPFS-I/O failure tests.
