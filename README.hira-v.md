# OpenLara on Hira-V

[OpenLara](https://github.com/XProger/OpenLara) (Timur Gagiev and contributors, BSD 2-Clause:
[openlara/LICENSE](openlara/LICENSE)) is Tomb Raider (1996) on an engine of its own. This
folder is its Hira-V port, `OpenLara.app`: the Blackhole's alone for now
(`X280_ONLY_DYN` in `software/Makefile`).

| | |
|---|---|
| `openlara/` | upstream's engine at `3b268ca` ("Allow game data in symlink dirs for nix platform", #535): the headers the game is (`game.h` and what it includes), `lang/`, `libs/` (`stb_vorbis`, `minimp3`, `tinf`), and of the graphics back ends only `gapi/sw.h`, the software renderer. Upstream's other platforms, its OpenGL/Vulkan/D3D back ends, shaders, tools and the fixed-point engine for the GBA are left out. |
| `hirav/` | ours: `game.cpp` (the whole game as one unit, and the `os*` calls it asks of a platform), `gapi_hv.h` (the game's graphics: the back end in place of `gapi/sw.h`), `raster.cpp`/`raster.h` (the rasterizer), `compat.cpp` (its C library), `sys.cpp` and `hv_sys.h` (Hira-V's files and clock under that library), `plat.h` (all the game and the frontend share) |
| `openlara.cpp` | the frontend: the window, the keys, the sound, the loop |
| `OpenLara.app/`, `icon.txt` | the bundle's skeleton and its icon |

## The data

Core Design's, not free to give away, and never in this repository: Tomb Raider's `DATA/`
folder (`TITLE.PHD`, `GYM.PHD`, `LEVEL1.PHD` ... `LEVEL10C.PHD`, the cutscenes, the `.PCX`
pictures) from the CD and, for the music, the CD's audio tracks 2 to 10 as Ogg Vorbis in
`audio/1/002.ogg` ... `010.ogg`, both under a `data` folder of the settings,
`/sd/data/assets/TR1_GOLD/` by default (`software/disk/data/assets` is a link to the
assets kept outside the repository; `make disk` stages through it). The CD's FMVs
(`FMV/*.RPL`, the intro and the cutscenes) go beside them in `FMV/`.

The game keeps its settings and saved games beside the app's own,
in `/sd/config/OpenLara/`.

## How it is built

The engine is header-only C++; `hirav/game.cpp` includes `game.h`, so the whole game is one
unit, compiled hosted (`-std=gnu++17`, against newlib's headers, `-O3`) with neither newlib
nor libstdc++ linked, as Descent is: their code addresses its data absolutely, which an image
the loader moves cannot have. `hirav/compat.cpp` is the C library it calls -- Descent's, with
stdio's `FILE` made real (the game reads its levels, music and saved games with `fopen`; each
`FILE` has a 16 KiB read buffer of its own), plus `qsort` and `rand`. `<math.h>` is umath's.

`core.h` gets a platform of its own (`__HIRAV__` -> `_OS_HIRAV`, `_GAPI_SW`, no pthreads):
the fixed-function path (FFP: 8-bit texture tiles, render states, a model matrix and four
lights a draw), with our back end in place of upstream's software renderer.

## The renderer

Upstream's software renderer (`gapi/sw.h`, kept unused) draws 8-bit tiles affine, without
depth, drops any face that crosses the near plane and skips everything drawn from an RGBA
texture (the title's picture, the videos). `hirav/gapi_hv.h` is the game's graphics
interface as a GPU would implement it, and `hirav/raster.cpp` the rasterizer under it:

- **Recorded, prepared, drawn.** A draw (`DIP`) is only recorded, on the game's thread: its
  geometry (a dynamic mesh's, which the game rewrites between draws, copied) and the state
  it was drawn under -- the matrix, the lights and the eye in the model's space, material,
  fog, texture, render states. At the end of the frame every drawing thread (three: the
  game's and two of the frontend's, `plat_parallel`) takes recorded draws in turn and makes
  their faces: positions first, faces off the screen or facing away rejected before
  anything else is done for them; the rest lit, clipped against the near plane (and a guard
  band only when needed), and set up as planes (1/w, u/w, v/w, the light, the colour). The
  commands are stitched back in the game's order and drawn by the threads in bands of 8
  rows, each band in the thread's own scratch in cache (colour and depth cleared there; the
  depth never reaches memory) and its colour written once, straight into the window's
  buffer. The picture is the one a single thread would draw.
- **Perspective-correct** texturing, a **depth** buffer (1/w), the trapezoid warp of room
  quads (the GL path's projective `texCoord.zw`), alpha test, five blends, RGBA textures.
- **The light is the GL shaders'** (`shaders/compose.glsl` without shadows): the diffuse,
  an entity's ambient and four lights, a room's own light and three, a sprite's toward the
  eye, the fog. A pixel's colour is one lookup in a **lit palette** (the palette at 64
  light levels, the light 2 x 2-dithered into its level); a coloured fog (mist, sand, the
  water's) is mixed per pixel.
- **Bilinear filtering** (`filter`, on by default) of tiles, the title's picture and the
  videos; the nearest texel decides a tile's hole (index 0).
- **The vector unit** draws the spans that are most of a frame (a tile opaque and depth-
  tested; an RGBA texture opaque or blended), 32 pixels a step: gathers for the texels and
  the lit palette, `vfrec7` and two Newton steps for 1/w. The kernel saves a thread's vector
  state since this port (`system/core/context.S`).
- **The blob shadows** and **the inventory over the blurred, grayed game** (the GL path's;
  the FFP had neither): `level.h` and `inventory.h`, marked `HIRAV:`.

Measured on the Blackhole at 640 x 480, filtered (the console has it every 5 s): Level 1's
start, the frame ~5 ms; Level 2 (Vilcabamba, ~3900 faces, a quarter drawn) 8-9 ms -- the
faces ~2 ms and the pixels ~6 ms on three harts. The span benchmark (`bench = on`): the
vector tile span 11 cycles a pixel on long spans, 20 on 16-pixel ones; scalar 26.

The sound: the game's mixer (`Sound::fill`, 44.1 kHz stereo, its own lock) is run by an
audio thread every 4 ms for what keeps the ring three display frames ahead, and stretched
to the machine's 48 kHz (linear interpolation, the phase carried across blocks). The game's
mutexes are recursive, as pthreads' are on its other platforms; `usys::Mutex` is not, so
the frontend adds an owner and a count (`plat_mutex_*`).

## Changes to upstream

Every one is marked `HIRAV:` in the source.

- `core.h`: the `__HIRAV__` platform; `gapi_hv.h` in place of `gapi/sw.h`.
- `cache.h`: the shader cache tells the back end the pass and kind of geometry it binds.
- `inventory.h`: the title's quad not scaled by 1/32767 (the PSP's GPU reads 16-bit
  coordinates normalised; ours, as GL, as they are); the in-game inventory's background
  captured from the last frame, and drawn.
- `level.h`: the blob shadows drawn.

## Running it

From the Launcher, or `hirav-remote launch /sd/apps/OpenLara.app [LEVEL]` (LEVEL: a path
under the data folder, `DATA/LEVEL2.PHD`). Test options: `--frames N`, `--seconds N` (a
report and out), `--1x` .. `--4x`. Settings (`/sd/config/OpenLara/app.cfg`): `data`, `size`
(640x480), `scale`, `filter`, and for measuring `threads`, `vector`, `bench`. Every five
seconds the console has what a picture took (the game's step, the drawing, the waits for a
free buffer), and the renderer's own line: the draws by kind, the faces kept, culled and
clipped, and the time recording, preparing and drawing.

The keys are the game's own (arrows, Ctrl action, Alt jump, Shift walk, Space draw weapons,
Esc the inventory); its menus remap them.
