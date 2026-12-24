#include "pipe_geom.h"
#include <algorithm>
#include <array>
#include <iterator>
#include <limits>

namespace ui::pipescene {
namespace {
constexpr float pi=3.14159265358979323846f;
constexpr int kSides=24;
constexpr float kJoinTol=1.0f;        // mm: the solver's node snap (kSnapTolMm, core/piping/solve.cpp)
constexpr float kTeeHalf=0.85f;       // tee centre to end, in ODs
constexpr float kReducerHalf=0.65f;   // reducer half length, in large-end ODs
constexpr float kBody=0.54f;          // forged body radius: slightly proud of the pipe
constexpr float kLegShare=0.98f;      // of a leg its two ends may use up
constexpr float kAtmosphere=101.325f; // kPa, P_ATM in core/piping/solve.cpp
using json=nlohmann::json;
float number(const json& j,const char* key,float fallback=0) {
    auto it=j.find(key); return it!=j.end() && it->is_number() ? it->get<float>() : fallback;
}
std::string text(const json& j,const char* key,const char* fallback="") {
    auto it=j.find(key); return it!=j.end() && it->is_string() ? it->get<std::string>() : fallback;
}
void put(std::vector<float>& v,Point p) { v.insert(v.end(),{p.x,p.y,p.z}); }
void triangle(Soup& m,Point a,Point b,Point c,Point na,Point nb,Point nc) {
    put(m.xyz,a); put(m.xyz,b); put(m.xyz,c);
    put(m.nrm,na); put(m.nrm,nb); put(m.nrm,nc);
}
Point perpendicular(Point axis) {
    return unit(cross(axis,std::fabs(axis.z)<0.9f ? Point{0,0,1} : Point{0,1,0}));
}
void frustum(Soup& m,Point a,Point b,float ra,float rb,bool caps=true) {
    if (length(b-a)<1e-5f) return;
    const Point axis=unit(b-a),u=perpendicular(axis),v=cross(axis,u);
    const float slope=(ra-rb)/length(b-a);
    for (int i=0;i<kSides;++i) {
        const float t=2*pi*i/kSides,s=2*pi*(i+1)/kSides;
        const Point r=u*std::cos(t)+v*std::sin(t),q=u*std::cos(s)+v*std::sin(s);
        const Point na=unit(r+axis*slope),nb=unit(q+axis*slope);
        triangle(m,a+r*ra,a+q*ra,b+q*rb,na,nb,nb);
        triangle(m,a+r*ra,b+q*rb,b+r*rb,na,nb,na);
        if (caps) {
            triangle(m,a,a+q*ra,a+r*ra,axis*(-1),axis*(-1),axis*(-1));
            triangle(m,b,b+r*rb,b+q*rb,axis,axis,axis);
        }
    }
}
void cylinder(Soup& m,Point o,Point axis,float halfLength,float radius) {
    frustum(m,o-axis*halfLength,o+axis*halfLength,radius,radius);
}
void ring(Soup& m,Point o,Point axis,float major,float minor) {
    const Point u=perpendicular(axis),v=cross(axis,u);
    for (int i=0;i<kSides;++i) for (int j=0;j<kSides;++j) {
        Point p[4],n[4];
        const int is[4]={i,i+1,i+1,i},js[4]={j,j,j+1,j+1};
        for(int k=0;k<4;++k) {
            const float a=2*pi*is[k]/kSides,b=2*pi*js[k]/kSides;
            const Point radial=u*std::cos(a)+v*std::sin(a);
            n[k]=radial*std::cos(b)+axis*std::sin(b);
            p[k]=o+radial*major+n[k]*minor;
        }
        triangle(m,p[0],p[1],p[2],n[0],n[1],n[2]);
        triangle(m,p[0],p[2],p[3],n[0],n[2],n[3]);
    }
}
void plate(Soup& m,Point o,Point axis,float outer,float inner,float half) {
    const Point u=perpendicular(axis),v=cross(axis,u);
    for(int i=0;i<kSides;++i) {
        const Point r=u*std::cos(2*pi*i/kSides)+v*std::sin(2*pi*i/kSides);
        const Point q=u*std::cos(2*pi*(i+1)/kSides)+v*std::sin(2*pi*(i+1)/kSides);
        for(int sign:{-1,1}) {
            Point c=o+axis*(half*sign),n=axis*float(sign);
            Point p[4]={c+r*inner,c+r*outer,c+q*outer,c+q*inner};
            if(sign>0) { triangle(m,p[0],p[1],p[2],n,n,n); triangle(m,p[0],p[2],p[3],n,n,n); }
            else { triangle(m,p[0],p[2],p[1],n,n,n); triangle(m,p[0],p[3],p[2],n,n,n); }
        }
        triangle(m,o-axis*half+r*outer,o-axis*half+q*outer,o+axis*half+q*outer,r,q,q);
        triangle(m,o-axis*half+r*outer,o+axis*half+q*outer,o+axis*half+r*outer,r,q,r);
    }
}
void roundedBlock(Soup& m,Point o,Point axis,Point up,float d) {
    // Rounded-square cross-section, swept along the pipe: the extra radial harmonics flatten
    // the kSides without adding an unlit box or a second topology representation.
    const Point u=unit(up-axis*dot(up,axis)),v=cross(axis,u);
    for(int i=0;i<kSides;++i) {
        const float a=2*pi*i/kSides,b=2*pi*(i+1)/kSides;
        auto radial=[&](float t) { return (u*std::cos(t)+v*std::sin(t))*(d*(0.74f-0.08f*std::cos(4*t))); };
        const Point r=radial(a),q=radial(b),na=unit(r),nb=unit(q);
        const Point x=o-axis*(d*0.6f),y=o+axis*(d*0.6f);
        triangle(m,x+r,x+q,y+q,na,nb,nb); triangle(m,x+r,y+q,y+r,na,nb,na);
        triangle(m,x,x+q,x+r,axis*(-1),axis*(-1),axis*(-1));
        triangle(m,y,y+r,y+q,axis,axis,axis);
    }
}
// Closed tube along pts. End rings are square to the end tangents, so a pipe cut at a bend and the
// bend itself meet on one plane; the basis is parallel-transported, so straights and bends share
// one untwisted seam.
void tube(Soup& mesh,const std::vector<Point>& pts,float r0,float r1,int sides,
          const Point* startDir=nullptr,const Point* endDir=nullptr) {
    if(pts.size()<2) return;
    std::vector<Point> previous(sides),previousNormals(sides),current(sides),normals(sides);
    Point u=perpendicular(unit(pts[1]-pts[0]));
    for(std::size_t k=0;k<pts.size();++k) {
        const bool first=k==0,last=k+1==pts.size();
        const Point tangent=first ? (startDir?*startDir:unit(pts[1]-pts[0])) :
                            last ? (endDir?*endDir:unit(pts[k]-pts[k-1])) :
                            unit(unit(pts[k]-pts[k-1])+unit(pts[k+1]-pts[k]));
        u=unit(u-tangent*dot(u,tangent)); const Point v=cross(tangent,u);
        const float radius=r0+(r1-r0)*float(k)/float(pts.size()-1);
        for(int j=0;j<sides;++j) {
            normals[j]=u*std::cos(2*pi*j/sides)+v*std::sin(2*pi*j/sides);
            current[j]=pts[k]+normals[j]*radius;
        }
        for(int j=0;j<sides;++j) {
            const int q=(j+1)%sides;
            if(!first) {
                triangle(mesh,previous[j],previous[q],current[q],previousNormals[j],previousNormals[q],normals[q]);
                triangle(mesh,previous[j],current[q],current[j],previousNormals[j],normals[q],normals[j]);
            }
            if(first) triangle(mesh,pts[k],current[q],current[j],tangent*(-1),tangent*(-1),tangent*(-1));
            if(last) triangle(mesh,pts[k],current[j],current[q],tangent,tangent,tangent);
        }
        std::swap(previous,current); std::swap(previousNormals,normals);
    }
}
float turnAngle(Point in,Point out) { return std::acos(std::clamp(dot(in,out),-1.0f,1.0f)); }
bool turns(float angle) { return angle>1e-4f && angle<pi-1e-3f; }
float idealTrim(Point in,Point out,float radius) {
    const float angle=turnAngle(in,out);
    return turns(angle) ? radius*std::tan(angle*0.5f) : 0;
}
// The arc tangent to `in` and `out`, `trim` either side of the corner `at`.
std::vector<Point> arcPoints(Point at,Point in,Point out,float trim) {
    const float angle=turnAngle(in,out);
    if(!turns(angle) || !(trim>0)) return {at};
    const float radius=trim/std::tan(angle*0.5f);
    const Point normal=unit(cross(in,out)),side=unit(cross(normal,in));
    const Point start=at-in*trim,center=start+side*radius,r0=start-center;
    const int steps=std::max(2,int(std::ceil(angle/(pi/24))));
    std::vector<Point> pts;
    for(int s=0;s<=steps;++s) {
        const float theta=angle*s/steps;
        pts.push_back(center+r0*std::cos(theta)+cross(normal,r0)*std::sin(theta));
    }
    return pts;
}
Point endPoint(const RunGeometry& r,int end) { return end==0?r.path.front():r.path.back(); }
// Unit direction from an end back into its own pipe.
Point intoRun(const RunGeometry& r,int end) {
    return end==0 ? unit(r.path[1]-r.path[0]) : unit(r.path[r.path.size()-2]-r.path.back());
}
float vertexDemand(const RunGeometry& r,std::size_t i) {
    return idealTrim(unit(r.path[i]-r.path[i-1]),unit(r.path[i+1]-r.path[i]),r.bendRadius);
}
// `want` cut down so that both ends of a leg fit on it.
float share(float want,float other,float leg) {
    return want+other>leg*kLegShare ? leg*kLegShare*want/(want+other) : want;
}
}

float segmentDistance(Point p,Point a,Point b,Point& nearest) {
    const Point d=b-a; const float dd=dot(d,d);
    nearest=a+d*(dd>1e-10f ? std::clamp(dot(p-a,d)/dd,0.0f,1.0f) : 0);
    return length(p-nearest);
}
float outerDiameter(double nps) {
    // ASME B36.10M OD (mm); schedule changes the bore, never this outside diameter.
    static constexpr double sizes[]={0.125,0.25,0.375,0.5,0.75,1,1.25,1.5,2,2.5,3,3.5,4,5,6,8,10,12,14,16,18,20,22,24,26,28,30,32,34,36,38,40,42,44,46,48};
    static constexpr float od[]={10.3f,13.7f,17.1f,21.3f,26.7f,33.4f,42.2f,48.3f,60.3f,73.0f,88.9f,101.6f,114.3f,141.3f,168.3f,219.1f,273.0f,323.9f,355.6f,406.4f,457.2f,508.0f,558.8f,609.6f,660.4f,711.2f,762.0f,812.8f,863.6f,914.4f,965.2f,1016.0f,1066.8f,1117.6f,1168.4f,1219.2f};
    std::size_t best=0;
    for(std::size_t i=1;i<std::size(sizes);++i) if(std::fabs(sizes[i]-nps)<std::fabs(sizes[best]-nps)) best=i;
    return od[best];
}
float cornerTrim(const RunGeometry& r,std::size_t i) {
    if(i==0 || i+1>=r.path.size()) return 0;
    const float want=vertexDemand(r,i);
    if(!(want>0)) return 0;
    const std::size_t last=r.path.size()-1;
    const float left=length(r.path[i]-r.path[i-1]),right=length(r.path[i+1]-r.path[i]);
    // Beside a joint the cut is already settled: use what is left of the leg.
    return std::min(i==1 ? std::min(want,(left-r.trim[0])*kLegShare) : share(want,vertexDemand(r,i-1),left),
                    i+1==last ? std::min(want,(right-r.trim[1])*kLegShare) : share(want,vertexDemand(r,i+1),right));
}
Point bendMiddle(Point at,Point in,Point out,float trim) {
    const auto arc=arcPoints(at,in,out,trim); return arc[arc.size()/2];
}
std::vector<Bend> joinRuns(std::vector<RunGeometry>& runs,const std::vector<FittingGeometry>& fittings) {
    struct End { int run,end; };
    struct Node { Point at; std::vector<End> ends; };
    std::vector<Node> nodes;
    for(int r=0;r<int(runs.size());++r) for(int e=0;e<2;++e) {
        runs[r].trim[e]=0;
        const Point p=endPoint(runs[r],e);
        auto node=std::find_if(nodes.begin(),nodes.end(),[&](const Node& n) { return length(n.at-p)<=kJoinTol; });
        if(node==nodes.end()) { nodes.push_back({p,{}}); node=nodes.end()-1; }
        node->ends.push_back({r,e});
    }
    const auto fittingAt=[&](Point p,const char* type) -> const FittingGeometry* {
        for(const auto& f:fittings) if(f.type==type && length(f.origin-p)<=kJoinTol) return &f;
        return nullptr;
    };
    // What each joint wants from its pipes, then what the legs can give.
    std::vector<std::array<float,2>> want(runs.size(),{0,0});
    std::vector<Bend> bends;
    for(const auto& n:nodes) {
        if(n.ends.size()==2 && n.ends[0].run!=n.ends[1].run) {
            const auto a=n.ends[0],b=n.ends[1];
            const Point in=intoRun(runs[a.run],a.end)*(-1),out=intoRun(runs[b.run],b.end);
            if(turns(turnAngle(in,out))) {
                const auto* elbow=fittingAt(n.at,"elbow");
                const int owner=elbow && elbow->runId==runs[b.run].id ? b.run : a.run;
                want[a.run][a.end]=want[b.run][b.end]=idealTrim(in,out,runs[owner].bendRadius);
                Bend bend; bend.run[0]=a.run; bend.run[1]=b.run; bend.end[0]=a.end; bend.end[1]=b.end; bend.at=n.at;
                bends.push_back(std::move(bend));
            } else if(fittingAt(n.at,"reducer")) {
                want[a.run][a.end]=want[b.run][b.end]=std::max(runs[a.run].od,runs[b.run].od)*kReducerHalf;
            }
        } else if(n.ends.size()==3 && fittingAt(n.at,"tee")) {
            float od=0; for(const auto& e:n.ends) od=std::max(od,runs[e.run].od);
            for(const auto& e:n.ends) want[e.run][e.end]=od*kTeeHalf;
        }
    }
    for(std::size_t r=0;r<runs.size();++r) {
        auto& run=runs[r]; const std::size_t last=run.path.size()-1;
        for(int e=0;e<2;++e) {
            const float leg=e==0 ? length(run.path[1]-run.path[0]) : length(run.path[last]-run.path[last-1]);
            const float other=last==1 ? want[r][1-e] : vertexDemand(run,e==0?1:last-1);
            run.trim[e]=want[r][e]>0 ? share(want[r][e],other,leg) : 0;
        }
    }
    for(auto& b:bends) {
        auto &r0=runs[b.run[0]],&r1=runs[b.run[1]];
        const float trim=std::min(r0.trim[b.end[0]],r1.trim[b.end[1]]);
        r0.trim[b.end[0]]=r1.trim[b.end[1]]=trim;
        b.arc=arcPoints(b.at,intoRun(r0,b.end[0])*(-1),intoRun(r1,b.end[1]),trim);
    }
    return bends;
}
bool seatTee(FittingGeometry& tee,const std::vector<RunGeometry>& runs) {
    struct Arm { Point direction; float od; };
    std::vector<Arm> arms;
    for(const auto& r:runs) for(int e=0;e<2;++e)
        if(length(endPoint(r,e)-tee.origin)<=kJoinTol) arms.push_back({intoRun(r,e),r.od});
    if(arms.size()!=3) return false;
    // The through pipes are the two that face each other most nearly.
    std::size_t branch=0; float best=2;
    for(std::size_t i=0;i<3;++i) {
        const float facing=dot(arms[(i+1)%3].direction,arms[(i+2)%3].direction);
        if(facing<best) { best=facing; branch=i; }
    }
    const Arm &a=arms[(branch+1)%3],&b=arms[(branch+2)%3];
    tee.axis=a.direction; tee.through=b.direction; tee.branch=arms[branch].direction;
    tee.od=std::max(a.od,b.od); tee.od2=arms[branch].od;
    return true;
}
Point clearOfBends(const RunGeometry& r,Point p,float margin) {
    std::size_t segment=1; float best=std::numeric_limits<float>::max(); Point q;
    for(std::size_t i=1;i<r.path.size();++i) {
        const float d=segmentDistance(p,r.path[i-1],r.path[i],q);
        if(d<best) { best=d; segment=i; }
    }
    const Point a=r.path[segment-1],direction=unit(r.path[segment]-a);
    const float leg=length(r.path[segment]-a);
    const auto taken=[&](std::size_t i) {
        const float t=i==0 ? r.trim[0] : i+1==r.path.size() ? r.trim[1] : cornerTrim(r,i);
        return t>0 ? t+margin : 0;
    };
    const float low=taken(segment-1),high=leg-taken(segment),at=dot(p-a,direction);
    if(at>=low && at<=high) return p;
    return a+direction*(low<high ? std::clamp(at,low,high) : (low+high)*0.5f);
}
void appendRun(Soup& mesh,RunGeometry& r,float diameter,int sides,int pieces) {
    const auto& path=r.path;
    if(path.size()<2) return;
    const Point startDir=unit(path[1]-path[0]),endDir=unit(path.back()-path[path.size()-2]);
    auto& pts=r.rounded;
    pts.clear(); pts.push_back(path.front()+startDir*r.trim[0]);
    for(std::size_t i=1;i+1<path.size();++i) {
        const auto arc=arcPoints(path[i],unit(path[i]-path[i-1]),unit(path[i+1]-path[i]),cornerTrim(r,i));
        for(const Point p:arc) if(length(p-pts.back())>1e-4f) pts.push_back(p);
    }
    const Point tail=path.back()-endDir*r.trim[1];
    if(length(tail-pts.back())>1e-4f) pts.push_back(tail);
    float whole=0;
    for(std::size_t i=1;i<pts.size();++i) whole+=length(pts[i]-pts[i-1]);
    std::vector<Point> rings{pts.front()};
    for(std::size_t i=1;i<pts.size();++i) {
        const int steps=1+int((pieces-1)*length(pts[i]-pts[i-1])/whole);
        for(int s=1;s<steps;++s) rings.push_back(pts[i-1]+(pts[i]-pts[i-1])*(float(s)/steps));
        rings.push_back(pts[i]);
    }
    tube(mesh,rings,diameter*0.5f,diameter*0.5f,sides,&startDir,&endDir);
}
void appendRun(Soup& mesh,const std::vector<Point>& path,float od,float bendRadius,std::vector<Point>* rounded) {
    RunGeometry r; r.path=path; r.od=od; r.bendRadius=bendRadius;
    appendRun(mesh,r,od);
    if(rounded) *rounded=std::move(r.rounded);
}
void appendBend(Soup& mesh,const Bend& b,const std::vector<RunGeometry>& runs) {
    if(b.arc.size()<2) return;
    const auto &r0=runs[b.run[0]],&r1=runs[b.run[1]];
    const Point in=intoRun(r0,b.end[0])*(-1),out=intoRun(r1,b.end[1]);
    tube(mesh,b.arc,r0.od*0.5f,r1.od*0.5f,kSides,&in,&out);
}
void readSolution(RunGeometry& run,const json& solve) {
    static const json none=json::array();
    const auto list=[&](const char* key) -> const json& {
        const auto it=solve.find(key); return it!=solve.end() && it->is_array() ? *it : none;
    };
    const json* link=nullptr;
    for(const auto& l:list("links")) if(text(l,"id")==run.id) { link=&l; break; }
    run.solved=link!=nullptr;
    if(!link) return;
    const float velocity=number(*link,"velocity_ms");
    run.velocity=std::fabs(velocity);
    run.gas=text(solve,"network_type")=="gas";
    const auto fluid=solve.find("fluid");
    run.column=run.gas || fluid==solve.end() ? 0 : number(*fluid,"rho")*9.80665f*1e-6f;
    for(int e=0;e<2;++e) {
        run.pressure[e]=0;
        for(const auto& n:list("nodes")) if(text(n,"id")==text(*link,e?"to":"from")) run.pressure[e]=number(n,"pressure_kpa");
    }
    const int out=velocity>=0 ? 1 : 0;   // the end the fluid flows to
    // A pump stands at that end, so its head is not in the pipe yet.
    const float pump=number(*link,"pump_head_m")*1000*run.column;
    run.pressure[out]-=out ? pump : -pump;
    // A choked gas leaves the pipe at a higher pressure than that of the node behind it.
    if(link->contains("exit_pressure_abs_kpa")) run.pressure[out]=number(*link,"exit_pressure_abs_kpa")-kAtmosphere;
}
Station stationAt(const std::vector<RunGeometry>& runs,int index,const std::vector<Bend>& bends,Point p) {
    const RunGeometry& run=runs[index];
    Station at;
    float whole=run.trim[0]+run.trim[1],behind=run.trim[0],best=std::numeric_limits<float>::max(); Point q;
    for(std::size_t k=1;k<run.rounded.size();++k) whole+=length(run.rounded[k]-run.rounded[k-1]);
    if(whole<=0) return at;
    for(std::size_t k=1;k<run.rounded.size();++k) {
        const float d=segmentDistance(p,run.rounded[k-1],run.rounded[k],q);
        if(d<best) { best=d; at={(behind+length(q-run.rounded[k-1]))/whole,q.z}; }
        behind+=length(run.rounded[k]-run.rounded[k-1]);
    }
    // The run ends in the middle of a bend.
    for(const auto& b:bends) for(int side=0;side<2;++side) if(b.run[side]==index)
        for(std::size_t k=1;k<b.arc.size();++k) {
            const float d=segmentDistance(p,b.arc[k-1],b.arc[k],q);
            if(d>=best) continue;
            best=d;
            const float turned=(k-0.5f)/(b.arc.size()-1),past=side ? 1-turned : turned;
            const float left=run.trim[b.end[side]]*std::max(0.0f,1-2*past)/whole;
            at={b.end[side] ? 1-left : left,q.z};
        }
    return at;
}
float pressureAt(const RunGeometry& run,Station at) {
    if(run.gas) {
        const float a=run.pressure[0]+kAtmosphere,b=run.pressure[1]+kAtmosphere;
        return std::sqrt(std::max(0.0f,a*a+(b*b-a*a)*at.travel))-kAtmosphere;
    }
    const float a=run.pressure[0]+run.column*run.path.front().z,b=run.pressure[1]+run.column*run.path.back().z;
    return a+(b-a)*at.travel-run.column*at.z;
}
void appendFitting(Soup& mesh,const FittingGeometry& f) {
    const float d=f.od;
    const Point o=f.origin,a=unit(f.axis),up=unit(f.branch-a*dot(f.branch,a));
    if(f.type=="elbow") {
        // Bends between runs and inside one are swept with the pipe (joinRuns / appendRun).
        // Only an elbow on a run's free end is left to draw here.
        if(f.bendCovered) return;
        const float angle=number(f.params,"angle",90)*pi/180;
        const float radius=d*(text(f.params,"radius","LR")=="SR"?1:1.5f);
        const Point out=a*std::cos(angle)+up*std::sin(angle);
        const auto arc=arcPoints(o,a,out,radius*std::tan(angle*0.5f));
        tube(mesh,arc,d*0.5f,d*0.5f,kSides);
    } else if(f.type=="tee") {
        // Reach the cut pipe ends joinRuns leaves, whatever angle the three pipes meet at.
        const float reach=std::max(d,f.od2)*kTeeHalf;
        const Point through=dot(f.through,f.through)>0 ? f.through : a*(-1),in=a*(-1);
        if(turns(turnAngle(in,through))) tube(mesh,arcPoints(o,in,through,reach),d*kBody,d*kBody,kSides,&in,&through);
        else cylinder(mesh,o,a,reach,d*kBody);
        const Point out=unit(f.branch);
        cylinder(mesh,o+out*(reach*0.5f),out,reach*0.5f,f.od2*kBody);
    } else if(f.type=="reducer") {
        const float half=std::max(d,f.od2)*kReducerHalf;
        frustum(mesh,o-a*half,o+a*half,d*0.5f,f.od2*0.5f);
    } else if(f.type=="flange") {
        plate(mesh,o,a,d*0.95f,d*0.43f,d*0.12f);
        cylinder(mesh,o,a,d*0.3f,d*0.57f);
    } else if(f.type=="orifice") {
        plate(mesh,o,a,d*0.83f,d*0.35f,d*0.045f);
        cylinder(mesh,o+up*(d*0.86f),up,d*0.18f,d*0.12f);
    } else if(f.type=="custom") {
        roundedBlock(mesh,o,a,up,d); plate(mesh,o,a,d*0.92f,d*0.5f,d*0.08f);
    } else if(f.type=="valve") {
        const std::string type=text(f.params,"valve_type","gate");
        const bool quarter=type=="ball" || type=="plug" || type=="butterfly";
        const bool check=type=="check_swing" || type=="check_lift";
        if(type=="butterfly") cylinder(mesh,o,a,d*0.2f,d*0.78f);
        else if(type=="globe" || type=="ball") {
            frustum(mesh,o-a*(d*0.65f),o,d*0.53f,d*0.82f);
            frustum(mesh,o,o+a*(d*0.65f),d*0.82f,d*0.53f);
        } else roundedBlock(mesh,o,a,up,d*0.9f);
        if(type=="angle") cylinder(mesh,o-up*(d*0.5f),up,d*0.5f,d*0.5f);
        for(float s:{-1.0f,1.0f}) plate(mesh,o+a*(d*0.65f*s),a,d*0.72f,d*0.43f,d*0.08f);
        const float bonnetHeight=type=="check_swing"?0.8f:type=="check_lift"?1.3f:1.2f;
        frustum(mesh,o+up*(d*0.45f),o+up*(d*bonnetHeight),d*0.36f,d*0.22f);
        if(!check) {
            cylinder(mesh,o+up*(d*1.4f),up,d*0.25f,d*0.075f);
            const Point wheel=o+up*(d*1.67f);
            if(quarter) cylinder(mesh,wheel+a*(d*0.4f),a,d*0.5f,d*0.075f);
            else {
                ring(mesh,wheel,up,d*0.52f,d*0.06f);
                cylinder(mesh,wheel,a,d*0.52f,d*0.035f);
                cylinder(mesh,wheel,cross(up,a),d*0.52f,d*0.035f);
            }
        }
    }
}
} // namespace ui::pipescene
