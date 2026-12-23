// core/sim/lbm_rows.h: row kernels of the CPU wind tunnel (see lbm_rows.inc).
#pragma once

namespace chudware::sim {
namespace lbm_base {
void scatter_row(const float* const s[], float* const f[], int n, float omega, float smag);
void gather_row(const float* const f[], float* const s[], int n);
}  // namespace lbm_base
namespace lbm_avx2 {
void scatter_row(const float* const s[], float* const f[], int n, float omega, float smag);
void gather_row(const float* const f[], float* const s[], int n);
bool built();  // ask only after the CPU check; false when the compiler or architecture gave no AVX2 build
}  // namespace lbm_avx2
}  // namespace chudware::sim
