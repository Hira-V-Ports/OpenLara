# OpenLara

`OpenLara.app`: Tomb Raider (1996) on XProger's OpenLara engine, software-rendered through
`sw3dr.lib`. How it was ported, its renderer and speed: [README.hira-v.md](README.hira-v.md).
Source: `openlara.cpp` (the frontend: window, keys, sound, the loop), `hirav/` (the game's unit
`game.cpp`, `plat.h`), `openlara/` (upstream, with `__HIRAV__` changes).

```
OpenLara                     the game, from the data in the settings' folders
OpenLara LEVEL1.PHD          straight into a level (DATA/LEVEL1.PHD: the path under the data folder)
```

## Settings

`/sd/config/OpenLara/app.cfg` over `app.base.cfg`: `data` (folders `DATA/` is looked for in),
`size` (the picture the game draws), `filter`, `mipmap`, the lighting and picture adjustments,
`threads`, `vector`. The game keeps its own settings and saved games beside them.

## The controls

For each of two players, OpenLara's 14 actions and 4 stick axes are the system's game controls
(docs/Gamepads.md, "OpenLara"), each bound to a key and/or a game controller's control, in
`/sd/config/OpenLara/controls.cfg` over `controls.base.cfg`. Choosing **Controls** in the inventory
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

## The app's own keys

| Key | |
|---|---|
| F12 | the Picture window (the filter's sliders) |
| Ctrl+F11 / Ctrl+F12 | the picture a whole size smaller / bigger |
