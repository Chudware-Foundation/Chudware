#include "sim_scene.h"
#include "pipe_mesh.h"
#include "pipe_sketch.h"
#include "../../core/app_state.h"
#include "../sim_manager.h"

namespace ui::pipescene {
namespace {
struct State {
    PipingPanel* panel=nullptr;
    MeshCache mesh;
    SketchTool sketch;
};
State& state(PipingPanel& panel) {
    static State s;
    if(s.panel!=&panel) {
        s.panel=&panel;
        s.sketch.reset();
        // Keep vector capacities, but fence document switches even when revision numbers match.
        s.mesh.owner=nullptr;
    }
    s.mesh.update(panel);
    return s;
}
PipingPanel* openPanel(AppState& st) {
    if(st.activeWorkspace!=AppState::Workspace::Simulate || !st.simManager) return nullptr;
    auto& p=st.simManager->piping(); return p.isOpen()?&p:nullptr;
}
}
bool active(AppState& st) {
    auto* p=openPanel(st);
    return p && (p->network().is_object() || p->tool()!=PipingPanel::Tool::None || p->showsRunEnds());
}
bool colorRange(PipingPanel& panel,float& low,float& high) {
    const auto& mesh=state(panel).mesh; low=mesh.low; high=mesh.high; return low<=high;
}
void collect(AppState& st,simscene::Scene& out) {
    auto* panel=openPanel(st); if(!panel) return;
    panel->syncUnits(st);   // viewport HUD lengths follow the display unit even before the pane draws
    auto& s=state(*panel);
    s.sketch.tick(st,*panel);
    if(!panel->sizingOnly()) s.mesh.collect(out);
    if(panel->tool()!=PipingPanel::Tool::None) s.sketch.collect(out);
}
bool toolArmed(AppState& st) {
    // A CFD port may also be picked on a model face, so the viewport keeps its selection then.
    auto* p=openPanel(st);
    return p && (p->tool()!=PipingPanel::Tool::None ||
                 (p->endTool()!=PipingPanel::EndTool::None && !p->wantsFacePick()));
}
bool handleViewport(AppState& st,const simscene::ViewportCtx& vp,ImDrawList* dl) {
    auto* panel=openPanel(st); if(!panel) return false;
    panel->syncUnits(st);
    auto& s=state(*panel);
    if(panel->sizingOnly()) {
        if(dl) drawHint(vp,dl,"Sized from the values in the panel. The view shows your model, not the vessel or duct.");
        return false;
    }
    return s.sketch.handle(st,*panel,s.mesh,vp,dl);
}
bool onPlaneChip(AppState& st,simscene::Plane plane) {
    auto* panel=openPanel(st); if(!panel || panel->tool()==PipingPanel::Tool::None) return false;
    return state(*panel).sketch.onPlane(*panel,plane);
}
} // namespace ui::pipescene
