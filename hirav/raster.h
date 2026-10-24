#ifndef HIRAV_OL_RASTER_H
#define HIRAV_OL_RASTER_H
// raster.h -- OpenLara's picture on Hira-V: what the front end (hirav/gapi_hv.h, the
// game's GAPI) hands the rasterizer (hirav/raster.cpp), and how (Hira-V; not part
// of OpenLara).
//
// A FRAME is a list of commands, built as the game draws: triangles, already
// transformed, lit, clipped and set up (their attributes as planes over the
// screen), and clears, in the game's order. At the end of the frame the list is
// drawn by several threads at once, each into BANDS of rows of its own -- every
// band walks the whole list in order, so the picture is exactly the one a single
// thread would draw, and no two threads ever touch one pixel or one depth.
//
// THE PIXEL PIPELINE, per triangle (Tri::mode):
//   TILE     a texel of an 8-bit tile (the level's textures, 256 x 256), index 0
//            transparent; its colour at the pixel's light from the LIT PALETTE
//   FLAT     one palette index for the whole triangle (the level's untextured
//            faces), likewise
//   RGBA     a texel of an RGBA8888 texture (the title's picture, the video's
//            frames), times the vertex colour; alpha tested when asked
// then the depth test (1/w: nearer is larger, 0 is nothing drawn), the blend, and
// the writes.
//
// A BAND IS DRAWN IN CACHE: into its thread's scratch -- the band's rows of colour
// and depth, a few KiB, cleared there -- and only its finished colour is written
// out, once, to the destination (the window's own buffer). The depth never
// reaches memory, and the picture is never copied again. Texture coordinates are perspective-correct: u/w and v/w are
// planes, divided by the 1/w plane at every pixel.
//
// THE LIGHT is the game's GL shaders' (hirav/gapi_hv.h shade()): a vertex's
// brightness as a light value 0..255 (128 = 1.0, the texture as it is; 255 about
// twice), interpolated over the face. A LIT PALETTE is the palette at 64 levels of
// it (kLevels x 256 RGBA8888: the front end builds one for each palette and
// shading), so a pixel's colour is one lookup: lit[level << 8 | index]. The level is the light's top 6 bits after
// a 2 x 2 ordered dither of its bottom 2, so a gradient keeps all 256 steps to
// the eye.
#include <stdint.h>

namespace ra {

constexpr int kLevels = 64;               // light levels a lit palette has

enum Mode : uint8_t { TILE = 0, FLAT = 1, RGBA = 2 };
enum Blend : uint8_t { B_NONE = 0, B_ALPHA, B_ADD, B_MULT, B_PREMULT };
enum Flags : uint8_t {
	F_DEPTH_TEST  = 1,
	F_DEPTH_WRITE = 2,
	F_ALPHA_TEST  = 4,
	F_COLOR_WRITE = 8,
	F_WARP        = 16,       // the texture is warped (qu, qv): u = (u qu/w) / (qu/w)
	F_FOG         = 32,       // mixed toward `fog` by the plane f (256: none of it)
};

// A plane over the screen: value(x, y) = a + bx * x + by * y at pixel (x, y), its
// centre (x + 0.5, y + 0.5) folded into a.
struct Plane { float a, bx, by; };

struct Tri {
	// the edges, for finding a row's span: the three vertices on the screen, and
	// each edge's slope (x a row) and rows (centres in [lo, hi)) -- set up once,
	// not by every band
	float x[3], y[3];
	float s[3], lo[3], hi[3];
	int16_t y0, y1;              // the rows it covers: [y0, y1)
	int16_t cx0, cy0, cx1, cy1;  // the scissor: [cx0, cx1) x [cy0, cy1)
	Mode  mode;
	Blend blend;
	uint8_t flags;
	uint8_t flat;                // FLAT: the palette index
	Plane iw;                    // 1/w
	Plane uw, vw;                // u/w, v/w (texels: TILE in 0..256, RGBA in 0..tw/th); warped: u qu/w, v qv/w
	Plane qu, qv;                // F_WARP: qu/w, qv/w, the texture's own divisors
	Plane l;                     // TILE, FLAT: the light, 0..255, 128 = 1.0 (screen-linear)
	Plane f;                     // F_FOG: how much of the picture is left, 0..256 (screen-linear)
	uint32_t fog;                // F_FOG: the fog's colour, RGBA8888
	Plane r, g, b, a;            // RGBA: the vertex colour, 0..255 (screen-linear); the alpha for every mode
	const void *tex;             // TILE: 64 KiB of indices; RGBA: tw x th of RGBA8888
	const uint32_t *lit;         // TILE, FLAT: the lit palette, kLevels x 256 RGBA8888
	uint16_t tw, th;             // RGBA: the texture's size (powers of two are not assumed)
};

enum CmdKind : uint8_t { C_TRI = 0, C_CLEAR };

struct Cmd {
	CmdKind kind;
	uint8_t clear_color, clear_depth;
	uint32_t color;              // C_CLEAR: the colour, RGBA8888
	const Tri *tri;              // C_TRI: the triangle (in the list of the thread that made it)
};

struct Frame {
	uint32_t *color;             // the destination: width x height RGBA8888, `stride` pixels a row
	int stride;
	uint32_t *const *scolor;     // each thread's scratch: band_rows x width of colour,
	float *const *sdepth;        // and of depth
	int width, height;
	const Cmd *cmds;  int ncmds;
	int band_rows;               // rows a band
};

// Whether the spans are the vector unit's (the `vector` setting; on by default).
extern bool g_vector;
// Whether textures are filtered (bilinear; the `filter` setting, on by default).
extern bool g_filter;
// Counted as the frame is drawn (exact with one thread; with more, close).
extern uint64_t g_spans, g_span_px, g_rows;

// Draw rows [y0, y1) of the frame (at most band_rows of them): every command, in
// order, clipped to them, in thread `worker`'s scratch; then out to the destination.
void draw_band(const Frame &f, int y0, int y1, int worker);

// The span benchmark (the `bench` setting): cycles a pixel of the common span,
// long and short, by the vector unit and by the scalar code, to `log`.
void bench(void (*log)(const char *));

}  // namespace ra

#endif
