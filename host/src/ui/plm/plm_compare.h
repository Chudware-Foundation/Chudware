// PLM Compare page — what changed in one file between two of its versions.
//
// Pick a file, then any two of its versions; the newest two are picked to begin with. A design
// shows its picture with the difference colored in, both versions side by side, or the list of
// changes. A text document shows its added and removed lines.
//
// The file's own timeline comes from plm_history {item_id}; the answer from plm_compare, which
// rebuilds both versions and can take a while, so nothing here ever waits on the frame.
#pragma once

#include <string>

struct AppState;

namespace ui {

void plmDrawComparePage(AppState& st);

// Open the page on one file and two versions of it, which may be on any branch. The labels name
// the versions when they are not in the file's own timeline.
void plmOpenCompare(const std::string& itemId, const std::string& from, const std::string& to,
                    const std::string& fromLabel, const std::string& toLabel);

// True while a request of this page is in flight, so a screenshot can wait for it.
bool plmCompareBusy();

}  // namespace ui
