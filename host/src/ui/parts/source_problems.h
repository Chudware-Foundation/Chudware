// Turns the per-vendor "could not search" notices of a parts search into plain sentences.
// No ImGui or AppState: linked by host/tests/test_source_problems.cpp.
#pragma once
#include <functional>
#include <string>
#include <vector>

namespace ui {
namespace parts {

// parts_search "notices" — per-site skip reasons (login_required etc.) so stubbed vendors
// surface as a hint line instead of blank rows.
struct Notice {
    std::string site, reason, hint;
    std::string searchUrl;      // the same search on the vendor's own site, when it has one
};

struct SiteLink {
    std::string name, url;
};

struct SourceProblems {
    int  failed      = 0;       // vendors that could not be searched
    bool needsUser   = false;   // a sign-in, API key or browser check would fix at least one
    bool needsQuery  = false;   // the category has no browse term: the user has to type one
    std::vector<std::string> lines;   // one per reason: "Took too long: Amazon, MISUMI"

    std::vector<SiteLink> links;      // failed vendors whose own site can show the search

    std::string text() const;   // the lines, newline-separated
};

// `label` maps a site key to the vendor's name.
SourceProblems describeProblems(const std::vector<Notice>& notices,
                                const std::function<std::string(const std::string&)>& label);

}  // namespace parts
}  // namespace ui
