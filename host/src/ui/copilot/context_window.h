#pragma once

#include <algorithm>
#include <cstdio>
#include <string>
#include <string_view>

namespace ui {

// OMP uses the input ceiling for these Codex rows. Preserve that budget for compaction.
// Other providers (and rows already reporting the total) include output in contextWindow.
// https://developers.openai.com/api/docs/models/gpt-6.3-astra
inline int modelContextWindow(std::string_view provider, std::string_view model, int window) {
    if (provider == "openai-codex" && window == 922000 &&
        (model.substr(0, 6) == "gpt-6." || model.substr(0, 6) == "gpt-6-"))
        return 1050000;
    return std::max(0, window);
}

struct ContextModel {
    std::string provider, id;
};

inline ContextModel contextModelFor(const std::string& provider, const char* model,
                                    std::string_view assignment, const std::string& assignedProvider,
                                    const std::string& assignedModel) {
    if (assignment == "fixed") return {assignedProvider, assignedModel};
    if (assignment == "auto") return {};
    return {provider, model};
}

struct ContextWindow {
    int runtime = 0;  // catalog or session budget, before any display adjustment
    int model = 0;    // total model capacity
    int meter = 0;    // a larger explicit setting can extend the scale
};

inline ContextWindow contextWindowFor(std::string_view provider, std::string_view model,
                                      int catalog, int reported, std::string_view source,
                                      int configured) {
    // The last turn may have used a different model or a smaller context tier.
    const bool trusted = source == "catalog" || source == "probe" || source == "user";
    const int runtime = catalog > 0 ? catalog : trusted ? std::max(0, reported) : 0;
    const int total = modelContextWindow(provider, model, runtime);
    return {runtime, total, std::max(total, configured)};
}

// Keep up to two decimal places for million-token windows (1.05M, 1.2M, 2M).
inline std::string fmtTokens(long long n) {
    if (n < 1000) return std::to_string(n);
    if (n < 999500) return std::to_string((n + 500) / 1000) + "k";
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f", n / 1000000.0);
    std::string out = buf;
    while (out.back() == '0') out.pop_back();
    if (out.back() == '.') out.pop_back();
    return out + "M";
}

}  // namespace ui
