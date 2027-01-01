#pragma once

#include <imgui.h>
#include <nlohmann/json.hpp>

#include <array>
#include <cstddef>
#include <string>
#include <vector>

struct AppState;
struct GLFWwindow;
namespace ui::simscene { struct ViewportCtx; }

// Frame dispatch stays in ScenarioRunner. Each scenario owns its state and
// implements the matching pre-render and post-render steps together.
namespace scenario_detail {

struct SceneShotInput {
    int phase = 0;
    ImVec2 point;
    bool click(ImVec2 p, bool shift = false, int button = 0) {
        auto& io = ImGui::GetIO();
        if (phase == 0) point = p;
        io.AddMousePosEvent(point.x, point.y);
        io.AddKeyEvent(ImGuiMod_Shift, shift);
        if (phase == 1) io.AddMouseButtonEvent(button, true);
        if (phase == 2) io.AddMouseButtonEvent(button, false);
        if (++phase < 5) return false;
        io.AddKeyEvent(ImGuiMod_Shift, false);
        phase = 0;
        return true;
    }
    bool key(ImGuiKey k) {
        auto& io = ImGui::GetIO();
        // Headless backends may report an absent mouse between injected gestures.
        // Enter/Tab belong to the scene only while the last clicked point stays hovered.
        io.AddMousePosEvent(point.x, point.y);
        io.AddKeyEvent(k, phase == 0);
        if (++phase < 3) return false;
        phase = 0;
        return true;
    }
};

// Shot-only navigation: observations select the real scrollable ancestor, while input remains
// mouse hover + wheel. Never mutate ImGui Scroll/ScrollTarget or application form state.
struct ShotNavigation {
    std::string target;
    ImGuiID window = 0;
    int ticks = 0, wheels = 0;
    float direction = -1.0f;
    nlohmann::json evidence = nlohmann::json::array();
};
extern ShotNavigation g_simNavigation;

inline constexpr int kSaTabStatic = 13, kSaTabModal = 14, kSaTabFlow = 15, kSaTabThermal = 16,
              kSaTabFatigue = 17, kSaTabMotion = 18, kSaTabEm = 19;

void swapScenarioFrame(GLFWwindow* win);
bool writeBackbufferPng(const char* path, int dw, int dh, const char* mirrorPath = nullptr);
bool sceneShotViewport(AppState& st, ui::simscene::ViewportCtx& vp);
bool sceneShotPoint(AppState& st, const float world[3], ImVec2& screen);
nlohmann::json sceneShotPixels(AppState& st, const std::vector<std::array<float, 3>>& points,
                               bool composed = false, std::vector<size_t>* visibleIndices = nullptr);
double pipingNow();
bool shotLabel(const nlohmann::json& item, const char* label);
const nlohmann::json* shotItem(const char* label, bool visibleOnly = true,
                               const char* window = nullptr);
ImVec2 shotPoint(const nlohmann::json& item);
void shotScrollTo(const char* label, const char* window = nullptr, bool frameWholeItem = false,
                  const nlohmann::json* exact = nullptr);
nlohmann::json shotNavigationEvidence();

const nlohmann::json* uxField(const char* type, const char* key, const char* primitive);
const nlohmann::json* uxFeatureRow(const char* name);
bool uxInlineError();
nlohmann::json uxVisibleBounds(const AppState& st);
const nlohmann::json* uxRibbonItem(const char* cmd);
const nlohmann::json* uxRibbonDropItem(const char* cmd);
const nlohmann::json* uxRibbonPopupRow(const char* cmd, const char* primitive);
void uxQualityTick(AppState& st);
bool uxQualityEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);

void pipingShotTick(AppState& st);
bool pipingShotEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop);
void thicknessShotTick(AppState& st);
bool thicknessShotEndFrame(AppState& st, int dw, int dh, const char* screenshotPath,
                           bool& breakLoop);
void hydraulicsShotTick(AppState& st);
bool hydraulicsShotEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop);
void pipeDrawTick(AppState& st);
bool pipeDrawEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);

void simClickTick(AppState& st);
bool simClickEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);

std::string saRunRefusal(AppState& st);
// Animates and exports studies on the part of CHUDWARE_SHOT=fea. True when it ended; `why` is empty
// when everything worked.
bool simAnimationShot(AppState& st, const char* folder, uint32_t fixedFace, const std::string& fixed,
                      uint32_t freeFace, const std::string& free, std::string& why);
void simAuditTick(AppState& st);
bool simAuditEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop);
bool siFooterAction(const char* label, ImVec2& point);
void simInteractiveTick(AppState& st);
bool simInteractiveEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);

void demoReviewTick(AppState& st);
bool demoReviewEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop);
void dwgOpenTick(AppState& st);
bool dwgOpenEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop);
void docShotTick(AppState& st);
bool docShotEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop);
void explodeTick(AppState& st);
bool explodeEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop);
void featureStateTick(AppState& st);
bool featureStateEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);
void scadEditTick(AppState& st);
bool scadEditEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);
void partsCatalogTick(AppState& st);
bool partsCatalogEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);
void modelHistoryTick(AppState& st);
bool modelHistoryEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);
void meshReferenceShotTick(AppState& st);
bool meshReferenceShotEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);

void projectChatTick(AppState& st);
void chatStoreTick(AppState& st);
bool projectChatEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop);
void compactUiTick(AppState& st);
bool compactUiEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop);
void steerStatusTick(AppState& st);
bool steerStatusEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop);
void toolNestTick(AppState& st);
bool toolNestEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop);
void chatInlineTick(AppState& st);
bool chatInlineEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop);
void composerSpellTick(AppState& st);
bool composerSpellEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop);
void composerRowTick(AppState& st);
bool composerRowEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop);
void copilotUiTick(AppState& st);
bool copilotUiEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);
void copilotShowcaseTick(AppState& st);
bool copilotShowcaseEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);

void agentLockTick(AppState& st);
bool agentLockEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop);
void assemblyRefreshTick(AppState& st);
bool assemblyRefreshEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);
void agentLiveTick(AppState& st);
bool agentLiveEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop);
void ompGuiTick(AppState& st);
bool ompGuiEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop);
void presentationTick(AppState& st);
bool presentationEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop);

void textContrastTick(AppState& st);
bool textContrastEndFrame(AppState& st, int w, int h, const char* screenshotPath, bool& done);
void selectionActionsTick(AppState& st);
bool selectionActionsEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);
void ribbonChoicesTick(AppState& st);
bool ribbonChoicesEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);
void controlsTick(AppState& st);
bool controlsEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);
void leftColumnTick(AppState& st);
bool leftColumnEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);
void nothingOpenTick(AppState& st);
bool nothingOpenEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);
void aiPageTick(AppState& st);
bool aiPageEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);
void designCalcTick(AppState& st);
bool designCalcEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);
void settingsRouteTick(AppState& st);
bool settingsRouteEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);
void modelSettingsTick(AppState& st);
bool modelSettingsEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done);

}  // namespace scenario_detail
