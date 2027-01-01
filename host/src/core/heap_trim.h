#pragma once

#include <chrono>

#ifdef __GLIBC__
#include <malloc.h>
#endif

namespace core {

// glibc keeps most of what was freed in the process, and a closed part or a large read leaves
// hundreds of megabytes there. Call heapFreed() after such a release; the main loop calls
// trimFreedHeap() at a quiet moment, which hands the memory back to the system two seconds after
// the last release. Other C libraries return large blocks by themselves, so there both do nothing.
inline std::chrono::steady_clock::time_point& heapFreedAt() {
    static std::chrono::steady_clock::time_point at;
    return at;
}
inline void heapFreed() { heapFreedAt() = std::chrono::steady_clock::now(); }
inline void trimFreedHeap() {
#ifdef __GLIBC__
    auto& at = heapFreedAt();
    if (at == std::chrono::steady_clock::time_point{} ||
        std::chrono::steady_clock::now() - at < std::chrono::seconds(2)) return;
    at = {};
    malloc_trim(0);
#endif
}

}  // namespace core
