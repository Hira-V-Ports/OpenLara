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
// band walks its commands in order, so the picture is exactly the one a single
// thread would draw, and no two threads ever touch one pixel or one depth. The
// commands are BINNED: each band has the list of those that touch its rows.
//
// THE PIXEL PIPELINE, per triangle (Tri::mode):
//   TILE     a texel of a tile (the level's textures, 256 x 256) as RGBA8888, from
//            its MIP CHAIN (Mip: the tile and its halvings, made once a level from
//            the 8-bit tile and the palette); alpha 0 where the tile has index 0,
//            its hole. Times the light.
//   FLAT     one colour for the whole triangle (the level's untextured faces),
//            likewise times the light
//   RGBA     a texel of an RGBA8888 texture (the title's picture, the video's
//            frames), times the vertex colour; alpha tested when asked
// then the fog, the depth test (Tri::dz: nearer is larger, 0 is nothing drawn),
// the blend, and the writes.
//
// A BAND IS DRAWN IN CACHE: into its thread's scratch -- the band's rows of colour
// and depth, cleared there -- and only its finished colour is written out, once,
// to the destination (the window's own buffer). The depth never reaches memory,
// and the picture is never copied again. Texture coordinates are perspective-
// correct: u/w and v/w are planes, divided by the 1/w plane at every pixel.
//
// THE LIGHT is the game's GL shaders' (hirav/gapi_hv.h shade()): a vertex's
// brightness as a light value 0..255 (128 = 1.0, the texture as it is; 255 about
// twice), interpolated over the face; a channel of the colour is c x light / 128,
// at most 255. A water room's colours are tinted (Tri::tint), as the GL path's.
#include <stddef.h>
#include <stdint.h>

namespace ra {

constexpr int kMipLevels = 9;             // 256 x 256 down to 1 x 1

// A tile's mip chain: level k is (256 >> k) squared of RGBA8888, row after row (and
// its first row again after the last), each texel as a PAIR with the one to its
// right (wrapping), in 64 bits: a bilinear sample is two gathers, not four. A texel's alpha is how much of it is the
// tile's (not its hole): 255 or 0 at level 0, the average of the four below it at
// the others (their colours weighted by it); a hole's colour is its neighbours',
// so a filtered edge is not darkened by it -- the alpha, filtered too, decides.
struct Mip { const uint64_t *level[kMipLevels]; };

enum Mode : uint8_t { TILE = 0, FLAT = 1, RGBA = 2 };
enum Blend : uint8_t { B_NONE = 0, B_ALPHA, B_ADD, B_MULT, B_PREMULT };
enum Flags : uint8_t {
	F_DEPTH_TEST  = 1,
	F_DEPTH_WRITE = 2,
	F_ALPHA_TEST  = 4,
	F_COLOR_WRITE = 8,
	F_WARP        = 16,       // the texture is warped (qu, qv): u = (u qu/w) / (qu/w)
	F_FOG         = 32,       // mixed toward `fog` by the plane f (256: none of it)
	F_TINT        = 64,       // TILE, FLAT: the light tinted per channel by `tint`
	F_ZDEPTH      = 128,      // the depth is `dz` (no perspective); else 1/w, `iw`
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
	uint8_t soft;                // TILE, blended: blended by the texture's filtered alpha (its edges
	                             // fade: the water's surface); else (and opaque) the alpha is tested
	uint8_t fx;                  // Fx
	float time;                  // FX_RIPPLE: the clock, seconds
	Plane cx, cz, cw;            // FX_CAUSTICS: the world's x/w and z/w, and the caustics' weight
	                             // (light units for a byte of 255; screen-linear)
	Plane ww;                    // FX_SWIM: how far the texture swims, texels (screen-linear)
	Plane uw2, vw2;              // FX_FADE: the next frame's u/w, v/w (warped as uw, vw)
	float u0b, u1b, v0b, v1b;    // FX_FADE: its rectangle, as u0..v1
	uint8_t fade;                // FX_FADE: how much of it, 0..128
	const int16_t *sway;         // the view under water: each row's shift across, pixels (a wave down
	                             // the screen, made once a frame), or none. A row, not a vertex:
	                             // every triangle on it moves alike, so no edge parts
	const uint8_t *caustic;      // FX_CAUSTICS: kCausticSize squared
	Plane iw;                    // 1/w
	Plane dz;                    // F_ZDEPTH: the depth, nearer larger (0: nothing drawn), for a
	                             // projection without perspective (w the same everywhere): 1 - z/w
	Plane uw, vw;                // u/w, v/w (texels: TILE in 0..256, RGBA in 0..tw/th); warped: u qu/w, v qv/w
	Plane qu, qv;                // F_WARP: qu/w, qv/w, the texture's own divisors
	float u0, u1, v0, v1;        // TILE: the face's texture, its first and last texels' centres: a
	                             // sample is kept inside it (the page's next texture is not filtered in)
	Plane l;                     // TILE, FLAT: the light, 0..255, 128 = 1.0 (screen-linear)
	Plane f;                     // F_FOG: how much of the picture is left, 0..256 (screen-linear)
	uint32_t fog;                // F_FOG: the fog's colour, RGBA8888
	uint32_t flat;               // FLAT: the colour, RGBA8888
	uint16_t tint[3];            // F_TINT: each channel's share of the light, 0..256
	Plane r, g, b, a;            // RGBA: the vertex colour, 0..255 (screen-linear); the alpha for every mode
	const void *tex;             // TILE: its Mip; RGBA: tw x th of RGBA8888
	uint16_t tw, th;             // RGBA: the texture's size (powers of two are not assumed)
};

// The water's effects (Tri::fx; the `caustics_pixel` and `ripple` settings)
enum Fx : uint8_t {
	FX_CAUSTICS = 1,          // TILE, FLAT: light added from the caustics (Tri::caustic) at the
	                          // pixel's place in the world (cx, cz), by cw: an underwater floor's
	FX_RIPPLE   = 2,          // TILE: the texture's coordinates rippled (the water's surface)
	FX_SWIM     = 4,          // TILE: likewise, by the plane ww (what is under water, seen from above)
	FX_FADE     = 8,          // TILE: an animated texture -- its next frame (uw2, vw2, in its own
	                          // rectangle u0b..v1b) mixed in by `fade`, so it flows, not steps
};

// THE CAUSTICS: 128 x 128 bytes of light, tiling a square of the world 2048 units a side,
// made for time t (seconds); a web of bright lines drifting (sums of waves whose zeros
// are the lines), as the GL path's water simulation's look
constexpr int kCausticSize = 128;
void make_caustics(uint8_t *out, float t);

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
	const Cmd *cmds;             // every command, in the game's order
	const int *bin;              // each band's: the indices of its commands, in order,
	const int *bin_start;        // band b's from bin_start[b] to bin_start[b + 1]
	int band_rows;               // rows a band (at most kBandRowsMax)
};
constexpr int kBandRowsMax = 16;

// Whether the pixels are the vector unit's (the `vector` setting; on by default).
extern bool g_vector;
// Whether textures are filtered (bilinear; the `filter` setting, on by default), and
// how far tiles are mip-mapped (the `mipmap` setting): the smallest level used, 0
// for the tile alone.
extern bool g_filter;
extern int g_mip_max;
// For measuring (the replay): 0 all of it; 1 no pixels drawn; 2 no triangles at all.
extern int g_prof;
extern bool g_fake_tex;                   // (the replay: tiles' texels made up, not read)
extern uint32_t g_hist[11];

// Draw band `band`, rows [y0, y1) of the frame: its commands, in order, in thread
// `worker`'s scratch; then out to the destination.
void draw_band(const Frame &f, int band, int y0, int y1, int worker);

// A tile's mip chain, made from its 8-bit indices and the palette (RGBA8888; index
// 0 the hole) into `mem` (kMipTexels pairs), level 0 the colours as they are.
constexpr int kMipTexels = 87892;         // 256 x 257 + 128 x 129 + ... + 1 x 2
void make_mip(Mip &m, uint64_t *mem, const uint8_t *tile, const uint32_t *palette);

// n bytes from s to d (not overlapping), by the vector unit when it has it
void copy(void *d, const void *s, size_t n);

// The pixel benchmark (the `bench` setting): cycles a pixel of a row of a
// triangle's pixels, long and short, by the vector unit and by the scalar code.
void bench(void (*log)(const char *));

}  // namespace ra

#endif
