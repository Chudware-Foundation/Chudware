---
name: chudware-plm-graph
description: Work on the PLM Product map (the 2D view of the CAD graph) - its model, layout, page and change overlay.
---

# chudware-plm-graph

The Product map is one 2D view. `host/src/ui/plm/graph_model.*` folds the raw `cad_graph_get` answer onto files and computes the layered layout; it has no ImGui, GL or RPC in it, and `host/tests/test_graph_model.cpp` covers it. `graph_tab.cpp` fetches, draws and handles input; `graph_changes.*` owns the change diff and watch list. Put any rule about what is connected or where a card goes in the model, with a test, and keep the layout deterministic: the same project must always draw the same way. Do not bring back a second view mode.

Graph changes are explicitly user-triggered: `graph_changes.h` documents why the expensive diff must not be polled from rendering or automatic refresh. Capture the page with `CHUDWARE_SHOT=git CHUDWARE_PLM_PAGE=graph`, and one file's details with `CHUDWARE_PLM_GRAPH_SELECT=<name>`. Use isolated fixtures.

Verify: `scripts/testbox.py --suite parts`
