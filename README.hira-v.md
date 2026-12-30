# OpenLara on Hira-V

[OpenLara](https://github.com/XProger/OpenLara) (Timur Gagiev and contributors, BSD 2-Clause:
[openlara/LICENSE](openlara/LICENSE)) is Tomb Raider (1996) on an engine of its own. This
folder is its Hira-V port, `OpenLara.app`: built where there is a vector unit -- the
Blackhole, the Pioneer and the K3 (`VEC_ONLY_DYN`, `VEC_SW3D` in `software/Makefile`); not
on the Tang. How it was done and what it taught:
[software/ports/OpenLara/docs/OpenLara_Porting.md](docs/OpenLara_Porting.md).

**Status.** Tested working on the Blackhole (2026-10-26) and on the K3 (2026-11-26:
1280x960 at 60 a second where the scene allows, `eb0060f0`); built for the Pioneer's
XTheadVector since `0cef35ba`. Its renderer, `sw3dr.lib` (0.2.0), is built for every machine
and chooses its engine by vector length at run time. Every figure below is the Blackhole's.

| | |
|---|---|
| `openlara/` | upstream's engine at `3b268ca` ("Allow game data in symlink dirs for nix platform", #535): the headers the game is (`game.h` and what it includes), `lang/`, `libs/` (`stb_vorbis`, `minimp3`, `tinf`), and of the graphics back ends only `gapi/sw.h`, the software renderer. Upstream's other platforms, its OpenGL/Vulkan/D3D back ends, shaders, tools and the fixed-point engine for the GBA are left out. |
| `hirav/` | ours: `game.cpp` (the whole game as one unit, and the `os*` calls it asks of a platform), `gapi_hv.h` (the game's graphics: the back end in place of `gapi/sw.h`, over `sw3dr.lib`), `vmath.h` (a sine in lanes, for its light), `compat.cpp` (its C library), `sys.cpp` and `hv_sys.h` (Hira-V's files and clock under that library), `plat.h` (all the game and the frontend share) |
| `openlara.cpp` | the frontend: the window, the keys, the sound, the loop |
| `OpenLara.app/`, `icon.txt` | the bundle's skeleton and its icon |

## The data

Core Design's, not free to give away, and never in this repository: Tomb Raider's `DATA/`
folder (`TITLE.PHD`, `GYM.PHD`, `LEVEL1.PHD` ... `LEVEL10C.PHD`, the cutscenes, the `.PCX`
pictures) from the CD and, for the music, the CD's audio tracks 2 to 10 as Ogg Vorbis in
`audio/1/002.ogg` ... `010.ogg`, both under a `data` folder of the settings,
`/net/data/assets/TR1_GOLD/` then `/local/disks/sys/data/assets/TR1_GOLD/` by default (`software/disk/data/assets` is a link to the
assets kept outside the repository; `make disk` stages through it). The CD's FMVs
(`FMV/*.RPL`, the intro and the cutscenes) go beside them in `FMV/`.

The game keeps its settings and saved games beside the app's own, in its home: the app's
config folder as `SYS_DIR` names it (CONFIG + APP, made if it is not there),
`/local/disks/sys/config/OpenLara/`, or `/net/config/OpenLara/` with no system volume.

## How it is built

The engine is header-only C++; `hirav/game.cpp` includes `game.h`, so the whole game is one
unit, compiled hosted (`-std=gnu++17`, against newlib's headers, `-O3`) with neither newlib
nor libstdc++ linked, as DXX-Rebirth is: their code addresses its data absolutely, which an image
the loader moves cannot have. `hirav/compat.cpp` is the C library it calls -- DXX-Rebirth's, with
stdio's `FILE` made real (the game reads its levels, music and saved games with `fopen`; each
`FILE` has a 16 KiB read buffer of its own), plus `qsort` and `rand`. `<math.h>` is umath's.

All of it is built for the vector unit (the machine's `VEC_ARCH`: `zvl512b` on the Blackhole,
`xtheadvector` on the Pioneer; `OpenLara_REQ_EXT := $(VEC_EXT)`): the compiler vectorizes where it can (the game, the codecs, the frontend), and the
hot paths are ours, by hand (below). A thread's vector state is its own from its first vector
instruction (`system/core/context.S`). On the K3 the game is built for `zvl256b` (its vector
code is VLEN-agnostic), while the frontend and `hirav/compat.cpp`/`sys.cpp` stay scalar: the
frontend pins the process by `accel.rvv.vlen` in a first-priority constructor (`OL_PIN_FIRST`)
before any vector instruction runs, and sw3dr.lib's engine is then that VLEN's.

`core.h` gets a platform of its own (`__HIRAV__` -> `_OS_HIRAV`, `_GAPI_SW`, no pthreads):
the fixed-function path (FFP: 8-bit texture tiles, render states, a model matrix and four
lights a draw), with our back end in place of upstream's software renderer.

## The vector unit, as measured

What the design follows (the `bench` setting prints it): the X280's vector datapath is 256
bits, so an instruction on an m2 group of e32 (32 lanes at VLEN 512) takes 4 cycles,
chained to the one before it at no more cost; a gather costs 2.2 cycles an element, a
scatter into a cached 16 KB ~2.0 (6.8 once its lines are spread wider than the cache keeps),
a load or store of 32 in a row 6 or 7 in all. A step of a pipeline costs its
instructions and its gathers -- whether it has 32 elements or one -- and a scalar load
after vector stores waits for them to be done. So: full steps, few instructions, no
scatters, nothing read by the scalar core inside a vector loop. (A strided load or store is
priced as a gather or a scatter; cache misses in the vector unit are taken one at a time,
so working sets are kept small and reused.)

## The renderer

Upstream's software renderer (`gapi/sw.h`, kept unused) draws 8-bit tiles affine, without
depth, drops any face that crosses the near plane and skips everything drawn from an RGBA
texture (the title's picture, the videos). `hirav/gapi_hv.h` is the game's graphics
interface as a GPU would implement it, over **`sw3dr.lib`**, Hira-V's software 3D renderer
(`software/lib/sw3dr/sw3dr.hpp`, [docs/sw3dr.md](../../../docs/sw3dr.md)) -- which began here and
was made a library any program can load. The library has the frame (recording, preparing,
binning, the bands), the textures and every pixel; OpenLara keeps what is the game's: each
draw's state translated, its **vertex stage** (`vertexBlock()`: the game's light, below, in
the vector unit, a block of vertices at a time) and **face hook** (`OlStage::face`: flat faces,
the water's soft surface), the tiles as the library's textures, and the inventory's blur.

- **Recorded, prepared, drawn.** A draw (`DIP`) is only recorded, on the game's thread: its
  geometry (a dynamic mesh's, which the game rewrites between draws, copied) and the state
  it was drawn under -- the matrix, the lights and the eye in the model's space, material,
  fog, texture, render states. At the end of the frame the draws are PREPARED by the three
  drawing threads (the game's and two of the frontend's, `plat_parallel`) in parts of 128
  triangles: a part's window of vertices (the game's meshes keep a face's vertices together,
  ~35 of them) transformed, projected and lit by the vector unit 32 at a time into a
  per-thread scratch; its triangles rejected 32 at a time (behind the eye, off the scissor,
  facing away: gathers, masks, `vcompress`); the rest clipped against the near plane (and a
  guard band only when needed) and set up as planes (1/w, u/w, v/w, the light, the colour).
  The commands are stitched back in the game's order, BINNED to bands of 8 rows, and
  DRAWN by the threads a band at a time, each band in the thread's own scratch in cache
  (colour and depth cleared there; the depth never reaches memory) and its colour written
  once, straight into the window's buffer. The picture is the one a single thread would draw.
- **A triangle's pixels in a band, all at once.** Not row by row (a row is ~25 pixels, and
  most steps would be part-empty): every pixel it covers in the band goes into a list, with
  its colour and depth copied in from the band's rows (a run at a time, loads in a row); the
  pipeline runs over the list 32 pixels a step; the results go back. A triangle with fewer
  than 4 pixels in the band is drawn by the scalar code, the same steps a pixel at a time.
- **Tiles as RGBA mip chains** (`mipmap`, on by default), made from the 8-bit tiles and the
  palette as the level loads, on all the threads: each texel stored with its right-hand
  neighbour (two gathers a bilinear sample), a hole's colour its neighbours' (no dark edges;
  the alpha is filtered and tested), one level per triangle in a band (the texture's rate of
  change: the geometric mean of its rates across and down the screen, rounded down -- not
  GL's larger of them, which blurs a floor seen low). A sample is kept inside the face's own texture in the page (the page's
  textures are unpadded: else every face edge had a line of its neighbour's colour).
- **Perspective-correct** texturing, a **depth** buffer (1/w; 1 - z/w where a projection
  has no perspective), the trapezoid warp of room quads (the GL path's projective
  `texCoord.zw`), alpha test, five blends -- every kind of pixel by the vector unit.
- **The light is the GL shaders'** (`shaders/compose.glsl` without shadows): the diffuse,
  an entity's ambient and four lights, a room's own light and three, a sprite's toward the
  eye, the fog; a channel of the texture times it (a saturating multiply a byte: no lit
  palettes, no banding); a water room's colours tinted; a coloured fog mixed per pixel.
  Then a curve (`lighting.gamma`, 50% by default; off costs nothing): brightness b made b (1 + k (b - 1)) below 1 --
  the dim dimmer, deeper shadows -- and as it was from 1 up (the brightly lit not blown
  out); a vertex at a time, so free; the unlit (the interface, menus, videos) keep theirs.
- **Bilinear filtering** (`filter`, on by default) a byte at a time: four 7-bit weights,
  widening multiply-adds. A tile's alpha is filtered and tested (half and more drawn), so a
  leaf's or a grate's edge is sharp however close; but a room's blended face lying flat --
  the water's surface -- blends by its filtered alpha, as the GL path: its sparkles fade.
- **The water** (each its setting, all on by default): under water, the light shimmers a
  vertex at a time (the GL path's `VERT_CAUSTICS`: a room's own light, a model's ambient,
  x 0.5 + 0.75 |sin|), and **caustics** play over the floors and up-facing surfaces a pixel at
  a time (its `OPT_CAUSTICS`, the pattern made rather than simulated: 128 x 128 bytes a frame,
  six waves through a bent space, tiling the world every 2048 units; the waves' sine a
  parabola, six instructions; the pixel's place in the
  world perspective-correct; ~1-2 cycles a pixel under water); the view **sways** while the
  camera is under water -- each row of the picture shifted across by a wave down the screen
  as the triangles are drawn (a row, not a vertex: everything on it moves alike, so no edge
  parts; moving vertices opened seams at the T-junctions of the tunnels' walls) -- and from
  above, what is under water swims (its texture coordinates, the more the deeper: none at the
  surface, all 256 units down); the
  water's **surface ripples** (its texture coordinates, a pixel at a time). Measured with
  everything as if under water (`water_test`): ~+0.4 ms preparing, ~+0.3 ms drawing.
- **Animated textures flow** (`anim_fade`): the game steps one (the water's surface,
  waterfalls, lava) to its next frame every sixth of a second; each of its faces is built
  again from the frame to come (`mesh.h`, HIRAV), and drawn with that frame mixed in by how
  far to it the clock is (`level.h`) -- a second sample, its own coordinates and rectangle,
  on those faces alone.
- **The blob shadows** and **the inventory over the blurred, grayed game** (the GL path's;
  the FFP had neither): `level.h` and `inventory.h`, marked `HIRAV:`. The background is made
  as the inventory opens, every step on all the threads (~4.4 ms).

Measured on the Blackhole (2026-10-24, through `sw3dr.lib`), Level 2 (Vilcabamba) at 960 x 540
(the default), filtered and mip-mapped, the first 300 frames from the level's start: drawn
~7.4 ms on three harts, prepared 2.1-2.3 ms, recorded ~0.83 ms (the game's thread); frame 200
redrawn on one thread 19.3 ms, prepared on one 2.23 ms. A filtered tile pixel ~23 cycles on a
long row (`bench`); a frame redrawn on one thread, whole and in parts (`replay = N`). The
console has the frame's costs every 5 s. Earlier figures are under History.

## The sound

The game's mixer (`Sound::fill`, 44.1 kHz stereo, its own lock) is run by an audio thread
every 4 ms for what keeps the ring (a planar stream, `u::audio::Stream`: each channel stored to
its plane) three display frames ahead, and stretched to the
machine's 48 kHz by the vector unit (32 frames at a time, the two around each gathered as
words; a scalar loop on the K3, whose frontend is scalar). A music track is decoded from its file as it plays (`sound.h`, HIRAV), not read
whole at the cue (the game stopped for it). The sound costs ~2.5% of a hart, ~4% while
music plays (half of that Vorbis). The game's mutexes are recursive, as pthreads' are on its
other platforms; `usys::Mutex` is not, so the frontend adds an owner and a count
(`plat_mutex_*`).

## The stall watch

Each thread says what it is doing (`plat_doing`/`plat_done`: the game's step, preparing,
the bands, a file opened or read, a lock waited for). A thread of its own notes them all
when no picture has come for 50 ms (two display frames dropped), and again every 50 ms
while it lasts; the gap and what was seen are logged with the next picture
(`openlara: stall: ...`), or at once after 1 s (a hang: `openlara: no picture for ...`).

## The Picture window (F12)

F12 opens a small window of sliders beside the game: gamma (the tone curve's strength),
contrast (about mid-grey), brightness (+-64 levels), warmth (red up, blue down, +-15%) and
saturation (by Rec. 601 luma), and Reset. They do not touch the game's drawing: they set the
game window's **filter** (`wm_filter`, docs/GUI.md), done by the GPU as it draws the window --
the curve, then one colour matrix (`apply_filter`: M = tint x contrast x saturation, the
contrast's pivot and the brightness in the bias). With the window open its event loop
(`ui::Window::pump`) takes the events and hands the game window's back (`game_event`).
F12 again, or its close box, closes it. app.cfg's `picture.*` (gamma, contrast,
brightness, warmth, saturation) are the starting values and what Reset goes back to; the
sliders as they were last are kept in state.cfg (when one is let go, at Reset, as the window
closes and as the game quits), with the window's place and whether it was open -- the game
starts with that filter, and the window open again if it was.

## Changes to upstream

Every one is marked `HIRAV:` in the source.

- `core.h`: the `__HIRAV__` platform; `gapi_hv.h` in place of `gapi/sw.h`.
- `cache.h`: the shader cache tells the back end the pass and kind of geometry it binds,
  and whether it is under water.
- `mesh.h`: an animated texture's faces also built from its next frame, for the crossfade.
- `inventory.h`: the title's quad not scaled by 1/32767 (the PSP's GPU reads 16-bit
  coordinates normalised; ours, as GL, as they are); the in-game inventory's background
  captured from the last frame, and drawn.
- `level.h`: the blob shadows drawn; every tile's mip chain made as the level loads; whether
  the camera is under water, and how far to an animated texture's next frame, for the back end.
- `sound.h`: a music track decoded from its file as it plays; under water the whole final mix
  muffled (the low-pass: effects, ambience and music alike), reverberation on or off, started
  without a click.
- `level.h` also: Lara under water counts as the listener under water (the camera may be above).
- `video.h`: the frame copied by `sw3dr::copy` (the vector unit's on the Blackhole).

## Running it

From the Launcher, or `hirav-remote launch /local/disks/sys/apps/OpenLara.app [LEVEL]` (LEVEL: a path
under the data folder, `DATA/LEVEL2.PHD`). Test options: `--frames N`, `--seconds N` (a
report and out), `--res=WxH` (the size the game draws, over `size`; the last one is kept in
`state.cfg`'s `res`), `--size=WxH|I:O|auto` (the window's scale to open at). The window
(`software/apps/common/picture.hpp`) shows the game's picture at a scale: Ctrl+F11 / Ctrl+F12 step
it (RENDER's magnify -- a big window for little drawing -- or minify, smoothed); a drag keeps the
scale and has the game draw at the window's size over it (160x120 to 1280x960). Settings
(`/local/disks/sys/config/OpenLara/app.cfg`): `data`, `size` (960x540, which holds 60 frames a second with room
to spare; any shape: 928x696 is the largest 4:3 a 1280 x 720 screen fits), `filter`, `mipmap`, `lighting.gamma`,
`caustics_vertex`, `caustics_pixel`, `wobble`, `ripple`, `anim_fade`, `picture.*`, and for measuring `threads`,
`vector`, `bench`, `water_test` (every room and the view as if under water),
`replay = N` (frame N redrawn on one thread, whole and in parts: the game stops for it) and
`dump = N` (frame N's draws, a line each). Every five
seconds the console has what a picture took (the game's step, the drawing, the waits for a
free buffer), and the renderer's own line: the draws by kind, the faces kept, culled and
clipped, and the time recording, preparing and drawing.

The controls are the system's game controls (docs/Gamepads.md, "OpenLara"): for each of two
players, the game's 14 actions bound to keys and/or a game controller's controls, and four axes
(its analog sticks: move and look), in `/local/disks/sys/config/OpenLara/controls.cfg` over
`controls.base.cfg` (the game's own keys: arrows, Ctrl action, Alt jump, Shift walk, Space draw
weapons, Esc the inventory). Choosing Controls in the inventory opens the system's dialog beside
the game's page, whose key rows are gone (Retarget and Multi-aim stay). The game's
`Input::update` reads them once a tick (`openlara/input.h` under `__HIRAV__`, `hirav/plat.h`
`plat_controls_*`). F12 is the Picture window's.

## History

**Before `sw3dr.lib`** (the renderer was this port's own, in `hirav/gapi_hv.h`). At 640 x 480,
filtered and mip-mapped: Level 2, a frame ~6 ms -- recorded ~0.5 ms (the game's thread),
prepared ~1.05 ms, drawn ~4.4 ms on three harts. At 960 x 540, the first 300 frames from the
level's start, before and after the move to `sw3dr.lib` (2026-10-24): drawn 7.5 / 7.4 ms,
prepared 2.1 / 2.1-2.3 ms, recorded 0.70 / 0.83 ms (the draws go through the library's
interface: ~0.5 us each more); frame 200 redrawn on one thread 19.5 / 19.3 ms, prepared on one
2.17 / 2.23 ms.

**The scatter's cost (2026-10-25).** The first figure, 6.8 cycles an element, was measured by
a loop that ran past its buffer, over three times the lines; with that fixed a scatter into a
cached 16 KB costs ~2.0 cycles an element, like a gather, and 6.8 is the cost once its lines
are spread wider than the cache keeps.

**sw3dr.lib's Tang pass (2026-10-25)** left this game's drawing as it was (`06f95cfa`, before /
after): Level 2 drawn on three harts 10.4 / 10.4 ms; frame 900 replayed on one thread 19.3 /
19.1 ms, its bands 504 / 377 us (the 64-bit fills).
