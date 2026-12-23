// Design Calculators window. See design_calc_panel.h.
#include "design_calc_panel.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"     // ImRect (ui::adaptivePanel / ui::glassPanel rect argument)

#include "copilot/agent_text.h" // foldToAtlasGlyphs
#include "layout.h"             // setNextCommandDialogPlacement
#include "metrics.h"
#include "widgets/kit.h"

#include "../core/app_state.h"
#include "../ui_theme.h"

namespace ui {

namespace {

using nlohmann::json;

struct Calculators {
    bool open = false;
    json list = json::array();
    std::string listError;
    bool listPending = false;

    int selected = -1;
    std::string wanted = "bolt_select";   // opened once the list arrives
    char search[64] = "";
    std::map<std::string, json> inputs;   // per calculator, kept while the app runs

    json reply;                           // the shown calculator's answer
    std::string error;
    int gen = 0;                          // a late answer to older inputs is dropped
    bool stale = true;
} g;

std::string str(const json& o, const char* key) {
    const auto it = o.find(key);
    return it != o.end() && it->is_string() ? it->get<std::string>() : std::string();
}

const json& arr(const json& o, const char* key) {
    static const json empty = json::array();
    const auto it = o.find(key);
    return it != o.end() && it->is_array() ? *it : empty;
}

double num(const json& o, const char* key) {
    const auto it = o.find(key);
    return it != o.end() && it->is_number() ? it->get<double>() : 0.0;
}

// An engine failure in words: calculators answer {"error": {...}} or a plain message.
std::string failure(const core::RpcResult& r) {
    if (r.ok && r.result.is_object() && !r.result.contains("error") && !r.result.contains("code"))
        return {};
    if (r.result.is_object()) {
        const auto e = r.result.find("error");
        if (e != r.result.end() && e->is_string()) return e->get<std::string>();
        if (e != r.result.end() && e->is_object() && !str(*e, "message").empty()) return str(*e, "message");
        if (!str(r.result, "message").empty()) return str(r.result, "message");
    }
    return r.err.empty() ? "The engine did not answer." : r.err;
}

// The engine names inputs by key; the form shows them by label.
std::string withLabels(std::string text, const json& calc) {
    for (const auto& f : arr(calc, "fields")) {
        const std::string key = str(f, "key"), label = str(f, "label");
        const auto word = [&](size_t i) {
            return i < text.size() && (std::isalnum((unsigned char)text[i]) || text[i] == '_');
        };
        for (size_t at = text.find(key); at != std::string::npos; at = text.find(key, at)) {
            if ((at > 0 && word(at - 1)) || word(at + key.size())) { at += key.size(); continue; }
            text.replace(at, key.size(), label);
            at += label.size();
        }
    }
    if (!text.empty()) text[0] = (char)std::toupper((unsigned char)text[0]);
    return text;
}

void select(int index) {
    g.selected = index;
    g.reply = json();
    g.error.clear();
    g.stale = true;
    const json& calc = g.list[(size_t)index];
    json& in = g.inputs[str(calc, "id")];
    if (!in.is_null()) return;
    in = json::object();
    for (const auto& f : arr(calc, "fields")) in[str(f, "key")] = f.value("default", json());
}

void loadList(AppState& st) {
    g.listPending = true;
    st.rpc.call("design_calc_list", json::object(), [](const core::RpcResult& r) {
        g.listPending = false;
        g.listError = failure(r);
        if (!g.listError.empty()) return;
        g.list = arr(r.result, "calcs");
        for (size_t i = 0; i < g.list.size(); ++i)
            if (str(g.list[i], "id") == g.wanted) select((int)i);
        if (g.selected < 0 && !g.list.empty()) select(0);
    });
}

void calculate(AppState& st) {
    g.stale = false;
    const int gen = ++g.gen;
    const std::string id = str(g.list[(size_t)g.selected], "id");
    json inputs = json::object();
    for (const auto& [key, value] : g.inputs[id].items())
        if (!value.is_null()) inputs[key] = value;
    std::string missing;
    for (const auto& f : arr(g.list[(size_t)g.selected], "fields"))
        if (f.value("required", false) && !inputs.contains(str(f, "key")))
            missing += (missing.empty() ? "Fill in: " : ", ") + str(f, "label");
    if (!missing.empty()) {
        g.error = missing;
        g.reply = json();
        return;
    }
    st.rpc.call("design_calc", {{"calc", id}, {"inputs", inputs}}, [gen](const core::RpcResult& r) {
        if (gen != g.gen) return;
        g.error = withLabels(failure(r), g.list[(size_t)g.selected]);
        g.reply = g.error.empty() ? r.result : json();
    });
}

kit::Tone statusTone(const std::string& s) {
    if (s == "pass") return kit::Tone::Ok;
    if (s == "marginal") return kit::Tone::Warn;
    return s == "fail" ? kit::Tone::Err : kit::Tone::Info;
}

const char* statusWord(const std::string& s) {
    if (s == "pass") return "OK";
    if (s == "marginal") return "Marginal";
    return s == "fail" ? "Not safe" : "Info";
}

// Breaks lines at spaces only: the library also breaks after a period, which splits "1.66".
void wrapped(const std::string& text) {
    const float room = ImGui::GetContentRegionAvail().x, space = ImGui::CalcTextSize(" ").x;
    std::istringstream words(foldToAtlasGlyphs(text));
    std::string out, word;
    float used = 0.0f;
    while (words >> word) {
        const float w = ImGui::CalcTextSize(word.c_str()).x;
        const bool breakLine = !out.empty() && used + space + w > room;
        if (!out.empty()) out += breakLine ? '\n' : ' ';
        used = breakLine || out.empty() ? w : used + space + w;
        out += word;
    }
    ImGui::TextUnformatted(out.c_str());
}

std::string valueText(const json& row) {
    const auto v = row.find("value");
    if (v == row.end()) return {};
    if (v->is_number()) return kit::fmtQuantityScaled(v->get<double>(), str(row, "unit").c_str());
    return v->is_string() ? foldToAtlasGlyphs(v->get<std::string>()) : std::string();
}

// ---- left: the calculators ----------------------------------------------------------------------

bool matches(const json& calc, const std::string& query) {
    const auto lower = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        return s;
    };
    const std::string text = lower(str(calc, "title") + " " + str(calc, "summary") + " " +
                                   str(calc, "use_when") + " " + str(calc, "group"));
    std::istringstream words(lower(query));
    std::string word;
    while (words >> word)
        if (text.find(word) == std::string::npos) return false;
    return true;
}

void drawList() {
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##find", "Find: bolt, weld, gear", g.search, sizeof g.search);
    bool any = false;
    std::vector<std::string> groups;
    for (const auto& c : g.list)
        if (std::find(groups.begin(), groups.end(), str(c, "group")) == groups.end())
            groups.push_back(str(c, "group"));
    for (const auto& group : groups) {
        bool header = false;
        for (size_t i = 0; i < g.list.size(); ++i) {
            const json& c = g.list[i];
            if (str(c, "group") != group || !matches(c, g.search)) continue;
            if (!header) kit::sectionHeader(group.c_str(), nullptr, nullptr, -1, !any);
            header = any = true;
            const std::string title = str(c, "title"), tip = str(c, "summary") + "\n" + str(c, "use_when");
            kit::RowStyle style;
            style.tooltip = tip.c_str();
            style.selected = (int)i == g.selected;
            if (kit::row(str(c, "id").c_str(), title.c_str(), style) && !style.selected) select((int)i);
        }
    }
    if (!any) kit::dimText("No calculator matches.");
}

// ---- middle: the form ---------------------------------------------------------------------------

bool drawField(const json& f, json& value) {
    const std::string key = str(f, "key"), label = str(f, "label"), kind = str(f, "kind");
    const std::string tip = str(f, "help"), unit = str(f, "unit");
    kit::FieldOpts o;
    o.withTip(tip.c_str()).withUnit(unit.empty() ? nullptr : unit.c_str()).withRequired(f.value("required", false));

    if (kind == "bool") {
        bool on = value.is_boolean() && value.get<bool>();
        if (!kit::fieldCheckbox(key.c_str(), label.c_str(), &on, o)) return false;
        value = on;
        return true;
    }
    if (kind == "choice" || kind == "material") {
        std::vector<std::string> labels;
        int at = -1;
        const json& choices = arr(f, "choices");
        for (size_t i = 0; i < choices.size(); ++i) {
            labels.push_back(str(choices[i], "label"));
            if (choices[i].value("value", json()) == value) at = (int)i;
        }
        if (!kit::fieldCombo(key.c_str(), label.c_str(), &at, labels, o) || at < 0) return false;
        value = choices[(size_t)at]["value"];
        return true;
    }
    if (kind == "text") {
        std::string text = value.is_string() ? value.get<std::string>() : std::string();
        if (!kit::fieldText(key.c_str(), label.c_str(), &text, o)) return false;
        value = text.empty() ? json() : json(text);
        return true;
    }
    // A number with no default is optional: empty leaves it out.
    bool present = value.is_number();
    if (f.value("default", json()).is_null()) o.withPresent(&present).withHint("not set");
    bool changed = false;
    if (kind == "integer") {
        int n = present ? value.get<int>() : 0;
        changed = kit::fieldInt(key.c_str(), label.c_str(), &n, o);
        if (changed) value = present ? json(n) : json();
    } else {
        double x = present ? value.get<double>() : 0.0;
        changed = kit::fieldNumber(key.c_str(), label.c_str(), &x, o.withSigFigs(6));
        if (changed) value = present ? json(x) : json();
    }
    return changed;
}

void drawForm(AppState& st, const json& calc) {
    ImGui::PushFont(st.fonts.h2);
    ImGui::TextUnformatted(str(calc, "title").c_str());
    ImGui::PopFont();
    kit::dimText(str(calc, "use_when").c_str());
    json& in = g.inputs[str(calc, "id")];
    const auto fields = [&](bool advanced) {
        kit::FieldGroup group(advanced ? "more" : "main");
        for (const auto& f : arr(calc, "fields"))
            if (f.value("advanced", false) == advanced && drawField(f, in[str(f, "key")])) g.stale = true;
    };
    kit::gapRow();
    fields(false);
    const auto& all = arr(calc, "fields");
    if (std::any_of(all.begin(), all.end(), [](const json& f) { return f.value("advanced", false); })) {
        kit::sectionHeader("Only if you need them");
        fields(true);
    }
    kit::gapSection();
    if (kit::secondaryButton("Reset to defaults")) {
        g.inputs.erase(str(calc, "id"));
        select(g.selected);
    }
}

// ---- right: the answer --------------------------------------------------------------------------

// Section through one bolt, to scale, from the reply's data.drawing.
void drawBolt(const json& d) {
    const float size = metrics::px(200);
    const kit::Canvas c = kit::canvasFrame("bolt_section", ImVec2(0, size), "Section through one bolt, to scale");
    const float dia = (float)num(d, "d_mm"), head = std::max((float)num(d, "head_mm"), dia);
    const float washT = (float)num(d, "washer_t_mm"), washD = (float)num(d, "washer_od_mm");
    const float top = (float)num(d, "top_mm"), bottom = (float)num(d, "bottom_mm");
    const float hole = std::max((float)num(d, "hole_mm"), dia), length = (float)num(d, "length_mm");
    const float nut = (float)num(d, "nut_height_mm");
    const bool tapped = d.value("tapped", false);
    const float headH = 0.65f * dia;
    const float under = std::max({length - washT - top, tapped ? bottom : bottom + washT + nut, 1.0f});
    const float tall = headH + washT + top + under;
    const float wide = std::max(head, washD) * 2.4f;
    if (!(dia > 0.0f) || !(tall > 0.0f)) return;

    const ImVec2 room = c.inner.GetSize();
    const float s = std::min(room.y * 0.88f / tall, room.x * 0.45f / wide);
    // The labels stand to the right; the drawing moves left when the longest needs the room.
    const auto mm = [](double v) { return kit::fmtQuantity(v, "mm"); };
    const std::string first = "First part " + mm(top) + ", hole " + mm(hole);
    const float half = wide * 0.5f * s;
    const float x = std::max(c.inner.Min.x + half, std::min(c.inner.Min.x + room.x * 0.32f,
                             c.inner.Max.x - ImGui::CalcTextSize(first.c_str()).x - half - metrics::px(34)));
    const float y0 = c.inner.Min.y + (room.y - tall * s) * 0.5f + (headH + washT) * s;  // top face
    const ImU32 ink = kit::toneU32(kit::Tone::Neutral), bolt = kit::toneU32(kit::Tone::Accent);
    c.dl->PushClipRect(c.inner.Min, c.inner.Max, true);
    const auto box = [&](float half, float from, float to, ImU32 fill, ImU32 edge) {
        const ImVec2 a(x - half * s, y0 + from * s), b(x + half * s, y0 + to * s);
        c.dl->AddRectFilled(a, b, fill);
        c.dl->AddRect(a, b, edge, 0.0f, 0, metrics::stroke(1.0f));
    };
    const auto plate = [&](float from, float to, float inner, float alpha) {
        for (const float side : {-1.0f, 1.0f}) {
            const float a = x + side * inner * 0.5f * s, b = x + side * wide * 0.5f * s;
            const ImVec2 lo(std::min(a, b), y0 + from * s), hi(std::max(a, b), y0 + to * s);
            c.dl->AddRectFilled(lo, hi, kit::toneU32(kit::Tone::Neutral, alpha));
            c.dl->AddRect(lo, hi, ink, 0.0f, 0, metrics::stroke(1.0f));
        }
    };
    plate(0.0f, top, hole, 0.28f);
    plate(top, top + bottom, tapped ? dia : hole, 0.14f);
    if (washT > 0.0f) {
        box(washD * 0.5f, -washT, 0.0f, kit::toneU32(kit::Tone::Neutral, 0.6f), ink);
        if (!tapped)
            box(washD * 0.5f, top + bottom, top + bottom + washT, kit::toneU32(kit::Tone::Neutral, 0.6f), ink);
    }
    const ImU32 fill = kit::toneU32(kit::Tone::Accent, 0.45f);
    box(dia * 0.5f, -washT, length - washT, fill, bolt);
    box(head * 0.5f, -washT - headH, -washT, fill, bolt);
    if (!tapped) box(head * 0.5f, top + bottom + washT, top + bottom + washT + nut, fill, bolt);

    // Labels to the right, each beside what it names, pushed apart when they would touch.
    float next = c.inner.Min.y + metrics::px(4);
    const auto label = [&](float at, const std::string& text) {
        const float line = ImGui::GetTextLineHeight();
        const float y = std::max(y0 + at * s - line * 0.5f, next);
        const float tx = x + wide * 0.5f * s + metrics::px(28);
        c.dl->AddLine(ImVec2(x + wide * 0.5f * s + metrics::px(3), y0 + at * s),
                      ImVec2(tx - metrics::px(4), y + line * 0.5f), ink, metrics::stroke(1.0f));
        c.dl->AddText(ImVec2(tx, y), ImGui::GetColorU32(ImGuiCol_Text), text.c_str());
        next = y + line + metrics::px(2);
    };
    label(-washT - headH * 0.5f, "Bolt " + mm(dia) + " x " + mm(length));
    label(top * 0.5f, first);
    label(top + bottom * 0.5f, "Second part " + mm(bottom));
    if (tapped) label(top + num(d, "engagement_mm"), "Thread engagement " + mm(num(d, "engagement_mm")));
    else label(top + bottom + washT + nut * 0.5f, "Nut");
    c.dl->PopClipRect();
}

void drawChecks(const json& checks) {
    kit::sectionHeader("Checks");
    for (const auto& c : checks) {
        ImGui::PushID(str(c, "key").c_str());
        const std::string status = str(c, "status");
        const kit::Tone tone = statusTone(status);
        const std::string unit = str(c, "unit");
        kit::chip(statusWord(status), tone, true);
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(foldToAtlasGlyphs(str(c, "name")).c_str());
        std::string sf = "safety factor " + kit::fmtValue(num(c, "safety_factor"), 3) + " (wants " +
                         kit::fmtValue(num(c, "required"), 3) + ")";
        if (!unit.empty())
            sf += ", " + kit::fmtQuantityScaled(num(c, "demand"), unit.c_str()) + " of " +
                  kit::fmtQuantityScaled(num(c, "capacity"), unit.c_str());
        kit::dimText(foldToAtlasGlyphs(sf).c_str());
        kit::dimText(foldToAtlasGlyphs(str(c, "meaning")).c_str());
        if (status != "pass") kit::inlineStatus(foldToAtlasGlyphs("To fix: " + str(c, "fix")).c_str(), tone);
        kit::gapRow();
        ImGui::PopID();
    }
}

void drawOptions(const json& options) {
    kit::sectionHeader("Other bolts that work");
    const kit::TableAlign right = kit::TableAlign::Right;
    if (kit::tableBegin("options", {{"Bolts", kit::TableAlign::Left, 1.6f}, {"Length", right}, {"Torque", right},
                                    {"Safety", right, 0.8f}}))
        for (const auto& o : options) {
            kit::tableRow();
            kit::tableCell((std::to_string((int)num(o, "count")) + " x " + str(o, "size") + " " + str(o, "grade")).c_str());
            kit::tableCell(kit::fmtQuantity(num(o, "length_mm"), "mm").c_str());
            kit::tableCell(kit::fmtQuantity(num(o, "torque_nm"), kit::unitText("N m"), 3).c_str());
            kit::tableCell(kit::fmtValue(num(o, "safety_factor"), 3).c_str(), kit::Tone::Neutral,
                           ("Limited by: " + str(o, "limited_by")).c_str());
        }
    kit::tableEnd();
}

// Every equation with its numbers put in, in the font that carries the Greek letters.
void drawSteps(AppState& st, const json& steps) {
    kit::sectionHeader("Equations, with your numbers");
    for (const auto& s : steps) {
        const std::string name = foldToAtlasGlyphs(str(s, "title"));
        const std::string source = foldToAtlasGlyphs(str(s, "source"));
        const float room = ImGui::GetContentRegionAvail().x;
        wrapped(name);
        if (!source.empty()) {
            if (ImGui::CalcTextSize((name + "  " + source).c_str()).x < room) ImGui::SameLine();
            kit::dimText(source.c_str());
        }
        ImGui::PushFont(st.fonts.mono);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(str(s, "equation").c_str());
        ImGui::TextUnformatted(("= " + str(s, "numbers")).c_str());
        ImGui::TextUnformatted(("= " + kit::fmtQuantity(num(s, "value"), str(s, "unit").c_str())).c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopFont();
        kit::gapRow();
    }
}

void drawNotes(const char* title, const json& lines) {
    if (lines.empty()) return;
    kit::sectionHeader(title);
    for (const auto& line : lines)
        if (line.is_string()) wrapped("- " + line.get<std::string>());
}

// The whole answer as plain text, for a design note or an order.
std::string report(const json& calc, const json& r) {
    std::string out = str(calc, "title") + "\n" + str(r, "headline") + "\n";
    const auto section = [&](const char* title, const json& lines) {
        if (lines.empty()) return;
        out += std::string("\n") + title + "\n";
        for (const auto& l : lines)
            if (l.is_string()) out += "- " + l.get<std::string>() + "\n";
    };
    out += "\nInputs\n";
    const json inputs = r.value("inputs", json::object());
    for (const auto& f : arr(calc, "fields")) {
        const auto v = inputs.find(str(f, "key"));
        if (v == inputs.end() || v->is_null()) continue;
        out += "- " + str(f, "label") + ": " + (v->is_string() ? v->get<std::string>() : v->dump()) + " " +
               str(f, "unit") + "\n";
    }
    out += "\nResults\n";
    for (const auto& x : arr(r, "results")) out += "- " + str(x, "label") + ": " + valueText(x) + "\n";
    out += "\nChecks\n";
    for (const auto& c : arr(r, "checks"))
        out += "- " + str(c, "name") + ": " + statusWord(str(c, "status")) + ", safety factor " +
               kit::fmtValue(num(c, "safety_factor"), 3) + " (wants " + kit::fmtValue(num(c, "required"), 3) + ")\n";
    out += "\nEquations\n";
    for (const auto& s : arr(r, "steps"))
        out += "- " + str(s, "title") + ": " + str(s, "equation") + " = " + str(s, "numbers") + " = " +
               kit::fmtQuantity(num(s, "value"), str(s, "unit").c_str()) + "  [" + str(s, "source") + "]\n";
    section("Assumptions", arr(r, "assumptions"));
    section("Warnings", arr(r, "warnings"));
    return out + "\n" + str(r, "disclaimer") + "\n";
}

void drawAnswer(AppState& st, const json& calc) {
    if (!g.error.empty()) {
        kit::emptyState("equations", "No answer yet", foldToAtlasGlyphs(g.error).c_str());
        return;
    }
    if (!g.reply.is_object()) {
        kit::spinner("Calculating");
        return;
    }
    const json& r = g.reply;
    const std::string verdict = str(r, "verdict");
    kit::chip(statusWord(verdict), statusTone(verdict), true);
    ImGui::SameLine();
    if (kit::secondaryButton("Copy report")) ImGui::SetClipboardText(report(calc, r).c_str());
    kit::itemTooltip("Copy the inputs, results, checks and equations as text");
    ImGui::PushFont(st.fonts.medium);
    wrapped(str(r, "headline"));
    ImGui::PopFont();

    const json data = r.value("data", json::object());
    drawNotes("Shopping list", arr(data, "shopping_list"));
    const json& warnings = arr(r, "warnings");
    if (!warnings.empty()) kit::sectionHeader("Watch out");
    for (const auto& w : warnings)
        if (w.is_string()) kit::inlineStatus(foldToAtlasGlyphs(w.get<std::string>()).c_str(), kit::Tone::Warn);

    kit::sectionHeader("Results");
    for (const auto& x : arr(r, "results")) {
        kit::keyValueRow(foldToAtlasGlyphs(str(x, "label")).c_str(), valueText(x).c_str(), kit::Tone::Neutral, true);
        if (!str(x, "note").empty()) kit::dimText(foldToAtlasGlyphs(str(x, "note")).c_str());
    }
    if (data.contains("drawing")) {
        kit::gapSection();
        drawBolt(data["drawing"]);
    }
    if (!arr(r, "checks").empty()) drawChecks(arr(r, "checks"));
    if (arr(data, "options").size() > 1) drawOptions(arr(data, "options"));
    drawNotes("Good practice", arr(r, "advice"));
    if (!arr(r, "steps").empty()) drawSteps(st, arr(r, "steps"));
    drawNotes("Assumed", arr(r, "assumptions"));
    kit::gapSection();
    kit::dimText(foldToAtlasGlyphs(str(r, "disclaimer")).c_str());
}

void column(const char* id, float width, void (*body)(AppState&), AppState& st) {
    if (ImGui::BeginChild(id, ImVec2(width, 0), ImGuiChildFlags_AlwaysUseWindowPadding)) body(st);
    ImGui::EndChild();
}

void drawBody(AppState& st) {
    if (g.list.empty()) {
        if (g.listPending) kit::spinner("Loading calculators");
        else if (g.listError.empty()) loadList(st);
        else if (kit::emptyState("equations", "Calculators did not load", g.listError.c_str(), "Try again")) loadList(st);
        return;
    }
    if (g.stale) calculate(st);

    const float gap = metrics::px(14);
    const float listW = metrics::px(230);
    const float rest = ImGui::GetContentRegionAvail().x - listW - 2.0f * gap;
    column("calc_list", listW, [](AppState&) { drawList(); }, st);
    ImGui::SameLine(0.0f, gap);
    column("calc_form", rest * 0.44f, [](AppState& s) { drawForm(s, g.list[(size_t)g.selected]); }, st);
    ImGui::SameLine(0.0f, gap);
    column("calc_answer", 0.0f, [](AppState& s) { drawAnswer(s, g.list[(size_t)g.selected]); }, st);
}

}  // namespace

void openDesignCalc(const char* calcId) {
    g.open = true;
    g.wanted = calcId;
    for (size_t i = 0; i < g.list.size(); ++i)
        if (str(g.list[i], "id") == g.wanted && (int)i != g.selected) select((int)i);
}

void drawDesignCalcPanel(AppState& st) {
    if (!g.open) return;
    setNextCommandDialogPlacement("Design Calculators", ImVec2(metrics::px(1080), metrics::px(720)),
                                  ImVec2(metrics::px(680), metrics::px(360)));

    // Frosted content under an opaque title bar, like the Equations window.
    const ImVec4 title(palette.glassBg[0], palette.glassBg[1], palette.glassBg[2], 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_TitleBg, title);
    ImGui::PushStyleColor(ImGuiCol_TitleBgActive, title);
    ImGui::PushStyleColor(ImGuiCol_TitleBgCollapsed, title);
    const bool visible = ImGui::Begin("Design Calculators", &g.open);
    ImGui::PopStyleColor(3);
    if (visible) {
        const ImVec2 at = ImGui::GetWindowPos(), size = ImGui::GetWindowSize();
        const float top = ImGui::GetCursorScreenPos().y - ImGui::GetStyle().WindowPadding.y;
        const ImRect rect(ImVec2(at.x, top), ImVec2(at.x + size.x, at.y + size.y));
        const AdaptiveSurface& surf = adaptivePanel(panelId("host_design_calc_glass"), rect, GlassGroup::Global);
        glassPanel(ImGui::GetWindowDrawList(), rect, GlassLevel::Regular, 12.0f, surf);
        ImGui::PushStyleColor(ImGuiCol_Text, surf.textPrimary);
        drawBody(st);
        ImGui::PopStyleColor();
    }
    ImGui::End();
    ImGui::PopStyleColor();
}

}  // namespace ui
