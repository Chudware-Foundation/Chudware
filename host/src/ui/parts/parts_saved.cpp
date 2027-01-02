// Saved parts: the dialog that saves a product link and/or a CAD file to the library, the
// one-click save of a web result, edit and remove. The worker (services/parts/saved_parts.py)
// does the work; nothing here or there contacts the vendor. See contracts/parts.md §15.
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <string>
#include <vector>

#include "imgui.h"

#include "core/app_state.h"
#include "ui_theme.h"
#include "ui/file_dialog.h"
#include "ui/metrics.h"
#include "ui/web_capabilities.h"
#include "ui/widgets/kit.h"

#include "parts_internal.h"
#include "parts_widgets.h"
#include "parts_workspace.h"

namespace ui {
namespace parts {
namespace {

constexpr const char* kSaveTitle   = "Save a part###parts_save";
constexpr const char* kEditTitle   = "Edit saved part###parts_save";
constexpr const char* kRemoveTitle = "Remove this part?###parts_remove";
constexpr const char* kCadSuffixes[] = {".step", ".stp", ".iges", ".igs", ".brep",
                                        ".stl", ".3mf", ".obj", ".zip"};

struct Form {
    bool open = false, appearing = false, busy = false;
    std::string id;                       // the saved part being edited; empty for a new one
    bool hasCad = false, fromFolder = false;
    char link[2048] = {}, name[201] = {}, vendor[101] = {}, number[121] = {}, price[32] = {}, notes[2001] = {};
    std::string currency = "USD";
    std::string cadPath, member, error;
    std::vector<std::string> models;      // the choices when a ZIP holds several
    std::string guessedName, guessedVendor, guessedNumber;
    unsigned generation = 0;              // drops replies meant for an earlier form
};

Form& form() { static Form f; return f; }
std::deque<std::string>& dropped() { static std::deque<std::string> d; return d; }
std::string& removing() { static std::string id; return id; }

template <size_t N> void put(char (&out)[N], const std::string& text) {
    size_t n = std::min(text.size(), N - 1);
    while (n > 0 && n < text.size() && (static_cast<unsigned char>(text[n]) & 0xC0) == 0x80) --n;
    std::memcpy(out, text.data(), n);
    out[n] = '\0';
}

std::string fileName(const std::string& path) {
    return std::filesystem::u8path(path).filename().u8string();
}

std::string replyProblem(const core::RpcResult& r) {
    if (!r.ok) return r.err.empty() ? "The parts service did not answer. Try again." : r.err;
    if (!r.result.is_object()) return "The parts service sent an unexpected answer.";
    const std::string hint = r.result.value("hint", "");
    return hint.empty() ? r.result.value("reason", "The part could not be saved.") : hint;
}

bool succeeded(const core::RpcResult& r) {
    return r.ok && r.result.is_object() && r.result.value("ok", false);
}

// Fill what the link or file name says, but never over something the user typed.
void suggest(AppState& st) {
    Form& f = form();
    if (!f.link[0] && f.cadPath.empty()) return;
    const nlohmann::json p = {{"product_url", f.link}, {"cad_path", f.cadPath}};
    st.rpc.call("parts_saved_describe", p, [gen = f.generation](const core::RpcResult& r) {
        Form& f = form();
        if (gen != f.generation || !f.open || f.busy) return;
        if (!succeeded(r)) { f.error = replyProblem(r); return; }
        f.error.clear();
        const auto fill = [&](auto& field, std::string& guessed, const char* key) {
            const std::string text = r.result.value(key, "");
            if (!text.empty() && (!field[0] || guessed == field)) { put(field, text); guessed = field; }
        };
        fill(f.name, f.guessedName, "name");
        fill(f.vendor, f.guessedVendor, "supplier");
        fill(f.number, f.guessedNumber, "part_number");
    });
}

Form& startForm() {
    Form& f = form();
    const unsigned next = f.generation + 1;
    f = Form{};
    f.generation = next;
    f.open = f.appearing = true;
    return f;
}

void useFile(AppState& st, const std::string& path) {
    Form& f = form();
    f.cadPath = path;
    f.member.clear();
    f.models.clear();
    f.error.clear();
    suggest(st);
}

void nextDropped(AppState& st) {
    if (form().open || dropped().empty()) return;
    const std::string path = dropped().front();
    dropped().pop_front();
    startForm();
    useFile(st, path);
}

void submit(AppState& st) {
    Form& f = form();
    f.busy = true;
    f.error.clear();
    const nlohmann::json p = {
        {"id", f.id}, {"product_url", f.link}, {"cad_path", f.cadPath}, {"member", f.member},
        {"name", f.name}, {"supplier", f.vendor}, {"part_number", f.number},
        {"price", f.price}, {"currency", f.currency}, {"notes", f.notes}};
    st.rpc.call("parts_saved_save", p, [&st, gen = f.generation](const core::RpcResult& r) {
        Form& f = form();
        if (gen != f.generation) return;
        f.busy = false;
        if (!succeeded(r)) {
            f.error = replyProblem(r);
            f.models.clear();
            if (r.ok && r.result.is_object() && r.result.contains("candidates"))
                for (const auto& model : r.result["candidates"])
                    if (model.is_string()) f.models.push_back(model.get<std::string>());
            return;
        }
        f.open = false;
        const nlohmann::json part = r.result.value("part", nlohmann::json::object());
        st.toast(ui::ToastLevel::Success,
                 std::string(r.result.value("updated", false) ? "Updated " : "Saved ") +
                     part.value("name", std::string("the part")));
        const std::string id = part.value("id", "");
        S().thumbs.erase(id);            // the CAD file may be a new one
        S().thumbFailed.erase(id);
        showSavedParts(st, id);
    });
}

void label(const char* text) {
    ImGui::Dummy(ImVec2(0.0f, ui::metrics::px(2.0f)));
    fieldLabel(text);
    ImGui::SetNextItemWidth(-1.0f);
}

void drawCadField(AppState& st) {
    Form& f = form();
    fieldLabel(f.hasCad ? "Replace its CAD file (optional)" : "CAD file you downloaded (optional)");
    if (!f.cadPath.empty()) {
        const float room = ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize("Remove").x -
                           4.0f * ImGui::GetStyle().FramePadding.x;
        ImGui::AlignTextToFramePadding();
        ContentInset inset;
        ImGui::TextUnformatted(ui::kit::elide(fileName(f.cadPath).c_str(), std::max(1.0f, room)).c_str());
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", f.cadPath.c_str());
        ImGui::SameLine();
        if (ImGui::Button("Remove##cad")) {
            f.cadPath.clear();
            f.models.clear();
            f.member.clear();
            f.error.clear();
        }
    } else if (ui::haveOsFileManager()) {
        if (ImGui::Button("Choose a file...")) {
            const std::string path = ui::openFileDialog(
                "CAD model or ZIP\0*.step;*.stp;*.iges;*.igs;*.brep;*.stl;*.3mf;*.obj;*.zip\0");
            if (!path.empty()) useFile(st, path);
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("STEP, IGES, BREP, STL, 3MF, OBJ, or a ZIP with one inside.");
    }
    if (!f.models.empty()) {
        label("Model in the ZIP");
        if (ui::beginCombo("##zip_model", f.member.empty() ? "Choose a model" : f.member.c_str())) {
            for (const auto& model : f.models)
                if (ImGui::Selectable(model.c_str(), model == f.member)) {
                    f.member = model;
                    f.error.clear();
                }
            ui::endCombo();
        }
    }
}

// Called before the dialog's widgets: Escape in a field only leaves that field.
bool escapePressed() {
    return ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) && !ImGui::IsAnyItemActive() &&
           ImGui::IsKeyPressed(ImGuiKey_Escape, false);
}

void drawForm(AppState& st) {
    Form& f = form();
    const float sc = ui::uiScale;
    const char* title = f.id.empty() ? kSaveTitle : kEditTitle;
    if (f.open && !ImGui::IsPopupOpen(title)) ImGui::OpenPopup(title);
    const ImGuiViewport* view = ImGui::GetMainViewport();
    const float width = std::min(460.0f * sc, view->WorkSize.x - 24.0f * sc);
    ImGui::SetNextWindowPos(view->GetWorkCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.0f), ImVec2(width, view->WorkSize.y - 24.0f * sc));
    bool keep = true;
    if (!ImGui::BeginPopupModal(title, &keep, ImGuiWindowFlags_AlwaysAutoResize)) {
        if (!keep) f.open = false;
        return;
    }
    if (!f.open) {   // saved: the reply closed it
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    if (escapePressed()) keep = false;
    ImGui::BeginDisabled(f.busy);
    fieldLabel("Product link");
    ImGui::SetNextItemWidth(-1.0f);
    if (f.appearing) { ImGui::SetKeyboardFocusHere(); f.appearing = false; }
    ImGui::InputTextWithHint("##link", "Paste it from your browser", f.link, sizeof(f.link));
    if (ImGui::IsItemDeactivatedAfterEdit()) suggest(st);
    ImGui::Dummy(ImVec2(0.0f, 2.0f * sc));
    drawCadField(st);
    label("Name");
    ImGui::InputText("##name", f.name, sizeof(f.name));
    const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
    ImGui::BeginGroup();
    label("Vendor");
    ImGui::SetNextItemWidth(half);
    ImGui::InputText("##vendor", f.vendor, sizeof(f.vendor));
    ImGui::EndGroup();
    ImGui::SameLine();
    ImGui::BeginGroup();
    label("Part number");
    ImGui::SetNextItemWidth(half);
    ImGui::InputText("##number", f.number, sizeof(f.number));
    ImGui::EndGroup();
    label(("Price each (" + f.currency + ", optional)").c_str());
    ImGui::SetNextItemWidth(half);
    ImGui::InputText("##price", f.price, sizeof(f.price), ImGuiInputTextFlags_CharsDecimal);
    label("Notes (optional)");
    ImGui::InputTextMultiline("##notes", f.notes, sizeof(f.notes),
                              ImVec2(-1.0f, ImGui::GetTextLineHeight() * 3.0f + ImGui::GetStyle().FramePadding.y * 2.0f));
    if (!f.error.empty()) {
        ImGui::Dummy(ImVec2(0.0f, 2.0f * sc));
        ImGui::PushStyleColor(ImGuiCol_Text, ui::kit::toneVec(ui::kit::Tone::Err));
        ImGui::TextWrapped("%s", f.error.c_str());
        ImGui::PopStyleColor();
    }
    if (!dropped().empty())
        ImGui::TextDisabled("%d more dropped %s after this.", static_cast<int>(dropped().size()),
                            dropped().size() == 1 ? "file" : "files");
    ImGui::Dummy(ImVec2(0.0f, 4.0f * sc));
    const char* missing = !f.link[0] && f.cadPath.empty() && f.id.empty() ? "Add a product link or a CAD file."
        : !f.models.empty() && f.member.empty() ? "Choose a model from the ZIP." : nullptr;
    if (ui::kit::primaryButton(f.busy ? "Saving...###save" : "Save###save", missing == nullptr, missing,
                               ImVec2(110.0f * sc, 0.0f)))
        submit(st);
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(110.0f * sc, 0.0f))) keep = false;
    ImGui::EndDisabled();
    if (!keep && !f.busy) {
        f.open = false;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void drawRemove(AppState& st) {
    if (removing().empty()) return;
    const auto found = std::find_if(S().results.begin(), S().results.end(),
                                    [](const PartsItem& item) { return item.id == removing(); });
    if (found == S().results.end() || !found->saved) { removing().clear(); return; }
    if (!ImGui::IsPopupOpen(kRemoveTitle)) ImGui::OpenPopup(kRemoveTitle);
    bool keep = true;
    const ImGuiViewport* view = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(view->GetWorkCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal(kRemoveTitle, &keep, ImGuiWindowFlags_AlwaysAutoResize)) {
        if (escapePressed()) keep = false;
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 340.0f * ui::uiScale);
        ImGui::TextUnformatted(found->name.c_str());
        ImGui::TextDisabled("%s", found->savedFromFolder
            ? "Its link and notes are removed. The CAD file in your parts folder stays."
            : found->downloaded ? "The library's copy of its CAD file is deleted. The file you downloaded stays."
                                : "Its link, price and notes are removed.");
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        const ImVec2 size(110.0f * ui::uiScale, 0.0f);
        if (ImGui::Button("Remove", size)) {
            st.rpc.call("parts_saved_remove", {{"id", found->id}},
                        [&st, name = found->name](const core::RpcResult& r) {
                if (!succeeded(r)) { st.toast(ui::ToastLevel::Error, replyProblem(r)); return; }
                st.toast(ui::ToastLevel::Info, "Removed " + name);
                S().selectedId.clear();
                doSearch(st);
            });
            keep = false;
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", size)) keep = false;
        if (!keep) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (!keep) removing().clear();
}

}  // namespace

std::string productUrl(const PartsItem& item) {
    if (!item.productUrl.empty()) return item.productUrl;
    const auto at = item.id.find("::http");
    return item.id.rfind("catalog:", 0) == 0 && at != std::string::npos ? item.id.substr(at + 2) : std::string();
}

void showSavedParts(AppState& st, const std::string& selectId) {
    clearPartFilters();
    S().searchBuf[0] = '\0';
    S().selectedCategory.clear();
    S().filterDirtyAt = 0;
    S().sourceFilter = kSourceSaved;
    S().selectedId = selectId;
    S().scrollToSelected = !selectId.empty();
    doSearch(st);
}

void openSaveDialog(AppState& st) {
    Form& f = startForm();
    // The link the user just copied is the one they mean.
    const char* clip = ImGui::GetClipboardText();
    const std::string text = clip ? clip : "";
    if ((text.rfind("https://", 0) == 0 || text.rfind("http://", 0) == 0) &&
        text.size() < sizeof(f.link) && text.find_first_of(" \t\r\n") == std::string::npos) {
        put(f.link, text);
        suggest(st);
    }
}

void openEditDialog(const PartsItem& item) {
    Form& f = startForm();
    f.id = item.id;
    f.hasCad = item.downloaded;
    f.fromFolder = item.savedFromFolder;
    put(f.link, item.productUrl);
    put(f.name, item.savedName);
    put(f.vendor, item.savedVendor);
    put(f.number, item.partNumber);
    put(f.notes, item.savedNotes);
    if (!item.currency.empty()) f.currency = item.currency;
    if (item.price > 0.0) std::snprintf(f.price, sizeof(f.price), "%.10g", item.price);
}

void askToRemove(const PartsItem& item) { removing() = item.id; }

void saveWebResult(AppState& st, const PartsItem& item) {
    nlohmann::json p = {{"product_url", productUrl(item)}, {"name", item.name}, {"supplier", item.vendor},
                        // Without a number of its own the worker reads it from the link.
                        {"part_number", item.designation}, {"image_url", item.imageUrl}};
    if (item.price > 0.0 && !item.currency.empty()) {
        p["price"] = item.price;
        p["currency"] = item.currency;
    }
    const auto op = S().itemOperations.find(item.id);
    if (op != S().itemOperations.end())
        for (const auto& job : S().queue)
            if (job.id == op->second.jobId && job.status == "done" && job.artifactKind == "cad" &&
                job.cadValidated) {
                p["cad_path"] = job.artifactPath;
                p["member"] = job.artifactMember;
            }
    S().itemOperations[item.id].busy = true;
    st.rpc.call("parts_saved_save", p, [&st, id = item.id](const core::RpcResult& r) {
        auto& operation = S().itemOperations[id];
        operation.busy = false;
        operation.error = succeeded(r) ? "" : replyProblem(r);
        if (succeeded(r)) {
            S().savedWebResults.insert(id);
            st.toast(ui::ToastLevel::Success, "Saved to your library");
        } else {
            st.toast(ui::ToastLevel::Error, "Not saved: " + operation.error);
        }
    });
}

void drawSavedPartDialogs(AppState& st) {
    nextDropped(st);
    drawForm(st);
    drawRemove(st);
}

}  // namespace parts

bool savePartFiles(AppState&, const std::vector<std::string>& paths) {
    bool any = false;
    for (const auto& path : paths) {
        std::string suffix = std::filesystem::u8path(path).extension().u8string();
        std::transform(suffix.begin(), suffix.end(), suffix.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (std::find(std::begin(parts::kCadSuffixes), std::end(parts::kCadSuffixes), suffix) ==
            std::end(parts::kCadSuffixes)) continue;
        parts::dropped().push_back(path);
        any = true;
    }
    return any;
}

}  // namespace ui
