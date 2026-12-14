#include "doc/document.h"
#include "geom/dress.h"

#include <cstdlib>
#if defined(_WIN32)
#include <windows.h>
#endif

// The answer is written by now, and a check that was overtaken may still be running: end
// without unloading anything from under it.
int main(int argc, char** argv) {
    const int code =
        geom::fillet_worker_main(argc, argv, &chudware::doc::validate_fillet_solid);
#if defined(_WIN32)
    ::TerminateProcess(::GetCurrentProcess(), static_cast<UINT>(code));
#endif
    std::_Exit(code);
}
