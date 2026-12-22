#pragma once
// fw_checks.h — what an emulated firmware run must show, as fields instead of assertion text.
//
// A check is a small record ({"kind":"gpio","pin":"PA5","level":1}); fwCheckText() writes the
// assertion fw_sim_run evaluates ("gpio:PA5=1") and fwCheckSentence() says one in words.
// No ImGui here; the panels draw fwCheckSettings() with settings_form.h.

#include <cstdio>
#include <regex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "../settings_model.h"

namespace ui {
namespace firmware {

inline nlohmann::json fwNewCheck() { return {{"kind", "uart"}, {"text", "hello"}}; }

namespace checks {

inline std::string text(const nlohmann::json& check, const char* key, const char* unset) {
    const auto it = check.find(key);
    return it != check.end() && it->is_string() ? it->get<std::string>() : std::string(unset);
}
inline double number(const nlohmann::json& check, const char* key, double unset) {
    const auto it = check.find(key);
    return it != check.end() && it->is_number() ? it->get<double>() : unset;
}
// Plain digits: the engine does not read exponents.
inline std::string shown(double v) {
    char digits[64];
    std::snprintf(digits, sizeof(digits), "%.6f", v);
    std::string out = digits;
    while (out.back() == '0') out.pop_back();
    if (out.back() == '.') out.pop_back();
    return out;
}

}  // namespace checks

inline std::string fwCheckText(const nlohmann::json& c) {
    using namespace checks;
    const std::string kind = text(c, "kind", "uart"), pin = text(c, "pin", "PA5");
    const std::string time = shown(number(c, "time_ms", 100.0)) + "ms";
    if (kind == "uart_within") return "uart_within:" + text(c, "text", "") + "@" + time;
    if (kind == "gpio") {
        const std::string when = text(c, "when", "end");
        return "gpio:" + pin + "=" + shown(number(c, "level", 1.0)) +
               (when == "end" ? "" : (when == "before" ? "@<" : when == "after" ? "@>" : "@") + time);
    }
    if (kind == "toggles") return "toggles:" + pin + text(c, "compare", ">=") + shown(number(c, "count", 2.0));
    if (kind == "period")
        return "period:" + pin + "=" + shown(number(c, "period_ms", 100.0)) + "ms+-" +
               shown(number(c, "tolerance_ms", 5.0)) + "ms";
    return "uart:" + text(c, "text", "");
}

// Why a check cannot be evaluated, or "".
inline std::string fwCheckProblem(const nlohmann::json& c) {
    const std::string kind = checks::text(c, "kind", "uart");
    if (kind == "uart" || kind == "uart_within")
        return checks::text(c, "text", "").find_first_not_of(" \t") == std::string::npos
                   ? "Enter the text to look for." : "";
    static const std::regex pin("P[A-K]([0-9]|1[0-5])");
    return std::regex_match(checks::text(c, "pin", "PA5"), pin) ? "" : "Enter a pin from PA0 to PK15.";
}

inline nlohmann::json fwCheckAssertions(const nlohmann::json& list) {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& c : list) out.push_back(fwCheckText(c));
    return out;
}

inline std::vector<form::Setting> fwCheckSettings(const nlohmann::json& record) {
    std::vector<form::Setting> out;
    out.push_back(form::list("/checks", "Checks", "check", fwNewCheck())
                      .tip("What the run must show to pass. Without checks it only has to run."));
    const nlohmann::json list = form::valueAt(record, "/checks");
    for (std::size_t i = 0; list.is_array() && i < list.size(); ++i) {
        const std::string path = "/checks/" + std::to_string(i), group = "Check " + std::to_string(i + 1);
        const std::string kind = checks::text(list[i], "kind", "uart");
        out.push_back(form::choice(path + "/kind", "What to check",
                                   {{"uart", "Serial text", "The text appears on the serial port (UART)."},
                                    {"uart_within", "Serial text in time", "The text appears before a time."},
                                    {"gpio", "Pin level", "A pin is high or low."},
                                    {"toggles", "Pin changes", "How often a pin changes its level."},
                                    {"period", "Pin period", "How regularly a pin rises."}})
                          .in(group).required());
        if (kind == "uart" || kind == "uart_within") {
            out.push_back(form::text(path + "/text", "Text").in(group).required());
        } else {
            out.push_back(form::text(path + "/pin", "Pin").in(group).usually("PA5")
                              .tip("Port and number, PA0 to PK15."));
        }
        if (kind == "gpio") {
            out.push_back(form::choice(path + "/level", "Level", {{1, "High"}, {0, "Low"}}).in(group).usually(1));
            out.push_back(form::choice(path + "/when", "When",
                                       {{"end", "At the end of the run"}, {"after", "After a time"},
                                        {"before", "Before a time"}, {"at", "At a time or later"}})
                              .in(group).usually("end"));
        }
        if (kind == "uart_within" || (kind == "gpio" && checks::text(list[i], "when", "end") != "end"))
            out.push_back(form::number(path + "/time_ms", "Time", "ms").in(group).atLeast(0.0).usually(100.0)
                              .tip("Simulated time from the start of the run."));
        if (kind == "toggles") {
            out.push_back(form::choice(path + "/compare", "Changes",
                                       {{">=", "At least"}, {"<=", "At most"}, {"==", "Exactly"},
                                        {">", "More than"}, {"<", "Fewer than"}})
                              .in(group).usually(">="));
            out.push_back(form::integer(path + "/count", "Number of changes").in(group).atLeast(0.0).usually(2));
        }
        if (kind == "period") {
            out.push_back(form::number(path + "/period_ms", "Period", "ms").in(group).above(0.0).usually(100.0));
            out.push_back(form::number(path + "/tolerance_ms", "Allowed difference", "ms").in(group)
                              .atLeast(0.0).usually(5.0));
        }
    }
    return out;
}

// An assertion of the engine in words; text it does not know comes back unchanged.
inline std::string fwCheckSentence(const std::string& assertion) {
    std::smatch m;
    static const std::regex within(R"(uart_within:(.+)@([0-9.]+)ms)"), uart(R"(uart:(.+))"),
        level(R"(gpio:(\w+)=([01])(?:@([<>]?)([0-9.]+)ms)?)"), toggles(R"(toggles:(\w+)\s*(>=|<=|==|>|<)\s*(\d+))"),
        period("period:(\\w+)\\s*=\\s*([0-9.]+)ms\\s*(?:\\+-|\xc2\xb1)\\s*([0-9.]+)ms");
    if (std::regex_match(assertion, m, within))
        return "Serial text \"" + m[1].str() + "\" within " + m[2].str() + " ms";
    if (std::regex_match(assertion, m, uart)) return "Serial text \"" + m[1].str() + "\"";
    if (std::regex_match(assertion, m, level)) {
        const std::string when = !m[4].matched ? " at the end"
            : (m[3].str() == "<" ? " before " : m[3].str() == ">" ? " after " : " from ") + m[4].str() + " ms";
        return m[1].str() + (m[2].str() == "1" ? " high" : " low") + when;
    }
    if (std::regex_match(assertion, m, toggles)) {
        const std::string op = m[2].str();
        return m[1].str() + " changes " + (op == ">=" ? "at least " : op == "<=" ? "at most " : op == "==" ? "exactly "
                                           : op == ">" ? "more than " : "fewer than ") + m[3].str() + " times";
    }
    if (std::regex_match(assertion, m, period))
        return m[1].str() + " period " + m[2].str() + " ms, give or take " + m[3].str() + " ms";
    return assertion;
}

}  // namespace firmware
}  // namespace ui
