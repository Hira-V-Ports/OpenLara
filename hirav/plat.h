// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
#ifndef HIRAV_OL_PLAT_H
#define HIRAV_OL_PLAT_H
// plat.h -- the line between OpenLara and Hira-V (Hira-V; not part of OpenLara).
//
// The game (hirav/game.cpp, which is all of OpenLara: the engine is headers) is
// hosted C++, built against newlib's headers, and cannot include libu; the
// frontend (openlara.cpp) is freestanding, as every app is, and cannot include
// the game. Each calls the other only through these plain C functions.
//
//   ol_*    the game's, called by the frontend
//   plat_*  the frontend's, called by the game
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- the game's --------------------------------------------------------------
// Ready the game: the content folder (DATA/, audio/1/ under it), the folder its
// settings and saved games go in (both with a trailing slash), the picture's
// size, and a level to start in (NULL: the title).
int  ol_init(const char *content, const char *save, int w, int h, const char *level);
// One step of the game; 1 if there is a new picture to draw.
int  ol_update(void);
// The picture is now w x h (the window was made smaller than it, or larger again).
void ol_resize(int w, int h);
// The picture into `pixels` (RGBA8888, R in the low byte: the canvas's order),
// `pitch` pixels from one row to the next.
void ol_render(uint32_t *pixels, int pitch);   // straight into the window's buffer
// A key (OL_KEY_*), down or up.
void ol_key(int key, int down);
// Every key let go (the window lost the focus).
void ol_release_all(void);
// `frames` stereo frames of 16-bit sound at 44.1 kHz, the game's mixer's.
void ol_sound(int16_t *frames, int count);
// 1 once the game has asked to quit.
int  ol_quit(void);
void ol_deinit(void);

// The keys, as the game knows them (core.h's InputKey, which the frontend cannot see).
enum {
	OL_KEY_NONE, OL_KEY_LEFT, OL_KEY_RIGHT, OL_KEY_UP, OL_KEY_DOWN, OL_KEY_SPACE, OL_KEY_TAB,
	OL_KEY_ENTER, OL_KEY_ESCAPE, OL_KEY_SHIFT, OL_KEY_CTRL, OL_KEY_ALT,
	OL_KEY_0, OL_KEY_A = OL_KEY_0 + 10,
	OL_KEY_N0 = OL_KEY_A + 26,
	OL_KEY_F1 = OL_KEY_N0 + 15,
	OL_KEY_MINUS = OL_KEY_F1 + 12, OL_KEY_PLUS, OL_KEY_LSB, OL_KEY_RSB, OL_KEY_SLASH, OL_KEY_BSLASH,
	OL_KEY_COMMA, OL_KEY_DOT, OL_KEY_TILDA, OL_KEY_COLON, OL_KEY_APOS, OL_KEY_PREV, OL_KEY_NEXT,
	OL_KEY_HOME, OL_KEY_END, OL_KEY_DEL, OL_KEY_INS, OL_KEY_BACK
};

// ---- the frontend's ----------------------------------------------------------
// The game's controls (the system's: lib/libu/upadmap.hpp, docs/Gamepads.md "Game controls"):
// for each of two players, OpenLara's 14 actions (core.h's ControlKey, in its order) bound to a
// game controller's control and/or a key, and 4 axes (the analog sticks the game knows) bound to
// a controller's whole axes -- in /sd/config/OpenLara/controls.cfg (its defaults
// controls.base.cfg), edited in the system's dialog (Controls, in the inventory). The game's
// Input::update reads them once a tick (openlara/input.h, __HIRAV__).
enum {
	OL_CTL_BUTTONS = 14,                    // ControlKey's cMAX: cLeft ... cStart
	OL_CTL_MOVE_X = OL_CTL_BUTTONS, OL_CTL_MOVE_Y, OL_CTL_LOOK_X, OL_CTL_LOOK_Y,
	OL_CTL_COUNT
};
void     plat_controls_begin(void);                 // before reading: the controllers read
int      plat_control_down(int player, int f);      // a button function held (or pressed since)
int      plat_control_axis(int player, int f);      // an axis function: -32768 .. 32767, 0 for none
void     plat_controls_end(void);                   // after: a key pressed and let go is let go now
void     plat_controls_dialog(void);                // the system's dialog for them

uint32_t plat_ticks_ms(void);           // a monotonic clock
uint64_t plat_time_us(void);            // the same, in microseconds
int      plat_setting(const char *key, int dflt);   // an integer from the app's settings (on/off: 1/0)
const char *plat_setting_text(const char *key);    // a setting's text as it is, or null (kept until the next call)
void     plat_log(const char *line);    // one line to the console (no newline)
void    *plat_mutex_new(void);          // a recursive mutex
void     plat_mutex_free(void *m);
void     plat_mutex_lock(void *m);
void     plat_mutex_unlock(void *m);
// fn(ctx, part, worker) for every part in [0, parts), on the frontend's threads and
// this one at once, each part once; worker (0 .. plat_workers() - 1) says which
// thread runs it. Returns when all are done.
void     plat_parallel(void (*fn)(void *ctx, int part, int worker), void *ctx, int parts);
int      plat_workers(void);
// What this thread is doing, for the stall watch (openlara.cpp): nested, done in
// the order begun; `what` a string that outlives it, `detail` copied (a file's
// name) or NULL.
void     plat_doing(const char *what, const char *detail);
void     plat_done(void);

#ifdef __cplusplus
}
#endif

#endif
