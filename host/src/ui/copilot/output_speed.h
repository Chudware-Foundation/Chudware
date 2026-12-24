#pragma once
// Average output speed of a conversation: what each finished provider request of the root agent
// (agent.usage) contributes, how it is saved with its message, and the figure the composer shows
// beside the context ring. GL-free; tests/test_output_speed.cpp.
#include "core/app_state.h"

#include <cstdio>
#include <string>
#include <vector>

namespace ui {

// A replayed event carries the id it had the first time and is dropped. A request with no output
// or no measurable duration says nothing about speed.
inline void recordUsage(ChatMsg& m, const std::string& id, int outTokens, int durationMs) {
    if (outTokens <= 0 || durationMs <= 100) return;
    if (!id.empty())
        for (auto it = m.usage.rbegin(); it != m.usage.rend(); ++it)
            if (it->id == id) return;
    m.usage.push_back({id, outTokens, durationMs});
}

// Saved as [[id, output tokens, duration ms], ...].
inline nlohmann::json usageToJson(const std::vector<UsageSample>& usage) {
    nlohmann::json out = nlohmann::json::array();
    for (const UsageSample& u : usage)
        out.push_back(nlohmann::json::array({u.id, u.outTokens, u.durationMs}));
    return out;
}
inline void usageFromJson(ChatMsg& m, const nlohmann::json& saved) {
    if (!saved.is_array()) return;
    for (const auto& u : saved)
        if (u.is_array() && u.size() == 3 && u[0].is_string() && u[1].is_number_integer() &&
            u[2].is_number_integer())
            recordUsage(m, u[0].get<std::string>(), u[1].get<int>(), u[2].get<int>());
}
// The usage line older builds saved as an activity row: stage "usage:<id>", detail JSON.
inline void usageFromLegacyRow(ChatMsg& m, const std::string& stage, const std::string& detail) {
    const nlohmann::json j = nlohmann::json::parse(detail, nullptr, /*allow_exceptions=*/false);
    if (!j.is_object()) return;
    const auto num = [&j](const char* key) {
        const auto it = j.find(key);
        return it != j.end() && it->is_number_integer() ? it->get<int>() : 0;
    };
    recordUsage(m, stage.rfind("usage:", 0) == 0 ? stage.substr(6) : stage, num("out"),
                num("duration_ms"));
}

// All output tokens over all the time spent producing them, so a long reply weighs more than a
// one-line one. 0 = nothing measured yet.
inline double averageOutputSpeed(const std::vector<ChatMsg>& chat) {
    double tokens = 0.0, ms = 0.0;
    for (const ChatMsg& m : chat)
        for (const UsageSample& u : m.usage) {
            tokens += u.outTokens;
            ms += u.durationMs;
        }
    return ms > 0.0 ? tokens * 1000.0 / ms : 0.0;
}

// "119 tok/s", "8.4 tok/s"; empty when nothing is measured.
inline std::string outputSpeedText(double tokensPerSecond) {
    if (tokensPerSecond <= 0.0) return {};
    char buf[32];
    std::snprintf(buf, sizeof(buf), tokensPerSecond < 9.95 ? "%.1f tok/s" : "%.0f tok/s",
                  tokensPerSecond);
    return buf;
}

}  // namespace ui
