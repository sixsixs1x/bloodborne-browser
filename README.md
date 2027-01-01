# bloodborne-browser

PS4 web runtime for Bloodborne.

Proof of concept. Expect issues. Status: Central Yharnam is playable at around 29-30 FPS. Some effects are missing since WebGPU has no tessellation. I reached and defeated the Cleric Beast. Anything beyond that is untested.

You'll need your own copy of Bloodborne (CUSA03173) + update 1.09.

## Build

You'll need Windows, Node 22 or newer, Git, Python, a modern browser with WebGPU enabled (by default, the runtime opens Edge), and VS with the "Desktop development with C++" workload installed. 16 GB of RAM is the bare minimum, since the emulator consumes around 10 GB of RAM.

| What | Put it in |
| --- | --- |
| Your game files, decrypted | `dump/game/` |
| Update 1.09, decrypted | `dump/update/` |

Both folders have an `eboot.bin` at the top.

```
git clone -b 6.0.13 https://github.com/emscripten-core/emsdk .toolchains/emsdk
.toolchains\emsdk\emsdk.bat install 6.0.13

npm ci
npm run setup
npm run codegen
npm run compile
npm run link
npm run forecast
npm run play
```

`compile` takes about 25 minutes and `forecast` is optional but recommended. It builds the game's shaders ahead of time before gameplay, so new areas stutter less.

Controllers are supported. On a keyboard, WASD, IJKL and the arrow keys also work. Saves are in `saves/`.

`engine/` has the changed files of the projects that this is built on. `setup` downloads the rest of them. See [NOTICE](NOTICE).

The project's internal codename is Cinnabar.

## Screenshots

![Bloodborne running in Edge: Cleric Beast](screenshots/cleric-beast.jpg)

![Bloodborne running in Edge: title screen](screenshots/title.jpg)
