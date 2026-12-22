#pragma once

#include "scenarios_internal.h"

#include <functional>
#include <initializer_list>
#include <utility>

namespace ui { class PropertyManager; }

namespace scenario_detail {

// A pointer gesture owns its originally observed item until release and settle,
// even if activating it removes the item or changes the visible workspace.
struct UxPointerGesture {
    bool active = false, mismatched = false, initiallyEnabled = true;
    std::string owner, window;
    ImGuiID id = 0;
    ImVec2 point;
    size_t actionIndex = 0;
    int button = 0, presses = 0, releases = 0;
};

// Real worker mutations and rendered gestures; fixture construction never fabricates replies.
struct UxQualityShot {
    bool init = false, want = false, done = false, failed = false;
    bool sawAcceptPending = false, sawPreviewPending = false, sawPendingTogether = false;
    bool sketchForeign = false;
    int step = 0, settle = 0, textPhase = 0, filletCase = 0, partTab = -1;
    int revision = -1;
    double started = 0, stepStart = 0;
    SceneShotInput input;
    UxPointerGesture pointer;
    std::string dir, capture, feature, box, part, secondary;
    std::string seekForm, seekField, seekPrimitive;
    std::string regressionCase;
    nlohmann::json report, baseline, background, previewMass, unthreadedMass, fieldObservation;
};

enum class SheetFixture { SuppressedBend, LinkedBend, SeparateSphere };

bool uxCheck(const std::string& name, bool ok, nlohmann::json evidence = {});
const nlohmann::json* uxFeature(const AppState& st, const std::string& id);
double uxNumber(const nlohmann::json& value);
nlohmann::json uxMass(AppState& st);
bool uxSolid(const nlohmann::json& mass);
nlohmann::json uxStatus(const nlohmann::json& statuses, const std::string& id);

using UxItemResolver = std::function<const nlohmann::json*()>;
bool uxTryActivate(const std::string& owner, const char* seek, const char* window,
                   const UxItemResolver& resolve, bool ready = true, bool scrollMissing = true,
                   int button = 0, const char* actionName = "click");
bool uxClickItem(const char* seek, const char* window, const UxItemResolver& resolve,
                 bool ready = true);
bool uxClickOwned(const char* check, const char* target, const char* window,
                  const UxItemResolver& resolve);

bool uxClick(const char* label, const char* window = nullptr, bool ready = true);
bool uxClickPipingNetworkTab();
const nlohmann::json* uxModalModesItem();
int uxTooltipTextVertices();
bool uxTooltipContains(const std::string& text);
bool uxClickRail(const char* child, const char* railId);
bool uxFieldClick(const char* type, const char* key, const char* primitive);
bool uxEnsureGroup(const char* label);
bool uxTypedDimension(const char* type, const char* key, const char* text, bool numeric);
bool uxTypeDim(const char* type, const char* key, const char* text, bool enterTextMode);
bool uxTypeNumeric(const char* type, const char* key, const char* text);
bool uxClearText(const char* type, const char* key);
bool uxEnsurePmStatus(const char* check, const char* text);

void uxNext(int step, int settle = 3);
void uxRegressionDone(const char* name, int next);
bool uxNewBox(AppState& st, const char* name);
bool uxOpenExtrudeCancelFixture(AppState& st);
bool uxExtrudeCancelRestored(AppState& st, const char* name);
bool uxExtrudeFixture(AppState& st, bool surface);
bool uxSheetFixture(AppState& st, SheetFixture fixture);
bool uxContext(AppState& st, const char* name,
               std::initializer_list<std::pair<const char*, bool>> expected);
const nlohmann::json* uxRibbonItem(const char* cmd);
const nlohmann::json* uxRibbonDropItem(const char* cmd);
const nlohmann::json* uxRibbonPopupRow(const char* cmd, const char* primitive);
bool uxHoverUnavailable(const char* check);
bool uxCheckShortcutRendered(AppState& st, const char* name, int index, const char* command);
bool uxClickShortcut(int index, const char* context);

// Serve one step per frame. Intermediate gestures have their own step IDs,
// so only an unmatched case passes control to the next group.
struct UxQualityFrame {
    AppState& app;
    UxQualityShot& shot;

    void modeling();

private:
    ui::PropertyManager* pm() const;
    nlohmann::json current() const;
    void shoot(const std::string& name);
    bool clickOk();
    bool clickCancel();
    bool idle() const;
    double value(const char* key) const;

    void commands();
    void properties();
    void sketchAndStudies();
    void featureRecovery();
    void workspace();
    void manufacture();
};

}  // namespace scenario_detail
