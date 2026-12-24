#pragma once
#include "sim_scene.h"
#include "pipe_geom.h"

namespace ui { class PipingPanel; }
namespace ui::pipescene {
inline bool project(const simscene::ViewportCtx& vp, Point p, ImVec2& s) {
    const float xyz[]={p.x,p.y,p.z}; return simscene::worldToScreen(vp,xyz,s);
}
struct MeshCache {
    std::vector<RunGeometry> runs;
    std::vector<Bend> bends;
    std::vector<FittingGeometry> fittings;
    Soup mesh;
    std::vector<float> rgb, centerline, pressureFraction;
    std::uint64_t revision=1, lineRevision=1, networkRevision=0;
    const PipingPanel* owner=nullptr;
    const void* solveLinks=nullptr;
    const void* solveNodes=nullptr;
    int colorBy=-1;
    std::string selectedRun, selectedFitting, hoverRun, hoverFitting;
    std::string lastHoverRun, lastHoverFitting;
    float paletteKey[9]{};
    bool colorBlind=false;
    void update(PipingPanel& panel);
    void collect(simscene::Scene& out) const;
private:
    void seat(FittingGeometry& fitting) const;
};
struct Hit {
    int run=-1, fitting=-1;
    Point point;
    float distance=0;
};
Hit hitRun(const MeshCache& mesh, const simscene::ViewportCtx& vp, ImVec2 mouse,
           float threshold, bool vertices=false, bool rounded=false);
Hit hitFitting(const MeshCache& mesh, const simscene::ViewportCtx& vp, ImVec2 mouse,
               float threshold);
} // namespace ui::pipescene
