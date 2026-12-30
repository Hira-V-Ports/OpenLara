# OpenLara

`OpenLara.app`: Tomb Raider (1996) on XProger's OpenLara engine, in a window, for Hira-V. The
picture is drawn in software by Hira-V's `sw3dr.lib`.

This repository is one of the "Hira-V Ports": a program another project wrote, made to run on
Hira-V as an app bundle. Hira-V's `software/ports/README.md` describes them all.

## Upstream

| | |
|---|---|
| Project | XProger's (Timur Gagiev's) OpenLara: <https://github.com/XProger/OpenLara> |
| Commit | `3b268ca` ("Allow game data in symlink dirs for nix platform", #535) |
| Taken | in `openlara/`: the engine's headers (`game.h` and what it includes), `lang/`, `libs/` (`stb_vorbis`, `minimp3`, `tinf`), and of the graphics back ends only `gapi/sw.h`; upstream's `LICENSE` and `README.md` |
| Not taken | the other platforms, the OpenGL/Vulkan/D3D back ends, shaders, tools, and the fixed-point engine for the GBA |

## Licence

BSD 2-Clause: [LICENSE.txt](LICENSE.txt) has the full text (upstream's, also kept as
[openlara/LICENSE](openlara/LICENSE)) and notes on the libraries in `openlara/libs/`. One of them,
minimp3, is LGPL-2.1-or-later and is linked statically into the app (see LICENSE.txt).
Hira-V's own files here (the table below) are under the Mozilla Public License 2.0 (MPL-2.0), as is the Hira-V SDK the port builds against; each of their source files carries MPL-2.0's notice, and the MPL-2.0 text is at the end of LICENSE.txt. `hirav/gapi_hv.h` also hold code or tables taken from upstream, so they carry no MPL notice; LICENSE.txt says why.

## What Hira-V changed and added

Changes inside `openlara/` are under `__HIRAV__`, marked `HIRAV:` in the source, and listed in
[README.hira-v.md](README.hira-v.md), "Changes to upstream". Hira-V added:

| File | What |
|---|---|
| `openlara.cpp` | the frontend: the window, the keys, the sound, the loop |
| `hirav/game.cpp` | the whole game as one unit, and the `os*` calls it asks of a platform |
| `hirav/gapi_hv.h` | the game's graphics back end, in place of `gapi/sw.h`, over `sw3dr.lib` |
| `hirav/vmath.h` | a sine in vector lanes, for its light |
| `hirav/compat.cpp`, `hirav/sys.cpp`, `hirav/hv_sys.h` | the C library pieces, files and clock |
| `hirav/plat.h` | all the game and the frontend share |
| `OpenLara.app/`, `icon.txt` | the bundle's skeleton (`info.cfg`, strings) and its icon |

There is no `host/` reference: the port is checked on the Blackhole.

## Building

Not on its own: this repository is a submodule of Hira-V, at `software/ports/OpenLara`, and is
built only as part of Hira-V. It needs Hira-V's headers (`software/include/`), its libraries
(`software/lib/NAME/`, included as `"NAME/NAME.hpp"`) and its `software/Makefile`.

- Fetch it with Hira-V: `git clone --recurse-submodules`, or `git submodule update --init
  software/ports` in a clone. A port that is not checked out is left out of the build
  (`PORTS_ABSENT`).
- Hira-V's `software/Makefile` builds it with the other apps (`make -C software apps`; also
  `all`, `disk`, `install-apps`, `install-disk`). There it is the program `openlara`
  (`PORT_PROGS`: `openlara:OpenLara`) and the bundle `OpenLara.app`; its rules are the section headed
  OPENLARA.
- Products: `software/build_out/<config>/ports/OpenLara/` (the objects, `openlara.elf`, `openlara.bin`,
  the bundle `OpenLara.app`), and the zar bundle the installs put on a card,
  `software/build_out/<config>/apps/packed/OpenLara.app`.
- It is built only where there is a vector unit (`VEC_ONLY_DYN`, `VEC_SW3D`): not for the Tang.
  It loads `sw3dr.lib` (Hira-V's `software/lib/sw3dr/`). Its base settings are Hira-V's
  `software/disk/config/OpenLara/app.base.cfg`.

## Machines

Built only where there is a vector unit: the Blackhole, the Pioneer and the K3 (`VEC_ONLY_DYN`,
`VEC_SW3D` in Hira-V's `software/Makefile`); not for the Tang or the VisionFive 2. Tested working
on the Blackhole (2026-10-26) and the K3 (2026-11-26); built for the Pioneer's XTheadVector, with no
test there recorded. See [README.hira-v.md](README.hira-v.md), "Status".

## ROMs and data

Tomb Raider's data, which is Core Design's and not free to give away: the CD's `DATA/` folder
(`TITLE.PHD`, `GYM.PHD`, `LEVEL1.PHD` ..., the cutscenes, the `.PCX` pictures), the CD's audio
tracks 2 to 10 as Ogg Vorbis in `audio/1/002.ogg` ... `010.ogg`, and the FMVs in `FMV/`. None are in
this repository (`.gitignore` keeps them out). They are looked for under the settings' `data` folders:
`/net/data/assets/TR1_GOLD/`, then `/local/disks/sys/data/assets/TR1_GOLD/`. The game keeps its settings and
saved games in `/local/disks/sys/config/OpenLara/`.

ROMs, disk images and game data are never committed to this repository.

## Status and limits

- No emulator test of the game (sw3dr.lib's scalar path has one).
- Not on the Tang: the vertex stage's water effects and `anim_fade` are vector code only, and the
  heap it asks for is 64-192 MB.
- Its `.gitignore` keeps the game's data, what the game writes, build products and editor
  clutter out of git.

## Using it

```
OpenLara                     the game, from the data in the settings' folders
OpenLara LEVEL1.PHD          straight into a level (DATA/LEVEL1.PHD: the path under the data folder)
```

### Settings

`/local/disks/sys/config/OpenLara/app.cfg` over `app.base.cfg`: `data` (folders `DATA/` is looked for in),
`size` (the picture the game draws), `filter`, `mipmap`, the lighting and picture adjustments,
`threads`, `vector`. The game keeps its own settings and saved games beside them.

### The controls

For each of two players, OpenLara's 14 actions and 4 stick axes are the system's game controls
(Hira-V's docs/Gamepads.md, "OpenLara"), each bound to a key and/or a game controller's control, in
`/local/disks/sys/config/OpenLara/controls.cfg` over `controls.base.cfg`. Choosing **Controls** in the inventory
opens the Controls dialog beside the game's page (which keeps Retarget and Multi-aim).

| Action | Player 1's default key |
|---|---|
| Left, Right, Forward, Back | the arrows |
| Jump, Walk, Action | Left Alt, Left Shift, Left Ctrl |
| Draw weapons | Space |
| Look, Duck, Dash, Roll | C, Z, X, A |
| Inventory, Start | Esc, Enter |
| Move left-right, Move forward-back (the left stick) | none — a controller's, set in the dialog |
| Look left-right, Look up-down (the right stick) | none |

Player 2 has none until one is set. A binding names one physical key: Right Ctrl, Shift and Alt
are not the left ones unless bound.

### The app's own keys

| Key | |
|---|---|
| F12 | the Picture window (the filter's sliders) |
| Ctrl+F11 / Ctrl+F12 | the picture a whole size smaller / bigger |

## More

- [README.hira-v.md](README.hira-v.md): how it is built, the renderer, the sound, running it
- [docs/OpenLara_Porting.md](docs/OpenLara_Porting.md): what the port taught
- [openlara/README.md](openlara/README.md): upstream's own README
