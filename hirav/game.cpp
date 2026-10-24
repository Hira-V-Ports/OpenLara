// game.cpp -- OpenLara for Hira-V: the whole game (its engine is headers, game.h
// and what it includes), the os* calls it asks of a platform, and hirav/plat.h's
// ol_* for the frontend (Hira-V; not part of OpenLara).
//
// Hosted C++ against newlib's headers, as the game is written; its C library is
// hirav/compat.cpp, and everything of Hira-V's comes through hirav/plat.h.
#include "game.h"
#include "plat.h"

static_assert(OL_KEY_LEFT == ikLeft && OL_KEY_ENTER == ikEnter && OL_KEY_ALT == ikAlt, "plat.h's keys");
static_assert(OL_KEY_0 == ik0 && OL_KEY_A == ikA && OL_KEY_N0 == ikN0 && OL_KEY_F1 == ikF1, "plat.h's keys");
static_assert(OL_KEY_MINUS == ikMinus && OL_KEY_BACK == ikBack, "plat.h's keys");
static_assert(sizeof(Sound::Frame) == 4, "a stereo frame of two int16");

// ---- what core.h and utils.h ask of a platform ---------------------------------
int osGetTimeMS() { return int(plat_ticks_ms()); }

bool osJoyReady(int index) { return false; }
void osJoyVibrate(int index, float L, float R) { }

void *osMutexInit() { return plat_mutex_new(); }
void  osMutexFree(void *obj) { plat_mutex_free(obj); }
void  osMutexLock(void *obj) { plat_mutex_lock(obj); }
void  osMutexUnlock(void *obj) { plat_mutex_unlock(obj); }

// ---- plat.h --------------------------------------------------------------------
extern "C" {

int ol_init(const char *content, const char *save, int w, int h, const char *level)
{
	strcpy(contentDir, content);
	strcpy(saveDir, save);
	strcpy(cacheDir, save);

	Core::width  = w;
	Core::height = h;
	Core::defLang = 0;

	ra::g_vector = plat_setting("vector", 1) != 0;
	ra::g_filter = plat_setting("filter", 1) != 0;
	ra::g_mip_max = plat_setting("mipmap", 1) ? 4 : 0;
	if (plat_setting("bench", 0)) ra::bench(plat_log);
	Game::init(level);
	GAPI::resize();
	return 0;
}

// The picture's size changed (the window's was: the picture fits it)
void ol_resize(int w, int h)
{
	Core::width  = w;
	Core::height = h;
	GAPI::resize();
	GAPI::swLastColor = NULL;             // (the last picture was in the canvas that went)
}

int ol_update(void) { return Game::update() ? 1 : 0; }

void ol_render(uint32_t *pixels, int pitch)
{
	GAPI::swColor = pixels;
	GAPI::swPitch = pitch;
	Game::render();
}

void ol_key(int key, int down)
{
	if (key > ikNone && key < ikMAX) Input::setDown(InputKey(key), down != 0);
}

void ol_release_all(void)
{
	for (int k = ikNone + 1; k < ikMAX; k++) Input::setDown(InputKey(k), false);
}

void ol_sound(int16_t *frames, int count) { Sound::fill(reinterpret_cast<Sound::Frame *>(frames), count); }

int ol_quit(void) { return Core::isQuit ? 1 : 0; }

void ol_deinit(void) { Game::deinit(); }

}  // extern "C"
