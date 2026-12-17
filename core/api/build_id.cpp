// The only engine source that includes the generated build id, so that a new commit
// recompiles this file and not the engine.
#include "api/libchudware.h"
#include "sim/engine_build_id.h"
#include "version_info.h"  // CMake-configured CHUDWARE_HOSTD_BUILD_ID (shared with chudware-hostd)

// Same configure_file'd id chudware-hostd embeds (core/hostd/version_info.h.in) —
// one source of truth, so a matched-build daemon + engine report ONE id.
extern "C" CHUDWARE_API const char* chudware_build_id(void) { return CHUDWARE_HOSTD_BUILD_ID; }

namespace {
[[maybe_unused]] const bool build_id_set =
    (chudware::sim::engine_build_id = CHUDWARE_HOSTD_BUILD_ID, true);
}
