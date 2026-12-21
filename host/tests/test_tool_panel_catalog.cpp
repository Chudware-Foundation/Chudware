// Compare lookups against every generated row, including the endpoints.
// The settings panel can start before a live worker is available.
#include "ui/tool_panel_catalog.h"
#include "ui/tool_panel_tables.h"

#include <cstdio>
#include <cstring>

using namespace tool_panel_tables;

static int fail(const char* what, const char* name) {
    std::fprintf(stderr, "%s: %s\n", what, name);
    return 1;
}

int main() {
    for (const auto& row : kToolDescs) {
        const char* text = description(row.name);
        if (!text || std::strcmp(text, row.desc))
            return fail("Wrong description", row.name);
    }
    for (const auto& row : kToolGuidance) {
        const auto* found = guidance(row.name);
        if (!found || std::strcmp(found->name, row.name) ||
            std::strcmp(found->note, row.note) || found->timeout_s != row.timeout_s ||
            found->max_calls != row.max_calls ||
            std::strcmp(found->param_defaults_json, row.param_defaults_json))
            return fail("Wrong guidance", row.name);
    }
    for (const char* missing : {"", "get_job/unknown", "~"}) {
        if (description(missing) || guidance(missing))
            return fail("Unexpected match", missing);
    }

    const auto& families = offlineFamilies();
    if (families.size() != kFamToolMapN || &families != &offlineFamilies())
        return fail("Expected one reusable list", "families");
    for (int i = 0; i < kFamToolMapN; ++i) {
        const auto& row = kFamToolMap[i];
        std::vector<std::string> expected;
        for (int j = 0; j < row.n; ++j) {
            const std::string name = row.tools[j];
            if (name == "undo" || name == "redo" || name == "apply_ascii_edits") continue;
            if (name.rfind("render_", 0) == 0 && name.compare(name.size() - 6, 6, "_ascii") == 0)
                continue;
            expected.push_back(name);
        }
        if (families[i].first != row.fam || families[i].second != expected)
            return fail("Changed offline family or tool order", row.fam);
    }
    std::printf("Checked %d families, %d descriptions and %d guidance entries\n",
                kFamToolMapN, kToolDescsN, kToolGuidanceN);
    return 0;
}
