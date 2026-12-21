#include "tool_panel_catalog.h"
#include "tool_panel_tables.h"

#include <algorithm>

namespace tool_panel_tables {

const Families& offlineFamilies() {
    static const Families families = [] {
        Families result;
        result.reserve(kFamToolMapN);
        for (const auto& family : kFamToolMap) {
            auto& tools = result.emplace_back(family.fam, std::vector<std::string>{}).second;
            tools.reserve(family.n);
            for (int i = 0; i < family.n; ++i) {
                // The snapshot includes external MCP tools. Only a live worker
                // can confirm that these legacy views belong in the panel.
                const std::string_view name = family.tools[i];
                if (name == "undo" || name == "redo" || name == "apply_ascii_edits" ||
                    (name.substr(0, 7) == "render_" && name.substr(name.size() - 6) == "_ascii"))
                    continue;
                tools.emplace_back(name);
            }
        }
        return result;
    }();
    return families;
}

// The generator sorts descriptions and guidance by tool name.
template<class Row>
static const Row* findTool(const Row* rows, int count, std::string_view name) {
    const auto* end = rows + count;
    const auto* it = std::lower_bound(rows, end, name,
        [](const Row& row, std::string_view key) { return row.name < key; });
    return it != end && it->name == name ? it : nullptr;
}

const char* description(std::string_view name) {
    const auto* row = findTool(kToolDescs, kToolDescsN, name);
    return row ? row->desc : nullptr;
}

const ToolGuidance* guidance(std::string_view name) {
    return findTool(kToolGuidance, kToolGuidanceN, name);
}

}  // namespace tool_panel_tables
