# Changelog

## Delete an individual save state

- Select a slot, then use Settings → Delete selected save state. The confirmation identifies the exact game and slot; other slots and in-game memory cards stay untouched.

## Game audio and Game-only fullscreen

- Power starts game audio without a second tap or key press. Audio reconnects when the emulator restarts.
- Game-only fullscreen hides the on-screen Exit and Touch controls. Press Escape or Shift+V to leave. Regular fullscreen keeps its controls.

## Display ratio

- Choose standard 4:3 or stretched 16:9 in Settings → Aspect ratio without restarting the game.

## Disk-backed toolbar save states

- New GameCube snapshots use small compressed blocks in browser-local file storage instead of creating a complete state in WebAssembly memory.
- A slot is updated only after its new file is flushed. A failed save preserves the previous slot.
- Older snapshots are retained; their legacy decoder can still need more memory. In-game memory-card saves are unchanged.

## iPad save states

- The prior iPad-only heap increase was a stopgap. New disk-backed saves restore the previous 384 MiB fixed budget on iPadOS.

## Fullscreen and build identification

- Fullscreen hides the toolbar and overlays touch controls without shrinking the picture. Keyboard or controller input hides the overlay; a **Touch controls** button restores it. **Settings → Game-only fullscreen** (or **Shift+V**) skips the overlay entirely.
- In landscape touch mode, L, R, and Z are positioned below the in-game toolbar instead of at the screen edge.
- The console screen links to the deployed build's source commit.

## In-game saves

- GameCube memory cards are stored in this browser, separately from toolbar save states.
- Back to Games waits for pending card writes before returning to the game picker.
