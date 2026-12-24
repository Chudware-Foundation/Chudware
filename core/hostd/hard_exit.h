#pragma once

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace hostd {

// Ends the process while a thread may still be stuck inside the engine. On Windows not
// ExitProcess: DLL detach would run OCCT teardown under the loader lock with that thread's
// locks still taken, and the daemon would hang instead of making room for the next one.
[[noreturn]] inline void hardExit(int code) {
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
    for (;;) Sleep(INFINITE);  // it does not return; the compiler cannot know
#else
    _exit(code);
#endif
}

}  // namespace hostd
