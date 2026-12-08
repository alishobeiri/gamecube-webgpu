# Changelog

## iPad save states

- Give iPadOS a larger fixed emulator heap so toolbar Save State has room to create a snapshot. Phone and desktop memory settings are unchanged.

## Fullscreen and build identification

- Fullscreen hides the toolbar and overlays touch controls without shrinking the picture. Keyboard or controller input hides the overlay; a **Touch controls** button restores it. **More → Game-only fullscreen** (or **Shift+V**) skips the overlay entirely.
- In landscape touch mode, L, R, and Z are positioned below the in-game toolbar instead of at the screen edge.
- The console screen links to the deployed build's source commit.

## In-game saves

- GameCube memory cards are stored in this browser, separately from toolbar save states.
- Back to Games waits for pending card writes before returning to the game picker.
