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
//   --1x .. --4x      the picture 1 to 4 times as big (the window manager's
//                     magnify), over the scale setting -- magnify.hpp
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
// folder of the settings. The game writes its settings and saved games beside
// this app's settings (/sd/config/OpenLara/).
//
// THE SETTINGS, /sd/config/OpenLara/app.cfg over app.base.cfg (ucfg):
//
//   data = /sd/data/assets/TR1_GOLD/   where DATA/ is; one line a folder, in order
//   size = 640x480                the picture the game draws
//   scale = auto                  the picture 1 to 4 times as big (auto: as big
//                                 as fits, up to 3); --1x .. --4x win over it
//   filter = on                   textures filtered (bilinear), as the GL path's
//   threads = 3, vector = on      the drawing's threads (1..3) and its vector unit,
//   bench = off                   and the span benchmark at start: for measuring
//
// THE PICTURE is the canvas's own RGBA8888, drawn straight into a free one of the
// window's three buffers (hirav/raster.cpp writes each band there once, from
// cache); bigger is the window manager's magnify (WM_MAGNIFY -- the GPU draws each
// pixel N x N).
//
// THE DRAWING is the rasterizer's (hirav/raster.cpp), in bands of rows: this
// thread and two more take bands until none is left (plat_parallel), so a frame
// is drawn on three harts at once.
//
// THE SOUND: the game mixes at 44.1 kHz; an audio thread asks it for what
// keeps the ring a few display frames ahead and stretches that to the
// machine's 48 kHz (linear, a phase carried from one block to the next).
#include "libu.hpp"
#include "ucfg.hpp"
#include "magnify.hpp"
#include "umutex.hpp"
#include "ui/fit.hpp"
#include "plat.h"

using namespace u;

HIRAV_THREADS(3, 65536);                   // the audio thread (kAudioStack), the drawing's two (kWorkerStack)
HIRAV_STACK(1048576);
// The game's level (geometry, the 8-bit texture tiles, the sounds), its
// models and animations, the picture, the music's decoder.
HIRAV_HEAP(100663296);

namespace {

using i16 = int16_t;

constexpr u32 kBuffers = 3;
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
u32  g_canvas_id = 0;
i32  g_shown = -1;
u32  g_queue[kBuffers] = {};
u32  g_queued = 0;
u32  g_scale = 1;
const Args *g_args = nullptr;
u32  g_gw = 640, g_gh = 480;              // the game's picture
u32  g_ox = 0, g_oy = 0;                  // where it is in the client
ucfg::Cfg g_config;
ucfg::State *g_state = nullptr;

// Measured: a picture's game step, its drawing, the waits for a buffer.
u32 g_presents = 0, g_waits = 0;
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

bool busy(u32 b)
{
    if (i32(b) == g_shown) return true;
    for (u32 i = 0; i < g_queued; ++i) if (g_queue[i] == b) return true;
    return false;
}

u32 free_buffer()
{
    if (g_queued >= kBuffers - 1) return kBuffers;
    u32 b = 0;
    while (b < kBuffers && busy(b)) ++b;
    return b;
}

void on_shown(u32 b)
{
    u32 k = 0;
    while (k < g_queued && g_queue[k] != b) ++k;
    if (k == g_queued) return;
    for (u32 j = k + 1; j < g_queued; ++j) g_queue[j - k - 1] = g_queue[j];
    g_queued -= k + 1;
    g_shown = i32(b);
}

void layout()
{
    g_ox = g_cw > g_gw ? (g_cw - g_gw) / 2 : 0;
    g_oy = g_ch > g_gh ? (g_ch - g_gh) / 2 : 0;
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

void key(const usys::WmEvent &e)
{
    const bool down = e.y & usys::KEY_PRESSED;
    if (e.y & usys::KEY_REPEAT) return;          // the game sees a key held, not its repeats
    const u32 code = usys::key_usage(e.a);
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
    for (bool &d : g_down) d = false;
    ol_release_all();
}

void resized(const usys::WmEvent &e)
{
    g_canvas = reinterpret_cast<u8 *>(uintptr_t(e.a));
    g_canvas_id = e.a;
    g_stride = e.b & ~usys::WM_RESIZE_DONE;
    g_cw = u32(e.x);
    g_ch = u32(e.y);
    layout();
    g_queued = 0;
    g_shown = -1;
}

void events(bool block)
{
    usys::WmEvent ev[16];
    for (u32 flags = block ? usys::WM_WAIT_BLOCK : 0u;; flags = 0)
    {
        const i32 n = wm_wait(ev, 16, flags);
        if (n <= 0) return;
        for (i32 i = 0; i < n; ++i)
        {
            const usys::WmEvent &e = ev[i];
            switch (e.type)
            {
            case usys::WM_EV_KEY: key(e); break;
            case usys::WM_EV_SHOWN: on_shown(u32(e.x)); break;
            case usys::WM_EV_RESIZED: resized(e); break;
            case usys::WM_EV_CLOSE:
                close_all();
                exit(0);
            case usys::WM_EV_FOCUS: if (!e.a) release_all(); break;
            case usys::WM_EV_LOST: release_all(); break;
            }
        }
        if (n < 16) return;
    }
}

bool open_window()
{
    usys::WmCreate req{};
    usys::WmGeometry geo{};
    const bool have_geo = wm_geometry(-1, &geo) == 0;
    char scale[8] = "auto";
    g_config.get("scale", scale, sizeof scale);
    const u32 preferred = scale[0] >= '1' && scale[0] <= '4' ? u32(scale[0] - '0') : 3u;
    g_scale = magnify::choose(*g_args, g_gw, g_gh, preferred, have_geo ? &geo : nullptr);
    req.w = g_gw;
    req.h = g_gh;
    req.bg = 0xFF000000u;
    req.flags = magnify::flag(g_scale);
    req.buffers = kBuffers;
    if (have_geo)
    {
        ui::fit::Place p{-1, -1, i32(req.w * g_scale), i32(req.h * g_scale)};
        g_state->get("main.x", p.x);
        g_state->get("main.y", p.y);
        if (p.x < 0 && p.y < 0)
        {
            p.x = (geo.screen_w - (p.w + geo.left + geo.right)) / 2;
            p.y = (geo.screen_h - (p.h + geo.top + geo.bottom)) / 2;
        }
        p = ui::fit::window(p, ui::fit::Screen{geo.screen_w, geo.screen_h, geo.left, geo.top, geo.right, geo.bottom});
        req.x = p.x; req.y = p.y;
    }
    else
        req.flags |= usys::WM_PLACE_AUTO;
    g_win = wm_create(&req);
    if (g_win < 0) { Line().s("openlara: no window: ").d(g_win).out(); return false; }
    g_canvas = reinterpret_cast<u8 *>(uintptr_t(req.canvas));
    g_canvas_id = u32(req.canvas);
    g_stride = req.stride;
    g_cw = req.w;
    g_ch = req.h;
    wm_title(g_win, ustr("OpenLara"));
    layout();
    return true;
}

// A buffer of the window's free to draw into (waiting for one if all three are
// shown or queued), or kBuffers if the window has gone. The game draws straight
// into it (ol_render): there is no copy.
u32 acquire()
{
    events(false);
    u32 b;
    const Clock w0 = clock();
    while ((b = free_buffer()) == kBuffers)
    {
        ++g_waits;
        events(true);
        if (g_win < 0) return kBuffers;
    }
    const u32 wait = us_between(w0, clock());
    g_wait_us += wait;
    g_span_wait_us += wait;
    return b;
}

// Where the game's picture goes in buffer b, and its rows' distance in pixels
u32 *picture_in(u32 b) { return reinterpret_cast<u32 *>(g_canvas + b * g_stride * g_ch + g_oy * g_stride + g_ox * 4); }

void present(u32 b)
{
    if (wm_present(g_win, b, g_canvas_id) == 0)
        g_queue[g_queued++] = b;
    ++g_presents;
}

void close_all()
{
    if (g_win >= 0)
    {
        usys::WmGeometry geo{};
        if (wm_geometry(g_win, &geo) == 0 && g_state)
        {
            g_state->set("main.x", geo.x);
            g_state->set("main.y", geo.y);
            g_state->save();
        }
        wm_destroy(g_win);
        g_win = -1;
    }
    if (g_presents)
        Line().s("openlara: ").d(g_presents).s(" pictures: the game ").d(u32(g_update_us / g_presents))
              .s(" us each, the drawing ").d(u32(g_render_us / g_presents)).s(" us, ")
              .d(g_waits).s(" waits for a buffer").out();
}

// ---------------------------------------------------------------------------
//  The sound: the game's 44.1 kHz, stretched to 48 kHz, into the ring
// ---------------------------------------------------------------------------
struct alignas(16) AudioBuf {
    usys::AudioRing h;
    i16 s[2 * kRing];
};
AudioBuf *g_abuf = nullptr;
i32 g_stream = -1;
u32 g_per = 800;                          // frames a display frame
constexpr u32 kAudioStack = 65536;
constexpr u32 kChunk = 512;               // the game's frames a block, at most
volatile bool g_audio_quit = false, g_audio_done = false;
bool g_audio_thread = false;
// The resampler: the game's frames still to be used (the last one held, the
// next beyond it), and where between them the next output falls (16.16).
i16 g_src[2 * (kChunk + 2)];
u32 g_src_n = 0;                          // frames in g_src
u32 g_phase = 0;                          // 16.16 position in g_src
constexpr u32 kStep = u32((u64(kGameRate) << 16) / kRate);   // 44100/48000 in 16.16

void audio_fill()
{
    usys::AudioRing &h = g_abuf->h;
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
            ol_sound(g_src + 2 * kept, int(kChunk));
            g_src_n = kept + kChunk;
        }
        const u32 i = g_phase >> 16, f = g_phase & 0xFFFF;
        const i16 *a = g_src + 2 * i, *b = a + 2;
        const u32 at = 2 * (w % kRing);
        g_abuf->s[at]     = i16(a[0] + ((i32(b[0]) - a[0]) * i32(f) >> 16));
        g_abuf->s[at + 1] = i16(a[1] + ((i32(b[1]) - a[1]) * i32(f) >> 16));
        g_phase += kStep;
        ++w;
        --n;
    }
    __atomic_store_n(&h.write, w, __ATOMIC_RELEASE);
}

void audio_thread(u32)
{
    while (!g_audio_quit)
    {
        audio_fill();
        sleep_ms(4);
    }
    g_audio_done = true;
}

bool sound_open()
{
    g_abuf = static_cast<AudioBuf *>(aligned_alloc(16, sizeof(AudioBuf)));
    if (!g_abuf) return false;
    g_abuf->h = usys::AudioRing{};
    memset(g_abuf->s, 0, sizeof g_abuf->s);
    usys::AudioOpen ao{};
    ao.ring = uintptr_t(g_abuf);
    ao.samples = kRing;
    ao.channels = 2;
    ao.volume = usys::AUDIO_UNITY;
    ao.pan = 0;
    g_stream = audio_open(&ao);
    if (g_stream < 0) { Line().s("openlara: no sound: ").d(g_stream).out(); return false; }
    g_per = ao.per_frame ? ao.per_frame : 800;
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
    if (g_stream >= 0) audio_close(g_stream);
    g_stream = -1;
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
    if (g_config.each("data", [&](const char *d, u32) { look(d); }) == 0)
    {
        look("/sd/data/assets/TR1_GOLD/");
        look("/sd/openlara/");
        look("/net/openlara/");
    }
    return found;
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
    m->m.lock();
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
// jobs; the caller sleeps on `g_left` until the last part is done. A helper that
// wakes late finds the parts taken and goes back to sleep.
constexpr u32 kWorkers = 2, kWorkerStack = 65536;
void (*volatile g_fn)(void *, int, int) = nullptr;
void *volatile g_ctx = nullptr;
volatile u32 g_parts = 0, g_next = 0, g_left = 0, g_job = 0;
u32 g_workers = 0;

void take_parts(int worker)
{
    for (;;)
    {
        const u32 p = __atomic_fetch_add(&g_next, 1, __ATOMIC_ACQ_REL);
        if (p >= g_parts) return;
        g_fn(g_ctx, int(p), worker);
        if (__atomic_sub_fetch(&g_left, 1, __ATOMIC_ACQ_REL) == 0) usys::futex_wake(&g_left, 1);
    }
}

void worker(u32 id)
{
    u32 seen = 0;
    for (;;)
    {
        u32 j;
        while ((j = __atomic_load_n(&g_job, __ATOMIC_ACQUIRE)) == seen) usys::futex_wait(&g_job, seen);
        seen = j;
        take_parts(int(id) + 1);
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
    __atomic_store_n(&g_next, 0u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_job, 1, __ATOMIC_ACQ_REL);
    usys::futex_wake(&g_job, kWorkers);
    take_parts(0);
    u32 left;
    while ((left = __atomic_load_n(&g_left, __ATOMIC_ACQUIRE)) != 0) usys::futex_wait(&g_left, left);
}

}  // extern "C"

int umain(const Args &args)
{
    g_main_stack = uintptr_t(__builtin_frame_address(0));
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
        else if (magnify::is_option(args[a])) {}          // open_window's
        else if (word[0] != '-') cat(level, kPath, word);
        else { Line().s("openlara: what is ").s(word).s("? (LEVEL, --frames N, --seconds N, --1x..--4x)").out(); return 2; }
    }

    if (!find_data(data))
    {
        say("no DATA/TITLE.PHD in the settings' data folders (/sd/data/assets/TR1_GOLD/ by default)");
        return 1;
    }
    const char *save = exists("/sd/config/OpenLara") ? "/sd/config/OpenLara/" : "/net/config/OpenLara/";
    char size[16] = "640x480";
    g_config.get("size", size, sizeof size);
    parse_size(size, g_gw, g_gh);
    Line().s("openlara: data ").s(data).s(", settings and saved games in ").s(save)
          .s(", ").d(g_gw).s(" x ").d(g_gh).out();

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
    sound_open();

    while (!ol_quit() && g_win >= 0)
    {
        events(false);
        const Clock t0 = clock();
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
        if (!fresh) { yield(); continue; }
        const u32 b = acquire();
        if (b == kBuffers) break;
        const Clock t2 = clock();
        ol_render(picture_in(b), int(g_stride / 4));
        const u32 ren = us_between(t2, clock());
        g_update_us += upd;  g_render_us += ren;
        g_span_update_us += upd;  g_span_render_us += ren;
        if (ren > g_span_render_max) g_span_render_max = ren;
        present(b);
        // every 5 s: what a picture took
        ++g_span_pictures;
        if (!g_span_started) { g_span_start = t0; g_span_started = true; }
        const u32 span = us_between(g_span_start, clock());
        if (span >= 5000000u)
        {
            const u32 n = g_span_pictures;
            Line().s("openlara: ").d(n).s(" pictures in ").d(span / 1000u).s(" ms: the game ")
                  .d(u32(g_span_update_us / n)).s(" us, the drawing ").d(u32(g_span_render_us / n))
                  .s(" us (max ").d(g_span_render_max).s("), waits for a buffer ")
                  .d(u32(g_span_wait_us / 1000u)).s(" ms").out();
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
