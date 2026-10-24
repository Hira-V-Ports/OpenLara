# OpenLara on Hira-V

[OpenLara](https://github.com/XProger/OpenLara) (Timur Gagiev and contributors, BSD 2-Clause:
[openlara/LICENSE](openlara/LICENSE)) is Tomb Raider (1996) on an engine of its own. This
folder is its Hira-V port, `OpenLara.app`: the Blackhole's alone for now
(`X280_ONLY_DYN` in `software/Makefile`).

| | |
|---|---|
| `openlara/` | upstream's engine at `3b268ca` ("Allow game data in symlink dirs for nix platform", #535): the headers the game is (`game.h` and what it includes), `lang/`, `libs/` (`stb_vorbis`, `minimp3`, `tinf`), and of the graphics back ends only `gapi/sw.h`, the software renderer. Upstream's other platforms, its OpenGL/Vulkan/D3D back ends, shaders, tools and the fixed-point engine for the GBA are left out. |
| `hirav/` | ours: `game.cpp` (the whole game as one unit, and the `os*` calls it asks of a platform), `compat.cpp` (its C library), `sys.cpp` and `hv_sys.h` (Hira-V's files and clock under that library), `plat.h` (all the game and the frontend share) |
| `openlara.cpp` | the frontend: the window, the keys, the sound, the loop |
| `OpenLara.app/`, `icon.txt` | the bundle's skeleton and its icon |

## The data

Core Design's, not free to give away, and never in this repository: Tomb Raider's `DATA/`
folder (`TITLE.PHD`, `GYM.PHD`, `LEVEL1.PHD` ... `LEVEL10C.PHD`, the cutscenes, the `.PCX`
pictures) from the CD and, for the music, the CD's audio tracks 2 to 10 as Ogg Vorbis in
`audio/1/002.ogg` ... `010.ogg`, both under a `data` folder of the settings,
`/sd/data/assets/TR1_GOLD/` by default (`software/disk/data/assets` is a link to the
assets kept outside the repository; `make disk` stages through it). The CD's FMVs
(`FMV/*.RPL`) are not used yet.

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
the software renderer, and the frontend runs the only other thread (the sound's). The game
draws straight into the canvas's RGBA8888 (`gapi/sw.h`'s `CONV_COLOR` for `_OS_HIRAV`), into
the heap, and the frontend copies the picture into a free one of the window's three buffers;
bigger is the window manager's magnify.

The sound: the game's mixer (`Sound::fill`, 44.1 kHz stereo, its own lock) is run by an
audio thread every 4 ms for what keeps the ring three display frames ahead, and stretched
to the machine's 48 kHz (linear interpolation, the phase carried across blocks). The game's
mutexes are recursive, as pthreads' are on its other platforms; `usys::Mutex` is not, so
the frontend adds an owner and a count (`plat_mutex_*`).

## Changes to upstream

Every one is marked `HIRAV:` in the source.

- `core.h`: the `__HIRAV__` platform.
- `gapi/sw.h`: `CONV_COLOR` in the canvas's byte order.

## Running it

From the Launcher, or `hirav-remote launch /sd/apps/OpenLara.app [LEVEL]` (LEVEL: a path
under the data folder, `DATA/LEVEL2.PHD`). Test options: `--frames N`, `--seconds N` (a
report and out), `--1x` .. `--4x`. Every five seconds the console has what a picture took:
the game's step, the drawing, the copy, and the time spent waiting for a free buffer.

The keys are the game's own (arrows, Ctrl action, Alt jump, Shift walk, Space draw weapons,
Esc the inventory); its menus remap them.
