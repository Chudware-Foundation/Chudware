// tcmalloc has no malloc_trim. Where the daemon links it, malloc_trim(0) reached glibc's own,
// unused heap and gave nothing back, so the memory of closed documents stayed with the daemon.
// This definition comes first for the engine library too: the executable exports it.
#include <malloc.h>

#include <atomic>
#include <chrono>
#include <cstddef>

extern "C" void MallocExtension_ReleaseFreeMemory(void);

extern "C" int malloc_trim(std::size_t) noexcept {
    // Every edit ends with a trim, and the next one would fetch the same pages back (4 ms per
    // edit). The daemon's 15 s timer calls this too, so a skipped one is made up for.
    using namespace std::chrono;
    static std::atomic<long long> next{0};
    const long long now = duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    long long due = next.load();
    if (now < due || !next.compare_exchange_strong(due, now + 5000)) return 0;
    MallocExtension_ReleaseFreeMemory();
    return 1;
}
