// Settings can use the built-in catalog while the worker is starting. Keep
// the generated strings out of the settings panel's compilation unit.
#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tool_panel_tables {

using Families = std::vector<std::pair<std::string, std::vector<std::string>>>;

struct ToolGuidance {
    const char* name;
    const char* note;
    int timeout_s;
    int max_calls;
    const char* param_defaults_json;
};

// The built-in rows have static storage. Missing names return nullptr.
const Families& offlineFamilies();
const char* description(std::string_view name);
const ToolGuidance* guidance(std::string_view name);

}  // namespace tool_panel_tables
