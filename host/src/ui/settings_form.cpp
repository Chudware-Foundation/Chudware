#include "settings_form.h"

#include <algorithm>
#include <cstring>

#include <imgui.h>

#include "ui_audit.h"
#include "widgets/kit.h"

namespace ui {
namespace form {
namespace {

struct Edit {
    const Setting* setting = nullptr;
    json value;
    bool undo = false;
};

std::string hintFor(const Setting& s, double scale, double offset) {
    if (!s.hint.empty()) return s.hint;
    if (s.fallback.is_number())
        return kit::fmtValue(s.fallback.get<double>() * scale + offset);
    return s.fallback.is_null() ? std::string() : valueText(s.fallback) + " (default)";
}

// Names the input of field "v" after its setting in the shot/audit item snapshot.
void nameInput(const char* cell, const std::string& path) {
    ImGui::PushID("v");
    ui::audit::nameItem(ImGui::GetID(cell), path.c_str());
    ImGui::PopID();
}

int selectedChoice(const Setting& s, const json& value) {
    const auto matches = [&](const json& v) {
        for (std::size_t i = 0; i < s.choices.size(); ++i) {
            const Choice& c = s.choices[i];
            if (c.key ? v.is_object() && v.contains(c.key) : c.value == v)
                return static_cast<int>(i);
        }
        return -1;
    };
    const int stored = matches(value);
    return stored < 0 && value.is_null() ? matches(s.fallback) : stored;
}

// The rows of a table: one line of number cells per row, each with its own remove button.
bool drawTable(const Setting& s, const json& value, const kit::FieldOpts& base, json& out) {
    // The cell being typed in: ImGui writes the number back every keystroke, the edit commits
    // once the cell is left.
    static ImGuiID activeCell = 0;
    static double activeValue = 0.0;
    const bool list = s.kind == Kind::NumberList;  // one number in each row
    json rows = value.is_array() ? value : json::array();
    if (list)
        for (json& v : rows) v = json::array({v});
    // The columns of a list: its unit, or none.
    const std::size_t cells = list ? 1 : s.columns.size();
    bool changed = false;
    std::string columns;
    for (const std::string& c : s.columns) columns += (columns.empty() ? "" : " | ") + c;
    if (list) columns = s.unit.empty() ? std::to_string(rows.size()) : std::string(kit::unitText(s.unit.c_str()));
    kit::FieldOpts head = base;
    head.unit = nullptr;
    kit::fieldReadout("head", s.label.c_str(), rows.empty() ? "None" : columns.c_str(), head);
    const float button = ImGui::GetFrameHeight();
    const float gap = ImGui::GetStyle().ItemInnerSpacing.x;
    for (std::size_t r = 0; r < rows.size() && !changed; ++r) {
        ImGui::PushID(static_cast<int>(r));
        const std::string rowLabel = std::to_string(r + 1);
        const float width = kit::fieldBegin("row", rowLabel.c_str());
        const std::size_t n = rows[r].is_array() ? rows[r].size() : 0;
        const float cell = n ? (width - button - gap * static_cast<float>(n)) / static_cast<float>(n)
                             : width;
        for (std::size_t c = 0; c < n; ++c) {
            ImGui::PushID(static_cast<int>(c));
            const ImGuiID gid = ImGui::GetID("##cell");
            ImGui::SetNextItemWidth(cell);
            if (!s.choices.empty()) {
                const auto now = std::find_if(s.choices.begin(), s.choices.end(),
                                              [&](const Choice& x) { return x.value == rows[r][c]; });
                const std::string shown = now == s.choices.end() ? valueText(rows[r][c]) : now->label;
                if (ImGui::BeginCombo("##cell", shown.c_str())) {
                    for (const Choice& x : s.choices)
                        if (ImGui::Selectable(x.label.c_str(), x.value == rows[r][c]) &&
                            x.value != rows[r][c]) {
                            rows[r][c] = x.value;
                            changed = true;
                        }
                    ImGui::EndCombo();
                } else if (c < s.columns.size()) {
                    kit::itemTooltip(s.columns[c].c_str());
                }
                ImGui::PopID();
                ImGui::SameLine(0.0f, gap);
                continue;
            }
            double v = rows[r][c].is_number() ? rows[r][c].get<double>() : 0.0;
            if (ImGui::InputDouble("##cell", &v, 0.0, 0.0, "%.6g")) {
                activeCell = gid;
                activeValue = v;
            }
            ui::audit::nameItem(gid, (s.path + "/" + std::to_string(r) +
                                      (list ? "" : "/" + std::to_string(c))).c_str());
            if (c < s.columns.size()) kit::itemTooltip(s.columns[c].c_str());
            if (ImGui::IsItemDeactivatedAfterEdit() && activeCell == gid) {
                rows[r][c] = activeValue;
                activeCell = 0;
                changed = true;
            }
            ImGui::PopID();
            ImGui::SameLine(0.0f, gap);
        }
        if (kit::iconButton("remove", "delete", "Remove this row", s.optional || rows.size() > 1, kit::Tone::Neutral, button)) {
            rows.erase(r);
            changed = true;
        }
        kit::fieldEnd();
        ImGui::PopID();
    }
    const bool add = kit::secondaryButton(list ? "Add number###add" : "Add row###add");
    ui::audit::nameItem(ImGui::GetItemID(), (s.path + "/add").c_str());
    if (add) {
        json row = json::array();
        for (std::size_t c = 0; c < cells; ++c) {
            if (!s.choices.empty()) {  // two different entries to start with
                row.push_back(s.choices[std::min(c, s.choices.size() - 1)].value);
                continue;
            }
            const json last = rows.empty() || !rows.back().is_array() || rows.back().size() <= c
                                  ? json(1.0) : rows.back()[c];
            // Most tables run upwards in their first column, so the next row goes one step past the
            // last: the step between the last two rows, when there is one.
            if (c != 0 || rows.empty() || s.wholeNumbers) {
                row.push_back(last);
                continue;
            }
            const double end = last.get<double>();
            const json before = rows.size() > 1 && rows[rows.size() - 2].is_array() ? rows[rows.size() - 2][c] : json();
            const double step = before.is_number() ? end - before.get<double>() : 0.0;
            row.push_back(end + (step > 0.0 ? step : std::max(1.0, end)));
        }
        rows.push_back(std::move(row));
        changed = true;
    }
    if (changed && list) {
        out = json::array();
        for (json& row : rows) out.push_back(std::move(row[0]));
    } else if (changed) {
        out = std::move(rows);
    }
    return changed;
}

// How many entries a list has, with buttons that add one and remove each.
bool drawList(const Setting& s, const json& value, const kit::FieldOpts& base, json& out) {
    json rows = value.is_array() ? value : json::array();
    kit::fieldReadout("count", s.label.c_str(),
                      rows.empty() ? "None" : std::to_string(rows.size()).c_str(), base);
    bool changed = false;
    if (kit::secondaryButton(("Add " + s.entryName + "###add").c_str())) {
        rows.push_back(s.newEntry);
        changed = true;
    }
    for (std::size_t i = 0; i < rows.size() && !changed; ++i) {
        const std::string number = std::to_string(i + 1);
        if (kit::secondaryButton(("Remove " + s.entryName + " " + number + "###remove_" + number).c_str())) {
            rows.erase(i);
            changed = true;
        }
    }
    if (changed) out = std::move(rows);
    return changed;
}

// Draws one setting; true when the person entered a new value (null = unset it).
bool drawSetting(const Setting& s, const json& value, const std::string& problem, json& out,
                 const FormOptions& options) {
    std::string unit = s.unit;
    double scale = 1.0, offset = 0.0;
    if (options.units && !unit.empty()) options.units(unit, scale, offset);
    unit = kit::unitText(unit.c_str());
    const std::string hint = hintFor(s, scale, offset);
    std::string help = s.help;
    if (s.kind == Kind::Vector && s.fallback.is_array())
        help += " The default is " + valueText(s.fallback) + ".";
    if (s.optional && s.kind != Kind::Toggle && s.kind != Kind::Choice && s.kind != Kind::Table &&
        s.kind != Kind::List && s.kind != Kind::NumberList)
        help += std::string(help.empty() ? "" : " ") + "Clear it to go back to the default.";

    bool present = !value.is_null();
    kit::FieldOpts o;
    o.withTip(help.c_str())
        .withUnit(unit.c_str())
        .withScale(scale, offset)
        .withSigFigs(6)
        .withHint(hint.c_str())
        .withIssue(problem.empty() ? nullptr : problem.c_str());
    if (s.optional) o.withPresent(&present);
    const char* label = s.label.c_str();

    switch (s.kind) {
    case Kind::Number: {
        double v = value.is_number() ? value.get<double>() : 0.0;
        const bool entered = kit::fieldNumber("v", label, &v, o);
        nameInput("##v", s.path);
        if (!entered) return false;
        out = present || !s.optional ? json(v) : json();
        return true;
    }
    case Kind::Integer: {
        // Whole numbers go through the number field too, so 2.5 gets this form's message.
        double v = value.is_number() ? value.get<double>() : 0.0;
        const bool entered = kit::fieldNumber("v", label, &v, o.withSigFigs(12));
        nameInput("##v", s.path);
        if (!entered) return false;
        out = present || !s.optional ? json(v) : json();
        return true;
    }
    case Kind::Toggle: {
        bool on = value.is_boolean() ? value.get<bool>() : s.fallback == json(true);
        if (!kit::fieldCheckbox("v", label, &on, o)) return false;
        out = on;
        return true;
    }
    case Kind::Choice: {
        std::vector<const char*> labels, tips;
        for (const Choice& c : s.choices) {
            labels.push_back(c.label.c_str());
            tips.push_back(c.help);
        }
        int sel = selectedChoice(s, value);
        const std::string current = sel < 0 && !value.is_null() ? valueText(value) : std::string();
        if (!current.empty()) o.withPreview(current.c_str());
        o.withItemTips(tips.data());
        const bool picked =
            kit::fieldEnum("v", label, &sel, labels.data(), static_cast<int>(labels.size()), o);
        nameInput("##combo", s.path);
        if (!picked) return false;
        out = s.choices[static_cast<std::size_t>(sel)].value;
        return true;
    }
    case Kind::Text: {
        std::string t = value.is_string() ? value.get<std::string>() : std::string();
        const bool entered = kit::fieldText("v", label, &t, o);
        nameInput("##t", s.path);
        if (!entered) return false;
        out = t.empty() && s.optional ? json() : json(t);
        return true;
    }
    case Kind::Vector: {
        double v[3] = {0.0, 0.0, 0.0};
        if (value.is_array() && value.size() == 3)
            for (int i = 0; i < 3; ++i)
                if (value[i].is_number()) v[i] = value[i].get<double>();
        if (!kit::fieldVec3("v", label, v, o.withGroupCommit())) return false;
        out = present || !s.optional ? json{v[0], v[1], v[2]} : json();
        return true;
    }
    case Kind::NumberList:
    case Kind::Table: {
        const bool edited = drawTable(s, value, o, out);
        if (!problem.empty()) kit::inlineStatus(problem.c_str(), kit::Tone::Err);
        return edited;
    }
    case Kind::List: {
        const bool edited = drawList(s, value, o, out);
        if (!problem.empty()) kit::inlineStatus(problem.c_str(), kit::Tone::Err);
        return edited;
    }
    case Kind::Readout:
        kit::fieldReadout("v", label, valueText(value).c_str(), o);
        return false;
    }
    return false;
}

}  // namespace

bool draw(const char* id, const json& record, const std::vector<Setting>& settings, Drafts& drafts,
          const Save& save, const FormOptions& options) {
    // Edits are applied after the last field: saving may replace what the caller draws from.
    Edit edit;
    const std::string* resetGroup = nullptr;
    std::vector<const std::string*> groups;
    for (const Setting& s : settings)
        if (std::none_of(groups.begin(), groups.end(),
                         [&](const std::string* g) { return *g == s.group; }))
            groups.push_back(&s.group);

    ImGui::PushID(id);
    ImGui::BeginDisabled(!options.enabled);
    for (const std::string* group : groups) {
        if (!group->empty()) kit::sectionHeader(group->c_str(), nullptr, nullptr, -1, group == groups.front());
        kit::FieldGroup g(group->empty() ? "fields" : group->c_str());
        bool changed = false;
        for (const Setting& s : settings) {
            if (s.group != *group) continue;
            const json stored = valueAt(record, s.path);
            const auto draft = drafts.byPath.find(s.path);
            const bool drafted = draft != drafts.byPath.end();
            changed |= s.optional && !stored.is_null() && stored != s.fallback;
            ImGui::PushID(s.path.c_str());
            json value;
            if (drawSetting(s, drafted ? draft->second.value : stored,
                            issue(drafts, record, s), value, options)) {
                edit.setting = &s;
                edit.value = std::move(value);
            }
            if (drafted && kit::secondaryButton("Undo edit###undo")) {
                edit.setting = &s;
                edit.undo = true;
            }
            ImGui::PopID();
        }
        if (changed) {
            if (kit::secondaryButton("Reset to defaults###reset")) resetGroup = group;
            kit::itemTooltip("Unset every value in this section, so its defaults apply.");
        }
    }
    ImGui::EndDisabled();
    ImGui::PopID();
    if (!options.enabled && options.disabledReason) kit::dimText(options.disabledReason);

    if (edit.undo) {
        drafts.byPath.erase(edit.setting->path);
        return false;
    }
    if (edit.setting)
        return commit(drafts, record, *edit.setting, std::move(edit.value), settings, save);
    if (resetGroup) {
        json candidate = record;
        const Setting* first = nullptr;
        for (const Setting& s : settings) {
            if (s.group != *resetGroup || !s.optional) continue;
            if (!first) first = &s;
            candidate = withValue(candidate, s, json());
        }
        std::string error;
        const bool saved = save(candidate, error);
        for (const Setting& s : settings)
            if (s.group == *resetGroup) drafts.byPath.erase(s.path);
        if (!saved) {
            const json stored = valueAt(record, first->path);
            drafts.byPath[first->path] = {stored, stored, plainMessage(error, settings)};
        }
        return saved;
    }
    return false;
}

bool drawCard(const char* id, const char* title, const char* icon, const json& record,
              const std::vector<Setting>& settings, Drafts& drafts, const Save& save,
              const FormOptions& options) {
    if (settings.empty()) return false;
    bool saved = false;
    ImGuiStorage* state = ImGui::GetStateStorage();
    bool* open = state->GetBoolRef(ImGui::GetID(id), false);
    // These cards come last on their page: once opened, keep the top in view until it has unfolded.
    const ImGuiID revealId = ImGui::GetID((std::string(id) + "_reveal").c_str());
    const float now = static_cast<float>(ImGui::GetTime());
    if (now < state->GetFloat(revealId, 0.0f)) ImGui::SetScrollHereY(0.0f);
    const bool wasOpen = *open;
    if (kit::cardBegin(id, title, icon, open)) {
        kit::dimText("Extra settings. Most setups need none of them; empty fields use the default. "
                     "Changes are saved as you make them.");
        saved = draw("settings", record, settings, drafts, save, options);
    }
    kit::cardEnd();
    if (*open && !wasOpen) ImGui::GetStateStorage()->SetFloat(revealId, now + 0.6f);
    return saved;
}

bool drawNamedValues(const char* id, json& values, Drafts& drafts, std::string& newName,
                     const char* nameLabel, const char* nameHint, bool toggles,
                     const FormOptions& options) {
    const json stored = values.is_object() ? values : json::object();
    json next = stored;
    ImGui::PushID(id);
    if (!stored.empty()) {
        std::vector<Setting> settings = otherSettings(stored, {}, {});
        for (Setting& s : settings)  // a name typed by a person reads as it was typed
            if (s.path.find('/', 1) == std::string::npos) s.label = s.path.substr(1);
        draw("values", stored, settings, drafts,
             [&](const json& candidate, std::string&) { next = candidate; return true; }, options);
    }
    ImGui::BeginDisabled(!options.enabled);
    kit::fieldText("new_name", nameLabel, &newName, kit::FieldOpts().withHint(nameHint));
    const bool known = stored.contains(newName);
    const bool canAdd = !newName.empty() && !known;
    const char* why = known ? "This name is already listed." : "Enter a name first.";
    const auto add = [&](const char* label, json value) {
        if (!kit::secondaryButton(label, canAdd, why)) return;
        next[newName] = std::move(value);
        newName.clear();
    };
    add("Add number", 0);
    ImGui::SameLine();
    add("Add text", "");
    if (toggles) {
        ImGui::SameLine();
        add("Add yes or no", true);
        add("Add list of numbers", json::array({0}));
    }
    for (auto it = stored.begin(); it != stored.end(); ++it)
        if (kit::secondaryButton(("Remove " + it.key() + "###remove_" + it.key()).c_str())) {
            next.erase(it.key());
            drafts.clear();
        }
    ImGui::EndDisabled();
    ImGui::PopID();
    if (next == stored) return false;
    values = std::move(next);
    return true;
}

bool drawNumbers(const char* label, json& list) {
    const Setting s = numberList("", label).required();
    json out;
    std::string error;
    if (!drawSetting(s, list, "", out, FormOptions()) || !checkValue(s, list, out, error)) return false;
    list = std::move(out);
    return true;
}

}  // namespace form
}  // namespace ui
