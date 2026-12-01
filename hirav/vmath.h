// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
#ifndef HIRAV_OL_VMATH_H
#define HIRAV_OL_VMATH_H
// vmath.h -- a little maths in lanes for OpenLara's renderer (Hira-V; not part of
// OpenLara): what the effects need (the caustics, the wobble, the ripple).
#if defined(__riscv_vector)
#include <riscv_vector.h>
#include "thvcompat.hpp"                 // what XTheadVector (the C920) lacks, as 1.0 names it

namespace hv {

// sin(x), x in radians, near enough for water (within ~0.06; the effects need no more):
// x in turns, r its offset from the nearest whole one (-0.5..0.5), and sin as the
// parabola through its zeros and peaks, 8r - 16r|r| -- six instructions
inline vfloat32m2_t vsin(vfloat32m2_t x, size_t vl)
{
	const vfloat32m2_t f = __riscv_vfmul_vf_f32m2(x, 0.159154943f, vl);
	const vfloat32m2_t r = __riscv_vfsub_vv_f32m2(f, __riscv_vfcvt_f_x_v_f32m2(__riscv_vfcvt_x_f_v_i32m2(f, vl), vl), vl);
	return __riscv_vfmul_vv_f32m2(r, __riscv_vfnmsac_vf_f32m2(__riscv_vfmv_v_f_f32m2(8.0f, vl), 16.0f, __riscv_vfabs_v_f32m2(r, vl), vl), vl);
}

}  // namespace hv
#endif

#endif
