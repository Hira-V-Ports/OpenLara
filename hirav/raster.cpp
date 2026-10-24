// raster.cpp -- OpenLara's picture on Hira-V: the rasterizer (Hira-V; not part of
// OpenLara). What it draws, and how a frame is split between threads: raster.h.
//
// A triangle, in one band of rows: each row's span from its three edges (pixel
// centres, top-left rule: a pixel is in when its centre is in, an edge shared by
// two triangles gives every pixel to exactly one), clipped to the scissor; along
// the span the planes give each pixel's 1/w, u/w, v/w, light and colour, so a
// row needs no set-up of its own and any band can start at any row.
//
// The spans most of a frame is made of -- a tile, opaque (index 0 the only hole),
// depth-tested and written, no blend -- are drawn by the vector unit (span_tile_rvv:
// 16 pixels a step at VLEN 512), the rest by the scalar code beside it; the two
// give the same pixels.
#include "raster.h"
#include <string.h>
#if defined(__riscv_vector)
#include <riscv_vector.h>
#endif

namespace ra {
namespace {

inline uint32_t clamp255(uint32_t v) { return v > 255 ? 255 : v; }

// c (RGBA8888, R low) times m (8.8 fixed, 256 = 1.0) per colour channel; alpha kept
inline uint32_t lit(uint32_t c, uint32_t m)
{
	const uint32_t r = clamp255(((c & 0xFF) * m) >> 8);
	const uint32_t g = clamp255((((c >> 8) & 0xFF) * m) >> 8);
	const uint32_t b = clamp255((((c >> 16) & 0xFF) * m) >> 8);
	return (c & 0xFF000000u) | (b << 16) | (g << 8) | r;
}

// c times the colour (r, g, b, a: 0..255 each) per channel, alpha too
inline uint32_t modulate(uint32_t c, uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
	const uint32_t cr = ((c & 0xFF) * r + 127) / 255, cg = (((c >> 8) & 0xFF) * g + 127) / 255;
	const uint32_t cb = (((c >> 16) & 0xFF) * b + 127) / 255, ca = ((c >> 24) * a + 127) / 255;
	return (ca << 24) | (cb << 16) | (cg << 8) | cr;
}

// src over dst by the blend; `a` the source's alpha, 0..255
inline uint32_t blend(Blend mode, uint32_t src, uint32_t dst, uint32_t a)
{
	switch (mode)
	{
	case B_NONE: return src;
	case B_ALPHA: {
		const uint32_t ia = 255 - a;
		uint32_t o = 0;
		for (int s = 0; s < 24; s += 8)
			o |= ((((src >> s) & 0xFF) * a + ((dst >> s) & 0xFF) * ia + 127) / 255) << s;
		return 0xFF000000u | o;
	}
	case B_ADD: {
		uint32_t o = 0;
		for (int s = 0; s < 24; s += 8)
			o |= clamp255(((src >> s) & 0xFF) + ((dst >> s) & 0xFF)) << s;
		return 0xFF000000u | o;
	}
	case B_MULT: {
		uint32_t o = 0;
		for (int s = 0; s < 24; s += 8)
			o |= ((((src >> s) & 0xFF) * ((dst >> s) & 0xFF) + 127) / 255) << s;
		return 0xFF000000u | o;
	}
	case B_PREMULT: {
		const uint32_t ia = 255 - a;
		uint32_t o = 0;
		for (int s = 0; s < 24; s += 8)
			o |= clamp255(((src >> s) & 0xFF) + (((dst >> s) & 0xFF) * ia + 127) / 255) << s;
		return 0xFF000000u | o;
	}
	}
	return src;
}

inline float at(const Plane &p, float x, float y) { return p.a + p.bx * x + p.by * y; }

inline int to_int(float f) { return int(f); }                    // toward zero: the texel wraps below
inline uint32_t to_u8(float f) { return f <= 0.0f ? 0u : f >= 255.0f ? 255u : uint32_t(f); }

// ---------------------------------------------------------------------------
//  The general span: every mode, every blend
// ---------------------------------------------------------------------------
void span_any(const Frame &f, const Tri &t, int y, int x0, int x1)
{
	uint32_t *col = f.color + size_t(y) * f.width;
	float *dep = f.depth + size_t(y) * f.width;
	const float fy = float(y);
	const bool dtest = t.flags & F_DEPTH_TEST, dwrite = t.flags & F_DEPTH_WRITE;
	const bool atest = t.flags & F_ALPHA_TEST, cwrite = t.flags & F_COLOR_WRITE;
	float iw = at(t.iw, float(x0), fy), uw = at(t.uw, float(x0), fy), vw = at(t.vw, float(x0), fy);
	float l = at(t.l, float(x0), fy), r = at(t.r, float(x0), fy), g = at(t.g, float(x0), fy);
	float b = at(t.b, float(x0), fy), a = at(t.a, float(x0), fy);
	const bool warp = t.flags & F_WARP;
	float qu = warp ? at(t.qu, float(x0), fy) : 0.0f, qv = warp ? at(t.qv, float(x0), fy) : 0.0f;
	const float dqu = warp ? t.qu.bx : 0.0f, dqv = warp ? t.qv.bx : 0.0f;
	const uint8_t *tile = static_cast<const uint8_t *>(t.tex);
	const uint32_t *rgba = static_cast<const uint32_t *>(t.tex);
	for (int x = x0; x < x1; ++x, iw += t.iw.bx, uw += t.uw.bx, vw += t.vw.bx, l += t.l.bx,
	     r += t.r.bx, g += t.g.bx, b += t.b.bx, a += t.a.bx, qu += dqu, qv += dqv)
	{
		if (dtest && iw < dep[x]) continue;
		uint32_t c;
		const uint32_t alpha = to_u8(a);
		if (t.mode == FLAT)
			c = lit(t.pal[t.flat], t.shade[to_u8(l)]);
		else
		{
			int u, v;
			if (warp) { u = to_int(uw / qu); v = to_int(vw / qv); }
			else { const float w = 1.0f / iw; u = to_int(uw * w); v = to_int(vw * w); }
			if (t.mode == TILE)
			{
				const uint8_t i = tile[((v & 255) << 8) | (u & 255)];
				if (!i) continue;                                   // the tile's hole
				c = lit(t.pal[i], t.shade[to_u8(l)]);
			}
			else
			{
				const int tu = u < 0 ? 0 : u >= t.tw ? t.tw - 1 : u, tv = v < 0 ? 0 : v >= t.th ? t.th - 1 : v;
				c = modulate(rgba[tv * t.tw + tu], to_u8(r), to_u8(g), to_u8(b), alpha);
				if (atest && (c >> 24) < 128) continue;
			}
		}
		if (cwrite)
		{
			const uint32_t sa = t.mode == RGBA ? c >> 24 : alpha;
			col[x] = blend(t.blend, c, col[x], sa);
		}
		if (dwrite) dep[x] = iw;
	}
}

// ---------------------------------------------------------------------------
//  The common span: a tile, opaque, depth tested and written
// ---------------------------------------------------------------------------
void span_tile(const Frame &f, const Tri &t, int y, int x0, int x1)
{
	uint32_t *col = f.color + size_t(y) * f.width;
	float *dep = f.depth + size_t(y) * f.width;
	const float fy = float(y);
	const uint8_t *tile = static_cast<const uint8_t *>(t.tex);
	const uint32_t *pal = t.pal;
	const uint16_t *shade = t.shade;
	const bool warp = t.flags & F_WARP;
	float iw = at(t.iw, float(x0), fy), uw = at(t.uw, float(x0), fy), vw = at(t.vw, float(x0), fy);
	float l = at(t.l, float(x0), fy);
	float qu = warp ? at(t.qu, float(x0), fy) : 1.0f, qv = warp ? at(t.qv, float(x0), fy) : 1.0f;
	const float dqu = warp ? t.qu.bx : 0.0f, dqv = warp ? t.qv.bx : 0.0f;
	for (int x = x0; x < x1; ++x, iw += t.iw.bx, uw += t.uw.bx, vw += t.vw.bx, l += t.l.bx, qu += dqu, qv += dqv)
	{
		if (iw < dep[x]) continue;
		int u, v;
		if (warp) { u = to_int(uw / qu); v = to_int(vw / qv); }
		else { const float w = 1.0f / iw; u = to_int(uw * w); v = to_int(vw * w); }
		const uint8_t i = tile[((v & 255) << 8) | (u & 255)];
		if (!i) continue;
		col[x] = lit(pal[i], shade[to_u8(l)]);
		dep[x] = iw;
	}
}

#if defined(__riscv_vector)
// span_tile, by the vector unit: a step is as many pixels as an m2 group of e32
// holds (32 at VLEN 512). The same arithmetic as span_tile, lane by lane: the
// planes stepped by the lane's index, the depth test and the tile's hole as one
// mask, the texel and palette fetches as gathers, the light as a widening
// multiply. The scalar span's, to within the rounding of stepping a plane by a
// lane's index rather than one pixel at a time.
void span_tile_rvv(const Frame &f, const Tri &t, int y, int x0, int x1)
{
	uint32_t *col = f.color + size_t(y) * f.width;
	float *dep = f.depth + size_t(y) * f.width;
	const float fy = float(y);
	const uint8_t *tile = static_cast<const uint8_t *>(t.tex);
	const uint32_t *pal = t.pal;
	const uint16_t *shade = t.shade;
	const bool warp = t.flags & F_WARP;
	float iw0 = at(t.iw, float(x0), fy), uw0 = at(t.uw, float(x0), fy), vw0 = at(t.vw, float(x0), fy);
	float l0 = at(t.l, float(x0), fy);
	float qu0 = warp ? at(t.qu, float(x0), fy) : 0.0f, qv0 = warp ? at(t.qv, float(x0), fy) : 0.0f;
	const size_t vlmax = __riscv_vsetvlmax_e32m2();
	const vfloat32m2_t lane = __riscv_vfcvt_f_xu_v_f32m2(__riscv_vid_v_u32m2(vlmax), vlmax);
	int x = x0;
	while (x < x1)
	{
		const size_t vl = __riscv_vsetvl_e32m2(size_t(x1 - x));
		const vfloat32m2_t iw = __riscv_vfmacc_vf_f32m2(__riscv_vfmv_v_f_f32m2(iw0, vl), t.iw.bx, lane, vl);
		const vfloat32m2_t zb = __riscv_vle32_v_f32m2(dep + x, vl);
		vbool16_t m = __riscv_vmfge_vv_f32m2_b16(iw, zb, vl);
		const vfloat32m2_t uw = __riscv_vfmacc_vf_f32m2(__riscv_vfmv_v_f_f32m2(uw0, vl), t.uw.bx, lane, vl);
		const vfloat32m2_t vw = __riscv_vfmacc_vf_f32m2(__riscv_vfmv_v_f_f32m2(vw0, vl), t.vw.bx, lane, vl);
		vint32m2_t u, v;
		if (warp)
		{
			const vfloat32m2_t qu = __riscv_vfmacc_vf_f32m2(__riscv_vfmv_v_f_f32m2(qu0, vl), t.qu.bx, lane, vl);
			const vfloat32m2_t qv = __riscv_vfmacc_vf_f32m2(__riscv_vfmv_v_f_f32m2(qv0, vl), t.qv.bx, lane, vl);
			u = __riscv_vfcvt_rtz_x_f_v_i32m2(__riscv_vfdiv_vv_f32m2(uw, qu, vl), vl);
			v = __riscv_vfcvt_rtz_x_f_v_i32m2(__riscv_vfdiv_vv_f32m2(vw, qv, vl), vl);
		}
		else
		{
			const vfloat32m2_t w = __riscv_vfrdiv_vf_f32m2(iw, 1.0f, vl);
			u = __riscv_vfcvt_rtz_x_f_v_i32m2(__riscv_vfmul_vv_f32m2(uw, w, vl), vl);
			v = __riscv_vfcvt_rtz_x_f_v_i32m2(__riscv_vfmul_vv_f32m2(vw, w, vl), vl);
		}
		// the texel's offset: ((v & 255) << 8) | (u & 255)
		const vuint32m2_t off = __riscv_vor_vv_u32m2(
			__riscv_vsll_vx_u32m2(__riscv_vand_vx_u32m2(__riscv_vreinterpret_v_i32m2_u32m2(v), 255, vl), 8, vl),
			__riscv_vand_vx_u32m2(__riscv_vreinterpret_v_i32m2_u32m2(u), 255, vl), vl);
		// the index: a byte gathered at each offset (masked: a lane that fails the
		// depth test reads nothing), widened to a word
		const vuint8mf2_t idx8 = __riscv_vluxei32_v_u8mf2_m(m, tile, off, vl);
		const vuint32m2_t idx = __riscv_vzext_vf4_u32m2(idx8, vl);
		m = __riscv_vmand_mm_b16(m, __riscv_vmsne_vx_u32m2_b16(idx, 0, vl), vl);
		// the palette's colour, and the light's multiplier
		const vuint32m2_t c = __riscv_vluxei32_v_u32m2_m(m, pal, __riscv_vsll_vx_u32m2(idx, 2, vl), vl);
		const vfloat32m2_t lf = __riscv_vfmacc_vf_f32m2(__riscv_vfmv_v_f_f32m2(l0, vl), t.l.bx, lane, vl);
		// to_u8: clamped to 0..255, toward zero
		const vuint32m2_t li = __riscv_vfcvt_rtz_xu_f_v_u32m2(
			__riscv_vfmin_vf_f32m2(__riscv_vfmax_vf_f32m2(lf, 0.0f, vl), 255.0f, vl), vl);
		const vuint32m2_t mul = __riscv_vzext_vf2_u32m2(
			__riscv_vluxei32_v_u16m1_m(m, shade, __riscv_vsll_vx_u32m2(li, 1, vl), vl), vl);
		// each channel: min(255, (ch * mul) >> 8)
		const vuint32m2_t r = __riscv_vminu_vx_u32m2(__riscv_vsrl_vx_u32m2(__riscv_vmul_vv_u32m2(__riscv_vand_vx_u32m2(c, 0xFF, vl), mul, vl), 8, vl), 255, vl);
		const vuint32m2_t g = __riscv_vminu_vx_u32m2(__riscv_vsrl_vx_u32m2(__riscv_vmul_vv_u32m2(__riscv_vand_vx_u32m2(__riscv_vsrl_vx_u32m2(c, 8, vl), 0xFF, vl), mul, vl), 8, vl), 255, vl);
		const vuint32m2_t b = __riscv_vminu_vx_u32m2(__riscv_vsrl_vx_u32m2(__riscv_vmul_vv_u32m2(__riscv_vand_vx_u32m2(__riscv_vsrl_vx_u32m2(c, 16, vl), 0xFF, vl), mul, vl), 8, vl), 255, vl);
		const vuint32m2_t out = __riscv_vor_vv_u32m2(
			__riscv_vor_vv_u32m2(__riscv_vand_vx_u32m2(c, 0xFF000000u, vl), __riscv_vsll_vx_u32m2(b, 16, vl), vl),
			__riscv_vor_vv_u32m2(__riscv_vsll_vx_u32m2(g, 8, vl), r, vl), vl);
		__riscv_vse32_v_u32m2_m(m, col + x, out, vl);
		__riscv_vse32_v_f32m2_m(m, dep + x, iw, vl);
		x += int(vl);
		iw0 += t.iw.bx * float(vl);
		uw0 += t.uw.bx * float(vl);
		vw0 += t.vw.bx * float(vl);
		l0 += t.l.bx * float(vl);
		qu0 += warp ? t.qu.bx * float(vl) : 0.0f;
		qv0 += warp ? t.qv.bx * float(vl) : 0.0f;
	}
}
#endif

// The rows [y0, y1) of one triangle
void draw_tri(const Frame &f, const Tri &t, int y0, int y1)
{
	const int ya = t.y0 > y0 ? t.y0 : y0, yb = t.y1 < y1 ? t.y1 : y1;
	if (ya >= yb) return;
	// the edges: x at a row's centre, x[i] + (yc - y[i]) * s[i], for the rows between y[i] and y[j]
	float s[3], lo[3], hi[3];
	for (int i = 0; i < 3; ++i)
	{
		const int j = i == 2 ? 0 : i + 1;
		const float dy = t.y[j] - t.y[i];
		s[i] = dy != 0.0f ? (t.x[j] - t.x[i]) / dy : 0.0f;
		lo[i] = t.y[i] < t.y[j] ? t.y[i] : t.y[j];
		hi[i] = t.y[i] < t.y[j] ? t.y[j] : t.y[i];
	}
	const bool common = t.mode == TILE && t.blend == B_NONE &&
	                    (t.flags & (F_DEPTH_TEST | F_DEPTH_WRITE | F_COLOR_WRITE)) == (F_DEPTH_TEST | F_DEPTH_WRITE | F_COLOR_WRITE);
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
		int x0 = int(__builtin_ceilf(xl - 0.5f)), x1 = int(__builtin_ceilf(xr - 0.5f));
		if (x0 < t.cx0) x0 = t.cx0;
		if (x1 > t.cx1) x1 = t.cx1;
		if (x0 >= x1) continue;
#if defined(__riscv_vector)
		if (common) { span_tile_rvv(f, t, y, x0, x1); continue; }
#else
		if (common) { span_tile(f, t, y, x0, x1); continue; }
#endif
		span_any(f, t, y, x0, x1);
	}
}

}  // namespace

void draw_band(const Frame &f, int y0, int y1)
{
	for (int k = 0; k < f.ncmds; ++k)
	{
		const Cmd &c = f.cmds[k];
		if (c.kind == C_TRI)
		{
			const Tri &t = f.tris[c.tri];
			if (t.y1 <= y0 || t.y0 >= y1 || t.cy1 <= y0 || t.cy0 >= y1) continue;
			const int a = t.cy0 > y0 ? t.cy0 : y0, b = t.cy1 < y1 ? t.cy1 : y1;
			draw_tri(f, t, a, b);
		}
		else
		{
			for (int y = y0; y < y1; ++y)
			{
				if (c.clear_color)
				{
					uint32_t *row = f.color + size_t(y) * f.width;
					for (int x = 0; x < f.width; ++x) row[x] = c.color;
				}
				if (c.clear_depth) memset(f.depth + size_t(y) * f.width, 0, size_t(f.width) * sizeof(float));
			}
		}
	}
}

// For the frontend's self-test: the scalar common span and the vector one, over
// the same row (into two copies of it).
void check_span(const Frame &f, const Tri &t, int y, int x0, int x1, bool vector)
{
#if defined(__riscv_vector)
	if (vector) { span_tile_rvv(f, t, y, x0, x1); return; }
#endif
	(void)vector;
	span_tile(f, t, y, x0, x1);
}

}  // namespace ra
