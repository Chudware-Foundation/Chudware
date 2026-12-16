// Shared CHOLMOD/BLAS worker-thread cap for the sparse sim solvers (P2 / F3).
//
// CHOLMOD's supernodal kernels and the OpenMP-based system BLAS they call will happily
// take every core; a long solve must never starve the GUI/render/IPC threads (see
// fea_static.cpp's apply_solver_thread_cap, whose convention this mirrors). Past ~8
// threads the supernodal DGEMM saturates memory bandwidth on this class of desktop and
// oversubscribes against CHOLMOD's own OpenMP pool, so every path — including
// CHUDWARE_FEA_THREADS — is clamped to min(hardware minus two, 8). The environment
// value is a requested benchmarking cap, never permission for unbounded threads.
// F3: the cap is sourced from the resource governor / shared thread pool so nested
// solves share ONE budget instead of each ad-hoc OMP region oversubscribing.
// Static solves can additionally lower the default for small systems. An explicit
// benchmark request always stays within the same host limit.
#pragma once

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <string>

#include "util/resource_governor.h"
#include "util/thread_pool.h"

#ifdef CHUDWARE_HAVE_OPENMP
#include <omp.h>
#endif

namespace chudware::sim {

// Governed host thread budget for heavy solver kernels: min(pool max, hw-2, 8).
// CHUDWARE_FEA_THREADS requests a deterministic value within that hard host cap.
// Malformed, trailing-junk, zero and overflowed values are ignored. Always >= 1.
inline int governed_solver_threads(int preferred = 8) {
    const unsigned hw = chudware::governor::available_cpus();
    const unsigned available = hw > 2 ? hw - 2 : 1;
    const int hw_cap = static_cast<int>(std::min(available, 8u));

    if (const char* e = std::getenv("CHUDWARE_FEA_THREADS")) {
        errno = 0;
        char* end = nullptr;
        const long parsed = std::strtol(e, &end, 10);
        if (errno == 0 && end != e && *end == '\0' && parsed >= 1)
            return static_cast<int>(std::min(static_cast<unsigned long>(parsed),
                                             static_cast<unsigned long>(hw_cap)));
    }

    const auto& pool = chudware::pool::shared();
    return pool.in_worker() ? 1 : std::max(1, std::min({preferred, pool.max_workers(), hw_cap}));
}

inline void cap_solver_threads_for_host() {
#if defined(CHUDWARE_HAVE_OPENMP)
    const int want = governed_solver_threads();
    omp_set_num_threads(want);
    // Belt-and-suspenders for BLAS backends that read the env (FlexiBLAS/OpenBLAS).
    const std::string s = std::to_string(want);
#if defined(_WIN32)
    _putenv_s("OMP_NUM_THREADS", s.c_str());
    _putenv_s("OPENBLAS_NUM_THREADS", s.c_str());
#else
    setenv("OMP_NUM_THREADS", s.c_str(), 1);
    setenv("OPENBLAS_NUM_THREADS", s.c_str(), 1);
#endif
#else
    (void)governed_solver_threads();
#endif
}

}  // namespace chudware::sim
