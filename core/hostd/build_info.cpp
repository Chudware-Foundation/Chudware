// Only this object needs recompiling when the daemon's version stamps change.
#include "build_info.h"
#include "api/chudware_version.h"
#include "version_info.h"

namespace hostd {

const char buildId[] = CHUDWARE_HOSTD_BUILD_ID;
const char versionLine[] = CHUDWARE_VERSION_LINE;

}  // namespace hostd
