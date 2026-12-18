// Weldment Cut List panel (SolidWorks "Weldment Cut List").
//
// A dockable window that shows the active PART document's weldment cut list: the structural members
// produced by `weld_member` features, grouped by profile + dimensions + length into rows with a
// quantity and total length (Item / Profile / Description / Length / Qty / Total Length).
//
// Backed by the engine `weld_cut_list` RPC (read-only), called on the async lane. The result is
// cached and read again on a doc/revision change or the Refresh button. A part with no weldment
// members shows a "No weldment members" hint; drawing tabs / no document hide the table.
#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

struct AppState;

namespace ui {

class CutListPanel {
public:
    // Draw the "Cut List" window (no-op unless st.showCutListPanel). Call every frame from the main
    // loop. Reads weld_cut_list lazily and caches it; gated to part documents (a "no part" hint for
    // drawing tabs / no document; a "no weldment members" hint for parts without weld_member).
    void draw(AppState& st);

private:
    // Ask for weld_cut_list for the active doc without blocking the frame: one call at a time, and
    // the reply fills the cache only if the doc is still at the revision it was asked for. A failed
    // read logs, leaves the old cache and is asked for again after a pause.
    void refresh(AppState& st);
    // Fill rows_/totals/profiles_ from a weld_cut_list result.
    void applyList(const nlohmann::json& res);
    // Drop the cache after a change made here: the next draw reads again at once, and the
    // reply to a read sent before the change is ignored.
    void invalidate() { cacheValid_ = false; retryAt_ = 0.0; ++fetchGen_; }

    // ---- cached weld_cut_list result ----
    bool           cacheValid_ = false;
    std::string    cacheDocId_;          // doc id the cache reflects
    int            cacheRevision_ = -1;  // revision the cache reflects (re-pull when it advances)
    bool           fetchInFlight_ = false;  // a weld_cut_list call is out
    double         retryAt_ = 0.0;       // ImGui time before which a failed read is not repeated
    int            fetchGen_ = 0;        // bumped by invalidate()
    std::string    lastError_;           // message of the last failed read ("" after a good one)
    nlohmann::json rows_;                // [{item, profile, description, length_mm, quantity, total_length_mm}]
    int            totalMembers_ = 0;
    double         totalLengthMm_ = 0.0;
    std::vector<std::string> profiles_;  // distinct profile names present
};

}  // namespace ui
