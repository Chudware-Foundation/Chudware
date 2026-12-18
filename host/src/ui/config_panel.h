// Configurations panel (SolidWorks "ConfigurationManager").
//
// A dockable window that lists the active PART/ASM document's named configurations and lets the
// user switch (activate), add, and delete them. Per-config param overrides + feature suppressions
// are shown READ-ONLY under the selected config (a later "design tables" wave adds grid editing).
//
// Backed by the engine config_* RPCs: config_list is read on the async lane into a cache, and
// DocMirror::callConfig (activate/add/delete) ingests the ops-response so the viewport + tree
// refresh on switch. A doc/revision change or any config op invalidates the cache; the next draw
// asks for config_list again and the list updates when the reply lands.
#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

struct AppState;

namespace ui {

class ConfigPanel {
public:
    // Draw the ConfigurationManager contents into the current window/child. Pulls config_list
    // lazily and caches it; gated to part/asm documents (shows a "no part" hint otherwise).
    void drawEmbedded(AppState& st);

private:
    // Ask for config_list for the active doc without blocking the frame: one call at a time, and
    // the reply fills the cache only if the doc is still at the revision it was asked for. A failed
    // read logs, leaves the old cache and is asked for again after a pause.
    void refresh(AppState& st);
    // Fill names_/active_/detail_/selected_ from a config_list result.
    void applyList(const nlohmann::json& res);
    // Drop the cache after a change made here: the next draw reads again at once, and the
    // reply to a read sent before the change is ignored.
    void invalidate() { cacheValid_ = false; retryAt_ = 0.0; ++fetchGen_; }
    void drawBody(AppState& st);

    // Wrapper around DocMirror::callConfig: ingests the ops-response (viewport mesh reload from
    // aicm_path) and invalidates the cache. Returns true on success; toasts + returns false on error.
    bool runConfigOp(AppState& st, const std::string& method, const nlohmann::json& params);

    // ---- cached config_list result ----
    bool        cacheValid_ = false;
    std::string cacheDocId_;        // doc id the cache reflects
    int         cacheRevision_ = -1;  // revision the cache reflects (re-pull when it advances)
    bool        fetchInFlight_ = false;  // a config_list call is out
    double      retryAt_ = 0.0;       // ImGui time before which a failed read is not repeated
    int         fetchGen_ = 0;        // bumped by invalidate()
    std::string lastError_;           // message of the last failed read ("" after a good one)
    std::vector<std::string>          names_;     // configuration names (list order)
    std::string                       active_;    // active configuration name
    nlohmann::json                    detail_;    // [{name, param_overrides, suppressions}]
    int         selected_ = -1;     // index into names_ of the row whose overrides are expanded

    // ---- "Add configuration" inline prompt ----
    bool        addPromptOpen_ = false;
    char        addNameBuf_[128] = {0};
    bool        addActivate_ = true;  // activate the new config right after creating it
    bool        focusAddField_ = false;
};

}  // namespace ui
