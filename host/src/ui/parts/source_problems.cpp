#include "ui/parts/source_problems.h"

#include <algorithm>
#include <utility>

namespace ui {
namespace parts {
namespace {

struct Wording {
    const char* reason;
    const char* text;
    bool        needsUser;
};

// Display order: what the user can fix comes first.
constexpr Wording kWordings[] = {
    {"login_required",       "Needs you to sign in", true},
    {"no_profile",           "Needs you to sign in", true},
    {"credentials_required", "Needs an API key", true},
    {"captcha",              "Wants a check in the browser", true},
    {"browser_unavailable",  "Chudware's built-in browser did not start", false},
    {"blocked",              "Refused the automated search", false},
    {"rate_limited",         "Asked us to slow down", false},
    {"timeout",              "Took too long", false},
    {"parse_failed",         "Sent a page Chudware could not read", false},
    {"transport_failed",     "Could not be reached", false},
    {"unavailable",          "Could not be reached", false},
};
constexpr Wording kOther = {"", "Could not be searched", false};

const Wording& wordingFor(const std::string& reason) {
    for (const auto& w : kWordings)
        if (reason == w.reason) return w;
    return kOther;
}

}  // namespace

std::string SourceProblems::text() const {
    std::string out;
    for (const auto& line : lines) {
        if (!out.empty()) out += '\n';
        out += line;
    }
    return out;
}

SourceProblems describeProblems(const std::vector<Notice>& notices,
                                const std::function<std::string(const std::string&)>& label) {
    SourceProblems out;
    std::vector<std::string> seen;
    std::vector<std::pair<std::string, std::string>> groups;   // wording -> vendor names
    const auto add = [&groups](const char* text, const std::string& name) {
        for (auto& g : groups)
            if (g.first == text) { g.second += ", " + name; return; }
        groups.emplace_back(text, name);
    };
    const auto collect = [&](const Wording& want) {
        for (const auto& n : notices) {
            if (n.site.empty() || n.reason == "native_browse_deferred" ||
                n.reason == "query_required" || n.reason == "cef_unavailable" ||
                n.reason == "web_search_failed")
                continue;
            if (&wordingFor(n.reason) != &want) continue;
            // One vendor counts once, under the reason the user can do most about.
            if (std::find(seen.begin(), seen.end(), n.site) != seen.end()) continue;
            seen.push_back(n.site);
            ++out.failed;
            out.needsUser |= want.needsUser;
            add(want.text, label(n.site));
            if (!n.searchUrl.empty()) out.links.push_back({label(n.site), n.searchUrl});
        }
    };
    for (const auto& w : kWordings) collect(w);
    collect(kOther);

    for (const auto& n : notices) {
        if (n.reason == "query_required") {
            out.needsQuery = true;
        } else if (n.reason == "cef_unavailable") {
            ++out.failed;
            out.lines.push_back("The built-in browser most web sources need is missing from this build.");
        } else if (n.reason == "web_search_failed") {
            ++out.failed;
            out.lines.push_back(n.hint);
        }
    }
    for (const auto& g : groups) out.lines.push_back(g.first + ": " + g.second);
    return out;
}

}  // namespace parts
}  // namespace ui
