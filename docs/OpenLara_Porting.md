# Porting OpenLara to Hira-V: what we learned

XProger's OpenLara -- Tomb Raider (1996) on an engine of its own -- runs on Hira-V as
`OpenLara.app`, drawn in software at 960 x 540 on the Blackhole's X280 harts. The code and its
README are in [`software/ports/OpenLara/`](../README.hira-v.md). Its
renderer became **sw3dr.lib** ([`sw3dr.md`](../../../../docs/sw3dr.md)), the software 3D renderer any program can
load. Commits: `da197427` (first light) to `733515e5` (the Picture window's settings), all
2026-10-24; `32e2db82` (the renderer as sw3dr.lib, 2026-10-24); on 2026-10-25 the library's
Tang work (`d7fa4458`, `c78b447f`, `fe24e2ef`), the 64-bit fills (`06f95cfa`) and the data
folders (`0204fd29`).

**Status (2026-10-26).** Tested working on the Blackhole (user-tested 2026-10-26,
`hw_platform/blackhole/docs/Porting.md`'s log), and on the K3 (2026-11-26, `eb0060f0`). The
app is built where there is a vector unit -- the Blackhole, the Pioneer (`0cef35ba`) and the K3
(`VEC_ONLY_DYN := openlara`, `VEC_SW3D`); a Tang `OpenLara.app` is open work (section 11).
sw3dr.lib is built for every machine and chooses its engine by vector length at run time
(`5a01f599`); it ran on the first two machines from the start: 3D Demo (`3Ddemo.app`) draws through it on the Tang and the Blackhole,
tested working on both (2026-10-26). Every OpenLara figure here is the Blackhole's; the Tang
figures are 3D Demo's (as `sw3ddemo`). There is no emulator test of the game; the library's
scalar path has one (`emu/tests/t_sw3dr.cpp`, section 8).

This is the record of how it was done: what was taken, what was built in place of upstream's
renderer, what the vector unit and the A25 taught, and how it was checked.

---

## 1. Bringing it in

Upstream at `3b268ca` ("Allow game data in symlink dirs for nix platform", #535), as
`software/ports/OpenLara/openlara/`: the engine (it is headers: `game.h` and what it includes),
`lang/`, and `libs/` (`stb_vorbis`, `minimp3`, `tinf`). Of the graphics back ends only
`gapi/sw.h`, the software renderer -- kept, and now unused. Left out: upstream's other platforms,
its OpenGL/Vulkan/D3D back ends, shaders, tools, and the fixed-point engine for the GBA. Every
change to upstream is marked `HIRAV:` (the list is the README's "Changes to upstream").

The port's own code:

- **`hirav/game.cpp`**: the whole game as one unit (`#include "game.h"`), the `os*` calls a
  platform owes it (`osGetTimeMS`, `osMutex*`, the joystick stubs), and `plat.h`'s `ol_*`
  for the frontend.
- **`hirav/plat.h`**: the only line between the two halves -- `ol_*` (the game's: init,
  update, resize, render, key, sound, quit) and `plat_*` (the frontend's: the clock,
  settings, log, a recursive mutex, `plat_parallel`/`plat_workers` for the drawing threads,
  `plat_doing`/`plat_done` for the stall watch). Plain C both ways.
- **`hirav/compat.cpp`**: the C library the game calls -- DXX-Rebirth's, with stdio's `FILE` made
  real (levels, music and saved games are read with `fopen`; each `FILE` has its own 16 KiB
  read buffer), plus `qsort` and `rand`. `<math.h>` is umath's.
- **`hirav/sys.cpp`, `hirav/hv_sys.h`**: Hira-V's files and clock as plain C for that library
  (`hv_open`, `hv_read`, ...), as DXX-Rebirth's.
- **`hirav/gapi_hv.h`**: the game's graphics interface, in place of `gapi/sw.h` (section 3).
- **`hirav/vmath.h`**: a sine in vector lanes, for the light.
- **`openlara.cpp`**: the frontend -- the window, the keys, the sound, the loop.

`core.h` gets a platform of its own: `__HIRAV__` -> `_OS_HIRAV`, `_GAPI_SW`, no pthreads. The
game then takes its fixed-function path (FFP: the PSP's and the old software renderer's --
8-bit texture tiles, render states, a model matrix and four lights a draw).

---

## 2. Hosted headers, no hosted library

As DXX-Rebirth: the game is hosted C++ (`-std=gnu++17`, `-O3`) compiled against newlib's headers,
with neither newlib nor libstdc++ linked -- their code addresses its data absolutely, which an
image the loader moves cannot have. The frontend and `sys.cpp` are freestanding over libu, as
every app is; the game cannot include libu, and the frontend cannot include the game, so
`plat.h` is all they share.

All of it is built for the vector unit (`-march=rv64imafdcv_zvl512b_...`, `OpenLara_REQ_EXT :=
v`): the compiler vectorizes the game, the codecs and the frontend where it can, and the hot
paths are written by hand. A thread's vector state is its own from its first vector instruction
(`system/core/context.S`; saved lazily on `mstatus.VS`, Porting.md §8). The app needed V before
the kernel's context switch saved it (`609898e1`: `Cpu::ext` lists it; the bundle's arch folder
says so).

---

## 3. The renderer: from `gapi/sw.h` to sw3dr.lib

**First light** (`da197427`) used upstream's software renderer: the title, then the attract
demo in the Caves, at 60 pictures a second -- the game's step 10 us, the 320 x 240 drawing ~0.55
ms, the copy to the window 0.2 ms. But `gapi/sw.h` draws only 8-bit tiles, affine, without
depth; drops any face that crosses the near plane; and skips everything drawn from an RGBA
texture -- the title's picture and the videos among it.

**A renderer of our own** (`609898e1`): `gapi_hv.h` became the game's GAPI as a fixed-function
GPU would implement it -- every vertex transformed and lit, every face clipped against the near
plane (and a guard band when needed), culled by winding, set up as screen planes; 1/w, u/w, v/w
perspective-correct; the trapezoid warp of room quads (the GL path's projective
`texCoord.zw`) as two planes more. The frame is a list drawn at `endFrame` in bands of 8 rows
taken by three threads. Then, all on 2026-10-24:

| commit | what | measured (Blackhole) |
|---|---|---|
| `b277638c` | each band drawn in a per-thread scratch in cache (depth never reaches memory), its colour written once straight into the window's buffer: no copy | tile span 16 -> 11 cycles a pixel, scalar 73 -> 26; Level 1 at 320 x 240, pixels 1.78 ms on one thread / 0.79 on three (were 2.66 / 0.95) |
| `3cfe384f` | the GL shaders' light and fog (`shaders/compose.glsl`, no shadows) in place of the FFP's: the inventory's items were black | 640 x 480: the list 1.7 ms, the pixels 2.3 ms |
| `1cfef26f` | bilinear filtering (`filter`) | pixels 4.5 ms (2.3 unfiltered), frame ~6.3 ms |
| `ef188198` | draws only recorded; prepared at `endFrame` on every drawing thread, stitched back in order | Level 2 (~3900 faces, a quarter drawn): faces 1.96 ms on three threads (4 on one); recording 0.47 ms |
| `9fc88713` | V everywhere; a triangle's pixels in a band through the pipeline as one list, 32 a step; RGBA mip chains of texel pairs | filtered tile pixel ~23 cycles (was ~36); Level 2 drawn ~4.5 ms (was ~6) |
| `9119690d` | faces prepared in parts of 128 triangles, vertices lit 32 at a time, triangles rejected 32 at a time (`vcompress`) | Level 2 preparing ~1.05 ms (was 1.2-1.6) |
| `02784b9c` | a sample clamped inside the face's own texture (no seams along face edges) | four instructions a step |
| `fa4471b3` | mip level from the geometric mean of the two rates, rounded down (sharper floors) | one multiply a triangle a band |
| `10e117ab` ... `b46e9f38` | the water (caustics, sway, swim, ripple), animated textures crossfaded (`anim_fade`) | water everywhere (`water_test`): ~+0.4 ms preparing, ~+0.3 ms drawing |
| `6bf42e0b` | 960 x 540 the default | Level 2 ~10 ms a picture, every effect on (`97219a2f`: ~10.4, most 13) |

**The library** (`32e2db82`, 2026-10-24): the rasterizer (`raster.cpp`, its globals moved into
the context's settings, its mip chains any size) and the preparing (rejection, clipping, set-up,
binning, replay) moved out of `gapi_hv.h` into `software/lib/sw3dr*` -- a design note first
(`d5d283a3`, "r3d.lib"), then built as `sw3dr.lib`. The contract (docs/Dynamic-libraries.md §3):
no state in the library (a `Context` the program owns), no threads of its own (the program's
`Jobs`), plain structs by layout. OpenLara keeps what is the game's: each draw's state
translated; its **vertex stage** (`vertexBlock()`, the game's light in the vector unit, a block
of vertices at a time; a scalar `vertexOne()` loop where there is no vector unit); its **face
hook** (`OlStage::face`: flat faces, the water's soft surface); the tiles as the library's
textures; the inventory's blur. Same frame before and after (960 x 540, the first 300 frames of
Level 2): drawn 7.5 / 7.4 ms, prepared 2.1 / 2.1-2.3 ms, recorded 0.70 / 0.83 ms (~0.5 us a draw
more, the state and user bytes copied through the interface); frame 200 redrawn on one thread
19.5 / 19.3 ms.

**sw3drt.lib** is the same move made a second time (`62306085`): Ray Trace Demo's engine as a
library ([`sw3drt.md`](../../../../docs/sw3drt.md)). It shares sw3dr's contract and its thread pool
(`lib/sw3dr/jobs.hpp`'s `sw3dr::Pool`, behind a two-line adapter), not its code: a ray tracer,
not a rasterizer.

---

## 4. The vector unit, as measured

What the design follows (the `bench` setting prints it; the ray tracer's `--bench` the
rest, Porting.md §1g): the X280's vector datapath is 256 bits, so an m2 instruction of e32 (32
lanes at VLEN 512) takes 4 cycles, chained to the one before it at no more cost; a result comes 7
cycles after issue whatever the LMUL; a gather costs 2.2 cycles an element; a load or store of 32
in a row 6 or 7 in all; a scalar load after vector stores waits for them. So: full steps, few
instructions, nothing read by the scalar core inside a vector loop, working sets small (vector
cache misses are taken one at a time). Frame-wide vertex arrays were tried: their misses cost
more than the work (`9119690d`).

**A benchmark that lied.** The first scatter figure, 6.8 cycles an element, drove the design
away from scatters (colour and depth copied in and out of a pixel list in runs). It came from a
timing loop that stepped its base 32 words with offsets up to 4032, writing ~8 KB past a 16 KB
buffer into the heap's next block -- `bench` and `sw3ddemo --bench` died in the allocator, and a
crash report found it (`06f95cfa`, 2026-10-25). Fixed, a scatter into a cached 16 KB costs ~2.0,
like a gather; 6.8 is the cost once its lines are spread wider than the cache keeps. The design
was not revisited (not measured whether scatters would now pay).

---

## 5. The harts

Three drawing threads -- the game's and two of the frontend's -- on three of the Blackhole's
harts (the fourth renders the display). `plat_parallel` is a futex-slept pool; a part is taken
by compare-and-swap on the job's number and its next part **in one word**: with the job and the
part in separate words, a late helper could take a part of the next job twice and the caller
waited forever (`9119690d`). That pool became `sw3dr::Pool` (`lib/sw3dr/jobs.hpp`), used by the
demos too. The Tang's A25 has no atomics, so there a program passes a `Jobs` of one thread.

**The stall watch** (`9119690d`): each thread says what it is doing (`plat_doing`); a thread of
its own logs them when no picture has come for 50 ms, and a hang after 1 s. It earned its keep at
once: when the window was made smaller than the picture (`f7af74da`) the frontend drew the full
picture into the smaller canvas -- each buffer overflowed into the next, ~57 KB past the end; the
display stalled (one picture in ten seconds) while the game ran at 60 and the watch, rightly, saw
no gap in the game. The picture now shrinks with the window (`ol_resize`).

---

## 6. Sound

The game's mixer (44.1 kHz stereo) is run by an audio thread every 4 ms to keep the ring three
display frames ahead, and stretched to 48 kHz by the vector unit (32 frames a step, `e92ca436`).
A music track is decoded from its file as it plays (`sound.h`, HIRAV) -- read whole at the cue it
stalled the game when Vilcabamba's wolves appear (`9fc88713`). Cost: ~2.5% of a hart, ~4% with
music, half of that Vorbis (`02784b9c`: the title's music ~42 ms a second). Under water the
whole final mix is low-passed, Lara under water counting as well as the camera
(`be4de274`..`938c94ac`, the cut-off the user's). The game's mutexes are recursive;
`usys::Mutex` is not, so the frontend adds an owner and a count.

---

## 7. Data and settings

Core Design's data, never in the repository: the CD's `DATA/` folder (`TITLE.PHD`, the levels,
the cutscenes, the `.PCX` pictures), the music as `audio/1/002.ogg` ... `010.ogg` (tracks 2-10,
Ogg Vorbis), the FMVs in `FMV/`. The settings' `data` lines are looked in in order:
`/net/data/assets/TR1_GOLD/` then `/local/disks/sys/data/assets/TR1_GOLD/` with none set: `assets/TR1_GOLD/`
in each of `SYS_DIR`'s data folders (Hira-V's docs/Directories.md §9, ABI 0.29; by hand since `0204fd29`
before that, and in `app.base.cfg`, which no longer says it). `software/disk/data/assets` is a link to assets
kept outside the repository; `make disk` stages through it. The game's own settings and saved
games go in its home, `/local/disks/sys/config/OpenLara/`, beside the app's: `SYS_DIR`'s CONFIG + APP,
made if it is not there (under `/net/config/` with no system volume; before ABI 0.29 the card's
folder only if it existed, else `/net`'s).

`/local/disks/sys/config/OpenLara/app.cfg` over `app.base.cfg`: `data`, `size` (960x540; 928x696 the largest
4:3 a 1280 x 720 screen fits), `scale`, `filter`, `mipmap`, `lighting.gamma` (50),
`caustics_vertex`, `caustics_pixel`, `wobble`, `ripple`, `anim_fade`, `picture.*` (the F12
Picture window's starting values: a window filter done by the GPU, `769d3abb`), and for measuring
`threads`, `vector`, `bench`, `water_test`, `replay = N`, `dump = N`. Test options:
`--frames N`, `--seconds N`, `--res=WxH` (the size the game draws, over `size`; kept in
`state.cfg`), `--size=WxH|I:O|auto` (the window's scale, `software/apps/common/picture.hpp`:
Ctrl+F11 / Ctrl+F12 step it; a drag keeps it and has the game draw at the window's size).

---

## 8. sw3dr.lib on the A25

OpenLara is not built for the Tang, but its renderer is: sw3dr.lib was built for both from the
start (`32e2db82`), and 3D Demo is its example there. Made fast for the A25 on 2026-10-25,
measured on the Tang board with `sw3ddemo` (now 3D Demo) at 640 x 400 on one hart:

- **Scalar spans, bit-exact** (`d7fa4458`). Without the vector unit a triangle is drawn a row at
  a time (`span_rows`): what is constant along a row is worked out once, and each pixel does
  `pixel()`'s arithmetic in `pixel()`'s order, so the picture is the same to the bit. `pixel()`
  stays the readable reference. The common opaque face has its own instance with the rare
  features compiled out; bytes go four at a time (16-bit lanes where one factor serves all
  channels; the Andes DSP's `umul8`, `ukadd8`, `uclip32` where each has its own); floor and ceil
  one `fcvt` each; a plane one fused multiply-add from its row's part. Mip chains are plain
  texels (pairs only for RVV: half the bytes in the cache).
- **Bands sized to the 32 KB D-cache.** Without the vector unit a band is at most what fits
  8 KB of scratch: the demo's 8-row bands (40 KB) were the largest single cost. Frame 10 in bands
  of 1, 2, 4 and 8 rows: 47.5, 47.8, 51.2, 62.8 ms (`fe24e2ef`).
- **Colour drawn in the target** (`d7fa4458`, `c78b447f`): the target's rows read in first as one
  stream (`memword::touch_lines`) so the stores hit; only the depth stays in scratch. Clears are
  libu's `memset32` (and `memset16`, added for this; `memset64` on RV64, `06f95cfa`).
- **The picture must not depend on the band size** (`fe24e2ef`). One-row bands chose a tile's
  mip level from each row alone (two divides a row a triangle) -- a different picture from 8-row
  bands. Now the level is chosen once a triangle in each 8 aligned rows (`kMipRows`), as an 8-row
  band would, and kept in a per-thread cache (`Frame::mipc`).

Before / after (Tang, 2026-10-25): a frame 184 / ~64 ms; frame 10 replayed whole 94.6 / 54.9 ms,
its bands alone 40.6 / 8.8 ms; `--bench` (a filtered, mip-mapped 256 x 256 wall) 506 / 215 cycles a
pixel on a long row (the per-pixel reference in the same build: 470), 627 / 575 for one pixel.
`perf` on 3D Demo (the board, 2026-10-25, Debugger.md) puts the span drawing first (519 samples)
and `memword::touch` second (200): TODO §34.3.

The Blackhole's vector path was held unchanged through all this (`06f95cfa`, before / after):
pixel bench the same to the noise; OpenLara Level 2 drawn on three harts 10.4 / 10.4 ms; frame
900 replayed on one thread 19.3 / 19.1 ms, its bands 504 / 377 us (the 64-bit fill); sw3ddemo
1625 / 1625 us. The "Blackhole build unverified" note of `d7fa4458` (no RVV toolchain on the Mac)
was closed by those figures, and 3D Demo and OpenLara are tested working there (2026-10-26).

---

## 9. Testing

- **`emu/tests/t_sw3dr.cpp`** (the RV32 emulator): every mode, blend and effect drawn by the spans
  and by `pixel()`, compared word for word; one-row bands with the mip cache against 8-row bands,
  every tile case and a scene of small triangles; instructions a pixel (small tiles 262, small
  flats 131, large 114 / 31). Seen red: mutants caught in `d7fa4458` and `fe24e2ef`.
- **memword's host test**: `fill`, `fill16`, `fill32`, `fill64` in both their RV32 and 64-bit
  forms whatever the host (`c78b447f`: on a 64-bit host the RV32 forms had gone untested; three
  mutants caught).
- **The game, on the Blackhole**: no emulator (it is RV64) and no host build (`host/` as the
  other ports have is missing). Checked by eye and by its own measuring: the 5 s console line
  (the step, the drawing, the waits; the renderer's draws, faces kept, culled, clipped, the
  times), `replay = N` (one frame redrawn on one thread, whole and in parts), `bench`,
  `dump = N`, `water_test`; each change compared against the previous build on the same frames.
  The multi-threaded picture is by construction the one a single thread would draw (commands
  stitched back in the game's order); that was not checked pixel for pixel.
- **3D Demo** (`3Ddemo.app`): the library's example, on both machines; `--bench`, `--replay N`,
  `--rows N`, `--step MS` (the same frames every run), `--only K`, `--report FILE`.

---

## 10. Rules worth keeping

- **Measure the unit before designing for it.** Gathers, scatters, latency and chaining decided
  the pipeline's shape -- and a wrong figure (the scatter's) shaped it too. Check that a
  benchmark loop stays inside its buffer.
- **Hand-written vector code only where it counts**; build everything else with V and let the
  compiler have it.
- **Rows, not vertices, for screen-space waves.** Moving vertices opened seams at T-junctions
  (the tunnels' walls); shifting each row moves everything on it alike (`1438fda5`).
- **A job and its next part in one word**, or a late helper takes a part twice.
- **A scalar fast path beside a readable reference, compared bit for bit** in the emulator: the
  A25 work ran 184 -> ~64 ms without changing a pixel.
- **Size the working set to the cache, and measure the size** (bands of 1-8 rows).
- **Keep a picture independent of how the work is cut** (the mip cache), or tests that cut it
  differently cannot compare.

---

## 11. Open work

- **OpenLara on the Tang.** Not built (`VEC_ONLY_DYN`: the Blackhole, the Pioneer and the K3
  only). The vertex stage has a scalar loop (`vertexOne`), sw3dr.lib runs there, and the
  frontend's resampler has had a scalar path since the K3 build; but the vertex stage's water
  effects and `anim_fade` are vector code alone, the heap asked for is 64-192 MB (`info.cfg`),
  and one hart would draw. Not measured.
- **Four buffers and the pace** (`apps/common/pacer.hpp`, 2026-10-27, as DXX-Rebirth's): each
  present `WM_PRESENT_LATEST`; the next picture begun as late as it can be and be ready for the
  window manager's next take (`WM_EV_FRAME`'s `b`). Not built or measured on the Blackhole yet.
- **sw3dr.lib** ([`sw3dr.md`](../../../../docs/sw3dr.md) §9): 32-bit indices; non-square mip-mapped textures;
  filtering per draw; a thread pool on the Tang (needs atomics); fewer cache-line touches
  (TODO §34.3); the Blackhole's GPU hart drawing the bands (not in 0.1).
- **A pixel-for-pixel check of the game**: there is no reference build to compare against.
