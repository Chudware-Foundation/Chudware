// PLM History page, Graph view: every version on every branch as a graph, and what can be done
// with them: compare, branch, switch, merge, name, restore (contract plm.md Appendix K).
#pragma once

struct AppState;

namespace ui {

void plmDrawHistoryGraph(AppState& st);
void plmHistoryGraphOnProjectChanged();

}  // namespace ui
