#include "doc/document.h"
#include "doc/foreign_shapes.h"
#include "geom/dress.h"
#include "util/process_isolation.h"

#include <cstdlib>
#if defined(_WIN32)
#include <windows.h>
#endif

// The answer is written by now, and a check that was overtaken may still be running: end
// without unloading anything from under it.
int main(int argc, char** argv) {
    const int code = chudware::util::is_shape_decode_command(argc, argv)
        ? chudware::util::shape_decode_worker_main(argc, argv,
                                                   &chudware::doc::decode_foreign_request)
        : geom::fillet_worker_main(argc, argv, &chudware::doc::validate_fillet_solid);
#if defined(_WIN32)
    ::TerminateProcess(::GetCurrentProcess(), static_cast<UINT>(code));
#endif
    std::_Exit(code);
}
