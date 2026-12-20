#pragma once

#include <string>
#include <string_view>

namespace chudware::source {

// Absolute source-tree paths for test fixtures and developer data fallbacks.
std::string path(std::string_view relative);
extern const char materialsRegistry[];
extern const char camLibrary[];
extern const char advisorDir[];

}  // namespace chudware::source
