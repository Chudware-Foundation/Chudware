#include "scenarios_ux_internal.h"
#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "../app_commands.h"
#include "../render/splat_renderer.h"
#include "property_manager.h"
#include "ui_audit.h"
#include "widgets/ribbon.h"
#include "layout.h"
#include "firmware/fw_workspace.h"
#include "engine_backend.h"

#include "gl_compat.h"
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace scenario_detail {

static UxQualityShot g_ux;

bool uxCheck(const std::string& name, bool ok, nlohmann::json evidence) {
    auto& s = g_ux;
    s.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    std::printf("[uxquality] %s %s %s\n", ok ? "PASS" : "FAIL", name.c_str(),
                evidence.dump().c_str());
    std::fflush(stdout);
    if (!ok) {
        s.failed = s.done = true;
        s.report["failure"] = {{"name", name}, {"step", s.step}, {"evidence", evidence},
                               {"items", ui::audit::observedItems()},
                               {"windows", ui::audit::observedWindows()}};
        s.capture = s.dir + "/FAILED.png";
        ImGui::GetIO().AddMouseButtonEvent(0, false);
        ImGui::GetIO().AddMouseButtonEvent(1, false);
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
    }
    return ok;
}

const nlohmann::json* uxFeature(const AppState& st, const std::string& id) {
    const auto& tree = st.docMirror.tree();
    if (!tree.is_object() || !tree.contains("features") || !tree["features"].is_array())
        return nullptr;
    for (const auto& f : tree["features"])
        if (f.is_object() && f.value("id", std::string()) == id) return &f;
    return nullptr;
}

double uxNumber(const nlohmann::json& value) {
    if (value.is_number()) return value.get<double>();
    if (value.is_object() && value.contains("value") && value["value"].is_number())
        return value["value"].get<double>();
    return std::numeric_limits<double>::quiet_NaN();
}

nlohmann::json uxMass(AppState& st) {
    nlohmann::json result;
    std::string error;
    if (!st.worker.call("eval_mass", {{"doc_id", st.docMirror.docId()}}, result, error, 60000))
        return {{"error", error}};
    return result;
}

bool uxSolid(const nlohmann::json& mass) {
    if (!mass.is_object()) return false;
    auto one = [](const nlohmann::json& body) {
        if (!body.is_object() || !body.contains("volume_mm3") ||
            !body["volume_mm3"].is_number()) return false;
        const double volume = body["volume_mm3"].get<double>();
        return std::isfinite(volume) && volume > 0.0 &&
               body.value("closed_solid", true) && !body.value("surface", false) &&
               !body.value("is_surface", false);
    };
    if (!mass.contains("bodies")) return mass.value("body_count", 0) == 1 && one(mass);
    if (!mass["bodies"].is_array() || mass["bodies"].empty()) return false;
    for (const auto& body : mass["bodies"])
        if (!one(body)) return false;
    return true;
}

nlohmann::json uxStatus(const nlohmann::json& statuses, const std::string& id) {
    if (statuses.is_array())
        for (const auto& status : statuses)
            if (status.is_object() && status.value("id", std::string()) == id) return status;
    return nullptr;
}

// Match real PM group/index scopes, not a similarly labelled widget elsewhere.
const nlohmann::json* uxField(const char* type, const char* key, const char* primitive) {
    const auto* form = ui::pmFindForm(type);
    if (!form) return nullptr;
    for (size_t i = 0; i < form->fields.size(); ++i) {
        const auto& def = form->fields[i];
        if (std::strcmp(def.key, key) != 0) continue;
        const int index = static_cast<int>(i);
        for (const auto& observedWindow : ui::audit::observedWindows()) {
            const std::string window = observedWindow.value("window", std::string());
            if (window.find("FeatureManager") == std::string::npos &&
                window.find("##PMFloating") == std::string::npos) continue;
            ImGuiWindow* w = ImGui::FindWindowByName(window.c_str());
            if (!w) continue;
            ImGuiID id = ImHashStr(def.group, 0, w->ID);
            id = ImHashData(&index, sizeof(index), id);
            id = ImHashStr(primitive, 0, id);
            if (ui::audit::observedItemById(id, window, g_ux.fieldObservation))
                return &g_ux.fieldObservation;
        }
    }
    return nullptr;
}

static bool uxContinuePointer(const std::string& owner) {
    auto& s = g_ux;
    auto& p = s.pointer;
    p.mismatched = p.mismatched || owner != p.owner;

    // The hover frame precedes the press. Do not press a different item that
    // has replaced or moved out from under the original target in that frame.
    if (s.input.phase == 1) {
        nlohmann::json current;
        const bool found = ui::audit::observedItemById(p.id, p.window, current);
        bool stable = found && current.value("visible", false) &&
                      (!p.initiallyEnabled || current.value("enabled", true));
        if (stable) {
            const auto& r = current["rect"];
            stable = p.point.x >= r[0].get<float>() && p.point.x < r[2].get<float>() &&
                     p.point.y >= r[1].get<float>() && p.point.y < r[3].get<float>();
        }
        if (!stable || p.mismatched) {
            const auto original = s.report["actions"][p.actionIndex];
            p.active = false;
            s.input.phase = 0;
            uxCheck("pointer_original_target_before_press", false,
                    {{"original", original}, {"current", current}, {"requested", owner}});
            return false;
        }
        ++p.presses;
    } else if (s.input.phase == 2) {
        ++p.releases;
    }
    const bool done = s.input.click(p.point, false, p.button);
    auto& action = s.report["actions"][p.actionIndex];
    action["press_events"] = p.presses;
    action["release_events"] = p.releases;
    if (!done) return false;
    action["completed"] = true;
    const bool valid = !p.mismatched && p.presses == 1 && p.releases == 1;
    const auto evidence = action;
    p.active = false;
    if (!valid) {
        uxCheck("pointer_gesture_identity_and_release", false,
                {{"action", evidence}, {"requested", owner}});
        return false;
    }
    return true;
}

// Resolve only on gesture start. Once started, the original ID, window and point
// own the press/release, regardless of later observations or readiness changes.
bool uxTryActivate(const std::string& owner, const char* seek, const char* window,
                   const UxItemResolver& resolve, bool ready, bool scrollMissing,
                   int button, const char* actionName) {
    auto& s = g_ux;
    if (s.pointer.active) return uxContinuePointer(owner);
    if (!ready) return false;
    if (s.input.phase) {
        uxCheck("pointer_input_not_already_in_use", false, {{"owner", owner}, {"phase", s.input.phase}});
        return false;
    }
    const auto* item = resolve();
    if (s.failed) return false;
    bool clickable = item && item->value("visible", false);
    if (clickable) {
        const auto& r = (*item)["rect"];
        clickable = r[2].get<float>() - r[0].get<float>() >= 6.0f &&
                    r[3].get<float>() - r[1].get<float>() >= 6.0f;
    }
    if (!clickable) {
        if (item || scrollMissing) {
            const std::string observedWindow = item ? item->value("window", std::string()) : "";
            shotScrollTo(seek, item ? observedWindow.c_str() : window, true, item);
        }
        return false;
    }
    if (!uxCheck("interactive_pointer_target", item->value("id", ImGuiID(0)) != 0 &&
                 !item->value("text_only", false), {{"seek", seek}, {"item", *item}}))
        return false;
    auto& p = s.pointer;
    p = UxPointerGesture();
    p.active = true;
    p.owner = owner;
    p.id = item->value("id", ImGuiID(0));
    p.window = item->value("window", std::string());
    p.point = shotPoint(*item);
    p.initiallyEnabled = item->value("enabled", true);
    p.button = button;
    p.actionIndex = s.report["actions"].size();
    s.report["actions"].push_back({{"action", actionName}, {"target", seek}, {"item", *item},
                                   {"point", {p.point.x, p.point.y}}, {"button", button},
                                   {"press_events", 0}, {"release_events", 0}, {"completed", false}});
    return uxContinuePointer(owner);
}

bool uxClickItem(const char* seek, const char* window, const UxItemResolver& resolve,
                 bool ready) {
    return uxTryActivate(std::string("item:") + (window ? window : "") + "/" + seek,
                         seek, window, resolve, ready);
}

bool uxClick(const char* label, const char* window, bool ready) {
    return uxTryActivate(std::string("label:") + (window ? window : "") + "/" + label,
                         label, window, [&]() { return shotItem(label, true, window); }, ready);
}

// formTabs paints its labels itself; target the actual Network tab's scoped ImGui ID.
bool uxClickPipingNetworkTab() {
    return uxTryActivate("piping-network-tab", "Piping Network tab", nullptr, [&]() -> const nlohmann::json* {
        for (const auto& observed : ui::audit::observedWindows()) {
            const std::string name = observed.value("window", std::string());
            if (name.find("##sim_body") == std::string::npos) continue;
            ImGuiWindow* window = ImGui::FindWindowByName(name.c_str());
            if (!window) continue;
            ImGuiID id = ImHashStr("piping_panel", 0, window->ID);
            id = ImHashStr("forms", 0, id);
            const int index = 0;
            id = ImHashData(&index, sizeof(index), id);
            id = ImHashStr("##tab", 0, id);
            if (ui::audit::observedItemById(id, name, g_ux.fieldObservation))
                return &g_ux.fieldObservation;
        }
        return nullptr;
    }, true, false);
}
// Locate the actual Modes input in the card's field group, not another numeric field.
const nlohmann::json* uxModalModesItem() {
    for (const auto& observed : ui::audit::observedWindows()) {
        const std::string name = observed.value("window", std::string());
        if (name.find("##sim_body") == std::string::npos ||
            name.find("kit_card_body") == std::string::npos) continue;
        ImGuiWindow* window = ImGui::FindWindowByName(name.c_str());
        if (!window) continue;
        ImGuiID id = ImHashStr("modes", 0, window->ID);
        id = ImHashStr("n", 0, id);
        id = ImHashStr("##v", 0, id);
        if (ui::audit::observedItemById(id, name, g_ux.fieldObservation))
            return &g_ux.fieldObservation;
    }
    return nullptr;
}

// Tooltip text is painted by ImGui rather than registered as a labelled item. Inspect the
// previous rendered tooltip's non-white atlas vertices so a background alone cannot count.
int uxTooltipTextVertices() {
    const ImVec2 white = ImGui::GetIO().Fonts->TexUvWhitePixel;
    int vertices = 0;
    for (const auto& observed : ui::audit::observedWindows()) {
        const std::string name = observed.value("window", std::string());
        if (name.find("##Tooltip") == std::string::npos) continue;
        ImGuiWindow* window = ImGui::FindWindowByName(name.c_str());
        if (!window || !window->DrawList) continue;
        const auto& r = observed["rect"];
        for (const auto& v : window->DrawList->VtxBuffer) {
            if ((v.col >> IM_COL32_A_SHIFT) == 0 ||
                (std::abs(v.uv.x - white.x) < 1e-6f && std::abs(v.uv.y - white.y) < 1e-6f))
                continue;
            if (v.pos.x >= r[0].get<float>() && v.pos.x <= r[2].get<float>() &&
                v.pos.y >= r[1].get<float>() && v.pos.y <= r[3].get<float>()) ++vertices;
        }
    }
    return vertices;
}
// Verify the reason itself was rendered in the tooltip, not merely that some tooltip existed.
// The current blocker is ASCII; compare the ordered visible glyph quads against the live atlas.
bool uxTooltipContains(const std::string& text) {
    const auto& fonts = ImGui::GetIO().Fonts->Fonts;
    for (const auto& observed : ui::audit::observedWindows()) {
        const std::string name = observed.value("window", std::string());
        if (name.find("##Tooltip") == std::string::npos) continue;
        ImGuiWindow* window = ImGui::FindWindowByName(name.c_str());
        if (!window || !window->DrawList) continue;
        const auto& rect = observed["rect"];
        const auto& vertices = window->DrawList->VtxBuffer;
        for (int f = 0; f < fonts.Size; ++f) {
            std::vector<const ImFontGlyph*> glyphs;
            for (unsigned char c : text) {
                if (c >= 0x80) { glyphs.clear(); break; }
                if (std::isspace(c)) continue;
                const ImFontGlyph* glyph = fonts[f]->FindGlyphNoFallback((ImWchar)c);
                if (!glyph || !glyph->Visible) { glyphs.clear(); break; }
                glyphs.push_back(glyph);
            }
            if (glyphs.empty()) continue;
            for (int start = 0; start + (int)glyphs.size() * 4 <= vertices.Size; ++start) {
                bool match = true;
                for (size_t i = 0; i < glyphs.size(); ++i) {
                    const ImDrawVert& a = vertices[start + (int)i * 4];
                    const ImDrawVert& b = vertices[start + (int)i * 4 + 2];
                    const ImFontGlyph& g = *glyphs[i];
                    if ((a.col >> IM_COL32_A_SHIFT) == 0 ||
                        std::abs(a.uv.x - g.U0) > 1e-6f || std::abs(a.uv.y - g.V0) > 1e-6f ||
                        std::abs(b.uv.x - g.U1) > 1e-6f || std::abs(b.uv.y - g.V1) > 1e-6f ||
                        b.pos.x < rect[0].get<float>() || a.pos.x > rect[2].get<float>() ||
                        b.pos.y < rect[1].get<float>() || a.pos.y > rect[3].get<float>()) {
                        match = false;
                        break;
                    }
                }
                if (match) return true;
            }
        }
    }
    return false;
}

bool uxClickRail(const char* child, const char* railId) {
    return uxTryActivate(std::string("rail:") + child + "/" + railId, railId, child,
                         [&]() -> const nlohmann::json* {
        for (const auto& observed : ui::audit::observedWindows()) {
            const std::string name = observed.value("window", std::string());
            if (name.find(child) == std::string::npos) continue;
            ImGuiWindow* window = ImGui::FindWindowByName(name.c_str());
            if (!window) continue;
            const ImGuiID parent = ImHashStr(railId, 0, window->ID);
            const ImGuiID id = ImHashStr("##lp_tab", 0, parent);
            if (ui::audit::observedItemById(id, name, g_ux.fieldObservation))
                return &g_ux.fieldObservation;
        }
        return nullptr;
    }, true, false);
}

const nlohmann::json* uxFeatureRow(const char* name) {
    const size_t length = std::strlen(name);
    for (const auto& item : ui::audit::observedItems()) {
        const std::string label = item.value("label", std::string());
        const std::string window = item.value("window", std::string());
        if (window.find("FeatureManager") != std::string::npos && label.size() >= length &&
            label.compare(label.size() - length, length, name) == 0 &&
            item.value("id", ImGuiID(0)) != 0 && !item.value("text_only", false))
            return &item;
    }
    return nullptr;
}

bool uxFieldClick(const char* type, const char* key, const char* primitive) {
    auto& s = g_ux;
    if (s.seekForm != type || s.seekField != key || s.seekPrimitive != primitive) {
        s.seekForm = type; s.seekField = key; s.seekPrimitive = primitive;
    }
    return uxTryActivate(std::string("field:") + type + "/" + key + "/" + primitive,
                         primitive, "FeatureManager", [&]() -> const nlohmann::json* {
        const auto* item = uxField(type, key, primitive);
        if (item && !item->value("enabled", true)) {
            uxCheck("property_control_enabled", false,
                    {{"form", type}, {"field", key}, {"primitive", primitive}, {"item", *item}});
        }
        return item;
    });
}

bool uxEnsureGroup(const char* label) {
    const std::string owner = std::string("group:") + label;
    if (!g_ux.pointer.active) {
        const auto* header = shotItem(label, false, "FeatureManager");
        if (header && header->value("openable", false) && header->value("opened", false))
            return true;
    }
    uxTryActivate(owner, label, "FeatureManager",
                  [&]() { return shotItem(label, false, "FeatureManager"); });
    return false;
}

// Read the actual active ImGui input after the typing frame, before clicking OK. The
// authoritative rebuild checks below remain the proof of the committed value.
bool uxTypedDimension(const char* type, const char* key, const char* text, bool numeric) {
    const auto* item = uxField(type, key, "##dim");
    const ImGuiID id = item ? item->value("id", ImGuiID(0)) : 0;
    const auto* state = id ? ImGui::GetInputTextState(id) : nullptr;
    const std::string actual = state && state->TextA.Data ? state->TextA.Data : "";
    const bool active = id && ImGui::GetCurrentContext()->ActiveId == id;
    return uxCheck("typed_dimension_live_buffer",
                   item && item->value("visible", false) && item->value("enabled", true) &&
                   active && state && actual == text,
                   {{"form", type}, {"field", key}, {"numeric", numeric},
                    {"expected", text}, {"actual", actual}, {"active", active},
                    {"item", item ? *item : nlohmann::json()}});
}

// Do not press Enter: the following step clicks actual OK with the typed field still focused.
bool uxTypeDim(const char* type, const char* key, const char* text, bool enterTextMode) {
    auto& s = g_ux;
    auto& io = ImGui::GetIO();
    if (s.textPhase == 0) {
        if (enterTextMode && !uxFieldClick(type, key, "=##dim_txt")) return false;
        s.textPhase = 1;
        return false;
    }
    if (s.textPhase == 1) {
        if (!uxFieldClick(type, key, "##dim")) return false;
    } else if (s.textPhase == 2) {
        io.AddKeyEvent(ImGuiMod_Ctrl, true); io.AddKeyEvent(ImGuiKey_A, true);
    } else if (s.textPhase == 3) {
        io.AddKeyEvent(ImGuiKey_A, false); io.AddKeyEvent(ImGuiMod_Ctrl, false);
    } else if (s.textPhase == 4) {
        io.AddInputCharactersUTF8(text);
        s.report["actions"].push_back({{"action", "type dimension"}, {"form", type},
                                       {"field", key}, {"text", text}});
    } else {
        if (!uxTypedDimension(type, key, text, false)) return false;
        s.textPhase = 0;
        return true;
    }
    ++s.textPhase;
    return false;
}

bool uxTypeNumeric(const char* type, const char* key, const char* text) {
    auto& s = g_ux;
    auto& io = ImGui::GetIO();
    if (s.textPhase == 0) {
        io.AddKeyEvent(ImGuiMod_Ctrl, true);
        if (!uxFieldClick(type, key, "##dim")) return false;
        io.AddKeyEvent(ImGuiMod_Ctrl, false);
    } else if (s.textPhase == 1) {
        io.AddKeyEvent(ImGuiMod_Ctrl, true); io.AddKeyEvent(ImGuiKey_A, true);
    } else if (s.textPhase == 2) {
        io.AddKeyEvent(ImGuiKey_A, false); io.AddKeyEvent(ImGuiMod_Ctrl, false);
    } else if (s.textPhase == 3) {
        io.AddInputCharactersUTF8(text);
        s.report["actions"].push_back({{"action", "ctrl-click numeric entry"}, {"form", type},
                                       {"field", key}, {"text", text}});
    } else {
        if (!uxTypedDimension(type, key, text, true)) return false;
        s.textPhase = 0;
        return true;
    }
    ++s.textPhase;
    return false;
}

bool uxClearText(const char* type, const char* key) {
    auto& s = g_ux;
    auto& io = ImGui::GetIO();
    if (s.textPhase == 0) {
        if (!uxFieldClick(type, key, "##text")) return false;
    } else if (s.textPhase == 1) {
        io.AddKeyEvent(ImGuiMod_Ctrl, true); io.AddKeyEvent(ImGuiKey_A, true);
    } else if (s.textPhase == 2) {
        io.AddKeyEvent(ImGuiKey_A, false); io.AddKeyEvent(ImGuiMod_Ctrl, false);
    } else if (s.textPhase == 3) {
        io.AddKeyEvent(ImGuiKey_Backspace, true);
    } else if (s.textPhase == 4) {
        io.AddKeyEvent(ImGuiKey_Backspace, false);
    } else {
        s.report["actions"].push_back({{"action", "clear optional text"}, {"form", type},
                                       {"field", key}});
        s.textPhase = 0;
        return true;
    }
    ++s.textPhase;
    return false;
}

bool uxInlineError() {
    for (const auto& item : ui::audit::observedItems()) {
        const auto text = item.value("label", std::string());
        if (item.value("text_only", false) && item.value("visible", false) &&
            !text.empty() && text[0] == '!' &&
            (item.value("window", std::string()).find("FeatureManager") != std::string::npos ||
             item.value("window", std::string()).find("##PMFloating") != std::string::npos))
            return true;
    }
    return false;
}
// Require the actual PM status item, scrolling its real owner if necessary.
bool uxEnsurePmStatus(const char* check, const char* text) {
    const auto* item = shotItem(text, false, "FeatureManager");
    if (!item) item = shotItem(text, false, "##PMFloating");
    if (!item) {
        uxCheck(check, false, {{"expected", text}, {"items", ui::audit::observedItems()}});
        return false;
    }
    if (!item->value("visible", false)) {
        shotScrollTo(text, item->value("window", std::string()).c_str(), true, item);
        return false;
    }
    return uxCheck(check, item->value("text_only", false), {{"status", *item}});
}

nlohmann::json uxVisibleBounds(const AppState& st) {
    nlohmann::json bounds = nlohmann::json::object();
    for (const auto& body : st.bodyBBoxCache) bounds[std::to_string(body.first)] = body.second;
    return bounds;
}

void uxNext(int step, int settle) {
    auto& s = g_ux;
    s.step = step;
    s.settle = settle;
    s.stepStart = pipingNow();
    g_simNavigation = ShotNavigation();
}

void uxRegressionDone(const char* name, int next) {
    auto& s = g_ux;
    s.capture = s.dir + "/" + name + "_passed.png";
    if (!s.regressionCase.empty() || next == 0) {
        s.report["ok"] = true;
        s.done = true;
    } else {
        uxNext(next);
    }
}

bool uxNewBox(AppState& st, const char* name) {
    std::string error;
    const bool created = st.docMirror.newPart(st.worker, error);
    if (!uxCheck("new_private_part", created, {{"error", error}}))
        return false;
    st.clearViewportForNewDoc();
    st.addDocTab(false);
    const auto result = st.docMirror.applyOps(st.worker, nlohmann::json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", name},
            {"params", {{"length", 40.0}, {"width", 30.0}, {"height", 20.0},
                        {"centered", true}}}}}}
    }));
    g_ux.box = result.id_map.is_object() ? result.id_map.value("$0", std::string()) : "";
    const bool loaded = result.ok && !result.aicm_path.empty() &&
                        st.loadDocMesh(result.aicm_path, error);
    return uxCheck("box_fixture", loaded && !g_ux.box.empty(),
                   {{"tree", result.tree}, {"status", result.feature_status},
                    {"error", result.error_message}, {"mesh_error", error}});
}

bool uxOpenExtrudeCancelFixture(AppState& st) {
    auto& s = g_ux;
    nlohmann::json native;
    std::string error;
    const bool read = st.worker.call("doc_tree", {{"doc_id", st.docMirror.docId()}}, native, error, 15000);
    s.baseline = {{"doc_id", st.docMirror.docId()}, {"tree", st.docMirror.tree()}, {"mass", uxMass(st)}};
    const auto nativeTree = native.is_object() ? native.value("tree", nlohmann::json()) : nlohmann::json();
    if (!uxCheck("extrude_cancel_native_baseline", read && nativeTree.is_object() &&
                 native.value("revision", -1) == st.docMirror.revision() &&
                 nativeTree.value("features", nlohmann::json()) ==
                     s.baseline["tree"].value("features", nlohmann::json()) &&
                 uxSolid(s.baseline["mass"]),
                 {{"baseline", s.baseline}, {"native", native}, {"error", error}})) return false;
    return uxCheck("extrude_editor_open", st.propertyManager->openForCommand(st, "extrude_boss"), {});
}

bool uxExtrudeCancelRestored(AppState& st, const char* name) {
    auto& s = g_ux;
    nlohmann::json native;
    std::string error;
    const bool read = st.worker.call("doc_tree", {{"doc_id", s.baseline["doc_id"]}}, native, error, 15000);
    const auto nativeTree = native.is_object() ? native.value("tree", nlohmann::json()) : nlohmann::json();
    const auto mass = uxMass(st);
    return uxCheck(name, read && nativeTree.is_object() &&
                   st.docMirror.docId() == s.baseline["doc_id"] &&
                   native.value("revision", -1) == st.docMirror.revision() &&
                   nativeTree.value("features", nlohmann::json()) ==
                       s.baseline["tree"].value("features", nlohmann::json()) &&
                   st.docMirror.tree().value("features", nlohmann::json()) ==
                       s.baseline["tree"].value("features", nlohmann::json()) &&
                   uxSolid(mass) && std::abs(mass.value("volume_mm3", 0.0) -
                       s.baseline["mass"].value("volume_mm3", 0.0)) < 1e-6,
                   {{"before", s.baseline}, {"native", native}, {"mirror", st.docMirror.tree()},
                    {"mass", mass}, {"error", error}});
}

// A real closed sketch region feeds either a drafted solid or an open surface wall.
bool uxExtrudeFixture(AppState& st, bool surface) {
    auto& s = g_ux;
    st.shotWorkspacePin = -1;
    st.activeWorkspace = AppState::Workspace::Model;
    st.settings.units = Units::MMGS;
    st.workspaceDir = std::filesystem::absolute(s.dir).string();
    std::string error;
    if (!uxCheck("extrude_regression_new_part", st.docMirror.newPart(st.worker, error),
                 {{"error", error}})) return false;
    st.clearViewportForNewDoc(); st.addDocTab(false);
    nlohmann::json params = {{"end", "blind"}, {"depth", 10.0}};
    if (!surface) {
        params["mode"] = "boss";
        params["draft"] = 5.0;
        params["draft_outward"] = false;
    }
    const auto result = st.docMirror.applyOps(st.worker, nlohmann::json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Profile"},
            {"params", {{"entities", nlohmann::json::array()},
                        {"constraints", nlohmann::json::array()}}},
            {"refs", {{"plane", "plane.top"}}}}}},
        {{"op", "sketch_add_entity"}, {"sketch", "$0"},
         {"entity", {{"type", "line"}, {"p1", {-20, -15}}, {"p2", {20, -15}}}}},
        {{"op", "sketch_add_entity"}, {"sketch", "$0"},
         {"entity", {{"type", "line"}, {"p1", {20, -15}}, {"p2", {20, 15}}}}},
        {{"op", "sketch_add_entity"}, {"sketch", "$0"},
         {"entity", {{"type", "line"}, {"p1", {20, 15}}, {"p2", {-20, 15}}}}},
        {{"op", "sketch_add_entity"}, {"sketch", "$0"},
         {"entity", {{"type", "line"}, {"p1", {-20, 15}}, {"p2", {-20, -15}}}}},
        {{"op", "add_feature"}, {"feature", {
            {"type", surface ? "surf_extrude" : "extrude"}, {"name", "Extrude fixture"},
            {"params", params}, {"refs", {{"profile", nlohmann::json::array({
                {{"kind", "region"}, {"sketch", "$0"}, {"centroid", {0, 0}}, {"hint_index", 0}}
            })}}}}}}
    }));
    s.feature = result.id_map.is_object() ? result.id_map.value("$5", std::string()) : "";
    const auto status = uxStatus(result.feature_status, s.feature);
    const bool loaded = result.ok && !result.aicm_path.empty() &&
                        st.loadDocMesh(result.aicm_path, error);
    return uxCheck(surface ? "surface_extrude_fixture" : "inward_draft_fixture",
                   loaded && !s.feature.empty() && status.is_object() && status.value("ok", false) &&
                   st.propertyManager->openForEdit(st, s.feature),
                   {{"tree", result.tree}, {"status", result.feature_status},
                    {"error", result.error_message}, {"mesh_error", error}});
}

// Real base flange and resolved rim edge; the optional separate sphere makes
// Flatten's actual current-body candidate fail without disabling the command.
bool uxSheetFixture(AppState& st, SheetFixture fixture) {
    auto& s = g_ux;
    st.shotWorkspacePin = -1;
    st.activeWorkspace = AppState::Workspace::Model;
    st.settings.units = Units::MMGS;
    st.workspaceDir = std::filesystem::absolute(s.dir).string();
    st.suppressToasts = false;
    std::string error;
    if (!uxCheck("sheet_feedback_new_part", st.docMirror.newPart(st.worker, error), {{"error", error}}))
        return false;
    st.clearViewportForNewDoc(); st.addDocTab(false);
    const auto base = st.docMirror.applyOps(st.worker, nlohmann::json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Sheet profile"},
            {"params", {{"entities", nlohmann::json::array()},
                        {"constraints", nlohmann::json::array()}}},
            {"refs", {{"plane", "plane.top"}}}}}},
        {{"op", "sketch_add_entity"}, {"sketch", "$0"},
         {"entity", {{"type", "line"}, {"p1", {-30, -20}}, {"p2", {30, -20}}}}},
        {{"op", "sketch_add_entity"}, {"sketch", "$0"},
         {"entity", {{"type", "line"}, {"p1", {30, -20}}, {"p2", {30, 20}}}}},
        {{"op", "sketch_add_entity"}, {"sketch", "$0"},
         {"entity", {{"type", "line"}, {"p1", {30, 20}}, {"p2", {-30, 20}}}}},
        {{"op", "sketch_add_entity"}, {"sketch", "$0"},
         {"entity", {{"type", "line"}, {"p1", {-30, 20}}, {"p2", {-30, -20}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "sm_base_flange"}, {"name", "Base"},
            {"params", {{"thickness", 2.0}}},
            {"refs", {{"profile", nlohmann::json::array({
                {{"kind", "region"}, {"sketch", "$0"}, {"centroid", {0, 0}}, {"hint_index", 0}}
            })}}}}}}
    }));
    s.box = base.id_map.is_object() ? base.id_map.value("$5", std::string()) : "";
    nlohmann::json edges;
    const bool queried = base.ok && st.worker.call("doc_query",
        {{"doc_id", st.docMirror.docId()},
         {"query", {{"of", "edge"}, {"surf", "line"}, {"near", {0, 20, 1}}, {"count", 1}}}},
        edges, error, 15000);
    if (!uxCheck("sheet_feedback_resolved_edge", queried && edges.is_object() &&
                 !edges.contains("code") && edges.contains("matches") && edges["matches"].is_array() &&
                 !edges["matches"].empty() && !s.box.empty(),
                 {{"base", base.tree}, {"status", base.feature_status}, {"query", edges},
                  {"error", error}})) return false;
    // Enabling an invalid bend rejects the edit. Suppressing the base of a
    // valid bend commits the edit and rolls history back before the bend.
    const bool suppressed = fixture == SheetFixture::SuppressedBend;
    auto final = st.docMirror.applyOps(st.worker, nlohmann::json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "sm_edge_flange"}, {"name", "Bend"},
            {"suppressed", suppressed}, {"params", {{"length", suppressed ? 0.0 : 15.0}, {"angle", 90.0}}},
            {"refs", {{"edge", edges["matches"][0]}}}}}}
    }));
    s.feature = final.id_map.is_object() ? final.id_map.value("$0", std::string()) : "";
    if (fixture == SheetFixture::SeparateSphere && final.ok) {
        final = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "sphere"}, {"name", "Separate sphere"},
                {"params", {{"radius", 5.0}, {"mode", "new"}, {"at", {100, 0, 0}}}}}}}
        }));
    }
    const auto status = uxStatus(final.feature_status, s.feature);
    const bool loaded = final.ok && !final.aicm_path.empty() && st.loadDocMesh(final.aicm_path, error);
    s.baseline = {{"tree", st.docMirror.tree()}, {"revision", st.docMirror.revision()},
                  {"status", st.docMirror.featureStatus()}, {"mass", uxMass(st)}};
    return uxCheck("sheet_feedback_fixture", loaded && !s.feature.empty() && status.is_object() &&
                   status.value("ok", false) && st.hasDocMesh,
                   {{"tree", final.tree}, {"status", final.feature_status}, {"error", final.error_message},
                    {"mesh_error", error}, {"mass", s.baseline["mass"]}});
}

bool uxContext(AppState& st, const char* name,
               std::initializer_list<std::pair<const char*, bool>> expected) {
    const auto context = ui::commandContext(st);
    nlohmann::json rows = nlohmann::json::array();
    bool ok = true;
    for (const auto& e : expected) {
        const auto a = ui::commandAvailability(e.first, context);
        const auto ribbon = ui::ribbonCommandAvailability(e.first);
        const bool same = a.visible == ribbon.visible && a.enabled == ribbon.enabled;
        ok = ok && a.enabled == e.second && same && (a.enabled || a.reason);
        rows.push_back({{"command", e.first}, {"expected_enabled", e.second},
                        {"visible", a.visible}, {"enabled", a.enabled},
                        {"reason", a.reason ? a.reason : ""},
                        {"ribbon_visible", ribbon.visible}, {"ribbon_enabled", ribbon.enabled},
                        {"ribbon_reason", ribbon.reason ? ribbon.reason : ""}});
    }
    nlohmann::json evidence = {{"name", name}, {"document_kind", (int)context.activeDocKind},
        {"document_id", context.activeDocId}, {"workspace", context.workspace},
        {"sketch2d", context.sketch2dActive}, {"sketch3d", context.sketch3dActive},
        {"solid", context.modelHasSolid}, {"selected_study", context.selectedStudyType},
        {"schematic_open", context.hasOpenSchematic}, {"board_open", context.hasOpenBoard},
        {"cam_job", context.camHasJob}, {"cam_setup", context.camHasSetup},
        {"capabilities", {
            {"contact_known", context.contactCapabilityKnown},
            {"contact_available", context.contactCapabilityAvailable},
            {"vibration_known", context.vibrationCapabilityKnown},
            {"vibration_available", context.vibrationCapabilityAvailable},
            {"em_known", context.emCapabilityKnown}, {"em_available", context.emCapabilityAvailable},
            {"topology_known", context.topologyCapabilityKnown},
            {"topology_available", context.topologyCapabilityAvailable}}},
        {"commands", rows}};
    if (st.activeTab >= 0 && st.activeTab < static_cast<int>(st.docTabs.size())) {
        const auto& tab = st.docTabs[st.activeTab];
        evidence["tab_kind"] = static_cast<int>(tab.kind);
        evidence["tab_doc_id"] = tab.docId;
        evidence["tab_is_assembly"] = tab.isAssembly;
        evidence["presented_mirror"] = tab.aiHandoff;
    }
    evidence["mirror_doc_id"] = st.docMirror.docId();
    evidence["mirror_schema"] = st.docMirror.tree().is_object()
        ? st.docMirror.tree().value("schema", std::string()) : std::string();
    g_ux.report["contexts"].push_back(evidence);
    return uxCheck(std::string("availability_") + name, ok, evidence);
}

const nlohmann::json* uxRibbonItem(const char* cmd) {
    for (const auto& item : ui::audit::observedItems()) {
        const auto window = item.value("window", std::string());
        if (window.find("##RibbonBar") == std::string::npos) continue;
        ImGuiWindow* w = ImGui::FindWindowByName(window.c_str());
        if (!w) continue;
        const ImGuiID parent = ImHashStr(cmd, 0, w->ID);
        for (const char* primitive : {"##main", "##sm", "##msm"}) {
            if (item.value("id", ImGuiID(0)) == ImHashStr(primitive, 0, parent)) return &item;
        }
    }
    return nullptr;
}

const nlohmann::json* uxRibbonDropItem(const char* cmd) {
    for (const auto& item : ui::audit::observedItems()) {
        const auto window = item.value("window", std::string());
        if (window.find("##RibbonBar") == std::string::npos) continue;
        ImGuiWindow* w = ImGui::FindWindowByName(window.c_str());
        if (!w) continue;
        const ImGuiID parent = ImHashStr(cmd, 0, w->ID);
        for (const char* primitive : {"##drop", "##mdr"})
            if (item.value("id", ImGuiID(0)) == ImHashStr(primitive, 0, parent)) return &item;
    }
    return nullptr;
}

// The ribbon draws its popup rows with scoped IDs and painted labels. Resolve the
// real item in the actual popup window rather than guessing a label hit target.
const nlohmann::json* uxRibbonPopupRow(const char* cmd, const char* primitive) {
    for (const auto& observed : ui::audit::observedWindows()) {
        const std::string window = observed.value("window", std::string());
        if (window.find("##Popup_") == std::string::npos) continue;
        ImGuiWindow* w = ImGui::FindWindowByName(window.c_str());
        if (!w) continue;
        const ImGuiID parent = ImHashStr(cmd, 0, w->ID);
        const ImGuiID id = ImHashStr(primitive, 0, parent);
        if (ui::audit::observedItemById(id, window, g_ux.fieldObservation))
            return &g_ux.fieldObservation;
    }
    return nullptr;
}

bool uxClickOwned(const char* check, const char* target, const char* window,
                  const UxItemResolver& resolve) {
    auto& s = g_ux;
    if (s.pointer.active && s.input.phase == 2) {
        const ImGuiID active = ImGui::GetCurrentContext()->ActiveId;
        if (!uxCheck(check, active == s.pointer.id && ImGui::IsMouseDown(ImGuiMouseButton_Left),
                     {{"target_id", s.pointer.id}, {"active_id", active},
                      {"window", s.pointer.window}})) return false;
    }
    return uxClickItem(target, window, resolve);
}

// Keep the pointer on the original observed row long enough for its real
// tooltip to render, and verify the reason's actual glyphs, not just a tooltip.
bool uxHoverUnavailable(const char* check) {
    auto& s = g_ux;
    const auto& item = s.baseline["hover_item"];
    const ImGuiID id = item.value("id", ImGuiID(0));
    const std::string window = item.value("window", std::string());
    const ImVec2 point = shotPoint(item);
    nlohmann::json current;
    const bool found = ui::audit::observedItemById(id, window, current);
    bool stable = found && current.value("visible", false);
    if (stable) {
        const auto& r = current["rect"];
        stable = point.x >= r[0].get<float>() && point.x < r[2].get<float>() &&
                 point.y >= r[1].get<float>() && point.y < r[3].get<float>();
    }
    if (!stable)
        return uxCheck(check, false, {{"original", item}, {"current", current}});
    s.input.point = point;
    ImGui::GetIO().AddMousePosEvent(point.x, point.y);
    const int frames = s.baseline.value("hover_frames", 0);
    s.baseline["hover_frames"] = frames + 1;
    if (frames < 4) return false;
    const std::string reason = s.baseline["hover_reason"].get<std::string>();
    const ImGuiID hovered = ImGui::GetCurrentContext()->HoveredId;
    const int vertices = uxTooltipTextVertices();
    const bool rendered = uxTooltipContains(reason);
    return uxCheck(check, hovered == id && rendered && vertices >= 4,
                   {{"item", item}, {"hovered_id", hovered}, {"reason", reason},
                    {"rendered_reason", rendered}, {"tooltip_text_vertices", vertices}});
}

static const nlohmann::json* uxShortcutItem(int index) {
    for (const auto& item : ui::audit::observedItems()) {
        const auto window = item.value("window", std::string());
        ImGuiWindow* w = ImGui::FindWindowByName(window.c_str());
        if (!w) continue;
        ImGuiID id = ImHashStr("##sbar", 0, w->ID);
        id = ImHashData(&index, sizeof(index), id);
        id = ImHashStr("##sb", 0, id);
        if (item.value("id", ImGuiID(0)) == id && item.value("visible", false)) return &item;
    }
    return nullptr;
}
// The observed item alone does not encode the shortcut's command policy: its
// InvisibleButton remains interactive to explain why unavailable commands are disabled.
bool uxCheckShortcutRendered(AppState& st, const char* name, int index, const char* command) {
    const auto* item = uxShortcutItem(index);
    const auto shown = ui::ribbonCommandAvailability(command);
    const auto fresh = ui::commandAvailability(command, ui::commandContext(st));
    return uxCheck(name, item && item->value("enabled", false) &&
                        shown.visible && shown.enabled && fresh.visible && fresh.enabled,
                   {{"item", item ? *item : nlohmann::json()}, {"command", command},
                    {"rendered_visible", shown.visible}, {"rendered_enabled", shown.enabled},
                    {"fresh_visible", fresh.visible}, {"fresh_enabled", fresh.enabled}});
}

bool uxClickShortcut(int index, const char* context) {
    auto& s = g_ux;
    if (s.pointer.active && s.input.phase == 2) {
        const ImGuiID active = ImGui::GetCurrentContext()->ActiveId;
        if (!uxCheck(std::string("shortcut_") + context + "_press_owned_by_button",
                     active == s.pointer.id && ImGui::IsMouseDown(ImGuiMouseButton_Left),
                     {{"target_id", s.pointer.id}, {"active_id", active},
                      {"window", s.pointer.window}})) return false;
    }
    return uxClickItem("##sb", "Viewport", [&]() { return uxShortcutItem(index); });
}

ui::PropertyManager* UxQualityFrame::pm() const { return app.propertyManager; }

nlohmann::json UxQualityFrame::current() const {
    const auto* f = uxFeature(app, shot.feature);
    return f ? *f : nlohmann::json::object();
}

void UxQualityFrame::shoot(const std::string& name) {
    shot.capture = shot.dir + "/" + name + ".png";
}

bool UxQualityFrame::clickOk() { return uxClick("##pm_ok"); }
bool UxQualityFrame::clickCancel() { return uxClick("##pm_cancel"); }

bool UxQualityFrame::idle() const {
    return !app.rpc.busy() && !app.rebuildsInFlight &&
           pm() && !pm()->previewPending() && !pm()->acceptPending();
}

double UxQualityFrame::value(const char* key) const {
    const auto f = current();
    return f.is_object() && f.contains("params") && f["params"].contains(key)
               ? uxNumber(f["params"][key]) : std::numeric_limits<double>::quiet_NaN();
}

void uxQualityTick(AppState& st) {
    auto& s = g_ux;
    if (!s.init) {
        s.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        s.want = st.shot && mode && std::strcmp(mode, "uxquality") == 0;
        if (!s.want) return;
        const char* out = std::getenv("CHUDWARE_UXQUALITY_OUT");
        const char* repo = std::getenv("CHUDWARE_REPO");
        s.dir = out && *out ? out : std::string(repo ? repo : ".") + "/scratch/uxquality_shots";
        std::error_code ec;
        std::filesystem::create_directories(s.dir, ec);
        s.started = s.stepStart = pipingNow();
        s.report = {{"scenario", "uxquality"}, {"ok", false},
                    {"scope", "Private real DocMirror and rendered ImGui gestures; bounded UX smoke, not general geometry or solver certification."},
                    {"checks", nlohmann::json::array()}, {"actions", nlohmann::json::array()},
                    {"captures", nlohmann::json::array()}, {"contexts", nlohmann::json::array()}};
        if (!uxCheck("output_directory", !ec, {{"path", s.dir}, {"error", ec.message()}})) return;
        const char* daemon = std::getenv("CHUDWARE_ENGINE_DAEMON");
        if (!uxCheck("private_engine_required", daemon && std::strcmp(daemon, "0") == 0 &&
                     !engine::daemonMode(), {{"CHUDWARE_ENGINE_DAEMON", daemon ? daemon : "(unset)"},
                                             {"daemon_mode", engine::daemonMode()}})) return;
        const char* selected = std::getenv("CHU_UXQUALITY_CASE");
        if (selected && *selected) {
            s.regressionCase = selected;
            const std::pair<const char*, int> cases[] = {
                {"numeric_escape", 3000}, {"units_blur", 3100},
                {"cancel_atomic", 3200}, {"inward_draft", 3300},
                {"legacy_variable", 3400}, {"legacy_equal_expression", 3410},
                {"fillet_reopen", 3500},
                {"thread_autosize", 3600}, {"surface_through_all", 3700},
                {"surface_sides", 3750},
                {"presented_motion", 3800}, {"sketch2d_cancel", 3900},
                {"sketch_framing", 3950},
                {"equation_rejection", 4000}, {"equation_curve", 4050}, {"study_identity", 4100},
                {"sketch3d_cancel", 4200}, {"sketch3d_foreign", 4250},
                {"sketch_regions", 4270},
                {"study_lifecycle", 4300}, {"sketch_fitted", 4370}, {"sketch_picking", 4380},
                {"feature_rejection", 4400},
                {"feature_rollback", 4450}, {"flatten_rejection", 4500},
                {"appearance_body", 4550}, {"assembly_failed_component", 4600},
                {"copy_failed_history", 4700}, {"copy_resync_race", 4800},
                {"obsolete_rejection", 4900}, {"ecad_queued_origin", 5000},
                {"parked_mutation", 5100}, {"parked_mechanical", 5200},
                {"piping_footer", 5300}, {"boolean_editor", 5400},
                {"cam", 6000}, {"hole_thread", 1159}, {"commands", 199}
            };
            for (const auto& entry : cases)
                if (s.regressionCase == entry.first) s.step = entry.second;
            if (!uxCheck("recognized_regression_case", s.step != 0,
                         {{"case", s.regressionCase}})) return;
        }
        s.report["selection"] = s.regressionCase.empty() ? "all" : s.regressionCase;
    }
    if (!s.want || s.done) return;
    ui::audit::observedItems();
    if (pipingNow() - s.started > 1200.0 || pipingNow() - s.stepStart > 120.0) {
        uxCheck("timeout", false, {{"step", s.step}, {"revision", st.docMirror.revision()},
                                   {"status", st.docMirror.featureStatus()}, {"tree", st.docMirror.tree()},
                                   {"form_active", st.propertyManager && st.propertyManager->active()},
                                   {"accept_pending", st.propertyManager && st.propertyManager->acceptPending()},
                                   {"preview_pending", st.propertyManager && st.propertyManager->previewPending()},
                                   {"preview_error", st.propertyManager ? st.propertyManager->previewError() : ""},
                                   {"active_form", st.propertyManager ? st.propertyManager->activeFormType() : ""},
                                   {"input_phase", s.input.phase}, {"text_phase", s.textPhase},
                                   {"last_field", {{"form", s.seekForm}, {"field", s.seekField},
                                                   {"primitive", s.seekPrimitive}}},
                                   {"imgui_active_id", ImGui::GetCurrentContext()->ActiveId},
                                   {"navigation", shotNavigationEvidence()}}); return;
    }
    if (!st.workerStarted || st.frame < 5 || !s.capture.empty()) return;
    if (s.settle > 0) { --s.settle; return; }
    UxQualityFrame{st, s}.modeling();
}

bool uxQualityEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& s = g_ux;
    if (!s.want) return false;
    ++st.frame;
    // Switch after the real tree action submitted its RPC, but before the next
    // frame's normal callback drain. No worker reply or currentness is injected.
    if (s.step == 4902 && !s.background.value("switched", false) && st.rebuildsInFlight > 0) {
        s.background["submitted_doc"] = st.docMirror.docId();
        st.switchToTab(s.partTab);
        s.background["switched"] = true;
        s.background["active_after_switch"] = st.activeTab;
        s.background["mirror_after_switch"] = st.docMirror.docId();
    }
    // Preserve the real footer gesture and park its origin after submission, before
    // the next frame drains the network-creation callback.
    if (s.step == 5308 && s.input.phase >= 3 &&
        !s.background.value("switched", false) && st.rpc.interactionBusy()) {
        s.background["interaction_busy_after_click"] = true;
        st.switchToTab(s.baseline["ecad_tab"].get<int>());
        s.background["switched"] = true;
    }
    if (st.propertyManager && st.propertyManager->active()) {
        s.sawAcceptPending = s.sawAcceptPending || st.propertyManager->acceptPending();
        s.sawPreviewPending = s.sawPreviewPending || st.propertyManager->previewPending();
        s.sawPendingTogether = s.sawPendingTogether ||
            (st.propertyManager->acceptPending() && st.propertyManager->previewPending());
    }
    if (!s.capture.empty()) {
        const std::string path = s.capture;
        const bool wrote = writeBackbufferPng(path.c_str(), dw, dh, s.done ? screenshotPath : nullptr);
        s.capture.clear();
        if (wrote) s.report["captures"].push_back(path);
        else {
            s.failed = s.done = true;
            s.report["ok"] = false;
            s.report["failure"] = {{"name", "capture_write"}, {"path", path}, {"step", s.step}};
        }
    }
    swapScenarioFrame(st.win);
    done = s.done;
    if (done) {
        std::ofstream out(s.dir + "/report.json", std::ios::trunc);
        out << s.report.dump(2) << '\n';
        out.close();
        if (!out || s.failed) {
            core::framestats::flushReport();
            std::fflush(nullptr);
            std::_Exit(EXIT_FAILURE);
        }
    }
    return true;
}

}  // namespace scenario_detail
