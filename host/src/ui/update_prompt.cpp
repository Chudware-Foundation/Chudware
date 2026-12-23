#include "update_prompt.h"

#include <string>

#include "imgui.h"

#include "../core/app_state.h"
#include "../ui_theme.h"
#include "../update/updater.h"
#include "web_capabilities.h"  // ui::openExternalHttpUrl
#include "widgets/kit.h"

namespace ui {
namespace {

using chudware::update::Snapshot;
using chudware::update::State;

constexpr double kQuietSeconds = 3.0;  // since the last key or click, before it opens by itself

bool s_requested = false;

bool offered(const Snapshot& update) {
    return update.state == State::Staged || update.state == State::ManualDownload ||
           (update.state == State::Available && !update.downloadUrl.empty());
}

}  // namespace

bool updateOffered() { return offered(chudware::update::globalUpdater().snapshot()); }

void openUpdatePrompt() { s_requested = true; }

void drawUpdatePrompt(AppState& st) {
    static const char* const kTitle = "Update Chudware##update_prompt";
    static bool open = false;
    static std::string answered;       // the offer the user already closed
    static double lastInput = -kQuietSeconds;

    const ImGuiIO& io = ImGui::GetIO();
    if (ImGui::IsAnyMouseDown() || io.InputQueueCharacters.Size > 0) lastInput = ImGui::GetTime();

    const Snapshot update = chudware::update::globalUpdater().snapshot();
    if (!offered(update)) {
        s_requested = false;
        if (!open) return;
    }
    if (!open) {
        const bool interrupts =
            st.anyRunActive() || st.showWeb || ImGui::GetTime() - lastInput < kQuietSeconds ||
            ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
        if (!s_requested && (interrupts || answered == update.message)) return;
        s_requested = false;
        open = true;
        ImGui::OpenPopup(kTitle);
    }

    const float s = ui::uiScale;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->Pos.x + vp->Size.x * 0.5f, vp->Pos.y + vp->Size.y * 0.5f),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    bool keep = true;
    if (ImGui::BeginPopupModal(kTitle, &keep,
                               ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) {
        const bool staged = update.state == State::Staged;
        if (st.fonts.h1) ImGui::PushFont(st.fonts.h1);
        ImGui::Text("%s is %s",
                    update.version.empty() ? "A new version of Chudware"
                                           : ("Chudware " + update.version).c_str(),
                    staged ? "ready" : "available");
        if (st.fonts.h1) ImGui::PopFont();
        ImGui::Spacing();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 460.0f * s);
        ImGui::TextUnformatted(
            staged ? "Restart Chudware to install it. You can save your work first, and your "
                     "document opens again afterwards."
                   : "This copy cannot update itself. Download the new version and install it.");
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 8.0f * s));

        const ImVec2 wide(190.0f * s, 34.0f * s), narrow(110.0f * s, 34.0f * s);
        if (staged) {
            if (kit::primaryButton("Restart to update", true, nullptr, wide)) {
                st.wantRestartToUpdate = true;
                keep = false;
            }
        } else if (kit::primaryButton("Download update", !update.downloadUrl.empty(), nullptr, wide)) {
            openExternalHttpUrl(update.downloadUrl);
            keep = false;
        }
        if (staged && !update.version.empty()) {
            ImGui::SameLine();
            if (kit::secondaryButton("What's new", true, nullptr, narrow))
                openExternalHttpUrl("https://github.com/Chudware-Foundation/Chudware/releases/tag/v" +
                                    update.version);
        }
        ImGui::SameLine();
        if (kit::secondaryButton("Later", true, nullptr, narrow)) keep = false;
        if (!offered(update)) keep = false;  // withdrawn while the dialog was open
        if (!keep) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    } else {
        keep = false;
    }
    if (!keep) {
        open = false;
        answered = update.message;
    }
}

}  // namespace ui
