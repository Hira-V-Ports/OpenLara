#ifndef HIRAV_OL_VMATH_H
#define HIRAV_OL_VMATH_H
// vmath.h -- a little maths in lanes for OpenLara's renderer (Hira-V; not part of
// OpenLara): what the effects need (the caustics, the wobble, the ripple).
#if defined(__riscv_vector)
#include <riscv_vector.h>

namespace hv {

// sin(x), x in radians, to ~1e-4: x = k pi + r, r in [-pi/2, pi/2]; r's odd polynomial
// to r^7, its sign flipped for an odd k
inline vfloat32m2_t vsin(vfloat32m2_t x, size_t vl)
{
	const vint32m2_t k = __riscv_vfcvt_x_f_v_i32m2(__riscv_vfmul_vf_f32m2(x, 0.318309886f, vl), vl);   // round to nearest
	const vfloat32m2_t r = __riscv_vfnmsac_vf_f32m2(x, 3.14159265f, __riscv_vfcvt_f_x_v_f32m2(k, vl), vl);
	const vfloat32m2_t r2 = __riscv_vfmul_vv_f32m2(r, r, vl);
	vfloat32m2_t p = __riscv_vfmadd_vf_f32m2(r2, -1.0f / 5040.0f, __riscv_vfmv_v_f_f32m2(1.0f / 120.0f, vl), vl);
	p = __riscv_vfmadd_vv_f32m2(p, r2, __riscv_vfmv_v_f_f32m2(-1.0f / 6.0f, vl), vl);
	p = __riscv_vfmadd_vv_f32m2(p, r2, __riscv_vfmv_v_f_f32m2(1.0f, vl), vl);
	p = __riscv_vfmul_vv_f32m2(p, r, vl);
	const vuint32m2_t flip = __riscv_vsll_vx_u32m2(__riscv_vand_vx_u32m2(__riscv_vreinterpret_v_i32m2_u32m2(k), 1, vl), 31, vl);
	return __riscv_vreinterpret_v_u32m2_f32m2(__riscv_vxor_vv_u32m2(__riscv_vreinterpret_v_f32m2_u32m2(p), flip, vl));
}

}  // namespace hv
#endif

#endif
