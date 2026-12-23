// Built with AVX2 enabled (core/CMakeLists.txt) and called only after a CPU check.
#ifdef __AVX2__
#define LBM_ROWS_NS lbm_avx2
#include "sim/lbm_rows.inc"
namespace chudware::sim::lbm_avx2 { bool built() { return true; } }
#else
#include "sim/lbm_rows.h"
namespace chudware::sim::lbm_avx2 {
void scatter_row(const float* const*, float* const*, int, float, float) {}
void gather_row(const float* const*, float* const*, int) {}
bool built() { return false; }
}  // namespace chudware::sim::lbm_avx2
#endif
