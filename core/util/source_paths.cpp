#include "source_paths.h"

namespace chudware::source {

std::string path(std::string_view relative) {
    return std::string(CHUDWARE_SOURCE_DIR "/").append(relative);
}

const char materialsRegistry[] = CHUDWARE_SOURCE_DIR "/core/data/materials/registry.json";
const char camLibrary[] = CHUDWARE_SOURCE_DIR "/core/data/cam/library.json";
#ifdef CHUDWARE_POLYMESH_ADVISOR_SOURCE_DIR
const char advisorDir[] = CHUDWARE_POLYMESH_ADVISOR_SOURCE_DIR;
#endif

}  // namespace chudware::source
