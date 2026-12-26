// core/geom/joint_finder.h — from one picked face or edge to the bolt or weld that belongs there.
// Units: mm. Used by doc_joint_at (doc/session.h) for study.bolts and study.welds.
#pragma once

#include <string>
#include <vector>

#include <TopoDS_Shape.hxx>
#include <gp_Pnt.hxx>

namespace chudware::geom {

struct FoundBolt {
    gp_Pnt head, nut;               // on the hole's axis: outside face under the head, and under
                                    // the nut or where the thread starts
    bool tapped = false;            // the far part's hole is smaller, or does not go through
    double hole_diameter = 0.0;     // smallest clearance hole
    double tapped_diameter = 0.0;   // when tapped
    double thread_depth = 0.0;      // when tapped: depth of that hole
    std::vector<int> parts;         // indices of the clamped parts, head side first
};

struct FoundWeld {
    std::vector<gp_Pnt> path;
    bool butt = false;              // the parts are flush here, so there is no corner to fill
    double thickness = 0.0;         // of the thinner part
    int part = 0, other = 0;
};

// Every solid in these bodies, in the order a STEP export numbers them.
std::vector<TopoDS_Shape> solid_parts(const std::vector<TopoDS_Shape>& bodies);

// `pick` is a hole's wall or its round edge. The first result is the bolt through that hole; the
// rest are the matching holes in the same part. Empty, with a reason for the user, when there is
// no bolt to place.
std::vector<FoundBolt> bolts_at(const std::vector<TopoDS_Shape>& parts, const TopoDS_Shape& pick, double max_gap,
                                std::string& why);

// `pick` is an edge where two parts meet, or a face: its edges that touch another part, or the
// outline of the parts standing on it. Where no other part touches, its inner corners: the plates may be
// drawn as one solid.
std::vector<FoundWeld> welds_at(const std::vector<TopoDS_Shape>& parts, const TopoDS_Shape& pick, double max_gap,
                                std::string& why);

}  // namespace chudware::geom
