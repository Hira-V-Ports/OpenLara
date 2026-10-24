// raster.cpp -- OpenLara's picture on Hira-V: the rasterizer (Hira-V; not part of
// OpenLara). What it draws, and how a frame is split between threads: raster.h.
//
// A triangle, in one band of rows: each row's span from its three edges (pixel
// centres, top-left rule: a pixel is in when its centre is in, so an edge shared
// by two triangles gives every pixel to exactly one), clipped to the scissor;
// at each pixel the planes give its 1/w, u/w, v/w, light and colour, so nothing
// is carried from one pixel, row or band to the next.
//
// THE VECTOR UNIT, AS MEASURED (the `bench` setting): its datapath is 256 bits, so
// an instruction on an m2 group of e32 (32 lanes at VLEN 512) takes 4 cycles,
// chained to the one before it at no more cost; a gather costs 2.2 cycles an
// element, a scatter 6.8, a load or store of 32 in a row 6 or 7 in all. So a
// step of the pipeline costs its instructions, four cycles each, and its gathers
// -- whether it has 32 pixels or one. Hence:
//
// THE PIXELS OF A TRIANGLE IN A BAND, ALL AT ONCE. Not row by row (a row of a
// triangle is ~25 pixels, and most steps would be part-empty): every pixel the
// triangle covers in the band goes into a LIST (its x and row, one word), with its
// colour and depth copied in from the band's rows (a run at a time, loads and
// stores in a row); the pipeline runs over the list 32 pixels a step; the results
// go back. A triangle with fewer than kVectorMin pixels in the band is drawn by the
// scalar code, pixel() -- the same steps, one pixel at a time.
//
// AND AS FEW INSTRUCTIONS AS WILL DO: the bilinear blend a byte at a time (four
// 7-bit weights, widening multiply-adds); a tile's texels in pairs (two gathers a
// sample); a hole's colour its neighbours' (no fix-up at the edges: the alpha is
// filtered and tested); a texel's place and fraction from one conversion to fixed
// point; 1/w from the 7-bit estimate and one Newton step. A filtered, mip-mapped
// tile's pixel is ~23 cycles on a long row (bench()), against ~36 before.
//
// THE MIP LEVEL is the texture's rate of change at a pixel, in texels: the
// geometric mean of its rates across and down the screen, rounded down to a level
// (mip_level()) -- one for a triangle in a band, from the middle of it (draw_tri()).
#include "raster.h"
#include "plat.h"
#include "vmath.h"
#include <math.h>
#include <string.h>
#include <stdio.h>
#if defined(__riscv_vector)
#include <riscv_vector.h>
#endif

namespace ra {

bool g_vector = true;
bool g_filter = true;
int g_mip_max = 4;
int g_prof = 0;
bool g_fake_tex = false;
uint32_t g_hist[11];

namespace {

constexpr int kVectorMin = 4;             // pixels of a triangle in a band, at least, for the vector unit
int vector_min = kVectorMin;              // (the benchmark's to change)
constexpr int kStep = 32;                 // pixels a step of the vector pipeline
constexpr int kList = 512;                // pixels listed before the pipeline runs over them
constexpr int kXBias = 4096;              // a listed pixel's x (in the triangle's own place: a row
                                          // shifted under water may put it left of 0), + this

// ceil and floor, inline (the X280 has no instruction for them, and a call costs more)
inline int ceil_i(float f) { const int i = int(f); return i + (f > float(i)); }
inline int floor_i(float f) { const int i = int(f); return i - (f < float(i)); }
inline uint32_t clamp255(uint32_t v) { return v > 255 ? 255 : v; }
inline float at(const Plane &p, float x, float y) { return p.a + p.bx * x + p.by * y; }
inline uint32_t to_u8(float f) { return f <= 0.0f ? 0u : f >= 255.0f ? 255u : uint32_t(f); }

// THE MIP LEVEL at a pixel: log2 of the texture's rate of change there (in texels
// a pixel), rounded down. The rate is the geometric mean of the two directions'
// (across, ax = (du/dx)^2 + (dv/dx)^2, and down, ay), not GL's larger of them: a
// floor seen low, squeezed down the screen, keeps its detail across it (a little
// more shimmer for it). log2(rho) = log2(ax ay) / 4: level k for ax ay in
// [2^4k, 2^(4k+4)), read off the product's exponent. u = U / D (D: 1/w, or the
// warp's own divisor), so du/dx = (U_x - u D_x) / D.
int mip_level(const Tri &t, float fx, float fy)
{
	if (t.mode != TILE || g_mip_max <= 0) return 0;
	const bool warp = t.flags & F_WARP;
	const Plane &pu = warp ? t.qu : t.iw, &pv = warp ? t.qv : t.iw;
	const float Du = at(pu, fx, fy), Dv = at(pv, fx, fy);
	if (Du <= 0.0f || Dv <= 0.0f) return 0;
	const float wu = 1.0f / Du, wv = 1.0f / Dv;
	const float u = at(t.uw, fx, fy) * wu, v = at(t.vw, fx, fy) * wv;
	const float dudx = (t.uw.bx - u * pu.bx) * wu, dudy = (t.uw.by - u * pu.by) * wu;
	const float dvdx = (t.vw.bx - v * pv.bx) * wv, dvdy = (t.vw.by - v * pv.by) * wv;
	const float ax = dudx * dudx + dvdx * dvdx, ay = dudy * dudy + dvdy * dvdy;
	union { float f; uint32_t u; } b = { ax * ay };
	const int k = (int((b.u >> 23) & 0xFF) - 127) >> 2;
	return k <= 0 ? 0 : k > g_mip_max ? g_mip_max : k;
}

// The four texels around a sample blended a byte at a time: weights of 7 bits
// (fu, fv in 0..127 toward the right and the lower), their sum 128
inline uint32_t bilin(uint32_t c00, uint32_t c10, uint32_t c01, uint32_t c11, uint32_t fu, uint32_t fv)
{
	const uint32_t gu = 128 - fu, gv = 128 - fv;
	const uint32_t w00 = (gu * gv) >> 7, w10 = (fu * gv) >> 7, w01 = (gu * fv) >> 7, w11 = 128 - w00 - w10 - w01;
	uint32_t o = 0;
	for (int s = 0; s < 32; s += 8)
		o |= ((((c00 >> s) & 0xFF) * w00 + ((c10 >> s) & 0xFF) * w10 + ((c01 >> s) & 0xFF) * w01 + ((c11 >> s) & 0xFF) * w11) >> 7) << s;
	return o;
}

// a toward b by f/128 a byte at a time, f in 0..128
inline uint32_t lerp_b(uint32_t a, uint32_t b, uint32_t f)
{
	uint32_t o = 0;
	for (int s = 0; s < 32; s += 8)
		o |= ((((a >> s) & 0xFF) * (128 - f) + ((b >> s) & 0xFF) * f) >> 7) << s;
	return o;
}

// a + (b - a) x f / 256 on all four channels, two at a time (0x00FF00FF)
inline uint32_t lerp4(uint32_t a, uint32_t b, uint32_t f)
{
	const uint32_t g = 256 - f, M = 0x00FF00FFu;
	return ((((a & M) * g + (b & M) * f) >> 8) & M) | ((((a >> 8) & M) * g + ((b >> 8) & M) * f) & ~M);
}

// c times the colour (0..255 each) per channel, alpha too: (c * (k + 1)) >> 8,
// which is exact at 0 and 255
inline uint32_t modulate(uint32_t c, uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
	const uint32_t cr = ((c & 0xFF) * (r + 1)) >> 8, cg = (((c >> 8) & 0xFF) * (g + 1)) >> 8;
	const uint32_t cb = (((c >> 16) & 0xFF) * (b + 1)) >> 8, ca = ((c >> 24) * (a + 1)) >> 8;
	return (ca << 24) | (cb << 16) | (cg << 8) | cr;
}

// c lit: each channel x its light / 128, at most 255 (the alpha x 1)
inline uint32_t lit(const Tri &t, uint32_t c, uint32_t l)
{
	uint32_t m[3] = { l, l, l };
	if (t.flags & F_TINT)
		for (int i = 0; i < 3; ++i) m[i] = (l * t.tint[i]) >> 8;
	uint32_t o = c & 0xFF000000u;
	for (int i = 0; i < 3; ++i) o |= clamp255((((c >> (8 * i)) & 0xFF) * m[i]) >> 7) << (8 * i);
	return o;
}

// how much of the picture the fog leaves, 0..128
inline uint32_t fog_of(float f) { return f <= 0.0f ? 0u : f >= 256.0f ? 128u : uint32_t(f) >> 1; }

// src over dst by the blend; `a` the source's alpha, 0..255; opaque
inline uint32_t blend(Blend mode, uint32_t src, uint32_t dst, uint32_t a)
{
	uint32_t o = 0;
	switch (mode)
	{
	case B_NONE: return src;
	case B_ALPHA:
		return 0xFF000000u | lerp4(dst, src, a + 1);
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
			o |= clamp255(((src >> s) & 0xFF) + ((((dst >> s) & 0xFF) * (255 - a)) >> 8)) << s;
		break;
	}
	return 0xFF000000u | o;
}

// ---------------------------------------------------------------------------
//  One pixel, by the scalar code: what the vector pipeline does, as it does it
// ---------------------------------------------------------------------------
void pixel(const Tri &t, uint32_t *col, float *dep, int x, int y, int level)
{
	const float fx = float(x), fy = float(y);
	const float iw = at(t.iw, fx, fy), dz = (t.flags & F_ZDEPTH) ? at(t.dz, fx, fy) : iw;
	if ((t.flags & F_DEPTH_TEST) && dz < *dep) return;
	uint32_t c, alpha = to_u8(at(t.a, fx, fy));
	if (t.mode != FLAT)
	{
		// the texture's (u, v) in texels: perspective-correct, or warped
		float uf, vf;
		if (t.flags & F_WARP) { uf = at(t.uw, fx, fy) / at(t.qu, fx, fy); vf = at(t.vw, fx, fy) / at(t.qv, fx, fy); }
		else { const float w = 1.0f / iw; uf = at(t.uw, fx, fy) * w; vf = at(t.vw, fx, fy) * w; }
		const float ufr = uf, vfr = vf;            // (before the ripple: the next frame's takes its offset)
		if ((t.fx & (FX_RIPPLE | FX_SWIM)) && t.mode == TILE)
		{
			const float u0 = uf, amp = (t.fx & FX_SWIM) ? at(t.ww, fx, fy) : 1.5f;
			uf += amp * sinf(vf * 0.19634954f + t.time * 2.0f);
			vf += amp * sinf(u0 * 0.19634954f + t.time * 2.6f);
		}
		if (t.mode == TILE)
		{
			// kept inside the face's texture (run_rvv())
			const float inset = 0.5f * float((1 << level) - 1);
			float ulo = t.u0 + inset, uhi = t.u1 - inset, vlo = t.v0 + inset, vhi = t.v1 - inset;
			if (ulo > uhi) ulo = uhi = 0.5f * (t.u0 + t.u1);
			if (vlo > vhi) vlo = vhi = 0.5f * (t.v0 + t.v1);
			uf = uf < ulo ? ulo : uf > uhi ? uhi : uf;
			vf = vf < vlo ? vlo : vf > vhi ? vhi : vf;
		}
		// in fixed point, 7 bits of fraction; for filtering, from the texel centres
		const float k = 128.0f / float(1 << level), h = g_filter ? 64.0f : 0.0f;
		const int iu = floor_i(uf * k - h), iv = floor_i(vf * k - h);
		const int u0 = iu >> 7, v0 = iv >> 7;
		const uint32_t fu = uint32_t(iu & 127), fv = uint32_t(iv & 127);
		if (t.mode == RGBA)
		{
			const uint32_t *rgba = static_cast<const uint32_t *>(t.tex);
			auto texel = [&](int tu, int tv) {
				tu = tu < 0 ? 0 : tu >= t.tw ? t.tw - 1 : tu;
				tv = tv < 0 ? 0 : tv >= t.th ? t.th - 1 : tv;
				return rgba[tv * t.tw + tu];
			};
			const uint32_t tc = g_filter ? bilin(texel(u0, v0), texel(u0 + 1, v0), texel(u0, v0 + 1), texel(u0 + 1, v0 + 1), fu, fv)
			                             : texel(u0, v0);
			c = modulate(tc, to_u8(at(t.r, fx, fy)), to_u8(at(t.g, fx, fy)), to_u8(at(t.b, fx, fy)), alpha);
			if ((t.flags & F_ALPHA_TEST) && (c >> 24) < 128) return;
			alpha = c >> 24;
		}
		else
		{
			const uint64_t *lv = static_cast<const Mip *>(t.tex)->level[level];
			const int sh = 8 - level, msk = (256 >> level) - 1;
			auto sample = [&](int su0, int sv0, uint32_t sfu, uint32_t sfv) {
				const uint64_t top = lv[((sv0 & msk) << sh) | (su0 & msk)];
				if (!g_filter) return uint32_t(top);
				const uint64_t bot = lv[(((sv0 & msk) + 1) << sh) | (su0 & msk)];   // (the level's last row is its first again)
				return bilin(uint32_t(top), uint32_t(top >> 32), uint32_t(bot), uint32_t(bot >> 32), sfu, sfv);
			};
			c = sample(u0, v0, fu, fv);
			if (t.fx & FX_FADE)
			{
				// the next frame, mixed in (run_rvv())
				const bool warp = t.flags & F_WARP;
				float u2 = warp ? at(t.uw2, fx, fy) / at(t.qu, fx, fy) : at(t.uw2, fx, fy) / iw;
				float v2 = warp ? at(t.vw2, fx, fy) / at(t.qv, fx, fy) : at(t.vw2, fx, fy) / iw;
				u2 += uf - ufr;  v2 += vf - vfr;           // (the ripple's offset, as the frame's)
				const float inset = 0.5f * float((1 << level) - 1);
				float lo = t.u0b + inset, hi = t.u1b - inset;
				if (lo > hi) lo = hi = 0.5f * (t.u0b + t.u1b);
				u2 = u2 < lo ? lo : u2 > hi ? hi : u2;
				lo = t.v0b + inset;  hi = t.v1b - inset;
				if (lo > hi) lo = hi = 0.5f * (t.v0b + t.v1b);
				v2 = v2 < lo ? lo : v2 > hi ? hi : v2;
				const int iu2 = floor_i(u2 * k - h), iv2 = floor_i(v2 * k - h);
				c = lerp_b(c, sample(iu2 >> 7, iv2 >> 7, uint32_t(iu2 & 127), uint32_t(iv2 & 127)), t.fade);
			}
			// the tile's hole: the alpha under half; blended (run_rvv()), none at all
			const bool soft = t.soft;
			if (soft ? !(c >> 24) : (c >> 24) < 128) return;
			if (soft) alpha = ((c >> 24) * (alpha + 1)) >> 8;
		}
	}
	else
		c = t.flat;
	if (t.mode != RGBA)
	{
		float l = at(t.l, fx, fy);
		if ((t.fx & FX_CAUSTICS) && t.caustic)
		{
			const float w = 1.0f / iw, k = float(kCausticSize) / 2048.0f;
			const int cx = floor_i(at(t.cx, fx, fy) * w * k) & (kCausticSize - 1), cz = floor_i(at(t.cz, fx, fy) * w * k) & (kCausticSize - 1);
			l += float(t.caustic[cz * kCausticSize + cx]) * at(t.cw, fx, fy);
		}
		c = lit(t, c, to_u8(l)) | 0xFF000000u;
	}
	if (t.flags & F_FOG) c = lerp_b(t.fog, c, fog_of(at(t.f, fx, fy)));
	const bool soft = t.mode == TILE && t.soft;
	if (soft && t.blend == B_PREMULT)
		for (int s = 0; s < 24; s += 8)
			c = (c & ~(0xFFu << s)) | (((((c >> s) & 0xFF) * (alpha + 1)) >> 8) << s);
	if (t.flags & F_COLOR_WRITE) *col = blend(t.blend, c, *col, alpha);
	if ((t.flags & F_DEPTH_WRITE) && (!soft || alpha >= 128)) *dep = dz;
}

#if defined(__riscv_vector)
// ---------------------------------------------------------------------------
//  The vector pipeline
// ---------------------------------------------------------------------------
typedef vfloat32m2_t vf;
typedef vuint32m2_t vu;
typedef vint32m2_t vi;
typedef vbool16_t vm;

// the bytes of a step (4 a pixel) as a vector of them, and back
inline vuint8m2_t bytes(vu v) { return __riscv_vreinterpret_v_u32m2_u8m2(v); }
inline vu words(vuint8m2_t v) { return __riscv_vreinterpret_v_u8m2_u32m2(v); }
// a value 0..255 a lane into each of its four bytes
inline vu rep4(vu v, size_t vl) { return __riscv_vmul_vx_u32m2(v, 0x01010101u, vl); }

inline vu vclamp_u8(vf f, size_t vl)
{
	return __riscv_vfcvt_rtz_xu_f_v_u32m2(__riscv_vfmin_vf_f32m2(__riscv_vfmax_vf_f32m2(f, 0.0f, vl), 255.0f, vl), vl);
}

// bilin(), in lanes: the weights, each in all four bytes, and three multiply-adds
// on bytes widened to 16 bits
inline vu vbilin(vu c00, vu c10, vu c01, vu c11, vu fu, vu fv, size_t vl)
{
	const vu gu = __riscv_vrsub_vx_u32m2(fu, 128, vl), gv = __riscv_vrsub_vx_u32m2(fv, 128, vl);
	const vu w00 = __riscv_vsrl_vx_u32m2(__riscv_vmul_vv_u32m2(gu, gv, vl), 7, vl);
	const vu w10 = __riscv_vsrl_vx_u32m2(__riscv_vmul_vv_u32m2(fu, gv, vl), 7, vl);
	const vu w01 = __riscv_vsrl_vx_u32m2(__riscv_vmul_vv_u32m2(gu, fv, vl), 7, vl);
	const vu w11 = __riscv_vrsub_vx_u32m2(__riscv_vadd_vv_u32m2(__riscv_vadd_vv_u32m2(w00, w10, vl), w01, vl), 128, vl);
	const size_t vb = vl * 4;
	vuint16m4_t acc = __riscv_vwmulu_vv_u16m4(bytes(c00), bytes(rep4(w00, vl)), vb);
	acc = __riscv_vwmaccu_vv_u16m4(acc, bytes(c10), bytes(rep4(w10, vl)), vb);
	acc = __riscv_vwmaccu_vv_u16m4(acc, bytes(c01), bytes(rep4(w01, vl)), vb);
	acc = __riscv_vwmaccu_vv_u16m4(acc, bytes(c11), bytes(rep4(w11, vl)), vb);
	return words(__riscv_vnsrl_wx_u8m2(acc, 7, vb));
}

// lerp_b(), in lanes: a toward b by f/128 (f 0..128)
inline vu vlerp_b(vu a, vu b, vu f, size_t vl)
{
	const size_t vb = vl * 4;
	const vuint16m4_t acc = __riscv_vwmaccu_vv_u16m4(__riscv_vwmulu_vv_u16m4(bytes(a), bytes(rep4(__riscv_vrsub_vx_u32m2(f, 128, vl), vl)), vb),
	                                                 bytes(b), bytes(rep4(f, vl)), vb);
	return words(__riscv_vnsrl_wx_u8m2(acc, 7, vb));
}

// a + (b - a) x f / 256 on all four channels at once (lerp4()); g = 256 - f
inline vu vlerp4(vu a, vu b, vu f, vu g, size_t vl)
{
	const uint32_t M = 0x00FF00FFu;
	const vu rb = __riscv_vand_vx_u32m2(__riscv_vsrl_vx_u32m2(__riscv_vmacc_vv_u32m2(
		__riscv_vmul_vv_u32m2(__riscv_vand_vx_u32m2(a, M, vl), g, vl), __riscv_vand_vx_u32m2(b, M, vl), f, vl), 8, vl), M, vl);
	const vu ga = __riscv_vand_vx_u32m2(__riscv_vmacc_vv_u32m2(
		__riscv_vmul_vv_u32m2(__riscv_vand_vx_u32m2(__riscv_vsrl_vx_u32m2(a, 8, vl), M, vl), g, vl),
		__riscv_vand_vx_u32m2(__riscv_vsrl_vx_u32m2(b, 8, vl), M, vl), f, vl), ~M, vl);
	return __riscv_vor_vv_u32m2(rb, ga, vl);
}

// c lit (lit()): each byte times its multiplier (m: a byte each, 128 = 1.0) / 128,
// at most 255 -- widened, then narrowed with saturation
inline vu vlit(vu c, vu m, size_t vl)
{
	const vuint16m4_t w = __riscv_vwmulu_vv_u16m4(bytes(c), bytes(m), vl * 4);
	return words(__riscv_vnclipu_wx_u8m2(w, 7, __RISCV_VXRM_RDN, vl * 4));
}

// The blends (blend(), the same arithmetic), opaque
inline vu vblend(Blend mode, vu s, vu d, vu a, size_t vl)
{
	switch (mode)
	{
	case B_NONE: return s;
	case B_ALPHA:
		s = vlerp4(d, s, __riscv_vadd_vx_u32m2(a, 1, vl), __riscv_vrsub_vx_u32m2(a, 255, vl), vl);
		break;
	case B_ADD:
		s = words(__riscv_vsaddu_vv_u8m2(bytes(s), bytes(d), vl * 4));
		break;
	case B_MULT:
	{
		// s x (d + 1) >> 8: s x d + s
		const vuint16m4_t w = __riscv_vwaddu_wv_u16m4(__riscv_vwmulu_vv_u16m4(bytes(s), bytes(d), vl * 4), bytes(s), vl * 4);
		s = words(__riscv_vnsrl_wx_u8m2(w, 8, vl * 4));
		break;
	}
	case B_PREMULT:
	{
		// s + d x (255 - a) >> 8, at most 255
		const uint32_t M = 0x00FF00FFu;
		const vu f = __riscv_vrsub_vx_u32m2(a, 255, vl);
		const vu rb = __riscv_vand_vx_u32m2(__riscv_vsrl_vx_u32m2(__riscv_vmul_vv_u32m2(__riscv_vand_vx_u32m2(d, M, vl), f, vl), 8, vl), M, vl);
		const vu ga = __riscv_vand_vx_u32m2(__riscv_vmul_vv_u32m2(__riscv_vand_vx_u32m2(__riscv_vsrl_vx_u32m2(d, 8, vl), M, vl), f, vl), ~M, vl);
		s = words(__riscv_vsaddu_vv_u8m2(bytes(s), bytes(__riscv_vor_vv_u32m2(rb, ga, vl)), vl * 4));
		break;
	}
	}
	return __riscv_vor_vx_u32m2(s, 0xFF000000u, vl);
}

// A list of a triangle's pixels in a band (x | row << 16, the row from the band's
// top), and the pixels' colours and depths, copied in from the band's rows and
// out again a run (a row's part) at a time: in the list's order, the pipeline
// loads and stores them as they are. Every step is a full one (the last's lanes
// past the end masked off), so the room for one more.
struct List {
	uint32_t px[kList + kStep];
	uint32_t col[kList + kStep];
	float dep[kList + kStep];
	struct Run { int16_t row, x, n, at; } run[kList / 8];
	int n, runs;
};

// n words between the band's row and the list, eight registers a step
inline void move_words(uint32_t *d, const uint32_t *s, int n)
{
	for (size_t vl; n > 0; n -= int(vl), d += vl, s += vl)
	{
		vl = __riscv_vsetvl_e32m8(size_t(n));
		__riscv_vse32_v_u32m8(d, __riscv_vle32_v_u32m8(s, vl), vl);
	}
}

// THE PIPELINE over a list: every step of 32 pixels, start to end. Nothing in the
// loop is read by the scalar core from memory: what it needs of the triangle is
// in registers before it starts (a scalar load waits for the vector unit's stores
// before it to be done).
void run_rvv(const Tri &t, int band0, List &L, int n, int level)
{
	const bool dtest = t.flags & F_DEPTH_TEST, dwrite = t.flags & F_DEPTH_WRITE, cwrite = t.flags & F_COLOR_WRITE;
	const bool warp = t.flags & F_WARP, fog = t.flags & F_FOG, tint = t.flags & F_TINT, atest = t.flags & F_ALPHA_TEST;
	const bool tile = t.mode == TILE, rgba = t.mode == RGBA, flat = t.mode == FLAT, filter = g_filter;
	const Blend bl = t.blend;
	// a soft tile (Tri::soft: the water's surface) has its texture's alpha, filtered,
	// for its blend, as the GL path: its edges fade. Any other (walls, leaves,
	// grates) has the alpha tested: half and more is drawn, the edge sharp.
	const bool soft = tile && t.soft;
	const float fband = float(band0);
	const Plane pdz = t.dz;
	const bool zdepth = t.flags & F_ZDEPTH;
	// the water's effects: the caustics (their planes and texture) and the ripple
	const bool caus = (t.fx & FX_CAUSTICS) && t.caustic && !rgba, ripple = (t.fx & FX_RIPPLE) && tile;
	const bool swim = (t.fx & FX_SWIM) && tile;
	const Plane pww = t.ww;
	// an animated texture's next frame, mixed in (FX_FADE): its planes and rectangle
	const bool fade = (t.fx & FX_FADE) && tile;
	const Plane puw2 = t.uw2, pvw2 = t.vw2;
	const uint32_t fadek = t.fade;
	const Plane pcx = t.cx, pcz = t.cz, pcw = t.cw;
	const uint8_t *ctex = t.caustic;
	const float rt = t.time;
	const Plane piw = t.iw, puw = t.uw, pvw = t.vw, pqu = t.qu, pqv = t.qv, pl = t.l, pf = t.f;
	const Plane pr = t.r, pg = t.g, pb = t.b, pa = t.a;
	const uint32_t fogc = t.fog, flatc = t.flat, tr = t.tint[0], tg = t.tint[1], tb = t.tint[2];
	const int tw = t.tw, tw1 = int(t.tw) - 1, th1 = int(t.th) - 1;
	const void *tex = tile ? static_cast<const void *>(static_cast<const Mip *>(t.tex)->level[level]) : t.tex;
	// a tile's level: (256 >> level) texels a side, and its scale to fixed point,
	// 128 x 2^-level (7 bits of fraction)
	const uint32_t msk = (256u >> level) - 1, rowb = (256u >> level) * 8;
	const size_t sh3 = size_t(11 - level);
	const float kf = 128.0f / float(1 << level);
	const float half = filter ? 64.0f : 0.0f;
	// a tile's sample kept inside the face's texture: its texels' centres at this
	// level, (2^level - 1) / 2 texels of level 0 inside the first and last's
	const float inset = 0.5f * float((1 << level) - 1);
	float ulo = t.u0 + inset, uhi = t.u1 - inset, vlo = t.v0 + inset, vhi = t.v1 - inset;
	if (ulo > uhi) ulo = uhi = 0.5f * (t.u0 + t.u1);
	if (vlo > vhi) vlo = vhi = 0.5f * (t.v0 + t.v1);
	float ulo2 = t.u0b + inset, uhi2 = t.u1b - inset, vlo2 = t.v0b + inset, vhi2 = t.v1b - inset;
	if (ulo2 > uhi2) ulo2 = uhi2 = 0.5f * (t.u0b + t.u1b);
	if (vlo2 > vhi2) vlo2 = vhi2 = 0.5f * (t.v0b + t.v1b);
	const uint32_t *px = L.px;
	uint32_t *colp = L.col;
	float *depp = L.dep;
	const size_t vl = __riscv_vsetvlmax_e32m2();
	const vu lane = __riscv_vid_v_u32m2(vl);
	for (int k = 0; k < n; k += kStep)
	{
		const vu p = __riscv_vle32_v_u32m2(px + k, vl);
		vm m = __riscv_vmsltu_vx_u32m2_b16(lane, uint32_t(n - k), vl);  // the lanes of the list
		const vu xi = __riscv_vand_vx_u32m2(p, 0xFFFF, vl), yr = __riscv_vsrl_vx_u32m2(p, 16, vl);
		const vf fx = __riscv_vfsub_vf_f32m2(__riscv_vfcvt_f_xu_v_f32m2(xi, vl), float(kXBias), vl);
		const vf fy = __riscv_vfadd_vf_f32m2(__riscv_vfcvt_f_xu_v_f32m2(yr, vl), fband, vl);
		auto plane = [&](const Plane &q) {
			return __riscv_vfmacc_vf_f32m2(__riscv_vfmacc_vf_f32m2(__riscv_vfmv_v_f_f32m2(q.a, vl), q.bx, fx, vl), q.by, fy, vl);
		};
		const vf iw = plane(piw);
		const vf dz = zdepth ? plane(pdz) : iw;
		const vf d0 = __riscv_vle32_v_f32m2(depp + k, vl);
		if (dtest) m = __riscv_vmand_mm_b16(m, __riscv_vmfge_vv_f32m2_b16(dz, d0, vl), vl);
		vu c, alpha, ta = lane;               // ta: a tile's texel's alpha
		if (!flat)
		{
			// the texture's (u, v), in texels, and their divisors' reciprocals: the
			// 7-bit estimate and one Newton step, ~14 bits (a texel at 256 is 8)
			const vf uw = plane(puw), vw = plane(pvw);
			auto recip = [&](vf x) {
				const vf w = __riscv_vfrec7_v_f32m2(x, vl);
				return __riscv_vfmul_vv_f32m2(w, __riscv_vfnmsac_vv_f32m2(__riscv_vfmv_v_f_f32m2(2.0f, vl), x, w, vl), vl);
			};
			vf wu, wv;
			if (warp) { wu = recip(plane(pqu)); wv = recip(plane(pqv)); }
			else wu = wv = recip(iw);
			vf u = __riscv_vfmul_vv_f32m2(uw, wu, vl), v = __riscv_vfmul_vv_f32m2(vw, wv, vl);
			vf du = fx, dv = fx;                  // (the ripple's, kept for the next frame's too)
			if (ripple || swim)
			{
				// the water's surface (1.5 texels), or what is under it seen from above
				// (as the plane says: none at the surface): each coordinate moved by a
				// wave along the other, 32 texels long, drifting
				const vf amp = swim ? plane(pww) : __riscv_vfmv_v_f_f32m2(1.5f, vl);
				du = __riscv_vfmul_vv_f32m2(hv::vsin(__riscv_vfmadd_vf_f32m2(v, 0.19634954f, __riscv_vfmv_v_f_f32m2(rt * 2.0f, vl), vl), vl), amp, vl);
				dv = __riscv_vfmul_vv_f32m2(hv::vsin(__riscv_vfmadd_vf_f32m2(u, 0.19634954f, __riscv_vfmv_v_f_f32m2(rt * 2.6f, vl), vl), vl), amp, vl);
				u = __riscv_vfadd_vv_f32m2(u, du, vl);
				v = __riscv_vfadd_vv_f32m2(v, dv, vl);
			}
			if (tile)
			{
				u = __riscv_vfmin_vf_f32m2(__riscv_vfmax_vf_f32m2(u, ulo, vl), uhi, vl);
				v = __riscv_vfmin_vf_f32m2(__riscv_vfmax_vf_f32m2(v, vlo, vl), vhi, vl);
			}
			// the texel (its top-left one, filtered) and the fractions toward the next
			const vi iu = __riscv_vfcvt_x_f_v_i32m2_rm(__riscv_vfmsub_vf_f32m2(u, kf, __riscv_vfmv_v_f_f32m2(half, vl), vl), __RISCV_FRM_RDN, vl);
			const vi iv = __riscv_vfcvt_x_f_v_i32m2_rm(__riscv_vfmsub_vf_f32m2(v, kf, __riscv_vfmv_v_f_f32m2(half, vl), vl), __RISCV_FRM_RDN, vl);
			const vi u0 = __riscv_vsra_vx_i32m2(iu, 7, vl), v0 = __riscv_vsra_vx_i32m2(iv, 7, vl);
			const vu fu = __riscv_vand_vx_u32m2(__riscv_vreinterpret_v_i32m2_u32m2(iu), 127, vl);
			const vu fv = __riscv_vand_vx_u32m2(__riscv_vreinterpret_v_i32m2_u32m2(iv), 127, vl);
			if (rgba)
			{
				// a texel (or, filtered, the four around the sample), clamped to the
				// texture; times the vertex colour
				const uint32_t *t32 = static_cast<const uint32_t *>(tex);
				auto texel = [&](vi tu, vi tv) {
					tu = __riscv_vmin_vx_i32m2(__riscv_vmax_vx_i32m2(tu, 0, vl), tw1, vl);
					tv = __riscv_vmin_vx_i32m2(__riscv_vmax_vx_i32m2(tv, 0, vl), th1, vl);
					return __riscv_vluxei32_v_u32m2_m(m, t32, __riscv_vsll_vx_u32m2(__riscv_vreinterpret_v_i32m2_u32m2(
						__riscv_vmacc_vx_i32m2(tu, tw, tv, vl)), 2, vl), vl);
				};
				if (filter)
				{
					const vi u1 = __riscv_vadd_vx_i32m2(u0, 1, vl), v1 = __riscv_vadd_vx_i32m2(v0, 1, vl);
					c = vbilin(texel(u0, v0), texel(u1, v0), texel(u0, v1), texel(u1, v1), fu, fv, vl);
				}
				else
					c = texel(u0, v0);
				// times the vertex colour, (c x (k + 1)) >> 8 a channel
				auto ch = [&](const Plane &q, int shift) {
					const vu cc = __riscv_vand_vx_u32m2(__riscv_vsrl_vx_u32m2(c, size_t(shift), vl), 0xFF, vl);
					return __riscv_vsrl_vx_u32m2(__riscv_vmul_vv_u32m2(cc, __riscv_vadd_vx_u32m2(vclamp_u8(plane(q), vl), 1, vl), vl), 8, vl);
				};
				const vu r = ch(pr, 0), g = ch(pg, 8), b = ch(pb, 16);
				alpha = ch(pa, 24);
				if (atest) m = __riscv_vmand_mm_b16(m, __riscv_vmsgeu_vx_u32m2_b16(alpha, 128, vl), vl);
				c = __riscv_vor_vv_u32m2(__riscv_vor_vv_u32m2(r, __riscv_vsll_vx_u32m2(g, 8, vl), vl),
				                         __riscv_vor_vv_u32m2(__riscv_vsll_vx_u32m2(b, 16, vl), __riscv_vsll_vx_u32m2(alpha, 24, vl), vl), vl);
			}
			else
			{
				// A TILE, sampled at (su, sv): a texel's pair is 8 bytes, at ((v & mask) << (8 - level)
				// | (u & mask)) x 8; the row below it one row on (the level's last row is its first again)
				const uint64_t *t64 = static_cast<const uint64_t *>(tex);
				auto sample = [&](vf su, vf sv) {
					const vi su7 = __riscv_vfcvt_x_f_v_i32m2_rm(__riscv_vfmsub_vf_f32m2(su, kf, __riscv_vfmv_v_f_f32m2(half, vl), vl), __RISCV_FRM_RDN, vl);
					const vi sv7 = __riscv_vfcvt_x_f_v_i32m2_rm(__riscv_vfmsub_vf_f32m2(sv, kf, __riscv_vfmv_v_f_f32m2(half, vl), vl), __RISCV_FRM_RDN, vl);
					const vu su0 = __riscv_vreinterpret_v_i32m2_u32m2(__riscv_vsra_vx_i32m2(su7, 7, vl));
					const vu sv0 = __riscv_vreinterpret_v_i32m2_u32m2(__riscv_vsra_vx_i32m2(sv7, 7, vl));
					const vu col8 = __riscv_vsll_vx_u32m2(__riscv_vand_vx_u32m2(su0, msk, vl), 3, vl);
					const vu top = __riscv_vadd_vv_u32m2(__riscv_vsll_vx_u32m2(__riscv_vand_vx_u32m2(sv0, msk, vl), sh3, vl), col8, vl);
					const vuint64m4_t pt = g_fake_tex ? __riscv_vwmulu_vx_u64m4(top, 0x01010101u, vl) : __riscv_vluxei32_v_u64m4_m(m, t64, top, vl);
					if (!filter) return __riscv_vnsrl_wx_u32m2(pt, 0, vl);
					const vu bot = __riscv_vadd_vx_u32m2(top, rowb, vl);
					const vuint64m4_t pb2 = g_fake_tex ? __riscv_vwmulu_vx_u64m4(bot, 0x01010101u, vl) : __riscv_vluxei32_v_u64m4_m(m, t64, bot, vl);
					return vbilin(__riscv_vnsrl_wx_u32m2(pt, 0, vl), __riscv_vnsrl_wx_u32m2(pt, 32, vl),
					              __riscv_vnsrl_wx_u32m2(pb2, 0, vl), __riscv_vnsrl_wx_u32m2(pb2, 32, vl),
					              __riscv_vand_vx_u32m2(__riscv_vreinterpret_v_i32m2_u32m2(su7), 127, vl),
					              __riscv_vand_vx_u32m2(__riscv_vreinterpret_v_i32m2_u32m2(sv7), 127, vl), vl);
				};
				c = sample(u, v);
				if (fade)
				{
					// the next frame, from its own coordinates (rippled alike, kept inside its
					// own rectangle), mixed in: the texture flows from frame to frame
					vf u2 = __riscv_vfmul_vv_f32m2(plane(puw2), wu, vl), v2 = __riscv_vfmul_vv_f32m2(plane(pvw2), wv, vl);
					if (ripple || swim) { u2 = __riscv_vfadd_vv_f32m2(u2, du, vl);  v2 = __riscv_vfadd_vv_f32m2(v2, dv, vl); }
					u2 = __riscv_vfmin_vf_f32m2(__riscv_vfmax_vf_f32m2(u2, ulo2, vl), uhi2, vl);
					v2 = __riscv_vfmin_vf_f32m2(__riscv_vfmax_vf_f32m2(v2, vlo2, vl), vhi2, vl);
					c = vlerp_b(c, sample(u2, v2), __riscv_vmv_v_x_u32m2(fadek, vl), vl);
				}
				// the tile's hole: the (filtered) alpha under half; blended, none at all
				ta = __riscv_vsrl_vx_u32m2(c, 24, vl);
				m = __riscv_vmand_mm_b16(m, soft ? __riscv_vmsne_vx_u32m2_b16(ta, 0, vl) : __riscv_vmsgeu_vx_u32m2_b16(ta, 128, vl), vl);
			}
		}
		else
			c = __riscv_vmv_v_x_u32m2(flatc, vl);
		if (!rgba)
		{
			// lit: the light (0..255) a byte each, or tinted per channel; alpha x 1
			vf lf = plane(pl);
			if (caus)
			{
				// the caustics: the pixel's place in the world (x/w, z/w by w, perspective-
				// correct), its texel of them (8 world units each), times the weight
				const vf w = __riscv_vfmul_vv_f32m2(__riscv_vfrec7_v_f32m2(iw, vl), __riscv_vfnmsac_vv_f32m2(
					__riscv_vfmv_v_f_f32m2(2.0f, vl), iw, __riscv_vfrec7_v_f32m2(iw, vl), vl), vl);
				const float k = float(kCausticSize) / 2048.0f;
				const vu cxi = __riscv_vand_vx_u32m2(__riscv_vreinterpret_v_i32m2_u32m2(__riscv_vfcvt_x_f_v_i32m2_rm(
					__riscv_vfmul_vf_f32m2(__riscv_vfmul_vv_f32m2(plane(pcx), w, vl), k, vl), __RISCV_FRM_RDN, vl)), kCausticSize - 1, vl);
				const vu czi = __riscv_vand_vx_u32m2(__riscv_vreinterpret_v_i32m2_u32m2(__riscv_vfcvt_x_f_v_i32m2_rm(
					__riscv_vfmul_vf_f32m2(__riscv_vfmul_vv_f32m2(plane(pcz), w, vl), k, vl), __RISCV_FRM_RDN, vl)), kCausticSize - 1, vl);
				const vu at = __riscv_vor_vv_u32m2(__riscv_vsll_vx_u32m2(czi, 7, vl), cxi, vl);
				const vu cv = __riscv_vzext_vf4_u32m2(__riscv_vluxei32_v_u8mf2_m(m, ctex, at, vl), vl);
				lf = __riscv_vfmacc_vv_f32m2(lf, __riscv_vfcvt_f_xu_v_f32m2(cv, vl), plane(pcw), vl);
			}
			const vu li = vclamp_u8(lf, vl);
			vu mul;
			if (tint)
			{
				const vu r = __riscv_vsrl_vx_u32m2(__riscv_vmul_vx_u32m2(li, tr, vl), 8, vl);
				const vu g = __riscv_vsrl_vx_u32m2(__riscv_vmul_vx_u32m2(li, tg, vl), 8, vl);
				const vu b = __riscv_vsrl_vx_u32m2(__riscv_vmul_vx_u32m2(li, tb, vl), 8, vl);
				mul = __riscv_vor_vv_u32m2(__riscv_vor_vv_u32m2(r, __riscv_vsll_vx_u32m2(g, 8, vl), vl),
				                           __riscv_vor_vx_u32m2(__riscv_vsll_vx_u32m2(b, 16, vl), 0x80000000u, vl), vl);
			}
			else
				mul = __riscv_vor_vx_u32m2(__riscv_vmul_vx_u32m2(li, 0x00010101u, vl), 0x80000000u, vl);
			c = __riscv_vor_vx_u32m2(vlit(c, mul, vl), 0xFF000000u, vl);
			alpha = bl == B_NONE ? c : vclamp_u8(plane(pa), vl);
			if (soft) alpha = __riscv_vsrl_vx_u32m2(__riscv_vmul_vv_u32m2(ta, __riscv_vadd_vx_u32m2(alpha, 1, vl), vl), 8, vl);
		}
		if (fog)
		{
			const vf ff = __riscv_vfmin_vf_f32m2(__riscv_vfmax_vf_f32m2(plane(pf), 0.0f, vl), 256.0f, vl);
			c = vlerp_b(__riscv_vmv_v_x_u32m2(fogc, vl), c, __riscv_vsrl_vx_u32m2(__riscv_vfcvt_rtz_xu_f_v_u32m2(ff, vl), 1, vl), vl);
		}
		if (soft && bl == B_PREMULT)
		{
			// premultiplied: the colour x its alpha, (c x a + c) >> 8 a byte
			const size_t vb = vl * 4;
			c = words(__riscv_vnsrl_wx_u8m2(__riscv_vwaddu_wv_u16m4(__riscv_vwmulu_vv_u16m4(bytes(c), bytes(rep4(alpha, vl)), vb), bytes(c), vb), 8, vb));
		}
		if (cwrite)
		{
			const vu c0 = __riscv_vle32_v_u32m2(colp + k, vl);
			if (bl != B_NONE) c = vblend(bl, c, c0, alpha, vl);
			__riscv_vse32_v_u32m2(colp + k, __riscv_vmerge_vvm_u32m2(c0, c, m, vl), vl);
		}
		// the depth: blended, only where half or more is the face's
		if (dwrite) __riscv_vse32_v_f32m2(depp + k, __riscv_vmerge_vvm_f32m2(d0, dz,
			soft ? __riscv_vmand_mm_b16(m, __riscv_vmsgeu_vx_u32m2_b16(alpha, 128, vl), vl) : m, vl), vl);
	}
}

// The list's pixels drawn: their colours and depths in from the band's rows, the
// pipeline, and out again
void flush_rvv(const Tri &t, uint32_t *scol, float *sdep, int width, int band0, List &L, int level)
{
	const bool cwrite = t.flags & F_COLOR_WRITE, dwrite = t.flags & F_DEPTH_WRITE;
	for (int r = 0; r < L.runs; ++r)
	{
		const List::Run &u = L.run[r];
		const size_t at = size_t(u.row) * size_t(width) + size_t(u.x);
		if (cwrite) move_words(L.col + u.at, scol + at, u.n);
		move_words(reinterpret_cast<uint32_t *>(L.dep + u.at), reinterpret_cast<const uint32_t *>(sdep + at), u.n);
	}
	run_rvv(t, band0, L, L.n, level);
	for (int r = 0; r < L.runs; ++r)
	{
		const List::Run &u = L.run[r];
		const size_t at = size_t(u.row) * size_t(width) + size_t(u.x);
		if (cwrite) move_words(scol + at, L.col + u.at, u.n);
		if (dwrite) move_words(reinterpret_cast<uint32_t *>(sdep + at), reinterpret_cast<const uint32_t *>(L.dep + u.at), u.n);
	}
	L.n = L.runs = 0;
}

// Words: filled with v, eight registers a step
inline void fill_words(uint32_t *d, uint32_t v, size_t n)
{
	for (size_t vl; n; n -= vl, d += vl)
	{
		vl = __riscv_vsetvl_e32m8(n);
		__riscv_vse32_v_u32m8(d, __riscv_vmv_v_x_u32m8(v, vl), vl);
	}
}
#else
inline void fill_words(uint32_t *d, uint32_t v, size_t n) { for (size_t i = 0; i < n; ++i) d[i] = v; }
#endif

// The rows [y0, y1) of one triangle, into the band's scratch (its rows from band0)
void draw_tri(uint32_t *scol, float *sdep, int width, int band0, const Tri &t, int y0, int y1)
{
	const int ya = t.y0 > y0 ? t.y0 : y0, yb = t.y1 < y1 ? t.y1 : y1;
	if (ya >= yb) return;
	// each row's span: x at the row's centre on each edge whose rows hold it,
	// x[i] + (yc - y[i]) * s[i]; the pixels whose centres are in [left, right)
	int16_t xs[kBandRowsMax], xe[kBandRowsMax], sh[kBandRowsMax];
	int total = 0;
	for (int y = ya; y < yb; ++y)
	{
		const float yc = float(y) + 0.5f;
		float xl = 1e30f, xr = -1e30f;
		for (int i = 0; i < 3; ++i)
		{
			if (yc < t.lo[i] || yc >= t.hi[i]) continue;
			const float xi = t.x[i] + (yc - t.y[i]) * t.s[i];
			xl = xi < xl ? xi : xl;
			xr = xi > xr ? xi : xr;
		}
		// the view under water: the row shifted across (the pixels drawn at x + s are the
		// triangle's at x), then clipped to the scissor where it lands
		const int s = t.sway ? t.sway[y] : 0;
		int x0 = 0, x1 = 0;
		if (xl < xr)
		{
			x0 = ceil_i(xl - 0.5f) + s;
			x1 = ceil_i(xr - 0.5f) + s;
			if (x0 < t.cx0) x0 = t.cx0;
			if (x1 > t.cx1) x1 = t.cx1;
			if (x1 < x0) x1 = x0;
		}
		xs[y - ya] = int16_t(x0);
		xe[y - ya] = int16_t(x1);
		sh[y - ya] = int16_t(s);
		total += x1 - x0;
	}
	if (!total || g_prof == 1) return;
	// THE MIP LEVEL, one for the triangle in the band: at the middle of its middle
	// row (a face of the game's is one square of its texture or less: what it
	// covers in 8 rows is near enough one distance)
	int level = 0;
	if (t.mode == TILE && g_mip_max > 0)
	{
		int ym = (ya + yb) / 2;
		while (ym > ya && xs[ym - ya] >= xe[ym - ya]) --ym;
		level = mip_level(t, float(xs[ym - ya] + xe[ym - ya]) * 0.5f - float(sh[ym - ya]), float(ym));
	}
	g_hist[total >= 512 ? 10 : 31 - __builtin_clz(uint32_t(total))]++;
#if defined(__riscv_vector)
	if (g_vector && total >= vector_min)
	{
		// the list, a row's run of pixels at a time; drawn when it is full
		List L;
		L.n = L.runs = 0;
		const size_t vlmax = __riscv_vsetvlmax_e32m2();
		const vu id = __riscv_vid_v_u32m2(vlmax);
		for (int y = ya; y < yb; ++y)
		{
			int x = xs[y - ya];
			const int x1 = xe[y - ya];
			const uint32_t row = uint32_t(y - band0) << 16;
			const int s = sh[y - ya];
			while (x < x1)
			{
				int n = x1 - x;
				if (n > kList - L.n) n = kList - L.n;
				List::Run &u = L.run[L.runs++];
				u.row = int16_t(y - band0);
				u.x = int16_t(x);
				u.n = int16_t(n);
				u.at = int16_t(L.n);
				for (int i = 0; i < n;)
				{
					const size_t vl = __riscv_vsetvl_e32m2(size_t(n - i));
					__riscv_vse32_v_u32m2(L.px + L.n + i, __riscv_vadd_vx_u32m2(id, row | uint32_t(x + i - s + kXBias), vl), vl);
					i += int(vl);
				}
				L.n += n;
				x += n;
				if (L.n == kList || L.runs == kList / 8) flush_rvv(t, scol, sdep, width, band0, L, level);
			}
		}
		if (L.n) flush_rvv(t, scol, sdep, width, band0, L, level);
		return;
	}
#endif
	for (int y = ya; y < yb; ++y)
	{
		uint32_t *col = scol + size_t(y - band0) * width;
		float *dep = sdep + size_t(y - band0) * width;
		for (int x = xs[y - ya]; x < xe[y - ya]; ++x) pixel(t, col + x, dep + x, x - sh[y - ya], y, level);
	}
}

}  // namespace

// THE BAND, IN CACHE: its rows are drawn into the thread's scratch (a few rows
// of colour and depth), cleared there, and only the finished colour leaves it --
// written once, to its rows of the destination. The depth never reaches memory.
void draw_band(const Frame &f, int band, int y0, int y1, int worker)
{
	uint32_t *scol = f.scolor[worker];
	float *sdep = f.sdepth[worker];
	const size_t n = size_t(y1 - y0) * size_t(f.width);
	fill_words(scol, 0xFF000000u, n);                                // black, as a clear would leave it
	fill_words(reinterpret_cast<uint32_t *>(sdep), 0, n);
	for (int i = f.bin_start[band]; i < f.bin_start[band + 1]; ++i)
	{
		const Cmd &c = f.cmds[f.bin[i]];
		if (c.kind == C_TRI)
		{
			if (g_prof >= 2) continue;
			const Tri &t = *c.tri;
			const int a = t.cy0 > y0 ? t.cy0 : y0, b = t.cy1 < y1 ? t.cy1 : y1;
			if (a < b) draw_tri(scol, sdep, f.width, y0, t, a, b);
		}
		else
		{
			if (c.clear_color) fill_words(scol, c.color, n);
			if (c.clear_depth) fill_words(reinterpret_cast<uint32_t *>(sdep), 0, n);
		}
	}
	for (int y = y0; y < y1; ++y)
		copy(f.color + size_t(y) * size_t(f.stride), scol + size_t(y - y0) * f.width, size_t(f.width) * 4);
}

void copy(void *d, const void *s, size_t n)
{
#if defined(__riscv_vector)
	uint8_t *dd = static_cast<uint8_t *>(d);
	const uint8_t *ss = static_cast<const uint8_t *>(s);
	for (size_t vl; n; n -= vl, dd += vl, ss += vl)
	{
		vl = __riscv_vsetvl_e8m8(n);
		__riscv_vse8_v_u8m8(dd, __riscv_vle8_v_u8m8(ss, vl), vl);
	}
#else
	memcpy(d, s, n);
#endif
}

// THE CAUSTICS (raster.h): at texel (i, j) of the tile, a = 2 pi i / 128 and
// b = 2 pi j / 128, first bent by two slow waves of each other (the cells irregular,
// not a grid), then s the sum of six waves of them, each its own direction and speed;
// every frequency whole across the tile, so it tiles. The light (1 - |s| / 3)^6 --
// bright only near the zeros of s: a web of lines that drifts and changes
struct Wave { float ka, kb, kt; };
static const Wave kWaves[6] = {
	{ 2.0f,  1.0f,  1.6f }, { 1.0f, -3.0f, -1.3f }, { 3.0f,  2.0f,  2.1f },
	{-2.0f,  3.0f, -1.8f }, { 4.0f, -1.0f,  1.1f }, {-1.0f,  4.0f, -2.4f },
};
void make_caustics(uint8_t *out, float t)
{
	const int n = kCausticSize;
	const float step = 6.28318531f / float(n);
	for (int j = 0; j < n; ++j)
	{
		const float b0 = float(j) * step;
#if defined(__riscv_vector)
		for (int i = 0; i < n;)
		{
			const size_t vl = __riscv_vsetvl_e32m2(size_t(n - i));
			const vf a0 = __riscv_vfmul_vf_f32m2(__riscv_vfcvt_f_xu_v_f32m2(__riscv_vadd_vx_u32m2(__riscv_vid_v_u32m2(vl), uint32_t(i), vl), vl), step, vl);
			// the bend
			const vf bb = __riscv_vfmv_v_f_f32m2(b0, vl);
			const vf a = __riscv_vfmacc_vf_f32m2(a0, 0.7f, hv::vsin(__riscv_vfadd_vf_f32m2(bb, 0.9f * t, vl), vl), vl);
			const vf b = __riscv_vfmacc_vf_f32m2(bb, 0.7f, hv::vsin(__riscv_vfadd_vf_f32m2(__riscv_vfmul_vf_f32m2(a0, 2.0f, vl), -0.7f * t, vl), vl), vl);
			vf s = __riscv_vfmv_v_f_f32m2(0.0f, vl);
			for (const Wave &w : kWaves)
				s = __riscv_vfadd_vv_f32m2(s, hv::vsin(__riscv_vfmacc_vf_f32m2(__riscv_vfmacc_vf_f32m2(
					__riscv_vfmv_v_f_f32m2(w.kt * t, vl), w.ka, a, vl), w.kb, b, vl), vl), vl);
			vf c = __riscv_vfrsub_vf_f32m2(__riscv_vfmul_vf_f32m2(__riscv_vfabs_v_f32m2(s, vl), 1.0f / 3.0f, vl), 1.0f, vl);
			c = __riscv_vfmax_vf_f32m2(c, 0.0f, vl);
			const vf c2 = __riscv_vfmul_vv_f32m2(c, c, vl);
			c = __riscv_vfmul_vv_f32m2(__riscv_vfmul_vv_f32m2(c2, c2, vl), c2, vl);    // ^6
			const vu q = __riscv_vfcvt_rtz_xu_f_v_u32m2(__riscv_vfmul_vf_f32m2(c, 255.0f, vl), vl);
			__riscv_vse8_v_u8mf2(out + j * n + i, __riscv_vncvt_x_x_w_u8mf2(__riscv_vncvt_x_x_w_u16m1(q, vl), vl), vl);
			i += int(vl);
		}
#else
		for (int i = 0; i < n; ++i)
		{
			const float a0 = float(i) * step;
			const float a = a0 + 0.7f * sinf(b0 + 0.9f * t), b = b0 + 0.7f * sinf(2.0f * a0 - 0.7f * t);
			float s = 0.0f;
			for (const Wave &w : kWaves) s += sinf(w.ka * a + w.kb * b + w.kt * t);
			float c = 1.0f - fabsf(s) * (1.0f / 3.0f);
			c = c < 0.0f ? 0.0f : c;
			const float c2 = c * c;
			out[j * n + i] = uint8_t(c2 * c2 * c2 * 255.0f);
		}
#endif
	}
}

// A tile's mip chain. Level 0 the palette's colours (alpha 0 at index 0, the hole);
// each level after it 2 x 2 of the one before -- the colours weighted by their
// alpha (a hole adds nothing to its neighbours), the alpha the four's average. At
// every level a hole (alpha 0) then takes its neighbours' colour, twice over, so
// filtering toward it does not darken an edge. Last, each texel paired with the
// one to its right, and the first row again after the last.
void make_mip(Mip &m, uint64_t *mem, const uint8_t *tile, const uint32_t *palette)
{
	uint32_t *scratch = new uint32_t[2 * 256 * 256];   // a level and the one before it
	uint32_t *cur = scratch, *prev = scratch + 256 * 256;
	uint64_t *out = mem;
	for (int k = 0; k < kMipLevels; ++k)
	{
		const int s = 256 >> k, msk = s - 1;
		if (k == 0)
			for (int i = 0; i < 256 * 256; ++i) cur[i] = tile[i] ? (palette[tile[i]] | 0xFF000000u) : 0u;
		else
		{
			const int ps = s * 2;
			for (int y = 0; y < s; ++y)
				for (int x = 0; x < s; ++x)
				{
					const uint32_t q[4] = { prev[(2 * y) * ps + 2 * x], prev[(2 * y) * ps + 2 * x + 1],
					                        prev[(2 * y + 1) * ps + 2 * x], prev[(2 * y + 1) * ps + 2 * x + 1] };
					uint32_t sa = 0, sc[3] = { 0, 0, 0 };
					for (int j = 0; j < 4; ++j)
					{
						const uint32_t a = q[j] >> 24;
						sa += a;
						for (int c = 0; c < 3; ++c) sc[c] += ((q[j] >> (8 * c)) & 0xFF) * a;
					}
					uint32_t o = 0;
					if (sa)
					{
						o = ((sa + 2) / 4) << 24;
						for (int c = 0; c < 3; ++c) o |= ((sc[c] + sa / 2) / sa) << (8 * c);
					}
					cur[y * s + x] = o;
				}
		}
		// the holes' colours: their coloured neighbours' average, twice (a hole that
		// gets one counts as coloured the second time)
		for (int pass = 0; pass < 2; ++pass)
		{
			uint32_t *src = prev;                      // the level as it was
			memcpy(src, cur, sizeof(uint32_t) * size_t(s) * size_t(s));
			for (int y = 0; y < s; ++y)
				for (int x = 0; x < s; ++x)
				{
					if (src[y * s + x] & 0xFF000000u || (pass && (src[y * s + x] & 0x00FFFFFFu))) continue;
					uint32_t n = 0, sc[3] = { 0, 0, 0 };
					for (int dy = -1; dy <= 1; ++dy)
						for (int dx = -1; dx <= 1; ++dx)
						{
							const uint32_t q = src[((y + dy) & msk) * s + ((x + dx) & msk)];
							if (!(q & 0xFF000000u) && !(pass && (q & 0x00FFFFFFu))) continue;
							++n;
							for (int c = 0; c < 3; ++c) sc[c] += (q >> (8 * c)) & 0xFF;
						}
					if (n) cur[y * s + x] = ((sc[0] / n) | (sc[1] / n) << 8 | (sc[2] / n) << 16) & 0x00FFFFFFu;
				}
		}
		m.level[k] = out;
		for (int y = 0; y <= s; ++y)
			for (int x = 0; x < s; ++x)
				out[y * s + x] = uint64_t(cur[(y & msk) * s + x]) | uint64_t(cur[(y & msk) * s + ((x + 1) & msk)]) << 32;
		out += size_t(s + 1) * size_t(s);
		uint32_t *t = prev; prev = cur; cur = t;
	}
	delete[] scratch;
}

#if defined(__riscv_vector)
// THE VECTOR UNIT'S OWN COSTS (bench): cycles a step of 32 lanes of a few kinds of
// instruction, and of vadd at each group size, independent and chained
#define VOPS8(LM, OPS) asm volatile("vsetvli zero, %0, e32, " LM ", ta, ma\n" OPS : : "r"(avl) : "memory")
#define VADD8(D0, D1, D2, D3, D4, D5, D6, D7, S) \
	"vadd.vv " D0 "," D0 "," S "\nvadd.vv " D1 "," D1 "," S "\nvadd.vv " D2 "," D2 "," S "\nvadd.vv " D3 "," D3 "," S "\n" \
	"vadd.vv " D4 "," D4 "," S "\nvadd.vv " D5 "," D5 "," S "\nvadd.vv " D6 "," D6 "," S "\nvadd.vv " D7 "," D7 "," S "\n"
static void bench_ops(void (*log)(const char *))
{
	static uint32_t buf[4096], out[4096];
	static uint32_t idx[64];
	for (int i = 0; i < 64; ++i) idx[i] = uint32_t(((i * 37) & 63) * 64 * 4);
	char line[200];
	const int reps = 100000;
	const size_t avl = 1024;
	double ind[4], dep[4];
	for (int i = 0; i < 4; ++i)
	{
		uint64_t t0 = plat_time_us();
		for (int r = 0; r < reps; ++r)
			switch (i)
			{
			case 0: VOPS8("m1", VADD8("v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15", "v1")); break;
			case 1: VOPS8("m2", VADD8("v8", "v10", "v12", "v14", "v16", "v18", "v20", "v22", "v2")); break;
			case 2: VOPS8("m4", VADD8("v8", "v12", "v16", "v20", "v24", "v28", "v8", "v12", "v4")); break;
			case 3: VOPS8("m8", VADD8("v8", "v16", "v24", "v8", "v16", "v24", "v8", "v16", "v0")); break;
			}
		uint64_t t1 = plat_time_us();
		for (int r = 0; r < reps; ++r)
			switch (i)
			{
			case 0: VOPS8("m1", VADD8("v8", "v8", "v8", "v8", "v8", "v8", "v8", "v8", "v1")); break;
			case 1: VOPS8("m2", VADD8("v8", "v8", "v8", "v8", "v8", "v8", "v8", "v8", "v2")); break;
			case 2: VOPS8("m4", VADD8("v8", "v8", "v8", "v8", "v8", "v8", "v8", "v8", "v4")); break;
			case 3: VOPS8("m8", VADD8("v8", "v8", "v8", "v8", "v8", "v8", "v8", "v8", "v0")); break;
			}
		uint64_t t2 = plat_time_us();
		ind[i] = double(t1 - t0) * 1750.0 / double(reps) / 8.0;
		dep[i] = double(t2 - t1) * 1750.0 / double(reps) / 8.0;
	}
	snprintf(line, sizeof line, "raster: vadd cycles, independent / chained: m1 %.1f / %.1f, m2 %.1f / %.1f, m4 %.1f / %.1f, m8 %.1f / %.1f",
	         ind[0], dep[0], ind[1], dep[1], ind[2], dep[2], ind[3], dep[3]);
	log(line);
	const size_t vl = __riscv_vsetvlmax_e32m2();
	const vu ix = __riscv_vle32_v_u32m2(idx, vl);
	vu acc = __riscv_vmv_v_x_u32m2(0, vl);
	uint64_t t[4];
	uint64_t t0 = plat_time_us();
	for (int r = 0; r < reps; ++r) acc = __riscv_vadd_vv_u32m2(acc, __riscv_vle32_v_u32m2(buf + (r & 63) * 32, vl), vl);
	t[0] = plat_time_us() - t0; t0 = plat_time_us();
	for (int r = 0; r < reps; ++r) acc = __riscv_vadd_vv_u32m2(acc, __riscv_vluxei32_v_u32m2(buf + (r & 63), ix, vl), vl);
	t[1] = plat_time_us() - t0; t0 = plat_time_us();
	for (int r = 0; r < reps; ++r) __riscv_vse32_v_u32m2(out + (r & 63) * 32, acc, vl);
	t[2] = plat_time_us() - t0; t0 = plat_time_us();
	for (int r = 0; r < reps; ++r) __riscv_vsuxei32_v_u32m2(out + (r & 63) * 32, ix, acc, vl);
	t[3] = plat_time_us() - t0;
	buf[0] = __riscv_vmv_x_s_u32m2_u32(acc);
	auto cyc = [&](uint64_t us) { return double(us) * 1750.0 / double(reps); };
	snprintf(line, sizeof line, "raster: a step of 32 lanes, cycles: vle %.1f, gather %.1f, vse %.1f, scatter %.1f",
	         cyc(t[0]), cyc(t[1]), cyc(t[2]), cyc(t[3]));
	log(line);
}
#endif

// THE PIXEL BENCHMARK: a row of a tile's pixels -- a wall going away, filtered and
// mip-mapped as set -- long and short, by the vector pipeline and by the scalar
// code; cycles at the X280's 1750 MHz (Porting.md 1b) from the microsecond clock
// (U-mode has no rdcycle here).
void bench(void (*log)(const char *))
{
#if defined(__riscv_vector)
	bench_ops(log);
#endif
	static uint8_t tile[65536];
	static uint32_t pal[256];
	static uint64_t mem[kMipTexels];
	static Mip mip;
	for (int i = 0; i < 65536; ++i) tile[i] = uint8_t((i * 2654435761u) >> 24) | 1;
	for (int i = 0; i < 256; ++i) pal[i] = 0xFF000000u | uint32_t(i * 0x010101);
	make_mip(mip, mem, tile, pal);
	const int W = 512;
	static uint32_t color[W];
	static float depth[W];
	Tri t{};
	t.mode = TILE; t.blend = B_NONE; t.flags = F_DEPTH_TEST | F_DEPTH_WRITE | F_COLOR_WRITE;
	t.soft = 0;
	t.tex = &mip;
	// a triangle whose row 0 is x in [0, 2048), clipped to [0, len)
	t.x[0] = 0.0f; t.y[0] = 0.0f; t.x[1] = 4096.0f; t.y[1] = 0.0f; t.x[2] = 0.0f; t.y[2] = 1.0f;
	t.s[1] = -4096.0f; t.lo[1] = 0.0f; t.hi[1] = 1.0f;
	t.lo[2] = 0.0f; t.hi[2] = 1.0f;
	t.y0 = 0; t.y1 = 1; t.cy0 = 0; t.cy1 = 1;
	t.iw = Plane{0.01f, 1e-6f, 0.0f};
	t.uw = Plane{0.0f, 0.0071f, 0.0f}; t.vw = Plane{0.0f, 0.0013f, 0.0f};
	t.l  = Plane{40.0f, 0.3f, 0.0f};
	t.u0 = t.v0 = -1e9f;  t.u1 = t.v1 = 1e9f;
	char line[160];
	static const int lens[] = {480, 64, 24, 8, 4, 2, 1};
	const bool vector = g_vector;
	for (int len : lens)
		for (int vec = 0; vec < 2; ++vec)
		{
#if !defined(__riscv_vector)
			if (vec) continue;
#endif
			g_vector = vec;
			vector_min = vec ? 1 : kVectorMin;
			t.cx0 = 0; t.cx1 = int16_t(len);
			const int reps = 2000000 / len + 1;
			const uint64_t t0 = plat_time_us();
			for (int r = 0; r < reps; ++r)
			{
				fill_words(reinterpret_cast<uint32_t *>(depth), 0, size_t(len));
				draw_tri(color, depth, W, 0, t, 0, 1);
			}
			const uint64_t t1 = plat_time_us();
			snprintf(line, sizeof line, "raster: bench %s, a row of %d: %.1f cycles a pixel",
			         vec ? "vector" : "scalar", len, double(t1 - t0) * 1750.0 / double(reps) / double(len));
			log(line);
		}
	g_vector = vector;
	vector_min = kVectorMin;
}

}  // namespace ra
