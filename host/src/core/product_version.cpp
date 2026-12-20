// Keep the configure-time commit, date and dirty flag out of the GUI's large sources.
#include "product_version.h"
#include "api/chudware_version.h"

namespace chudware::product {

const char version[] = CHUDWARE_VERSION;
const char gitSha[] = CHUDWARE_GIT_SHA;
const char versionLine[] = CHUDWARE_VERSION_LINE;
const bool dirty = CHUDWARE_BUILD_DIRTY != 0;

}  // namespace chudware::product
