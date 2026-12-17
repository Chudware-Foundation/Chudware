// Auto-compaction threshold of one model, as Settings → AI → Compaction configures it.
//
// Mirrors services/agent/compaction_threshold.py (resolve + clamp_to_window), which turns
// config.json agent.compaction.threshold_tokens / model_thresholds into OMP's per-model
// compaction settings: keep the two in step. Defaults: every Anthropic model compacts at 400k,
// any other model at 500k when its window is >= 1M tokens and at 250k otherwise, never above
// 90% of the window. A user threshold or per-model override replaces the default.
#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace ui::compaction {

constexpr int64_t kAnthropicTokens   = 400000;
constexpr int64_t kLargeWindowTokens = 500000;
constexpr int64_t kDefaultTokens     = 250000;
constexpr int64_t kLargeWindow       = 1000000;
constexpr int64_t kMinTokens         = 10000;
constexpr int64_t kMaxTokens         = 10000000;
constexpr size_t  kMaxOverrides      = 64;

struct Config {
    int64_t thresholdTokens = 0;   // 0 = Chudware's per-model defaults
    std::vector<std::pair<std::string, int64_t>> overrides;   // selector -> tokens, config order
};

inline bool validTokens(int64_t v) { return v >= kMinTokens && v <= kMaxTokens; }

// OMP's selector rule: "provider/model-id" or "provider/prefix*" ('*' only last).
inline bool validSelector(const std::string& s) {
    if (s.empty() || s.size() > 256) return false;
    const size_t star = s.find('*');
    if (star != std::string::npos && star != s.size() - 1) return false;
    const size_t slash = s.find('/');
    return slash != std::string::npos && slash > 0 && slash != s.size() - 1;
}

// agent.compaction (the object) -> Config. Invalid entries are skipped here; the worker
// refuses them, and the settings page never writes them.
inline Config parseConfig(const nlohmann::json& compaction) {
    Config c;
    if (!compaction.is_object()) return c;
    const auto t = compaction.find("threshold_tokens");
    if (t != compaction.end() && t->is_number_integer() && validTokens(t->get<int64_t>()))
        c.thresholdTokens = t->get<int64_t>();
    const auto m = compaction.find("model_thresholds");
    if (m != compaction.end() && m->is_object()) {
        for (auto it = m->begin(); it != m->end() && c.overrides.size() < kMaxOverrides; ++it) {
            if (validSelector(it.key()) && it->is_number_integer() &&
                validTokens(it->get<int64_t>()))
                c.overrides.emplace_back(it.key(), it->get<int64_t>());
        }
    }
    return c;
}

inline bool isAnthropic(const std::string& provider, const std::string& model) {
    if (provider == "anthropic") return true;
    std::string lower = model;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char ch) { return (char)std::tolower(ch); });
    return lower.find("claude") != std::string::npos;
}

inline int64_t clampToWindow(int64_t tokens, int64_t window) {
    return window > 0 ? std::min(tokens, (int64_t)(window * 0.9)) : tokens;
}

struct Threshold {
    int64_t     tokens = 0;
    std::string source;   // "default", "global" or the matching override selector
};

inline Threshold resolve(const std::string& provider, const std::string& model, int64_t window,
                         const Config& c) {
    const std::string key = provider + "/" + model;
    const std::pair<std::string, int64_t>* best = nullptr;
    for (const auto& o : c.overrides) {
        if (o.first == key) return {o.second, o.first};
        if (o.first.back() == '*' && key.compare(0, o.first.size() - 1, o.first, 0,
                                                 o.first.size() - 1) == 0 &&
            (!best || o.first.size() > best->first.size()))
            best = &o;
    }
    if (best) return {best->second, best->first};
    if (c.thresholdTokens > 0) return {clampToWindow(c.thresholdTokens, window), "global"};
    const int64_t base = isAnthropic(provider, model) ? kAnthropicTokens
                         : window >= kLargeWindow   ? kLargeWindowTokens
                                                    : kDefaultTokens;
    return {clampToWindow(base, window), "default"};
}

// Where OMP actually triggers for a fixed threshold: at or above the window it compacts at
// the window minus its reserve (15%, at least 16384 tokens).
inline int64_t effectiveTrigger(int64_t tokens, int64_t window) {
    if (window <= 0 || tokens < window) return window > 0 ? std::min(tokens, window - 1) : tokens;
    const int64_t reserve = std::max<int64_t>(window * 15 / 100, 16384);
    return std::max<int64_t>(0, std::min(window - 1, window - reserve));
}

}  // namespace ui::compaction
