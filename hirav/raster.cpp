// raster.cpp -- OpenLara's picture on Hira-V: the rasterizer (Hira-V; not part of
// OpenLara). What it draws, and how a frame is split between threads: raster.h.
//
// A triangle, in one band of rows: each row's span from its three edges (pixel
// centres, top-left rule: a pixel is in when its centre is in, so an edge shared
// by two triangles gives every pixel to exactly one), clipped to the scissor;
// along the span the planes give each pixel's 1/w, u/w, v/w, light and colour, so
// a row needs no set-up of its own and any band can start at any row.
//
// THE SPANS. Two kinds are most of every frame, and the vector unit draws them,
// 32 pixels a step (an m2 group of e32 at VLEN 512):
//   span_tile_rvv   a tile (or a flat face), opaque but for index 0, depth tested
//                   and written, no blend -- the rooms and every model
//   span_rgba_rvv   an RGBA texture times the vertex colour, opaque or alpha
//                   blended, with or without the depth -- the title's picture and
//                   the video's frames, full screen, twice a frame
// The rest -- other blends, colour or depth writes off, a few pixels -- by
// span_any, which does everything one pixel at a time. A span shorter than
// kVectorMin goes to the scalar code too: there the vector's set-up costs more
// than it saves.
//
// Measured on the Blackhole (the `bench` setting), the tile span: see bench().
#include "raster.h"
#include "plat.h"
#include <string.h>
#include <stdio.h>
#if defined(__riscv_vector)
#include <riscv_vector.h>
#endif

namespace ra {

bool g_vector = true;
bool g_filter = true;
uint64_t g_spans = 0, g_span_px = 0, g_rows = 0;

namespace {

constexpr int kVectorMin = 6;
// ceil, inline (the X280 has no instruction for it, and the call was the row's cost)
inline int ceil_i(float f) { const int i = int(f); return i + (f > float(i)); }

inline uint32_t clamp255(uint32_t v) { return v > 255 ? 255 : v; }
inline float at(const Plane &p, float x, float y) { return p.a + p.bx * x + p.by * y; }
inline int to_int(float f) { return int(f); }                    // toward zero: the texel wraps below
inline uint32_t to_u8(float f) { return f <= 0.0f ? 0u : f >= 255.0f ? 255u : uint32_t(f); }

// The ordered dither added to the light (0..255) before its top 6 bits pick a
// level: 2 x 2, by the pixel's parity. dither(x, y) in 0..3.
inline uint32_t dither(int x, int y) { return ((y & 1) << 1 | (x & 1)) * 3 & 3; }    // 0, 3, 2, 1
inline uint32_t level(float l, int x, int y)
{
	const uint32_t v = (to_u8(l) + dither(x, y)) >> 2;
	return v > uint32_t(kLevels - 1) ? uint32_t(kLevels - 1) : v;
}

// c times the colour (0..255 each) per channel, alpha too: (c * (k + 1)) >> 8,
// which is exact at 0 and 255
inline uint32_t modulate(uint32_t c, uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
	const uint32_t cr = ((c & 0xFF) * (r + 1)) >> 8, cg = (((c >> 8) & 0xFF) * (g + 1)) >> 8;
	const uint32_t cb = (((c >> 16) & 0xFF) * (b + 1)) >> 8, ca = ((c >> 24) * (a + 1)) >> 8;
	return (ca << 24) | (cb << 16) | (cg << 8) | cr;
}

// c mixed toward the fog: c x f + fog x (256 - f), >> 8, f in 0..256
inline uint32_t fogged(uint32_t c, uint32_t fog, uint32_t f)
{
	const uint32_t g = 256 - f;
	uint32_t o = c & 0xFF000000u;
	for (int s = 0; s < 24; s += 8)
		o |= ((((c >> s) & 0xFF) * f + ((fog >> s) & 0xFF) * g) >> 8) << s;
	return o;
}
inline uint32_t fog_of(float f) { return f <= 0.0f ? 0u : f >= 256.0f ? 256u : uint32_t(f); }

// a + (b - a) x f / 256 on all four channels, two at a time (0x00FF00FF)
inline uint32_t lerp4(uint32_t a, uint32_t b, uint32_t f)
{
	const uint32_t g = 256 - f, M = 0x00FF00FFu;
	return ((((a & M) * g + (b & M) * f) >> 8) & M) | ((((a >> 8) & M) * g + ((b >> 8) & M) * f) & ~M);
}
inline uint32_t bilerp(uint32_t c00, uint32_t c10, uint32_t c01, uint32_t c11, uint32_t fu, uint32_t fv)
{
	return lerp4(lerp4(c00, c10, fu), lerp4(c01, c11, fu), fv);
}

// src over dst by the blend; `a` the source's alpha, 0..255
inline uint32_t blend(Blend mode, uint32_t src, uint32_t dst, uint32_t a)
{
	uint32_t o = 0;
	switch (mode)
	{
	case B_NONE: return src;
	case B_ALPHA:
		for (int s = 0; s < 24; s += 8)
			o |= ((((src >> s) & 0xFF) * (a + 1) + ((dst >> s) & 0xFF) * (256 - a - 1)) >> 8) << s;
		break;
	case B_ADD:
		for (int s = 0; s < 24; s += 8)
			o |= clamp255(((src >> s) & 0xFF) + ((dst >> s) & 0xFF)) << s;
		break;
	case B_MULT:
		for (int s = 0; s < 24; s += 8)
			o |= ((((src >> s) & 0xFF) * (((dst >> s) & 0xFF) + 1)) >> 8) << s;
		break;
	case B_PREMULT:
		for (int s = 0; s < 24; s += 8)
			o |= clamp255(((src >> s) & 0xFF) + ((((dst >> s) & 0xFF) * (256 - a - 1)) >> 8)) << s;
		break;
	}
	return 0xFF000000u | o;
}

// ---------------------------------------------------------------------------
//  The general span: every mode, every blend, a pixel at a time
// ---------------------------------------------------------------------------
void span_any(uint32_t *col, float *dep, const Tri &t, int y, int x0, int x1)
{
	const float fy = float(y);
	const bool dtest = t.flags & F_DEPTH_TEST, dwrite = t.flags & F_DEPTH_WRITE;
	const bool atest = t.flags & F_ALPHA_TEST, cwrite = t.flags & F_COLOR_WRITE;
	const bool warp = t.flags & F_WARP;
	const uint8_t *tile = static_cast<const uint8_t *>(t.tex);
	const uint32_t *rgba = static_cast<const uint32_t *>(t.tex);
	for (int x = x0; x < x1; ++x)
	{
		const float fx = float(x);
		const float iw = at(t.iw, fx, fy);
		if (dtest && iw < dep[x]) continue;
		uint32_t c;
		const uint32_t alpha = to_u8(at(t.a, fx, fy));
		if (t.mode == FLAT)
			c = t.lit[level(at(t.l, fx, fy), x, y) << 8 | t.flat];
		else
		{
			float uf, vf;
			if (warp) { uf = at(t.uw, fx, fy) / at(t.qu, fx, fy); vf = at(t.vw, fx, fy) / at(t.qv, fx, fy); }
			else { const float w = 1.0f / iw; uf = at(t.uw, fx, fy) * w; vf = at(t.vw, fx, fy) * w; }
			const int u = to_int(uf), v = to_int(vf);
			if (t.mode == TILE && g_filter)
			{
				// bilinear, as span_tile_rvv: the nearest decides the hole
				const float su = uf - 0.5f, sv = vf - 0.5f;
				const int u0 = int(__builtin_floorf(su)), v0 = int(__builtin_floorf(sv));
				const uint32_t fu = uint32_t((su - float(u0)) * 256.0f), fv = uint32_t((sv - float(v0)) * 256.0f);
				const int ua = u0 & 255, ub = (u0 + 1) & 255, va = (v0 & 255) << 8, vb = ((v0 + 1) & 255) << 8;
				uint32_t i00 = tile[va | ua], i10 = tile[va | ub], i01 = tile[vb | ua], i11 = tile[vb | ub];
				const uint32_t n = fv >= 128 ? (fu >= 128 ? i11 : i01) : (fu >= 128 ? i10 : i00);
				if (!n) continue;
				if (!i00) i00 = n;
				if (!i10) i10 = n;
				if (!i01) i01 = n;
				if (!i11) i11 = n;
				const uint32_t lv = level(at(t.l, fx, fy), x, y) << 8;
				c = bilerp(t.lit[lv | i00], t.lit[lv | i10], t.lit[lv | i01], t.lit[lv | i11], fu, fv);
			}
			else if (t.mode == TILE)
			{
				const uint8_t i = tile[((v & 255) << 8) | (u & 255)];
				if (!i) continue;                                   // the tile's hole
				c = t.lit[level(at(t.l, fx, fy), x, y) << 8 | i];
			}
			else
			{
				auto texel = [&](int tu, int tv) {
					tu = tu < 0 ? 0 : tu >= t.tw ? t.tw - 1 : tu;
					tv = tv < 0 ? 0 : tv >= t.th ? t.th - 1 : tv;
					return rgba[tv * t.tw + tu];
				};
				uint32_t tc;
				if (g_filter)
				{
					const float su = uf - 0.5f, sv = vf - 0.5f;
					const int u0 = int(__builtin_floorf(su)), v0 = int(__builtin_floorf(sv));
					const uint32_t fu = uint32_t((su - float(u0)) * 256.0f), fv = uint32_t((sv - float(v0)) * 256.0f);
					tc = bilerp(texel(u0, v0), texel(u0 + 1, v0), texel(u0, v0 + 1), texel(u0 + 1, v0 + 1), fu, fv);
				}
				else
					tc = texel(u, v);
				c = modulate(tc, to_u8(at(t.r, fx, fy)), to_u8(at(t.g, fx, fy)), to_u8(at(t.b, fx, fy)), alpha);
				if (atest && (c >> 24) < 128) continue;
			}
		}
		if (t.flags & F_FOG) c = fogged(c, t.fog, fog_of(at(t.f, fx, fy)));
		if (cwrite) col[x] = blend(t.blend, c, col[x], t.mode == RGBA ? c >> 24 : alpha);
		if (dwrite) dep[x] = iw;
	}
}

#if defined(__riscv_vector)
// ---------------------------------------------------------------------------
//  The vector spans
// ---------------------------------------------------------------------------
// A plane along a span, a lane a pixel: base + bx * lane
inline vfloat32m2_t vplane(float base, float bx, vfloat32m2_t lane, size_t vl)
{
	return __riscv_vfmacc_vf_f32m2(__riscv_vfmv_v_f_f32m2(base, vl), bx, lane, vl);
}

// 1/x: the 7-bit estimate and two Newton steps, ~21 bits -- far below a texel
// at 256, and a fraction of a divide's time
inline vfloat32m2_t vrecip(vfloat32m2_t x, size_t vl)
{
	vfloat32m2_t w = __riscv_vfrec7_v_f32m2(x, vl);
	w = __riscv_vfmul_vv_f32m2(w, __riscv_vfnmsac_vv_f32m2(__riscv_vfmv_v_f_f32m2(2.0f, vl), x, w, vl), vl);
	return __riscv_vfmul_vv_f32m2(w, __riscv_vfnmsac_vv_f32m2(__riscv_vfmv_v_f_f32m2(2.0f, vl), x, w, vl), vl);
}

// The texture's (u, v) at each lane, in texels, perspective-correct (or warped)
inline void vtexel_f(const Tri &t, float uw0, float vw0, float qu0, float qv0, vfloat32m2_t iw, vfloat32m2_t lane,
                     size_t vl, vfloat32m2_t &u, vfloat32m2_t &v)
{
	const vfloat32m2_t uw = vplane(uw0, t.uw.bx, lane, vl), vw = vplane(vw0, t.vw.bx, lane, vl);
	if (t.flags & F_WARP)
	{
		u = __riscv_vfmul_vv_f32m2(uw, vrecip(vplane(qu0, t.qu.bx, lane, vl), vl), vl);
		v = __riscv_vfmul_vv_f32m2(vw, vrecip(vplane(qv0, t.qv.bx, lane, vl), vl), vl);
	}
	else
	{
		const vfloat32m2_t w = vrecip(iw, vl);
		u = __riscv_vfmul_vv_f32m2(uw, w, vl);
		v = __riscv_vfmul_vv_f32m2(vw, w, vl);
	}
}

// ...as the texel it falls in (toward zero, as the scalar code)
inline void vtexel(const Tri &t, float uw0, float vw0, float qu0, float qv0, vfloat32m2_t iw, vfloat32m2_t lane,
                   size_t vl, vint32m2_t &u, vint32m2_t &v)
{
	vfloat32m2_t uf, vf;
	vtexel_f(t, uw0, vw0, qu0, qv0, iw, lane, vl, uf, vf);
	u = __riscv_vfcvt_rtz_x_f_v_i32m2(uf, vl);
	v = __riscv_vfcvt_rtz_x_f_v_i32m2(vf, vl);
}

// BILINEAR: the four texels around a sample at (u, v) (texel centres at +0.5) and
// its fractions 0..256 toward the right and the lower ones
inline void vbilin(vfloat32m2_t u, vfloat32m2_t v, size_t vl, vint32m2_t &u0, vint32m2_t &v0, vuint32m2_t &fu, vuint32m2_t &fv)
{
	const vfloat32m2_t su = __riscv_vfsub_vf_f32m2(u, 0.5f, vl), sv = __riscv_vfsub_vf_f32m2(v, 0.5f, vl);
	u0 = __riscv_vfcvt_x_f_v_i32m2_rm(su, __RISCV_FRM_RDN, vl);
	v0 = __riscv_vfcvt_x_f_v_i32m2_rm(sv, __RISCV_FRM_RDN, vl);
	const vfloat32m2_t du = __riscv_vfsub_vv_f32m2(su, __riscv_vfcvt_f_x_v_f32m2(u0, vl), vl);
	const vfloat32m2_t dv = __riscv_vfsub_vv_f32m2(sv, __riscv_vfcvt_f_x_v_f32m2(v0, vl), vl);
	fu = __riscv_vminu_vx_u32m2(__riscv_vfcvt_rtz_xu_f_v_u32m2(__riscv_vfmul_vf_f32m2(du, 256.0f, vl), vl), 256, vl);
	fv = __riscv_vminu_vx_u32m2(__riscv_vfcvt_rtz_xu_f_v_u32m2(__riscv_vfmul_vf_f32m2(dv, 256.0f, vl), vl), 256, vl);
}

// a + (b - a) x f / 256 on all four channels at once, a pair of them a multiply
// (0x00FF00FF: each in 16 bits, its products below 65536)
inline vuint32m2_t vlerp4(vuint32m2_t a, vuint32m2_t b, vuint32m2_t f, vuint32m2_t g, size_t vl)
{
	const uint32_t M = 0x00FF00FFu;
	const vuint32m2_t rb = __riscv_vand_vx_u32m2(__riscv_vsrl_vx_u32m2(__riscv_vmacc_vv_u32m2(
		__riscv_vmul_vv_u32m2(__riscv_vand_vx_u32m2(a, M, vl), g, vl), __riscv_vand_vx_u32m2(b, M, vl), f, vl), 8, vl), M, vl);
	const vuint32m2_t ga = __riscv_vand_vx_u32m2(__riscv_vmacc_vv_u32m2(
		__riscv_vmul_vv_u32m2(__riscv_vand_vx_u32m2(__riscv_vsrl_vx_u32m2(a, 8, vl), M, vl), g, vl),
		__riscv_vand_vx_u32m2(__riscv_vsrl_vx_u32m2(b, 8, vl), M, vl), f, vl), ~M, vl);
	return __riscv_vor_vv_u32m2(rb, ga, vl);
}

// The four corners blended: (c00, c10) and (c01, c11) along u, then along v
inline vuint32m2_t vbilerp(vuint32m2_t c00, vuint32m2_t c10, vuint32m2_t c01, vuint32m2_t c11, vuint32m2_t fu, vuint32m2_t fv, size_t vl)
{
	const vuint32m2_t gu = __riscv_vrsub_vx_u32m2(fu, 256, vl), gv = __riscv_vrsub_vx_u32m2(fv, 256, vl);
	return vlerp4(vlerp4(c00, c10, fu, gu, vl), vlerp4(c01, c11, fu, gu, vl), fv, gv, vl);
}

// The fog (F_FOG): c x f + fog x (256 - f), >> 8, the factor a plane over the span
inline vuint32m2_t vfog(const Tri &t, vuint32m2_t c, float f0, vfloat32m2_t lane, size_t vl)
{
	if (!(t.flags & F_FOG)) return c;
	const vfloat32m2_t ff = __riscv_vfmin_vf_f32m2(__riscv_vfmax_vf_f32m2(vplane(f0, t.f.bx, lane, vl), 0.0f, vl), 256.0f, vl);
	const vuint32m2_t fi = __riscv_vfcvt_rtz_xu_f_v_u32m2(ff, vl), gi = __riscv_vrsub_vx_u32m2(fi, 256, vl);
	return vlerp4(__riscv_vmv_v_x_u32m2(t.fog, vl), c, fi, gi, vl) ;
}

// A tile (or a flat face): opaque but for index 0, depth tested and written, no blend.
void span_tile_rvv(uint32_t *col, float *dep, const Tri &t, int y, int x0, int x1)
{
	const float fy = float(y), fx0 = float(x0);
	const uint8_t *tile = static_cast<const uint8_t *>(t.tex);
	const bool flat = t.mode == FLAT, filter = g_filter && !flat;
	float iw0 = at(t.iw, fx0, fy), uw0 = at(t.uw, fx0, fy), vw0 = at(t.vw, fx0, fy), l0 = at(t.l, fx0, fy);
	const bool warp = t.flags & F_WARP, fog = t.flags & F_FOG;
	float qu0 = warp ? at(t.qu, fx0, fy) : 0.0f, qv0 = warp ? at(t.qv, fx0, fy) : 0.0f;
	float f0 = fog ? at(t.f, fx0, fy) : 0.0f;
	const size_t vlmax = __riscv_vsetvlmax_e32m2();
	const vuint32m2_t id = __riscv_vid_v_u32m2(vlmax);
	const vfloat32m2_t lane = __riscv_vfcvt_f_xu_v_f32m2(id, vlmax);
	// this row's dither by the pixel's parity, starting at x0 (dither(): 0, 3 / 2, 1)
	const uint32_t d_even = dither(0, y), d_odd = dither(1, y);
	const vbool16_t odd = __riscv_vmsne_vx_u32m2_b16(__riscv_vand_vx_u32m2(id, 1, vlmax), uint32_t(x0 & 1), vlmax);
	const vuint32m2_t dith = __riscv_vmerge_vxm_u32m2(__riscv_vmv_v_x_u32m2(d_even, vlmax), d_odd, odd, vlmax);
	int x = x0;
	while (x < x1)
	{
		const size_t vl = __riscv_vsetvl_e32m2(size_t(x1 - x));
		const vfloat32m2_t iw = vplane(iw0, t.iw.bx, lane, vl);
		vbool16_t m = __riscv_vmfge_vv_f32m2_b16(iw, __riscv_vle32_v_f32m2(dep + x, vl), vl);
		// the level: the light (clamped to 0..255) plus the dither, its top 6 bits, << 8
		const vfloat32m2_t lf = __riscv_vfmin_vf_f32m2(__riscv_vfmax_vf_f32m2(vplane(l0, t.l.bx, lane, vl), 0.0f, vl), 255.0f, vl);
		vuint32m2_t lv = __riscv_vsrl_vx_u32m2(__riscv_vadd_vv_u32m2(__riscv_vfcvt_rtz_xu_f_v_u32m2(lf, vl), dith, vl), 2, vl);
		lv = __riscv_vsll_vx_u32m2(__riscv_vminu_vx_u32m2(lv, kLevels - 1, vl), 8, vl);
		// a colour from the lit palette: (level << 8 | index) * 4, where the mask says
		auto lit = [&](vuint32m2_t i, vbool16_t mm) {
			return __riscv_vluxei32_v_u32m2_m(mm, t.lit, __riscv_vsll_vx_u32m2(__riscv_vor_vv_u32m2(lv, i, vl), 2, vl), vl);
		};
		vuint32m2_t c;
		if (flat)
			c = lit(__riscv_vmv_v_x_u32m2(t.flat, vl), m);
		else if (!filter)
		{
			vint32m2_t u, v;
			vtexel(t, uw0, vw0, qu0, qv0, iw, lane, vl, u, v);
			// the texel's offset, ((v & 255) << 8) | (u & 255); the index, a byte gathered
			// there (only where the depth passed) and widened
			const vuint32m2_t off = __riscv_vor_vv_u32m2(
				__riscv_vsll_vx_u32m2(__riscv_vand_vx_u32m2(__riscv_vreinterpret_v_i32m2_u32m2(v), 255, vl), 8, vl),
				__riscv_vand_vx_u32m2(__riscv_vreinterpret_v_i32m2_u32m2(u), 255, vl), vl);
			const vuint32m2_t idx = __riscv_vzext_vf4_u32m2(__riscv_vluxei32_v_u8mf2_m(m, tile, off, vl), vl);
			m = __riscv_vmand_mm_b16(m, __riscv_vmsne_vx_u32m2_b16(idx, 0, vl), vl);
			c = lit(idx, m);
		}
		else
		{
			// BILINEAR: the four texels' indices; the nearest decides the hole (index
			// 0), and a hole among the other three takes the nearest's colour, so a
			// sprite's edge is not darkened by the black behind it
			vfloat32m2_t uf, vf;
			vtexel_f(t, uw0, vw0, qu0, qv0, iw, lane, vl, uf, vf);
			vint32m2_t bu0, bv0;
			vuint32m2_t bfu, bfv;
			vbilin(uf, vf, vl, bu0, bv0, bfu, bfv);
			const vuint32m2_t ua = __riscv_vand_vx_u32m2(__riscv_vreinterpret_v_i32m2_u32m2(bu0), 255, vl);
			const vuint32m2_t ub = __riscv_vand_vx_u32m2(__riscv_vadd_vx_u32m2(ua, 1, vl), 255, vl);
			const vuint32m2_t va = __riscv_vsll_vx_u32m2(__riscv_vand_vx_u32m2(__riscv_vreinterpret_v_i32m2_u32m2(bv0), 255, vl), 8, vl);
			const vuint32m2_t vb = __riscv_vand_vx_u32m2(__riscv_vadd_vx_u32m2(va, 256, vl), 0xFF00, vl);
			vuint32m2_t i00 = __riscv_vzext_vf4_u32m2(__riscv_vluxei32_v_u8mf2_m(m, tile, __riscv_vor_vv_u32m2(va, ua, vl), vl), vl);
			vuint32m2_t i10 = __riscv_vzext_vf4_u32m2(__riscv_vluxei32_v_u8mf2_m(m, tile, __riscv_vor_vv_u32m2(va, ub, vl), vl), vl);
			vuint32m2_t i01 = __riscv_vzext_vf4_u32m2(__riscv_vluxei32_v_u8mf2_m(m, tile, __riscv_vor_vv_u32m2(vb, ua, vl), vl), vl);
			vuint32m2_t i11 = __riscv_vzext_vf4_u32m2(__riscv_vluxei32_v_u8mf2_m(m, tile, __riscv_vor_vv_u32m2(vb, ub, vl), vl), vl);
			const vbool16_t right = __riscv_vmsgeu_vx_u32m2_b16(bfu, 128, vl), lower = __riscv_vmsgeu_vx_u32m2_b16(bfv, 128, vl);
			const vuint32m2_t top = __riscv_vmerge_vvm_u32m2(i00, i10, right, vl), bot = __riscv_vmerge_vvm_u32m2(i01, i11, right, vl);
			const vuint32m2_t nearest = __riscv_vmerge_vvm_u32m2(top, bot, lower, vl);
			m = __riscv_vmand_mm_b16(m, __riscv_vmsne_vx_u32m2_b16(nearest, 0, vl), vl);
			i00 = __riscv_vmerge_vvm_u32m2(i00, nearest, __riscv_vmseq_vx_u32m2_b16(i00, 0, vl), vl);
			i10 = __riscv_vmerge_vvm_u32m2(i10, nearest, __riscv_vmseq_vx_u32m2_b16(i10, 0, vl), vl);
			i01 = __riscv_vmerge_vvm_u32m2(i01, nearest, __riscv_vmseq_vx_u32m2_b16(i01, 0, vl), vl);
			i11 = __riscv_vmerge_vvm_u32m2(i11, nearest, __riscv_vmseq_vx_u32m2_b16(i11, 0, vl), vl);
			c = vbilerp(lit(i00, m), lit(i10, m), lit(i01, m), lit(i11, m), bfu, bfv, vl);
		}
		c = vfog(t, c, f0, lane, vl);
		__riscv_vse32_v_u32m2_m(m, col + x, c, vl);
		__riscv_vse32_v_f32m2_m(m, dep + x, iw, vl);
		x += int(vl);
		const float s = float(vl);
		iw0 += t.iw.bx * s;  uw0 += t.uw.bx * s;  vw0 += t.vw.bx * s;  l0 += t.l.bx * s;
		if (warp) { qu0 += t.qu.bx * s;  qv0 += t.qv.bx * s; }
		if (fog) f0 += t.f.bx * s;
	}
}

// Each 8-bit channel of c times k (k + 1 a lane, 32 bits wide): (ch * (k + 1)) >> 8
inline vuint32m2_t vmul_ch(vuint32m2_t c, int shift, vuint32m2_t k1, size_t vl)
{
	const vuint32m2_t ch = __riscv_vand_vx_u32m2(__riscv_vsrl_vx_u32m2(c, size_t(shift), vl), 0xFF, vl);
	return __riscv_vsrl_vx_u32m2(__riscv_vmul_vv_u32m2(ch, k1, vl), 8, vl);
}

inline vuint32m2_t vchannel(const Plane &p, float base, vfloat32m2_t lane, size_t vl)
{
	const vfloat32m2_t f = __riscv_vfmin_vf_f32m2(__riscv_vfmax_vf_f32m2(vplane(base, p.bx, lane, vl), 0.0f, vl), 255.0f, vl);
	return __riscv_vadd_vx_u32m2(__riscv_vfcvt_rtz_xu_f_v_u32m2(f, vl), 1, vl);             // k + 1
}

// An RGBA texture times the vertex colour; opaque (B_NONE) or alpha blended (B_ALPHA).
void span_rgba_rvv(uint32_t *col, float *dep, const Tri &t, int y, int x0, int x1)
{
	const float fy = float(y), fx0 = float(x0);
	const uint32_t *tex = static_cast<const uint32_t *>(t.tex);
	const bool dtest = t.flags & F_DEPTH_TEST, dwrite = t.flags & F_DEPTH_WRITE, atest = t.flags & F_ALPHA_TEST;
	const bool alpha = t.blend == B_ALPHA;
	float iw0 = at(t.iw, fx0, fy), uw0 = at(t.uw, fx0, fy), vw0 = at(t.vw, fx0, fy);
	float r0 = at(t.r, fx0, fy), g0 = at(t.g, fx0, fy), b0 = at(t.b, fx0, fy), a0 = at(t.a, fx0, fy);
	const size_t vlmax = __riscv_vsetvlmax_e32m2();
	const vfloat32m2_t lane = __riscv_vfcvt_f_xu_v_f32m2(__riscv_vid_v_u32m2(vlmax), vlmax);
	int x = x0;
	while (x < x1)
	{
		const size_t vl = __riscv_vsetvl_e32m2(size_t(x1 - x));
		const vfloat32m2_t iw = vplane(iw0, t.iw.bx, lane, vl);
		vbool16_t m = dtest ? __riscv_vmfge_vv_f32m2_b16(iw, __riscv_vle32_v_f32m2(dep + x, vl), vl)
		                    : __riscv_vmset_m_b16(vl);
		// the texel (or, filtered, the four around the sample), clamped to the texture
		const int tw1 = int(t.tw) - 1, th1 = int(t.th) - 1;
		auto texel = [&](vint32m2_t u, vint32m2_t v) {
			u = __riscv_vmin_vx_i32m2(__riscv_vmax_vx_i32m2(u, 0, vl), tw1, vl);
			v = __riscv_vmin_vx_i32m2(__riscv_vmax_vx_i32m2(v, 0, vl), th1, vl);
			return __riscv_vluxei32_v_u32m2_m(m, tex, __riscv_vsll_vx_u32m2(__riscv_vreinterpret_v_i32m2_u32m2(
				__riscv_vmacc_vx_i32m2(u, int(t.tw), v, vl)), 2, vl), vl);
		};
		vuint32m2_t c;
		if (g_filter)
		{
			vfloat32m2_t uf, vf;
			vtexel_f(t, uw0, vw0, 0.0f, 0.0f, iw, lane, vl, uf, vf);
			vint32m2_t u0, v0;
			vuint32m2_t fu, fv;
			vbilin(uf, vf, vl, u0, v0, fu, fv);
			const vint32m2_t u1 = __riscv_vadd_vx_i32m2(u0, 1, vl), v1 = __riscv_vadd_vx_i32m2(v0, 1, vl);
			c = vbilerp(texel(u0, v0), texel(u1, v0), texel(u0, v1), texel(u1, v1), fu, fv, vl);
		}
		else
		{
			vint32m2_t u, v;
			vtexel(t, uw0, vw0, 0.0f, 0.0f, iw, lane, vl, u, v);
			c = texel(u, v);
		}
		// times the vertex colour
		const vuint32m2_t r = vmul_ch(c, 0, vchannel(t.r, r0, lane, vl), vl);
		const vuint32m2_t g = vmul_ch(c, 8, vchannel(t.g, g0, lane, vl), vl);
		const vuint32m2_t b = vmul_ch(c, 16, vchannel(t.b, b0, lane, vl), vl);
		const vuint32m2_t a = vmul_ch(c, 24, vchannel(t.a, a0, lane, vl), vl);
		if (atest) m = __riscv_vmand_mm_b16(m, __riscv_vmsgeu_vx_u32m2_b16(a, 128, vl), vl);
		vuint32m2_t out;
		if (alpha)
		{
			// src * (a + 1) + dst * (255 - a), >> 8, a channel at a time
			const vuint32m2_t d = __riscv_vle32_v_u32m2(col + x, vl);
			const vuint32m2_t a1 = __riscv_vadd_vx_u32m2(a, 1, vl), ia = __riscv_vrsub_vx_u32m2(a, 255, vl);
			auto mix = [&](vuint32m2_t s, int shift) {
				const vuint32m2_t dc = __riscv_vand_vx_u32m2(__riscv_vsrl_vx_u32m2(d, size_t(shift), vl), 0xFF, vl);
				return __riscv_vsrl_vx_u32m2(__riscv_vmacc_vv_u32m2(__riscv_vmul_vv_u32m2(s, a1, vl), dc, ia, vl), 8, vl);
			};
			out = __riscv_vor_vv_u32m2(__riscv_vor_vv_u32m2(mix(r, 0), __riscv_vsll_vx_u32m2(mix(g, 8), 8, vl), vl),
			                           __riscv_vor_vx_u32m2(__riscv_vsll_vx_u32m2(mix(b, 16), 16, vl), 0xFF000000u, vl), vl);
		}
		else
			out = __riscv_vor_vv_u32m2(__riscv_vor_vv_u32m2(r, __riscv_vsll_vx_u32m2(g, 8, vl), vl),
			                           __riscv_vor_vv_u32m2(__riscv_vsll_vx_u32m2(b, 16, vl), __riscv_vsll_vx_u32m2(a, 24, vl), vl), vl);
		__riscv_vse32_v_u32m2_m(m, col + x, out, vl);
		if (dwrite) __riscv_vse32_v_f32m2_m(m, dep + x, iw, vl);
		x += int(vl);
		const float s = float(vl);
		iw0 += t.iw.bx * s;  uw0 += t.uw.bx * s;  vw0 += t.vw.bx * s;
		r0 += t.r.bx * s;  g0 += t.g.bx * s;  b0 += t.b.bx * s;  a0 += t.a.bx * s;
	}
}
#endif

// Which span draws a triangle's rows: the vector unit's where they fit
enum SpanKind { S_ANY, S_TILE, S_RGBA };

SpanKind kind_of(const Tri &t)
{
#if defined(__riscv_vector)
	if (!g_vector || !(t.flags & F_COLOR_WRITE)) return S_ANY;
	if ((t.mode == TILE || t.mode == FLAT) && t.blend == B_NONE &&
	    (t.flags & (F_DEPTH_TEST | F_DEPTH_WRITE)) == (F_DEPTH_TEST | F_DEPTH_WRITE))
		return S_TILE;
	if (t.mode == RGBA && (t.blend == B_NONE || t.blend == B_ALPHA) && !(t.flags & F_WARP))
		return S_RGBA;
#else
	(void)t;
#endif
	return S_ANY;
}

// The rows [y0, y1) of one triangle, into the band's scratch (its rows from band0)
void draw_tri(uint32_t *scol, float *sdep, int width, int band0, const Tri &t, int y0, int y1)
{
	const int ya = t.y0 > y0 ? t.y0 : y0, yb = t.y1 < y1 ? t.y1 : y1;
	if (ya >= yb) return;
	g_rows += uint64_t(yb - ya);
	// the edges: x at a row's centre, x[i] + (yc - y[i]) * s[i], for the rows in [lo[i], hi[i])
	const float *s = t.s, *lo = t.lo, *hi = t.hi;
	const SpanKind kind = kind_of(t);
	for (int y = ya; y < yb; ++y)
	{
		const float yc = float(y) + 0.5f;
		float xl = 1e30f, xr = -1e30f;
		for (int i = 0; i < 3; ++i)
		{
			if (yc < lo[i] || yc >= hi[i]) continue;
			const float xi = t.x[i] + (yc - t.y[i]) * s[i];
			if (xi < xl) xl = xi;
			if (xi > xr) xr = xi;
		}
		if (xl >= xr) continue;
		// pixels whose centres are in [xl, xr)
		int x0 = ceil_i(xl - 0.5f), x1 = ceil_i(xr - 0.5f);
		if (x0 < t.cx0) x0 = t.cx0;
		if (x1 > t.cx1) x1 = t.cx1;
		if (x0 >= x1) continue;
		++g_spans;
		g_span_px += uint64_t(x1 - x0);
		uint32_t *col = scol + size_t(y - band0) * width;
		float *dep = sdep + size_t(y - band0) * width;
#if defined(__riscv_vector)
		if (x1 - x0 >= kVectorMin)
		{
			if (kind == S_TILE) { span_tile_rvv(col, dep, t, y, x0, x1); continue; }
			if (kind == S_RGBA) { span_rgba_rvv(col, dep, t, y, x0, x1); continue; }
		}
#endif
		span_any(col, dep, t, y, x0, x1);
	}
}

}  // namespace

// THE BAND, IN CACHE: its rows are drawn into the thread's scratch (a few rows
// of colour and depth: the L1's), cleared there, and only the finished colour
// leaves it -- written once, to its rows of the destination. The depth never
// reaches memory at all.
void draw_band(const Frame &f, int y0, int y1, int worker)
{
	uint32_t *scol = f.scolor[worker];
	float *sdep = f.sdepth[worker];
	const size_t n = size_t(y1 - y0) * size_t(f.width);
	for (size_t i = 0; i < n; ++i) scol[i] = 0xFF000000u;          // black, as a clear would leave it
	memset(sdep, 0, n * sizeof(float));
	for (int k = 0; k < f.ncmds; ++k)
	{
		const Cmd &c = f.cmds[k];
		if (c.kind == C_TRI)
		{
			const Tri &t = f.tris[c.tri];
			if (t.y1 <= y0 || t.y0 >= y1 || t.cy1 <= y0 || t.cy0 >= y1) continue;
			const int a = t.cy0 > y0 ? t.cy0 : y0, b = t.cy1 < y1 ? t.cy1 : y1;
			draw_tri(scol, sdep, f.width, y0, t, a, b);
		}
		else
		{
			if (c.clear_color) for (size_t i = 0; i < n; ++i) scol[i] = c.color;
			if (c.clear_depth) memset(sdep, 0, n * sizeof(float));
		}
	}
	for (int y = y0; y < y1; ++y)
		memcpy(f.color + size_t(y) * size_t(f.stride), scol + size_t(y - y0) * f.width, size_t(f.width) * 4);
}

// THE SPAN BENCHMARK: the tile span over a synthetic tile and a wall going away,
// long and short, by the vector unit and by the scalar code; cycles at the X280's
// 1750 MHz (Porting.md 1b) from the microsecond clock (U-mode has no rdcycle here).
void bench(void (*log)(const char *))
{
	static uint8_t tile[65536];
	static uint32_t lit[kLevels * 256];
	for (int i = 0; i < 65536; ++i) tile[i] = uint8_t((i * 2654435761u) >> 24) | 1;
	for (int i = 0; i < kLevels * 256; ++i) lit[i] = 0xFF000000u | uint32_t(i * 0x010101);
	const int W = 512, H = 4;
	static uint32_t color[W * H];
	static float depth[W * H];
	Tri t{};
	t.mode = TILE; t.blend = B_NONE; t.flags = F_DEPTH_TEST | F_DEPTH_WRITE | F_COLOR_WRITE;
	t.tex = tile; t.lit = lit;
	t.iw = Plane{0.01f, 1e-6f, 0.0f};
	t.uw = Plane{0.0f, 0.0071f, 0.0f}; t.vw = Plane{0.0f, 0.0013f, 0.0f};
	t.l  = Plane{40.0f, 0.3f, 0.0f};
	char line[160];
	static const int lens[] = {480, 64, 16, 6};
	for (int len : lens)
		for (int vec = 0; vec < 2; ++vec)
		{
#if !defined(__riscv_vector)
			if (vec) continue;
#endif
			const int reps = 2000000 / len + 1;
			const uint64_t t0 = plat_time_us();
			for (int r = 0; r < reps; ++r)
			{
				memset(depth, 0, sizeof(float) * size_t(len));
#if defined(__riscv_vector)
				if (vec) { span_tile_rvv(color, depth, t, 0, 0, len); continue; }
#endif
				span_any(color, depth, t, 0, 0, len);
			}
			const uint64_t t1 = plat_time_us();
			snprintf(line, sizeof line, "raster: bench %s span of %d: %.1f cycles a pixel",
			         vec ? "vector" : "scalar", len, double(t1 - t0) * 1750.0 / double(reps) / double(len));
			log(line);
		}
}

}  // namespace ra
