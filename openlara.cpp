// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// openlara -- OpenLara.app ("OpenLara"): XProger's OpenLara, Tomb Raider (1996)
// on its own engine, in a window, software-rendered.
//
//   OpenLara                      the game, from the data in the settings' folders
//   OpenLara LEVEL                ...straight into a level (DATA/LEVEL1.PHD: the
//                                 path under the data folder)
//
// THE TEST OPTIONS (before the level):
//
//   --frames N        the report, "openlara: done", and out, after N pictures
//   --seconds N       ...or after N seconds
//   --res=WxH         the size the game draws (over the size setting; kept in
//                     state.cfg)
//   --size=WxH, --size=I:O, --size=auto
//                     the window's size to open at, instead of the last one --
//                     apps/common/picture.hpp (Ctrl+F11 / Ctrl+F12 step it)
//
// THE GAME is OpenLara (OpenLara/openlara/: upstream's engine, the parts a
// software-rendered build uses; OpenLara/README.hira-v.md), all of it one unit
// (hirav/game.cpp) over its own C library (hirav/compat.cpp). It and this
// file meet only in hirav/plat.h: this file runs the loop -- events in, a step
// of the game, a picture out -- and the sound.
//
// THE DATA is Core Design's, not free to give away: Tomb Raider's DATA folder
// (LEVEL1.PHD and the rest, from the CD) and, for the music, its CD audio as
// audio/1/002.ogg ... (the CD's tracks 2 to 10, Ogg Vorbis), in a `data`
// folder of the settings. The game writes its settings and saved games in its
// home: this app's config folder, as SYS_DIR names it (CONFIG + APP:
// /local/disks/sys/config/OpenLara/, or /net/config/OpenLara/ with no system volume).
//
// THE CONTROLS are the system's (lib/libu/upadmap.hpp; docs/Gamepads.md "Game controls"): for each
// of two players, the game's 14 actions -- each bound to a game controller's control and/or a key --
// and four axes (the analog sticks it knows: move, look), in controls.cfg in its home (until
// the dialog makes it, controls.base.cfg: OpenLara's default keys). Choosing Controls in the
// inventory opens the system's dialog beside its page (whose key rows are gone; its Retarget and
// Multi-aim stay). The game reads them once a tick (hirav/plat.h, plat_controls_*).
//
// THE SETTINGS, /local/disks/sys/config/OpenLara/app.cfg over app.base.cfg (ucfg):
//
//   data = /net/data/assets/TR1_GOLD/   where DATA/ is; one line a folder, in order;
//                                 unset: assets/TR1_GOLD/ in each data folder (SYS_DIR)
//   size = 960x540                the picture the game draws, at first (--res and the
//                                 last one, state.cfg's res, win over it)
//   filter = on                   textures filtered (bilinear), as the GL path's
//   threads = 3, vector = on      the drawing's threads (1..3) and its vector unit,
//   bench = off                   and the span benchmark at start: for measuring
//
// THE PICTURE is a canvas view's own RGBA8888, the size the game draws, drawn straight into a free
// one of its four buffers (sw3dr.lib writes each band there once, from cache); the window
// manager draws it at the window's size (apps/common/picture.hpp: any drag, the window shrunk
// round the picture on release; Ctrl+F11 / Ctrl+F12 the next whole size: RENDER's magnify --
// a big window for little drawing -- or minify, smoothed).
//
// THE DRAWING is sw3dr.lib's (docs/sw3dr.md), in bands of rows: this
// thread and two more take bands until none is left (plat_parallel), so a frame
// is drawn on three harts at once.
//
// THE SOUND: the game mixes at 44.1 kHz; an audio thread asks it for what
// keeps the ring a few display frames ahead and stretches that to the
// machine's 48 kHz (linear, a phase carried from one block to the next).
#include "libu.hpp"
#include "audiostream.hpp"
#include "ucfg.hpp"
#include "picture.hpp"
#include "pacer.hpp"
#include "umutex.hpp"
#include "ui/fit.hpp"
#include "ui/state.hpp"                 // the Picture window's place, kept in state.cfg
#include "plat.h"
#include "ui/ui.hpp"                    // the Picture window (F12): ui.lib, linked at load
#include "upadmap.hpp"                  // the game controls (lib/libu)
#if defined(OL_PIN_FIRST)
#include "rvvsel.hpp"                   // the K3: the process pinned to one VLEN first (umain)
#endif
#if defined(__riscv_vector)
#include <riscv_vector.h>
#include "thvcompat.hpp"                 // what XTheadVector (the C920) lacks, as 1.0 names it
#endif
#include <stdio.h>

using namespace u;

HIRAV_THREADS(4, 65536);                   // the audio thread (kAudioStack), the drawing's two (kWorkerStack), the stall watch's
HIRAV_STACK(1048576);
// The game's level (geometry, the 8-bit texture tiles, the sounds), its
// models and animations, the picture, the music's decoder.
HIRAV_HEAP(100663296);

namespace {

using i16 = int16_t;

constexpr u32 kBuffers = pacer::Frames::kBuffers;
constexpr u32 kRing = 4096;               // frames (left/right pairs): 5 display frames
constexpr u32 kAhead = 3;                 // display frames of sound kept in the ring
constexpr u32 kPath = 256;
constexpr u32 kGameRate = 44100, kRate = 48000;

void say(const char *s) { Line().s("openlara: ").s(s).out(); }
void close_all();

// ---------------------------------------------------------------------------
//  The window
// ---------------------------------------------------------------------------
i32  g_win = -1;
u8*  g_canvas = nullptr;
u32  g_stride = 0;                        // bytes
u32  g_cw = 0, g_ch = 0;
usys::uaddr_t g_canvas_id = 0;            // the canvas view's texture: what a present names
picture::Window g_pic;                    // the window: the picture's view and its size
pacer::Frames g_frames;                   // its buffers and the pace (apps/common/pacer.hpp)
const Args *g_args = nullptr;
u32  g_gw = 960, g_gh = 540;              // the game's picture
u32  g_ox = 0, g_oy = 0;                  // where it is in the client
ucfg::Cfg g_config;
ucfg::State *g_state = nullptr;

// Measured: a picture's game step, its drawing, the waits for the display.
u32 g_presents = 0;
u64 g_update_us = 0, g_render_us = 0, g_wait_us = 0;
u32 g_span_pictures = 0;
u64 g_span_update_us = 0, g_span_render_us = 0, g_span_wait_us = 0;
u32 g_span_render_max = 0;
Clock g_span_start{};
bool g_span_started = false;

u32 g_stop_after = 0, g_stop_seconds = 0;
Clock g_started{};

u32 seconds_since(const Clock &t)
{
    const Clock now = clock();
    return t.per_us ? u32((now.ticks - t.ticks) / t.per_us / 1000000u) : 0u;
}

void layout()
{
    g_ox = g_oy = 0;                              // the canvas is the game's picture's size
    for (u32 b = 0; b < kBuffers; ++b) memset(g_canvas + b * g_stride * g_ch, 0, g_stride * g_ch);
}

// ---------------------------------------------------------------------------
//  Keys: by position (the USB usage) to the game's
// ---------------------------------------------------------------------------
bool g_down[256] = {};
// A key let go before the game has stepped once since it went down -- a tap shorter
// than a frame, or two events in one batch -- is let go after that step instead:
// the game reads keys as edges once a step, and would never see it pressed.
u32 g_fresh_down[256] = {};               // the step a key went down in (g_steps), +1
u32 g_steps = 0;                          // ol_update calls that stepped the game
int g_pending_up[32]; u32 g_pending = 0;

int game_key(u32 code)
{
    using namespace usys;
    if (code >= HID_KEY_A && code <= HID_KEY_Z) return OL_KEY_A + int(code - HID_KEY_A);
    if (code >= HID_KEY_1 && code <= HID_KEY_9) return OL_KEY_0 + 1 + int(code - HID_KEY_1);
    if (code == HID_KEY_0) return OL_KEY_0;
    if (code >= HID_KEY_F1 && code <= HID_KEY_F12) return OL_KEY_F1 + int(code - HID_KEY_F1);
    if (code >= HID_KEY_KP_1 && code <= HID_KEY_KP_9) return OL_KEY_N0 + 1 + int(code - HID_KEY_KP_1);
    switch (code)
    {
    case HID_KEY_LEFT: return OL_KEY_LEFT;   case HID_KEY_RIGHT: return OL_KEY_RIGHT;
    case HID_KEY_UP: return OL_KEY_UP;       case HID_KEY_DOWN: return OL_KEY_DOWN;
    case HID_KEY_SPACE: return OL_KEY_SPACE; case HID_KEY_TAB: return OL_KEY_TAB;
    case HID_KEY_ENTER: case HID_KEY_KP_ENTER: return OL_KEY_ENTER;
    case HID_KEY_ESCAPE: return OL_KEY_ESCAPE;
    case HID_KEY_LSHIFT: case HID_KEY_RSHIFT: return OL_KEY_SHIFT;
    case HID_KEY_LCTRL: case HID_KEY_RCTRL: return OL_KEY_CTRL;
    case HID_KEY_LALT: case HID_KEY_RALT: return OL_KEY_ALT;
    case HID_KEY_KP_0: return OL_KEY_N0;
    case HID_KEY_MINUS: return OL_KEY_MINUS;  case HID_KEY_EQUALS: return OL_KEY_PLUS;
    case HID_KEY_LBRACKET: return OL_KEY_LSB; case HID_KEY_RBRACKET: return OL_KEY_RSB;
    case HID_KEY_SLASH: return OL_KEY_SLASH;  case HID_KEY_BACKSLASH: return OL_KEY_BSLASH;
    case HID_KEY_COMMA: return OL_KEY_COMMA;  case HID_KEY_PERIOD: return OL_KEY_DOT;
    case HID_KEY_GRAVE: return OL_KEY_TILDA;  case HID_KEY_SEMICOLON: return OL_KEY_COLON;
    case HID_KEY_APOSTROPHE: return OL_KEY_APOS;
    case HID_KEY_PAGEUP: return OL_KEY_PREV;  case HID_KEY_PAGEDOWN: return OL_KEY_NEXT;
    case HID_KEY_HOME: return OL_KEY_HOME;    case HID_KEY_END: return OL_KEY_END;
    case HID_KEY_DELETE: return OL_KEY_DEL;   case HID_KEY_INSERT: return OL_KEY_INS;
    case HID_KEY_BACKSPACE: return OL_KEY_BACK;
    }
    return OL_KEY_NONE;
}

// ---------------------------------------------------------------------------
//  THE PICTURE WINDOW (F12): sliders for the game window's FILTER -- the window
//  manager's, done by the GPU as it draws the window (usys::WmFilter: a curve, then
//  a colour matrix); the game draws exactly as before. KEPT: app.cfg's picture.* are
//  the starting values and what Reset goes back to; state.cfg's the sliders as they
//  were last (and picture.x, .y, .open: the window, open again as the game starts)
// ---------------------------------------------------------------------------
void game_event(const usys::WmEvent &e);
void picture_save(bool place = true);
struct Setting { const char *name, *key; i32 lo, hi, def, val; };
Setting g_set[] = {
    { "Gamma",      "picture.gamma",         0, 100,   0,   0 },     // the curve's strength, %
    { "Contrast",   "picture.contrast",      0, 200, 100, 100 },     // %, about mid-grey
    { "Brightness", "picture.brightness", -100, 100,   0,   0 },     // +-64 levels
    { "Warmth",     "picture.warmth",     -100, 100,   0,   0 },     // red up and blue down (or the other way), +-15%
    { "Saturation", "picture.saturation",    0, 200, 100, 100 },     // %, by Rec. 601 luma
};
constexpr i32 kSettings = 5;

i32 rnd(float f) { return f < 0.0f ? -i32(-f + 0.5f) : i32(f + 0.5f); }
i32 clampi(i32 v, i32 lo, i32 hi) { return v < lo ? lo : v > hi ? hi : v; }

// The sliders as a filter: the curve's k; the matrix M = tint x (contrast x saturation), the bias
// the contrast's pivot and the brightness (scanline: Q2.10, quarter levels)
void apply_filter()
{
    const float ct = float(g_set[1].val) / 100.0f, br = float(g_set[2].val) * 0.64f;
    const float wm = float(g_set[3].val) / 100.0f, sat = float(g_set[4].val) / 100.0f;
    const float tint[3] = { 1.0f + 0.15f * wm, 1.0f, 1.0f - 0.15f * wm };
    const float luma[3] = { 0.299f, 0.587f, 0.114f };
    usys::WmFilter f{};
    bool none = g_set[0].val == 0;
    for (int i = 0; i < 3; ++i) {
        f.bias[i] = i16(clampi(rnd(4.0f * tint[i] * ((1.0f - ct) * 128.0f + br)), -2048, 2045));
        none = none && f.bias[i] == 0;
        for (int j = 0; j < 3; ++j) {
            const float ms = (i == j ? sat : 0.0f) + (1.0f - sat) * luma[j];
            f.m[i][j] = i16(clampi(rnd(1024.0f * tint[i] * ct * ms), -2048, 2047));
            none = none && f.m[i][j] == (i == j ? 1024 : 0);
        }
    }
    f.gamma = u16(g_set[0].val * 1024 / 100);
    wm_filter(g_win, none ? nullptr : &f);
}

// The sliders: ui::Slider (drag, click, keys, the wheel); its value shown in the label beside it
void show_value(ui::Label *value, i32 v)
{
    char t[16];
    snprintf(t, sizeof t, "%d", int(v));
    value->set_text(ustr(t));
}

struct Picture final : ui::Window::EventHook, ui::Button::Listener, ui::Slider::Listener {
    ui::Window win;
    ui::Panel *root = nullptr;
    ui::Slider *bars[kSettings] = {};
    ui::Label *vals[kSettings] = {};
    void window_event(const usys::WmEvent &e) override { game_event(e); }     // the game window's
    void pressed(ui::Button *) override                                      // Reset
    {
        for (i32 i = 0; i < kSettings; ++i) { g_set[i].val = g_set[i].def; bars[i]->set_value(g_set[i].val); show_value(vals[i], g_set[i].val); }
        apply_filter();
        picture_save();
    }
    void slid(ui::Slider *s, i32 v, bool done) override                     // dragged: applied; let go: kept
    {
        for (i32 i = 0; i < kSettings; ++i) {
            if (bars[i] != s) continue;
            if (v != g_set[i].val) { g_set[i].val = v; show_value(vals[i], v); apply_filter(); }
        }
        if (done) picture_save();
    }
    bool open()
    {
        constexpr i32 W = 330, kRow = 26;
        const i32 H = kSettings * kRow + 46;
        const ui::Rect at = ui::restore_place(*g_state, "picture", ui::Rect{-1, -1, W, H});   // state.cfg, else placed for it
        if (!win.open("Picture", at.x, at.y, W, H, ui::Theme::kPane)) return false;
        root = new ui::Panel();
        root->set_frame(ui::Rect{0, 0, W, H});
        for (i32 i = 0; i < kSettings; ++i) {
            const i32 y = 8 + i * kRow;
            ui::Label *name = new ui::Label();
            name->set_text(ustr(g_set[i].name));
            name->set_frame(ui::Rect{10, y, 90, 20});
            ui::Label *val = new ui::Label();
            val->set_right(true);
            val->set_frame(ui::Rect{W - 52, y, 42, 20});
            vals[i] = val;
            bars[i] = new ui::Slider(this, g_set[i].lo, g_set[i].hi);
            bars[i]->set_value(g_set[i].val);
            show_value(val, g_set[i].val);
            bars[i]->set_frame(ui::Rect{104, y + 1, W - 166, 18});
            root->add(name);  root->add(bars[i]);  root->add(val);
        }
        ui::Button *reset = new ui::Button(this, "Reset");
        reset->set_frame(ui::Rect{W - 90, H - 34, 80, 26});
        root->add(reset);
        win.set_root(root);
        win.set_event_hook(this);
        return true;
    }
};
Picture *g_picture = nullptr;

// The sliders and the window's place into state.cfg (picture.open: whether it is open)
void picture_save(bool place)
{
    if (!g_state) return;
    for (i32 i = 0; i < kSettings; ++i) g_state->set(g_set[i].key, g_set[i].val);
    g_state->set("picture.open", g_picture ? 1 : 0);
    if (g_picture && place) ui::save_place(*g_state, "picture", g_picture->win);
    g_state->save();
}

// A slider's value from a file: an integer, kept to its range; false if the file has none
template <class F> bool picture_value(const F &file, const Setting &st, i32 &v)
{
    char t[16] = {};
    if (!file.get(st.key, t, sizeof t)) return false;
    const char *c = t;
    const bool neg = *c == '-';
    if (neg || *c == '+') ++c;
    if (*c < '0' || *c > '9') return false;
    i32 n = 0;
    for (; *c >= '0' && *c <= '9'; ++c) n = n * 10 + (*c - '0');
    v = clampi(neg ? -n : n, st.lo, st.hi);
    return true;
}

// As the game starts: the defaults from app.cfg, the sliders as they were from state.cfg (else
// the defaults), the filter set, and the window open if it was
void picture_toggle();
void picture_load()
{
    for (i32 i = 0; i < kSettings; ++i) {
        Setting &st = g_set[i];
        picture_value(g_config, st, st.def);
        st.val = st.def;
        if (g_state) picture_value(*g_state, st, st.val);
    }
    apply_filter();
    i32 open = 0;
    if (g_state && g_state->get("picture.open", open) && open) picture_toggle();
}

void picture_toggle()
{
    if (g_picture) {
        Picture *p = g_picture;
        g_picture = nullptr;
        if (g_state) ui::save_place(*g_state, "picture", p->win);
        picture_save();                        // closed: where it was, and that it is not open
        u::wm_destroy(p->win.id());
        g_picture = nullptr;                   // (its widgets go with the process: a few hundred bytes)
        return;
    }
    g_picture = new Picture();
    if (!g_picture->open()) { delete g_picture; g_picture = nullptr; return; }
    picture_save(false);                       // open: so it opens again next time (where: not placed yet)
}

// The game controls (plat_controls_*): their names, in plat.h's order -- ControlKey's, then the axes.
const char *const kControls[OL_CTL_COUNT] = {
    "Left", "Right", "Forward", "Back", "Jump", "Walk", "Action", "Draw weapons",
    "Look", "Duck", "Dash", "Roll", "Inventory", "Start",
    "Move left-right:axis", "Move forward-back:axis", "Look left-right:axis", "Look up-down:axis",
};
const char *const kPlayers[] = {"Player 1", "Player 2"};
upadmap::Input *g_controls = nullptr;

void key(const usys::WmEvent &e)
{
    if (g_pic.key(e)) return;                     // Ctrl+F11 / Ctrl+F12: the next whole size (picture.hpp)
    if (g_controls) g_controls->key(e);           // (it passes over repeats itself)
    const bool down = e.y & usys::KEY_PRESSED;
    if (e.y & usys::KEY_REPEAT) return;          // the game sees a key held, not its repeats
    const u32 code = usys::key_usage(e.a);
    if (code == usys::HID_KEY_F12) { if (down) picture_toggle(); return; }    // the Picture window
    if (code < 256) g_down[code] = down;
    const int k = game_key(code);
    if (k == OL_KEY_NONE) return;
    if (down)
    {
        if (code < 256) g_fresh_down[code] = g_steps + 1;
        ol_key(k, 1);
    }
    else if (code < 256 && g_fresh_down[code] == g_steps + 1 && g_pending < 32)
        g_pending_up[g_pending++] = k;    // not seen down yet: up after the next step
    else
        ol_key(k, 0);
}

void release_all()
{
    if (g_controls) g_controls->all_up();
    for (bool &d : g_down) d = false;
    ol_release_all();
}

bool g_game_up = false;
bool make_canvas();

// A drag's size (picture.hpp: the client area over the scale, the window kept at its scale),
// between pictures: the game draws at it from now (160 x 120 to 1280 x 960), shown at the same
// scale.
void apply_wanted()
{
    u32 w, h;
    if (!g_pic.wanted(w, h)) return;
    w = w < 160u ? 160u : w > 1280u ? 1280u : w;
    h = h < 120u ? 120u : h > 960u ? 960u : h;
    if (w == g_gw && h == g_gh) return;
    const u32 ow = g_gw, oh = g_gh;
    g_gw = w; g_gh = h;
    if (!make_canvas()) { g_gw = ow; g_gh = oh; return; }
    layout();
    if (g_game_up) ol_resize(int(w), int(h));
    g_pic.rescale(w, h);
    Line().s("openlara: the picture now ").d(w).s(" x ").d(h).out();
}

// One of the game window's events
void game_event(const usys::WmEvent &e)
{
    switch (e.type)
    {
    case usys::WM_EV_KEY: key(e); break;
    case usys::WM_EV_SHOWN: g_frames.on_shown(u32(e.x)); break;
    case usys::WM_EV_FRAME: g_frames.on_frame(u32(e.x), e.b); break;
    case usys::WM_EV_RESIZED: g_pic.resized(e); break;
    case usys::WM_EV_CLOSE:
        close_all();
        u::exit(0);
    case usys::WM_EV_FOCUS: if (!e.a) release_all(); break;
    case usys::WM_EV_LOST: release_all(); break;
    }
}

// The events waiting (block: at least one). With the Picture window open, its loop takes
// them, and hands the game window's back (Picture::window_event).
void events(bool block)
{
    if (g_picture) {
        if (!g_picture->win.pump(block)) picture_toggle();     // its close box: gone
        return;
    }
    usys::WmEvent ev[16];
    for (u32 flags = block ? usys::WM_WAIT_BLOCK : 0u;; flags = 0)
    {
        const i32 n = g_pic.wait(ev, 16, flags);   // (less the toolkit's: picture.hpp)
        if (n <= 0) return;
        for (i32 i = 0; i < n; ++i) game_event(ev[i]);
        if (n < 16) return;
    }
}

// A canvas view g_gw x g_gh for the game's picture (the window's view 0, a new texture replacing
// any before it).
bool make_canvas()
{
    usys::WmCanvas cq{};
    cq.w = g_gw; cq.h = g_gh; cq.buffers = kBuffers;                // RGBA8888
    if (!g_pic.canvas(cq, "openlara")) return false;
    g_canvas = reinterpret_cast<u8 *>(uintptr_t(cq.canvas));
    g_canvas_id = cq.canvas;
    g_stride = cq.stride;
    g_cw = g_gw;
    g_ch = g_gh;
    g_frames.reset();
    return true;
}

bool open_window()
{
    usys::WmCreate req{};
    req.bg = 0xFF000000u;                                           // the filler round the picture while it is resized
    req.flags = usys::WM_FRAME_EVENTS;                              // the pace's (pacer.hpp)
    g_pic.game = true;                                              // a drag asks for another size to draw
    if (!g_pic.open(req, g_gw, g_gh, *g_state, *g_args, "openlara")) return false;
    g_win = g_pic.win;
    if (!make_canvas()) return false;
    g_pic.title("OpenLara");                    // shaped in the theme's UI font (ui.lib)
    layout();
    wm_present(g_win);                                              // the window shown
    return true;
}

// A buffer of the window's free to draw into (there always is one: pacer.hpp), or
// kBuffers if the window has gone. The game draws straight into it (ol_render):
// there is no copy.
u32 acquire()
{
    events(false);
    if (g_win < 0) return kBuffers;
    return g_frames.free_buffer();
}

// Where the game's picture goes in buffer b, and its rows' distance in pixels
u32 *picture_in(u32 b) { return reinterpret_cast<u32 *>(g_canvas + b * g_stride * g_ch + g_oy * g_stride + g_ox * 4); }

// Buffer b presented, then the pace (pacer.hpp): the next picture begun as late as it can be
// and be ready for its take
void present(u32 b)
{
    events(false);                                                  // the latest take (WM_EV_FRAME) before the pace's sum
    g_frames.present(g_win, b, g_canvas_id);
    ++g_presents;
    const u64 waited = g_frames.wait_us;
    g_frames.pace();
    g_wait_us += g_frames.wait_us - waited;
    g_span_wait_us += g_frames.wait_us - waited;
}

void close_all()
{
    if (g_win >= 0)
    {
        if (g_state)
        {
            char r[24];                        // the size the game drew, for next time
            u32 n = 0;
            auto num = [&](u32 v) { char t[10]; u32 k = 0; do t[k++] = char('0' + v % 10u); while (v /= 10u); while (k) r[n++] = t[--k]; };
            num(g_gw); r[n++] = 'x'; num(g_gh); r[n] = 0;
            g_state->set("res", r);
            g_pic.save(*g_state);              // where it was and how big
            picture_save();                    // the sliders, and the Picture window's place (it stays open next time)
        }
        wm_destroy(g_win);
        g_win = -1;
    }
    if (g_presents)
        Line().s("openlara: ").d(g_presents).s(" pictures: the game ").d(u32(g_update_us / g_presents))
              .s(" us each, the drawing ").d(u32(g_render_us / g_presents)).s(" us, ")
              .d(g_frames.waits).s(" waits for the display, ").d(g_frames.replaced).s(" replaced unseen, ")
              .d(g_frames.late_count).s(" late").out();
}

// ---------------------------------------------------------------------------
//  THE STALL WATCH: what every thread was doing when the pictures stopped
// ---------------------------------------------------------------------------
// Each thread says what it is doing (plat_doing / plat_done: the game's step, the
// drawing's passes, a file opened or read, a lock waited for), told apart by its
// stack. A thread of its own watches the time since the last picture shown: past
// kStallUs (three display frames, two of them dropped) it notes what every thread
// is doing, and again every kStallUs while it lasts; when the next picture is
// shown, the main loop says how long the gap was, what that picture took, and
// what was seen.
constexpr u32 kSlots = 5, kDepth = 6, kStallUs = 50000;
const char *const kSlotName[kSlots] = { "game", "drawing 1", "drawing 2", "sound", "watch" };
struct Doing {
    uintptr_t top = 0;                    // its stack: (top - size, top]
    u32 size = 0;
    volatile u32 depth = 0;
    const char *what[kDepth];
    char detail[kDepth][40];
    u64 since[kDepth];                    // clock ticks
};
Doing g_doing[kSlots];
volatile u64 g_last_picture = 0;          // clock ticks: the last picture shown
volatile bool g_watch_quit = false;
usys::Mutex g_seen_lock;
char g_seen[2400];                        // what the watch saw, this gap
u32 g_seen_len = 0, g_seen_last = 0;     // its length; where its last note starts

void doing_is(u32 slot, u32 size)
{
    g_doing[slot].top = uintptr_t(__builtin_frame_address(0)) + 512;
    g_doing[slot].size = size;
}

Doing *doing_mine()
{
    const uintptr_t sp = uintptr_t(__builtin_frame_address(0));
    for (Doing &d : g_doing)
        if (d.top && sp <= d.top && sp > d.top - d.size) return &d;
    return nullptr;
}

extern "C" void plat_doing(const char *what, const char *detail)
{
    Doing *d = doing_mine();
    if (!d) return;
    const u32 n = d->depth;
    if (n < kDepth)
    {
        d->what[n] = what;
        d->detail[n][0] = 0;
        if (detail)
        {
            const u32 l = u::strlen(detail);
            const char *s = l < sizeof d->detail[n] ? detail : detail + l - (sizeof d->detail[n] - 1);
            u32 i = 0;
            for (; s[i] && i + 1 < sizeof d->detail[n]; ++i) d->detail[n][i] = s[i];
            d->detail[n][i] = 0;
        }
        d->since[n] = clock().ticks;
    }
    __atomic_store_n(&d->depth, n + 1, __ATOMIC_RELEASE);
}

extern "C" void plat_done(void)
{
    Doing *d = doing_mine();
    if (d && d->depth) __atomic_store_n(&d->depth, d->depth - 1, __ATOMIC_RELEASE);
}

// what every thread is doing, at `at` ms into the gap, onto g_seen
void note_doing(u32 at_ms, const Clock &now)
{
    char line[400];
    u32 n = 0;
    auto put = [&](const char *s) { while (*s && n + 1 < sizeof line) line[n++] = *s++; };
    auto num = [&](u32 v) { char t[12]; u32 k = 0; do { t[k++] = char('0' + v % 10); v /= 10; } while (v); while (k) { if (n + 1 < sizeof line) line[n++] = t[--k]; } };
    put("  at "); num(at_ms); put(" ms:");
    for (u32 s = 0; s < 4; ++s)
    {
        const Doing &d = g_doing[s];
        if (!d.top) continue;
        const u32 depth = d.depth < kDepth ? d.depth : kDepth;
        put("\n    ["); put(kSlotName[s]); put(": ");
        if (!depth) put("-");
        for (u32 i = 0; i < depth; ++i)
        {
            if (i) put(" > ");
            put(d.what[i]);
            if (d.detail[i][0]) { put(" "); put(d.detail[i]); }
        }
        if (depth && now.per_us) { put(", "); num(u32((now.ticks - d.since[depth - 1]) / now.per_us / 1000)); put(" ms"); }
        put("]");
    }
    line[n] = 0;
    g_seen_lock.lock();
    if (g_seen_len + n + 2 >= sizeof g_seen) g_seen_len = 0;       // the newest kept
    g_seen_last = g_seen_len;
    for (u32 i = 0; i < n && g_seen_len + 2 < sizeof g_seen; ++i) g_seen[g_seen_len++] = line[i];
    if (g_seen_len + 1 < sizeof g_seen) g_seen[g_seen_len++] = '\n';
    g_seen[g_seen_len] = 0;
    g_seen_lock.unlock();
}

void watch_thread(u32)
{
    doing_is(4, 65536);
    u64 gap_of = 0;                       // the picture the gap is after
    u32 next_us = kStallUs;               // the next look, into the gap
    while (!g_watch_quit)
    {
        sleep_ms(5);
        const u64 last = g_last_picture;
        const Clock now = clock();
        if (!last || !now.per_us) continue;
        if (last != gap_of) { gap_of = last; next_us = kStallUs; }
        const u64 gap = (now.ticks - last) / now.per_us;
        if (gap < next_us) continue;
        next_us = u32(gap) + kStallUs;
        note_doing(u32(gap / 1000), now);
        // a hang: said now, not when (if ever) the next picture comes; after 1 s,
        // and every 5 s after that
        if (gap >= 1000000 && (gap - 1000000) % 5000000 < kStallUs)
        {
            Line().s("openlara: no picture for ").d(u32(gap / 1000)).s(" ms; what every thread is doing:").out();
            g_seen_lock.lock();
            const u32 from = g_seen_last;          // the note just made
            char text[800];
            u32 n = 0;
            for (u32 i = from; i < g_seen_len && n + 1 < sizeof text; ++i) text[n++] = g_seen[i];
            text[n] = 0;
            g_seen_lock.unlock();
            for (char *t = text; *t;)
            {
                char *e = t;
                while (*e && *e != '\n') ++e;
                const char c = *e;
                *e = 0;
                if (*t) Line().s(t).out();
                if (!c) break;
                t = e + 1;
            }
        }
    }
}

// ---------------------------------------------------------------------------
//  The sound: the game's 44.1 kHz, stretched to 48 kHz, into the ring
// ---------------------------------------------------------------------------
constinit u::audio::Stream g_snd;         // stereo, 16-bit: a planar stream (u::audio::Stream, docs/Audio-Graph.md §9)
u32 g_per = 800;                          // frames a display frame
constexpr u32 kAudioStack = 65536;
constexpr u32 kChunk = 512;               // the game's frames a block, at most
volatile bool g_audio_quit = false, g_audio_done = false;
bool g_audio_thread = false;
// The resampler: the game's frames still to be used (the last one held, the
// next beyond it), and where between them the next output falls (16.16).
alignas(4) i16 g_src[2 * (kChunk + 2)];   // (a frame, left and right, read as one word)
u32 g_src_n = 0;                          // frames in g_src
u32 g_phase = 0;                          // 16.16 position in g_src
constexpr u32 kStep = u32((u64(kGameRate) << 16) / kRate);   // 44100/48000 in 16.16

u64 g_mix_us = 0, g_fill_us = 0;          // the game's mixer's time, and the whole fill's (the 5 s report)

// m frames out at g_phase on, into the left and right planes: each between the game's two frames around it,
// a + (b - a) x f a channel (f to 15 bits: the product fits 32), 32 at a time --
// the two frames gathered as words, the channels their halves
void stretch(i16 *outl, i16 *outr, u32 m)
{
    const u32 *src = reinterpret_cast<const u32 *>(g_src);
#if !defined(__riscv_vector)                // (the K3's build: OpenLara's own code without the vector unit)
    for (u32 i = 0; i < m; ++i)
    {
        const u32 ph = g_phase + i * kStep, at = ph >> 16;
        const i32 f = i32((ph & 0xFFFF) >> 1);
        const u32 a = src[at], b = src[at + 1];
        auto mix = [&](i32 x, i32 y) { return x + (((y - x) * f) >> 15); };
        const i32 l = mix(i32(i16(a)), i32(i16(b))), r = mix(i32(a) >> 16, i32(b) >> 16);
        outl[i] = i16(l);
        outr[i] = i16(r);
    }
#else
    for (u32 i = 0; i < m;)
    {
        const size_t vl = __riscv_vsetvl_e32m2(m - i);
        const vuint32m2_t ph = __riscv_vmacc_vx_u32m2(__riscv_vmv_v_x_u32m2(g_phase + i * kStep, vl), kStep, __riscv_vid_v_u32m2(vl), vl);
        const vuint32m2_t at = __riscv_vsll_vx_u32m2(__riscv_vsrl_vx_u32m2(ph, 16, vl), 2, vl);
        const vint32m2_t f = __riscv_vreinterpret_v_u32m2_i32m2(__riscv_vsrl_vx_u32m2(__riscv_vand_vx_u32m2(ph, 0xFFFF, vl), 1, vl));
        const vint32m2_t a = __riscv_vreinterpret_v_u32m2_i32m2(__riscv_vluxei32_v_u32m2(src, at, vl));
        const vint32m2_t b = __riscv_vreinterpret_v_u32m2_i32m2(__riscv_vluxei32_v_u32m2(src, __riscv_vadd_vx_u32m2(at, 4, vl), vl));
        auto mix = [&](vint32m2_t x, vint32m2_t y) {
            return __riscv_vadd_vv_i32m2(x, __riscv_vsra_vx_i32m2(__riscv_vmul_vv_i32m2(__riscv_vsub_vv_i32m2(y, x, vl), f, vl), 15, vl), vl);
        };
        const vint32m2_t l = mix(__riscv_vsra_vx_i32m2(__riscv_vsll_vx_i32m2(a, 16, vl), 16, vl), __riscv_vsra_vx_i32m2(__riscv_vsll_vx_i32m2(b, 16, vl), 16, vl));
        const vint32m2_t r = mix(__riscv_vsra_vx_i32m2(a, 16, vl), __riscv_vsra_vx_i32m2(b, 16, vl));
        __riscv_vse16_v_i16m1(outl + i, __riscv_vncvt_x_x_w_i16m1(l, vl), vl);   // each channel to its plane, narrowed
        __riscv_vse16_v_i16m1(outr + i, __riscv_vncvt_x_x_w_i16m1(r, vl), vl);
        i += u32(vl);
    }
#endif
}

void audio_fill()
{
    const Clock f0 = clock();
    usys::AudioRing &h = g_snd.header();
    audio_space(&h, kRing);
    const u32 queued = h.write - __atomic_load_n(&h.read, __ATOMIC_ACQUIRE);
    const u32 want = kAhead * g_per;
    if (queued >= want) return;
    u32 n = want - queued;
    const u32 room = audio_space(&h, kRing);
    if (n > room) n = room;
    u32 w = h.write;
    while (n)
    {
        // enough of the game's frames for the next output and the one after it
        if ((g_phase >> 16) + 1 >= g_src_n)
        {
            // keep what is still ahead of the position, then the game's next block
            const u32 keep_from = g_phase >> 16;
            const u32 kept = g_src_n > keep_from ? g_src_n - keep_from : 0;
            for (u32 i = 0; i < 2 * kept; ++i) g_src[i] = g_src[2 * keep_from + i];
            g_phase -= keep_from << 16;
            const Clock m0 = clock();
            ol_sound(g_src + 2 * kept, int(kChunk));
            g_mix_us += us_between(m0, clock());
            g_src_n = kept + kChunk;
        }
        // as many as need no more of the game's frames (each one's next is held),
        // and no further than the ring's end
        const u32 ahead = u32((((u64(g_src_n - 1)) << 16) - 1 - g_phase) / kStep) + 1;
        u32 m = n < ahead ? n : ahead;
        if (m > kRing - w % kRing) m = kRing - w % kRing;
        stretch(g_snd.s16(0) + w % kRing, g_snd.s16(1) + w % kRing, m);
        g_phase += m * kStep;
        w += m;
        n -= m;
    }
    __atomic_store_n(&h.write, w, __ATOMIC_RELEASE);
    g_fill_us += us_between(f0, clock());
}

void audio_thread(u32)
{
    doing_is(3, kAudioStack);
    while (!g_audio_quit)
    {
        plat_doing("mixing", nullptr);
        audio_fill();
        plat_done();
        sleep_ms(4);
    }
    g_audio_done = true;
}

bool sound_open()
{
    u::audio::Stream::Config sc;                 // the planes start silent (open zeroes them)
    sc.channels = 2; sc.sample = u::audio::Sample::S16; sc.samples = kRing;
    const i32 e = g_snd.open(sc);
    if (e < 0) { Line().s("openlara: no sound: ").d(e).out(); return false; }
    g_per = g_snd.per_frame() ? g_snd.per_frame() : 800;
    g_audio_thread = thread_spawn(audio_thread, 0, kAudioStack) >= 0;
    if (!g_audio_thread) say("no audio thread: no sound");
    return true;
}

void sound_close()
{
    if (g_audio_thread)
    {
        g_audio_quit = true;
        for (u32 i = 0; i < 500 && !g_audio_done; ++i) sleep_ms(1);
        g_audio_thread = false;
    }
    g_snd.close();
}

// ---------------------------------------------------------------------------
//  Files: the data folder
// ---------------------------------------------------------------------------
bool exists(const char *path) { usys::Stat st{}; return stat(ustr(path), &st) == 0; }

void cat(char *d, u32 cap, const char *a, const char *b = "", const char *c = "")
{
    u32 n = 0;
    for (const char *s : {a, b, c}) while (*s && n + 1 < cap) d[n++] = *s++;
    d[n] = 0;
}

// The first `data` folder with DATA/TITLE.PHD in it (a trailing slash added).
bool find_data(char *dir)
{
    bool found = false;
    auto look = [&](const char *d) {
        if (found) return;
        const u32 n = u::strlen(d);
        char path[kPath];
        cat(path, kPath, d, n && d[n - 1] == '/' ? "" : "/", "DATA/TITLE.PHD");
        if (exists(path))
        {
            cat(dir, kPath, d, n && d[n - 1] == '/' ? "" : "/");
            found = true;
        }
    };
    ucfg::each_folder(g_config, "data", usys::DIR_DATA, "assets/TR1_GOLD/", look);
    return found;
}

// The game's home, where it keeps its settings, saved games and its controls: this app's config
// folder (SYS_DIR's CONFIG + APP), made if it is not there -- /local/disks/sys/config/OpenLara/,
// or /net/config/OpenLara/ with no system volume. False if there is nowhere to write.
bool find_home(char *dir)
{
    return u::dir(usys::DIR_CONFIG, usys::DIR_APP | usys::DIR_WRITE | u::DIR_CREATE, dir, kPath) > 0;
}

// "320x240" -> w, h (each cut to 160..1280 and a multiple of 8 wide)
void parse_size(const char *s, u32 &w, u32 &h)
{
    u32 a = 0, b = 0;
    while (*s >= '0' && *s <= '9') a = a * 10 + u32(*s++ - '0');
    if (*s == 'x' || *s == 'X') ++s;
    while (*s >= '0' && *s <= '9') b = b * 10 + u32(*s++ - '0');
    if (a < 160 || a > 1280 || b < 120 || b > 960) return;
    w = a & ~7u;
    h = b;
}

}  // namespace

// ---------------------------------------------------------------------------
//  plat.h: what the game asks of the platform
// ---------------------------------------------------------------------------
extern "C" {

uint32_t plat_ticks_ms(void)
{
    const Clock c = clock();
    return c.per_us ? u32(c.ticks / c.per_us / 1000u) : 0u;
}

uint64_t plat_time_us(void)
{
    const Clock c = clock();
    return c.per_us ? c.ticks / c.per_us : 0u;
}

void plat_log(const char *line) { Line().s(line).out(); }

void plat_controls_begin(void) { if (g_controls) g_controls->poll(); }
int  plat_control_down(int pl, int f) { return g_controls && pl >= 0 && f >= 0 && f < OL_CTL_COUNT && g_controls->down(u32(pl), u32(f)); }
int  plat_control_axis(int pl, int f) { return g_controls && pl >= 0 && f >= 0 && f < OL_CTL_COUNT ? int(g_controls->axis(u32(pl), u32(f))) : 0; }
void plat_controls_end(void) { if (g_controls) g_controls->end_frame(); }
void plat_controls_dialog(void)
{
    if (g_controls && g_controls->open_dialog("OpenLara", kPlayers, 2) <= 0)
        Line().s("openlara: the controls dialog would not start").out();
}

#if defined(OL_PIN_FIRST)
// THE K3, PINNED BEFORE ANY OF THE GAME RUNS: its code is built for the vector unit at VLEN 256 or more, and a
// process's vector code runs on harts of one VLEN alone -- the kernel pins it at its first vector instruction,
// to whichever kind it is on then. The game's own static initializer is vector code (game.o: 173 vector
// instructions), and it ran before umain, so the process was pinned by chance -- to the A100s (1024) half the
// time, whatever accel.rvv.vlen said. So the choice is made here: a constructor of this scalar file with the
// first priority, before every other (dyn.ld sorts them), from the settings of the app by its own name (no
// Args yet), as sw3dr.lib will choose -- its engine is then this same VLEN's. Chosen off: the kernel pins at
// the first vector instruction after all, and sw3dr's picture is scalar.
__attribute__((constructor(101))) static void pin_first()
{
    constexpr rvvsel::Set kFrom256 = rvvsel::Set(~0u) & ~(rvvsel::of(256) - 1u) & ((rvvsel::of(65536) << 1) - 1u);
    ucfg::Cfg c = ucfg::Cfg::app("OpenLara");
    char v[64] = {};
    (void)rvvsel::select("openlara", c.get("accel.rvv.vlen", v, sizeof v) && v[0] ? v : nullptr, kFrom256);
}
#endif

int plat_setting(const char *key, int dflt)
{
    char v[16] = {};
    if (!g_config.get(key, v, sizeof v)) return dflt;
    if (!strcmp(v, "on") || !strcmp(v, "yes")) return 1;
    if (!strcmp(v, "off") || !strcmp(v, "no")) return 0;
    int n = 0;
    for (const char *c = v; *c >= '0' && *c <= '9'; ++c) n = n * 10 + (*c - '0');
    return v[0] >= '0' && v[0] <= '9' ? n : dflt;
}

const char *plat_setting_text(const char *key)
{
    static char v[64];
    v[0] = 0;
    return g_config.get(key, v, sizeof v) && v[0] ? v : nullptr;
}

// usys::Mutex is not recursive and the game's are (pthreads' RECURSIVE, as its
// other platforms make them), so an owner and a count make them so. There are
// two threads, this one and the audio thread, and libu has no thread id: a
// thread is told by its stack -- the main one's is the 1 MiB below where
// umain's frame was.
struct RMutex { usys::Mutex m; volatile i32 owner = -1; u32 depth = 0; };
uintptr_t g_main_stack = 0;               // umain's frame

i32 thread_me()
{
    const uintptr_t sp = uintptr_t(__builtin_frame_address(0));
    return sp <= g_main_stack && sp > g_main_stack - 1048576 ? 0 : 1;
}

void *plat_mutex_new(void) { return new RMutex(); }
void plat_mutex_free(void *m) { delete static_cast<RMutex *>(m); }
void plat_mutex_lock(void *p)
{
    RMutex *m = static_cast<RMutex *>(p);
    const i32 me = thread_me();
    if (m->owner == me) { ++m->depth; return; }
    if (!m->m.try_lock())
    {
        plat_doing("waiting for a lock", m->owner == 0 ? "(the game's thread has it)" : "(another thread has it)");
        m->m.lock();
        plat_done();
    }
    m->owner = me;
    m->depth = 1;
}
void plat_mutex_unlock(void *p)
{
    RMutex *m = static_cast<RMutex *>(p);
    if (--m->depth) return;
    m->owner = -1;
    m->m.unlock();
}

// ---------------------------------------------------------------------------
//  The drawing's threads (plat_parallel)
// ---------------------------------------------------------------------------
// A job is fn(ctx, part) for parts [0, parts); every thread, this one too, takes
// the next part until none is left. The helpers sleep on `g_job` (a futex) between
// jobs; the caller sleeps on `g_left` until the last part is done. A part is taken
// from `g_work`, the job's number and its next part in one word, by compare-and-
// swap: a helper that wakes late, its job long done and the next one begun, finds
// the number changed and takes nothing of the new job it has not read (jobs come
// back to back: a part taken twice, or one counted for the wrong job, and the
// caller waited forever).
constexpr u32 kWorkers = 2, kWorkerStack = 65536;
void (*volatile g_fn)(void *, int, int) = nullptr;
void *volatile g_ctx = nullptr;
volatile u32 g_parts = 0, g_left = 0, g_job = 0;
volatile u64 g_work = 0;                  // the job's number << 32 | its next part
u32 g_workers = 0;

void take_parts(int worker, u32 job)
{
    for (;;)
    {
        u64 w = __atomic_load_n(&g_work, __ATOMIC_ACQUIRE);
        if (u32(w >> 32) != job) return;
        void (*fn)(void *, int, int) = g_fn;
        void *ctx = g_ctx;
        const u32 parts = g_parts;
        const u32 p = u32(w);
        if (p >= parts) return;
        if (!__atomic_compare_exchange_n(&g_work, &w, w + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
        fn(ctx, int(p), worker);
        if (__atomic_sub_fetch(&g_left, 1, __ATOMIC_ACQ_REL) == 0) usys::futex_wake(&g_left, 1);
    }
}

void worker(u32 id)
{
    doing_is(1 + id, kWorkerStack);
    u32 seen = 0;
    for (;;)
    {
        u32 j;
        while ((j = __atomic_load_n(&g_job, __ATOMIC_ACQUIRE)) == seen) usys::futex_wait(&g_job, seen);
        seen = j;
        plat_doing("the drawing's parts", nullptr);
        take_parts(int(id) + 1, j);
        plat_done();
    }
}

int plat_workers(void) { return int(g_workers) + 1; }

void plat_parallel(void (*fn)(void *ctx, int part, int worker), void *ctx, int parts)
{
    if (parts <= 0) return;
    if (!g_workers) { for (int p = 0; p < parts; ++p) fn(ctx, p, 0); return; }
    g_fn = fn;
    g_ctx = ctx;
    g_parts = u32(parts);
    __atomic_store_n(&g_left, u32(parts), __ATOMIC_RELEASE);
    const u32 job = __atomic_load_n(&g_job, __ATOMIC_RELAXED) + 1;
    __atomic_store_n(&g_work, u64(job) << 32, __ATOMIC_RELEASE);
    __atomic_store_n(&g_job, job, __ATOMIC_RELEASE);
    usys::futex_wake(&g_job, kWorkers);
    take_parts(0, job);
    u32 left;
    while ((left = __atomic_load_n(&g_left, __ATOMIC_ACQUIRE)) != 0) usys::futex_wait(&g_left, left);
}

}  // extern "C"

int umain(const Args &args)
{
    g_main_stack = uintptr_t(__builtin_frame_address(0));
    g_doing[0].top = g_main_stack + 512;
    g_doing[0].size = 1048576;
    g_args = &args;
    g_config = ucfg::load_cfg(args);
    g_state = new ucfg::State(args);

    static char data[kPath], level[kPath];
    for (u32 a = 1; a < args.count(); ++a)
    {
        char word[kPath] = {};
        args[a].copy_to(word, kPath - 1);
        auto number = [&](u32 &v) {
            char n[16] = {};
            if (a + 1 < args.count()) args[++a].copy_to(n, sizeof n - 1);
            for (const char *d = n; *d >= '0' && *d <= '9'; ++d) v = v * 10 + u32(*d - '0');
        };
        if (!strcmp(word, "--frames")) number(g_stop_after);
        else if (!strcmp(word, "--seconds")) number(g_stop_seconds);
        else if (picture::is_option(args[a])) {}          // open_window's, the size's
        else if (word[0] != '-') cat(level, kPath, word);
        else { Line().s("openlara: what is ").s(word).s("? (LEVEL, --frames N, --seconds N, --size=..., --res=WxH)").out(); return 2; }
    }

    static char save[kPath];
    if (!find_home(save))
    {
        say("nowhere to keep the game's settings and saved games (no system volume and no /net)");
        return 1;
    }
    Line().s("openlara: settings and saved games in ").s(save).out();
    if (!find_data(data))
    {
        say("no DATA/TITLE.PHD in the settings' data folders (assets/TR1_GOLD/ in each data folder by default)");
        return 1;
    }
    char size[16] = "960x540";
    g_config.get("size", size, sizeof size);
    parse_size(size, g_gw, g_gh);
    if (i32 rw, rh; picture::res(args, g_state, rw, rh, "openlara"))      // --res, or the size it last drew
        if (rw >= 160 && rh >= 120 && rw <= 1280 && rh <= 960) { g_gw = u32(rw); g_gh = u32(rh); }
    {
        // The controls: controls.cfg beside the game's files, over its base (upadmap).
        static char controls[kPath];
        cat(controls, kPath, save, "controls.cfg");
        g_controls = new upadmap::Input();
        g_controls->begin(controls, kControls, OL_CTL_COUNT, 2);
        if (!g_controls->load()) Line().s("openlara: controls: neither ").s(controls).s(" nor its .base.cfg -- no keys").out();
    }
    Line().s("openlara: data ").s(data).s(", ").d(g_gw).s(" x ").d(g_gh).out();

    if (!open_window()) return 1;

    // the drawing's threads: this one and up to kWorkers more (`threads`: 1..3)
    {
        const int want = plat_setting("threads", int(kWorkers) + 1) - 1;
        const u32 helpers = want < 0 ? 0u : want > int(kWorkers) ? kWorkers : u32(want);
        for (u32 i = 0; i < helpers; ++i)
            if (thread_spawn(worker, i, kWorkerStack) >= 0) ++g_workers;
        Line().s("openlara: drawing on ").d(g_workers + 1).s(" threads, the vector unit ")
              .s(plat_setting("vector", 1) ? "on" : "off").out();
    }

    g_started = clock();
    if (ol_init(data, save, int(g_gw), int(g_gh), level[0] ? level : nullptr) != 0)
    {
        say("the game did not start");
        close_all();
        return 1;
    }
    g_game_up = true;
    picture_load();                            // the filter as it was left, its window if it was open
    sound_open();
    const bool watching = thread_spawn(watch_thread, 0, 65536) >= 0;

    while (!ol_quit() && g_win >= 0)
    {
        events(false);
        apply_wanted();                        // a drag's size: between pictures
        const Clock t0 = clock();
        plat_doing("the game's step", nullptr);
        const bool fresh = ol_update() != 0;
        if (fresh)
        {
            // a step the game took: the keys it has now seen down may go up
            ++g_steps;
            for (u32 i = 0; i < g_pending; ++i) ol_key(g_pending_up[i], 0);
            g_pending = 0;
        }
        const Clock t1 = clock();
        const u32 upd = us_between(t0, t1);
        plat_done();
        if (!fresh) { yield(); continue; }
        const u32 b = acquire();
        if (b == kBuffers) break;
        const Clock t2 = clock();
        plat_doing("drawing", nullptr);
        ol_render(picture_in(b), int(g_stride / 4));
        plat_done();
        const u32 ren = us_between(t2, clock());
        g_update_us += upd;  g_render_us += ren;
        g_span_update_us += upd;  g_span_render_us += ren;
        if (ren > g_span_render_max) g_span_render_max = ren;
        present(b);
        // a gap: what the watch saw, and what this picture took
        {
            const Clock now = clock();
            const u64 last = g_last_picture;
            const u32 gap = last && now.per_us ? u32((now.ticks - last) / now.per_us) : 0;
            if (gap > kStallUs && watching)
            {
                Line().s("openlara: stall: ").d(gap / 1000).s(" ms without a picture; this one: the game ")
                      .d(upd / 1000).s(" ms, a buffer ").d(us_between(t1, t2) / 1000).s(" ms, the drawing ")
                      .d(ren / 1000).s(" ms").out();
                g_seen_lock.lock();
                // a line at a time (the console's lines are short)
                for (char *s = g_seen; *s;)
                {
                    char *e = s;
                    while (*e && *e != '\n') ++e;
                    const char c = *e;
                    *e = 0;
                    Line().s(s).out();
                    if (!c) break;
                    s = e + 1;
                }
                g_seen_len = 0;
                g_seen[0] = 0;
                g_seen_lock.unlock();
            }
            else if (g_seen_len)
            {
                g_seen_lock.lock();
                g_seen_len = 0;
                g_seen[0] = 0;
                g_seen_lock.unlock();
            }
            g_last_picture = now.ticks;
        }
        // every 5 s: what a picture took
        ++g_span_pictures;
        if (!g_span_started) { g_span_start = t0; g_span_started = true; }
        const u32 span = us_between(g_span_start, clock());
        if (span >= 5000000u)
        {
            const u32 n = g_span_pictures;
            Line().s("openlara: ").d(n).s(" pictures in ").d(span / 1000u).s(" ms: the game ")
                  .d(u32(g_span_update_us / n)).s(" us, the drawing ").d(u32(g_span_render_us / n))
                  .s(" us (max ").d(g_span_render_max).s("), waits for the display ")
                  .d(u32(g_span_wait_us / 1000u)).s(" ms").out();
            Line().s("openlara: the sound: ").d(u32(g_fill_us * 1000000u / span)).s(" us a second (the game's mixer ")
                  .d(u32(g_mix_us * 1000000u / span)).s(")").out();
            g_fill_us = g_mix_us = 0;
            g_span_pictures = 0;
            g_span_update_us = g_span_render_us = g_span_wait_us = 0;
            g_span_render_max = 0;
            g_span_start = clock();
        }
        if ((g_stop_after && g_presents >= g_stop_after) ||
            (g_stop_seconds && seconds_since(g_started) >= g_stop_seconds))
        {
            sound_close();
            close_all();
            say("done");
            return 0;
        }
    }
    sound_close();
    ol_deinit();
    close_all();
    return 0;
}
