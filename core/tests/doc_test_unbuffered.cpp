// Linked into every document suite. On Windows, output to a pipe (ctest's) is held in 4 KB
// blocks, and a test killed at its timeout loses what was still held: a hanging case then
// cannot be named from the log. Writing stdout unbuffered there keeps every line.
#include <cstdio>

#ifdef _WIN32
namespace {
const bool unbuffered = std::setvbuf(stdout, nullptr, _IONBF, 0) == 0;
}  // namespace
#endif
