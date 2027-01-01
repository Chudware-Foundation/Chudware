// tcmalloc has no malloc_trim. Where the daemon links it, malloc_trim(0) reached glibc's own,
// unused heap and gave nothing back, so the memory of closed documents stayed with the daemon.
// This definition comes first for the engine library too: the executable exports it.
#include <malloc.h>

#include <cstddef>

extern "C" void MallocExtension_ReleaseFreeMemory(void);

extern "C" int malloc_trim(std::size_t) noexcept {
    MallocExtension_ReleaseFreeMemory();
    return 1;
}
