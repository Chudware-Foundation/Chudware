#pragma once

#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace startup_trace {

// main() supplies the first mark, so every translation unit shares the same
// process-entry reference. Disabled tracing never reads the clock or formats output.
// CHUDWARE_STARTUP_TRACE=1 writes to stderr; any other value names a file to append to, for
// launches whose stderr goes nowhere (a Store package started from the shell).
inline void mark(const char* phase) {
    static FILE* const out = []() -> FILE* {
        const char* value = std::getenv("CHUDWARE_STARTUP_TRACE");
        if (!value || !*value) return nullptr;
        if (value[0] == '1' && value[1] == '\0') return stderr;
        return std::fopen(value, "a");
    }();
    if (!out) return;
    using Clock = std::chrono::steady_clock;
    static const auto started = Clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now() - started).count();
    std::fprintf(out, "[startup] +%lld ms %s\n", static_cast<long long>(ms), phase);
    std::fflush(out);
}

}  // namespace startup_trace
