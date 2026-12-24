#include "pipe_mesh.h"
#include "../piping_panel.h"
#include "../../ui_theme.h"
#include "../../result_ramp.h"
#include <algorithm>
#include <limits>
#include <unordered_map>

namespace ui::pipescene {
namespace {
using json=nlohmann::json;
const json& array(const json& j,const char* key) {
    static const json empty=json::array();
    auto it=j.find(key); return it!=j.end() && it->is_array() ? *it : empty;
}
float number(const json& j,const char* key,float fallback=0) {
    auto it=j.find(key); return it!=j.end() && it->is_number() ? it->get<float>() : fallback;
}
std::string text(const json& j,const char* key,const char* fallback="") {
    auto it=j.find(key); return it!=j.end() && it->is_string() ? it->get<std::string>() : fallback;
}
void put(std::vector<float>& v,Point p) { v.insert(v.end(),{p.x,p.y,p.z}); }
bool point(const json& j,Point& p) {
    if (!j.is_array() || j.size()!=3) return false;
    for (const auto& x:j) if (!x.is_number()) return false;
    p={j[0].get<float>(),j[1].get<float>(),j[2].get<float>()};
    return std::isfinite(p.x)&&std::isfinite(p.y)&&std::isfinite(p.z);
}
bool isBend(const FittingGeometry& f,const Bend& b) { return f.type=="elbow" && !f.bendCovered && length(f.origin-b.at)<=1.0f; }
}

// Put a fitting on the pipe as drawn: a reducer faces its small end, an elbow inside a run is
// picked on its arc, and an inline fitting beside a corner follows the bend instead of floating
// at the sharp corner.
void MeshCache::seat(FittingGeometry& f) const {
    const RunGeometry* run=nullptr;
    for(const auto& r:runs) if(r.id==f.runId) { run=&r; break; }
    if(!run || f.type=="tee") return;
    if(f.type=="elbow") {
        for(std::size_t k=1;f.bendCovered && k+1<run->path.size();++k)
            if(length(run->path[k]-f.origin)<1e-3f) {
                f.origin=bendMiddle(run->path[k],unit(run->path[k]-run->path[k-1]),
                                    unit(run->path[k+1]-run->path[k]),cornerTrim(*run,k));
                break;
            }
        return;
    }
    if(f.type=="reducer") {
        // `od` is the owner's size, so the cone runs from the owner's end towards the other pipe.
        if(length(run->path.front()-f.origin)<=1.0f) f.axis=unit(run->path[0]-run->path[1]);
        return;
    }
    float best=std::numeric_limits<float>::max(); Point at=f.origin,axis=f.axis;
    const auto nearest=[&](const std::vector<Point>& pts) {
        for(std::size_t k=1;k<pts.size();++k) {
            Point q; const float d=segmentDistance(f.origin,pts[k-1],pts[k],q);
            if(d<best) { best=d; at=q; axis=unit(pts[k]-pts[k-1]); }
        }
    };
    nearest(run->rounded);
    for(const auto& b:bends) if(&runs[b.run[0]]==run || &runs[b.run[1]]==run) nearest(b.arc);
    if(best>run->bendRadius) return;   // not on this pipe at all: leave it where the document says
    f.origin=at; f.axis=axis;
    f.branch=std::fabs(axis.z)<0.9f ? Point{0,0,1} : Point{0,1,0};
}

void MeshCache::update(PipingPanel& panel) {
    bool geometryChanged=owner!=&panel || networkRevision!=panel.networkRevision();
    if(geometryChanged) {
        owner=&panel; networkRevision=panel.networkRevision(); runs.clear(); fittings.clear(); bends.clear(); mesh.clear(); centerline.clear();
        hoverRun.clear(); hoverFitting.clear();
        for(const auto& r:array(panel.network(),"runs")) {
            if(r.value("suppressed",false)) continue;
            RunGeometry g; g.id=text(r,"id"); g.od=outerDiameter(number(r,"nps",2));
            g.bendRadius=number(r,"bend_radius",g.od*(text(r,"bend_radius")=="SR"?1:1.5f));
            for(const auto& p:array(r,"path")) { Point v; if(point(p,v) && (g.path.empty() || length(v-g.path.back())>1e-5f)) g.path.push_back(v); }
            if(g.path.size()<2) continue;
            runs.push_back(std::move(g));
        }
        for(const auto& f:array(panel.network(),"fittings")) {
            if(f.value("suppressed",false)) continue;
            FittingGeometry g; g.id=text(f,"id"); g.type=text(f,"type"); g.runId=text(f,"run_id");
            auto o=f.find("origin"); if(o==f.end() || !point(*o,g.origin)) continue;
            g.od=outerDiameter(number(f,"nps",2)); g.od2=outerDiameter(number(f,"nps2",number(f,"nps",2)));
            g.params=f.value("params",json::object());
            if(g.type=="tee" && g.params.contains("branch_nps"))
                g.od2=outerDiameter(number(g.params,"branch_nps",number(f,"nps",2)));
            const RunGeometry* attached=nullptr; float best=std::numeric_limits<float>::max();
            for(const auto& r:runs) {
                if(!g.runId.empty() && r.id!=g.runId) continue;
                for(std::size_t k=1;k<r.path.size();++k) {
                    Point q; const float dist=segmentDistance(g.origin,r.path[k-1],r.path[k],q);
                    if(dist<best) { best=dist; g.axis=unit(r.path[k]-r.path[k-1]); attached=&r; }
                }
            }
            if(!attached && !g.runId.empty()) continue; // suppressed/deleted parent
            if(attached) { g.runId=attached->id; g.od=attached->od; }
            g.branch=std::fabs(g.axis.z)<0.9f ? Point{0,0,1} : Point{0,1,0};
            if(attached) for(std::size_t k=1;k+1<attached->path.size();++k)
                if(g.type=="elbow" && length(attached->path[k]-g.origin)<1e-3f) g.bendCovered=true;
            if(g.type=="tee" && !seatTee(g,runs)) {
                const std::string branch=text(g.params,"branch_run");
                for(const auto& r:runs) if(r.id==branch && r.path.size()>1) {
                    g.branch=length(r.path.front()-g.origin)<length(r.path.back()-g.origin) ? unit(r.path[1]-r.path.front()) : unit(r.path[r.path.size()-2]-r.path.back());
                    g.od2=r.od;
                }
            }
            fittings.push_back(std::move(g));
        }
        // Joints first: they decide where every pipe stops.
        bends=joinRuns(runs,fittings);
        const auto trace=[&](const std::vector<Point>& pts) {
            for(std::size_t k=1;k<pts.size();++k) { put(centerline,pts[k-1]); put(centerline,pts[k]); }
        };
        for(std::size_t i=0;i<runs.size();++i) {
            auto& r=runs[i];
            r.first=mesh.xyz.size(); appendRun(mesh,r,r.od); trace(r.rounded);
            for(const auto& b:bends) {
                if(b.run[0]!=int(i)) continue;
                trace(b.arc);
                // A corner with no elbow fitting still turns the flow: it is part of the pipe.
                if(std::none_of(fittings.begin(),fittings.end(),[&](const FittingGeometry& f) { return isBend(f,b); }))
                    appendBend(mesh,b,runs);
            }
            r.end=mesh.xyz.size();
        }
        for(auto& f:fittings) {
            f.first=mesh.xyz.size();
            const auto bend=std::find_if(bends.begin(),bends.end(),[&](const Bend& b) { return isBend(f,b); });
            if(bend!=bends.end()) {
                appendBend(mesh,*bend,runs);
                f.origin=bend->arc[bend->arc.size()/2];   // picked on the pipe, not at the bare corner
            } else {
                seat(f);
                appendFitting(mesh,f);
            }
            f.end=mesh.xyz.size();
        }
        rgb.resize(mesh.xyz.size()); pressureFraction.resize(mesh.xyz.size()/3);
        auto fractions=[&](std::size_t first,std::size_t end,const RunGeometry& run) {
            for(std::size_t i=first;i<end;i+=3) {
                const Point p{mesh.xyz[i],mesh.xyz[i+1],mesh.xyz[i+2]};
                float dist=std::numeric_limits<float>::max(),travel=0,bestTravel=0;
                for(std::size_t k=1;k<run.rounded.size();++k) {
                    Point q; const float d=segmentDistance(p,run.rounded[k-1],run.rounded[k],q);
                    if(d<dist) { dist=d; bestTravel=travel+length(q-run.rounded[k-1]); }
                    travel+=length(run.rounded[k]-run.rounded[k-1]);
                }
                pressureFraction[i/3]=travel>0?bestTravel/travel:0;
            }
        };
        for(const auto& r:runs) fractions(r.first,r.end,r);
        for(const auto& f:fittings)
            for(const auto& r:runs) if(r.id==f.runId) { fractions(f.first,f.end,r); break; }
        ++revision; ++lineRevision;
    }
    const auto& links=array(panel.solveResult(),"links"); const auto& nodes=array(panel.solveResult(),"nodes");
    const void* linkIdentity=links.get_ptr<const json::array_t*>();
    const void* nodeIdentity=nodes.get_ptr<const json::array_t*>();
    const bool solveChanged=geometryChanged || solveLinks!=linkIdentity || solveNodes!=nodeIdentity;
    if(solveChanged) {
        solveLinks=linkIdentity; solveNodes=nodeIdentity;
        std::unordered_map<std::string,float> pressure;
        for(const auto& n:nodes) pressure.emplace(text(n,"id"),number(n,"pressure_kpa"));
        for(auto& r:runs) {
            r.solved=false;
            for(const auto& l:links) if(text(l,"id")==r.id) {
                r.velocity=std::fabs(number(l,"velocity_ms"));
                auto a=pressure.find(text(l,"from")),b=pressure.find(text(l,"to"));
                r.pressure0=a!=pressure.end()?a->second:0; r.pressure1=b!=pressure.end()?b->second:0;
                r.solved=true; break;
            }
        }
    }
    const auto& pal=ui::palette;
    const float* roles[]={pal.partDefault,pal.selectionHighlight,pal.hoverHighlight};
    bool paletteChanged=false;
    for(int r=0;r<3;++r) for(int c=0;c<3;++c) if(paletteKey[r*3+c]!=roles[r][c]) { paletteKey[r*3+c]=roles[r][c]; paletteChanged=true; }
    if(colorBlind!=result_ramp::colorBlind) { colorBlind=result_ramp::colorBlind; paletteChanged=true; }
    const std::string sr=panel.selectedRunId(); const auto& sf=panel.selectedFittingId();
    // Hover changes are tracked against the last colours, without re-tessellating the network.
    bool colorsChanged=geometryChanged || solveChanged || paletteChanged || colorBy!=panel.colorBy() || selectedRun!=sr || selectedFitting!=sf || lastHoverRun!=hoverRun || lastHoverFitting!=hoverFitting;
    if(!colorsChanged) return;
    colorBy=panel.colorBy(); selectedRun=sr; selectedFitting=sf; lastHoverRun=hoverRun; lastHoverFitting=hoverFitting;
    float low=std::numeric_limits<float>::max(),high=-low;
    for(const auto& r:runs) if(r.solved) {
        if(colorBy==1) { low=std::min({low,r.pressure0,r.pressure1}); high=std::max({high,r.pressure0,r.pressure1}); }
        else { low=std::min(low,r.velocity); high=std::max(high,r.velocity); }
    }
    // The highlight orange is also a colour of the result ramp, so a coloured network keeps its
    // values and shows only the hover.
    const float* selection=colorBy>0 && low<=high ? nullptr : pal.selectionHighlight;
    auto colour=[&](std::size_t first,std::size_t end,const RunGeometry* run,const float* highlight) {
        float c[3];
        for(std::size_t i=first;i<end;i+=3) {
            std::copy_n(highlight?highlight:pal.partDefault,3,c);
            if(!highlight && colorBy>0 && run && run->solved) {
                float value=run->velocity;
                if(colorBy==1)
                    value=run->pressure0+(run->pressure1-run->pressure0)*pressureFraction[i/3];
                result_ramp::sample(high>low ? (value-low)/(high-low) : 0.5f,c);
            }
            std::copy_n(c,3,rgb.begin()+i);
        }
    };
    for(const auto& r:runs) colour(r.first,r.end,&r,r.id==hoverRun ? pal.hoverHighlight : r.id==selectedRun ? selection : nullptr);
    for(const auto& f:fittings) {
        const RunGeometry* r=nullptr; for(const auto& g:runs) if(g.id==f.runId) {r=&g; break;}
        colour(f.first,f.end,r,f.id==hoverFitting?pal.hoverHighlight:f.id==selectedFitting?selection:nullptr);
        if(f.bendCovered && r && (f.id==hoverFitting || (selection && f.id==selectedFitting))) {
            const float* c=f.id==hoverFitting?pal.hoverHighlight:selection;
            for(std::size_t i=r->first;i<r->end;i+=3) {
                const Point p{mesh.xyz[i],mesh.xyz[i+1],mesh.xyz[i+2]};
                if(length(p-f.origin)<r->bendRadius*0.8f+r->od*0.5f) std::copy_n(c,3,rgb.begin()+i);
            }
        }
    }
    ++revision;
}
void MeshCache::collect(simscene::Scene& out) const {
    if(!mesh.xyz.empty()) {
        simscene::LitBatch b; b.key=0x1000; b.xyz=&mesh.xyz; b.nrm=&mesh.nrm; b.rgb=&rgb; b.revision=revision;
        std::copy_n(ui::palette.partDefault,4,b.rgba); b.rgba[3]=1; out.lit.push_back(b);
    }
    if(!centerline.empty()) {
        simscene::LineBatch b; b.key=0x1001; b.xyz=&centerline; b.width=1; b.revision=lineRevision;
        std::copy_n(ui::palette.sketchDimLine,4,b.rgba); b.rgba[3]*=0.35f; out.lines.push_back(b);
    }
}
Hit hitRun(const MeshCache& mesh,const simscene::ViewportCtx& vp,ImVec2 mouse,float threshold,bool vertices,bool rounded) {
    Hit hit; hit.distance=threshold;
    float ro[3],rd[3]; simscene::screenRay(vp,mouse,ro,rd);
    const Point origin{ro[0],ro[1],ro[2]},ray{rd[0],rd[1],rd[2]};
    for(int r=0;r<int(mesh.runs.size());++r) {
        const auto& path=rounded?mesh.runs[r].rounded:mesh.runs[r].path;
        for(std::size_t k=0;k<path.size();++k) {
            ImVec2 a; if(!project(vp,path[k],a)) continue;
            if(vertices) {
                const float d=std::hypot(mouse.x-a.x,mouse.y-a.y);
                if(d<hit.distance) { hit.run=r; hit.point=path[k]; hit.distance=d; }
            } else if(k+1<path.size()) {
                ImVec2 b; if(!project(vp,path[k+1],b)) continue;
                const float dx=b.x-a.x,dy=b.y-a.y,den=dx*dx+dy*dy;
                const float t=den>1e-7f?std::clamp(((mouse.x-a.x)*dx+(mouse.y-a.y)*dy)/den,0.0f,1.0f):0;
                const float d=std::hypot(mouse.x-(a.x+dx*t),mouse.y-(a.y+dy*t));
                if(d<hit.distance) {
                    // Closest ray/segment point, rather than linear screen interpolation (which
                    // is wrong in perspective). The screen metric is only the picking tolerance.
                    const Point delta=path[k+1]-path[k],w=path[k]-origin;
                    const float aa=dot(delta,delta),bb=dot(delta,ray),dd=dot(delta,w),ee=dot(ray,w),det=aa-bb*bb;
                    const float along=det>1e-8f?std::clamp((bb*ee-dd)/det,0.0f,1.0f):t;
                    hit.run=r; hit.point=path[k]+delta*along; hit.distance=d;
                }
            }
        }
    }
    return hit;
}
Hit hitFitting(const MeshCache& mesh,const simscene::ViewportCtx& vp,ImVec2 mouse,float threshold) {
    Hit hit; hit.distance=threshold;
    for(int f=0;f<int(mesh.fittings.size());++f) {
        ImVec2 s; if(!project(vp,mesh.fittings[f].origin,s)) continue;
        const float d=std::hypot(mouse.x-s.x,mouse.y-s.y);
        if(d<hit.distance) { hit.fitting=f; hit.point=mesh.fittings[f].origin; hit.distance=d; }
    }
    return hit;
}
} // namespace ui::pipescene
