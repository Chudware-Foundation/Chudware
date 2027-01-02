// test_source_problems.cpp — ctest for the Parts Library's "could not search" wording
// (src/ui/parts/source_problems.cpp). No GL, ImGui or AppState.
#include "ui/parts/source_problems.h"

#include <cstdio>
#include <string>

static int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

using ui::parts::describeProblems;
using ui::parts::Notice;

static std::string label(const std::string& site) { return site == "homedepot" ? "Home Depot" : site; }

int main() {
    {   // Same reason -> one line; what the user can fix comes first.
        const auto p = describeProblems({{"homedepot", "blocked", ""},
                                         {"amazon", "timeout", ""},
                                         {"lowes", "blocked", ""},
                                         {"digikey", "captcha", ""}}, label);
        CHECK(p.failed == 4);
        CHECK(p.needsUser);
        CHECK(!p.needsQuery);
        CHECK(p.text() == "Wants a check in the browser: digikey\n"
                          "Refused the automated search: Home Depot, lowes\n"
                          "Took too long: amazon");
    }
    {   // Each failed vendor is offered on its own site once, when it has a search page.
        const auto p = describeProblems({{"amazon", "timeout", "", "https://a.example/s?k=608"},
                                         {"homedepot", "blocked", "", "https://h.example/s/608"},
                                         {"homedepot", "timeout", "", "https://h.example/s/608"},
                                         {"thk", "blocked", "", ""}}, label);
        CHECK(p.failed == 3);
        CHECK(p.links.size() == 2);
        CHECK(p.links[0].name == "Home Depot" && p.links[0].url == "https://h.example/s/608");
        CHECK(p.links[1].name == "amazon");
    }
    {   // A vendor reported twice counts once.
        const auto p = describeProblems({{"mouser", "timeout", ""}, {"mouser", "login_required", ""}}, label);
        CHECK(p.failed == 1);
        CHECK(p.text() == "Needs you to sign in: mouser");
    }
    {   // Unknown reasons still name the vendor, never the internal code.
        const auto p = describeProblems({{"thk", "some_new_code", ""}}, label);
        CHECK(p.text() == "Could not be searched: thk");
        CHECK(!p.needsUser);
    }
    {   // Our own fault is not put on the vendor.
        const auto p = describeProblems({{"thk", "browser_unavailable", ""}}, label);
        CHECK(p.text() == "Chudware's built-in browser did not start: thk");
    }
    {   // Not failures: a deferred KiCad browse, a category that needs a typed search.
        const auto p = describeProblems({{"KiCad", "native_browse_deferred", ""},
                                         {"", "query_required", ""}}, label);
        CHECK(p.failed == 0);
        CHECK(p.needsQuery);
        CHECK(p.lines.empty());
    }
    {   // Whole-service failures.
        CHECK(describeProblems({{"browser", "cef_unavailable", ""}}, label).failed == 1);
        const auto p = describeProblems({{"", "web_search_failed", "Worker stopped"}}, label);
        CHECK(p.failed == 1);
        CHECK(p.text() == "Worker stopped");
    }
    CHECK(describeProblems({}, label).failed == 0);

    if (g_failures == 0) std::printf("test_source_problems: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
