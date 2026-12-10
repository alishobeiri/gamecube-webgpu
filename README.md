# GameCube in the browser

A browser port of [Dolphin](https://dolphin-emu.org/) that runs GameCube games in a tab. WebAssembly emulates the console’s PowerPC CPU, WebGPU draws the frames, and Web Audio plays the sound.

**[Play in your browser](https://gamecube.alishobeiri.com/)**

[![Super Smash Bros. Melee running in a Chrome tab](docs/media/melee-preview.webp)](https://github.com/alishobeiri/gamecube-webgpu/raw/refs/heads/main/docs/media/melee-in-chrome.mp4)

*A four-player match on Princess Peach’s Castle in Super Smash Bros. Melee, running in Chrome.* [Download the 20-second recording with sound (MP4).](https://github.com/alishobeiri/gamecube-webgpu/raw/refs/heads/main/docs/media/melee-in-chrome.mp4)

## Play a game

1. Open the emulator in Chrome with WebGPU enabled.
2. Pick a homebrew game from the shelf to try it immediately. **Blockamok Remix**, **Crafti**, and **Super Methane Brothers** are included. For a game like Melee, choose **Your game…** and open your own disc image. The file stays on your computer.
3. Press the glowing power button on top of the console to boot the game.

The file picker accepts GameCube disc images (`.iso`, `.gcm`, `.rvz`, `.gcz`, `.ciso`, `.wia`) and homebrew programs (`.dol`, `.elf`).

## Controls

Connect a controller and press a button, use the touch controls, or play with the keyboard. Press `?` during play to see the controller layout. Press `V` or use the ⛶ button to toggle fullscreen. Fullscreen hides the toolbar and overlays touch controls on touch devices without shrinking the picture. Playing with a keyboard or controller hides the overlay; tap **Touch controls** to bring it back. To skip the overlay entirely, choose **Settings → Game-only fullscreen** or press `Shift+V`. Use **Exit**, `V`, or `Esc` to return. If the browser does not allow native fullscreen, the game fills the available page and the browser's controls may remain visible.

| GameCube input | Keyboard |
| --- | --- |
| Control stick | Arrow keys (hold Shift for half tilt) |
| A / B / X / Y | X / Z / S / A |
| L / R / Z | Q / W / D |
| C-stick | I / J / K / L |
| D-pad | T / F / G / H |
| Start | Enter |

**Settings → Aspect ratio** switches between standard 4:3 and 16:9 without restarting the game. The 16:9 setting widens the browser's display; turn on widescreen in the game itself if it supports it. For 4:3 games this only stretches the picture, rather than revealing a wider view.

**F5** saves to the selected slot and **F7** loads it. Each game has three save-state slots. To remove one, select the slot and choose **Settings → Delete selected save state**. Confirm the game and slot; this does not delete in-game memory-card saves. New snapshots are stored as small compressed blocks in browser-local file storage (OPFS), not as a full copy in the emulator heap. The previous slot remains available if a write fails. Older snapshots are kept and use the original decoder, which can require more memory. See the [save-state test notes](docs/save-state-testing.md).

A game's own save menu writes to its virtual memory card, separately from the
toolbar's save states. Wait for “In-game save stored in this browser” before
closing the page. The Back to Games button waits for the core to stop and flush
pending writes. Both kinds of saves stay in the same browser profile and site;
clearing site data removes them. Avoid editing the same in-game save in two
tabs at once.

To test memory-card persistence locally: `npm ci --prefix tools && npm test --prefix tools`.

## Run locally

The repository includes the compiled emulator. To serve it locally, you only need Python 3.

```sh
git clone https://github.com/alishobeiri/gamecube-webgpu.git
cd gamecube-webgpu
python3 tools/serve.py
```

Open [localhost:8772](http://localhost:8772/). The included server sets the cross-origin isolation headers required by WebAssembly threads.

## Website builds

Merging a change on GitHub does not publish it automatically. The site is deployed separately using `tools/deploy.sh`; the **Build** link on the console screen identifies the deployed source commit. See the [changelog](CHANGELOG.md) for notable changes. Local checkouts show **Local build**.

## How it works

The [CPU translator](src/WasmJit.cpp) lets Dolphin interpret new blocks of PowerPC code, then compiles frequently executed blocks to WebAssembly. The [graphics backend](src/WebGPUBackend.cpp) sends drawing commands through shared memory to the [WebGPU renderer](web/gpu.js), where [WGSL shaders](web/shaders.js) reproduce the GameCube’s texture and lighting stages.

Performance varies by game, stage, and device. Some effects that read the rendered picture back into game memory are still inaccurate. The [performance notes](docs/performance.md) include Melee match measurements, CPU benchmarks, and the changes behind them.

### Rebuild the emulator core

Install CMake and activate Emscripten SDK 7.0.1. The build looks for the SDK in `vendor/emsdk`. Set `EMSDK_DIR` to use an installation elsewhere. From the repository root, run

```sh
git submodule update --init --recursive
./build.sh
```

The build applies the [browser-port patches](patches) and writes `web/dolphin.js` and `web/dolphin.wasm`.

## License and credits

This port and Dolphin are licensed under [GPL-2.0-or-later](LICENSE). The bundled games include their own credits and license terms for [Blockamok Remix](games/blockamok/SOURCE.txt), [Crafti](games/crafti/SOURCE.txt), and [Super Methane Brothers](games/methane/SOURCE.txt). The 3D console uses [Three.js](web/vendor/three/LICENSE) and a [GameCube model by Hakimba/cartouche](web/models/gamecube/COPYING.txt).
