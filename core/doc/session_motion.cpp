// Interference and motion. See session.h for the public interface.

#include "doc/session.h"
#include "doc/session_internal.h"
#include "doc/session_analysis_internal.h"

#include "doc/motion_dynamics.h"
#include "geom/airfoil.h"
#include "geom/assembly_clearance.h"
#include "geom/common_check.h"
#include "geom/line_volumes.h"
#include "geom/minimum_distance.h"
#include "geom/near_part.h"
#include "geom/optimal_box.h"
#include "mate/mate.h"
#include "materials/materials.h"
#include "util/thread_pool.h"

#include <BOPAlgo_Alerts.hxx>
#include <BOPTools_AlgoTools.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepAlgoAPI_Common.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_Copy.hxx>
#include <BRepBuilderAPI_MakeVertex.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepClass3d_SolidClassifier.hxx>
#include <BRepClass_FaceClassifier.hxx>
#include <BRepExtrema_DistShapeShape.hxx>
#include <BRepGProp.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepTools.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <GProp_GProps.hxx>
#include <Message_Alert.hxx>
#include <Message_Report.hxx>
#include <Poly_Triangulation.hxx>
#include <Precision.hxx>
#include <Standard_Failure.hxx>
#include <TopAbs.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_AlertWithShape.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Iterator.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Vertex.hxx>
#include <gp_Ax3.hxx>
#include <gp_Cone.hxx>
#include <gp_Cylinder.hxx>
#include <gp_Mat.hxx>
#include <gp_Pln.hxx>
#include <gp_Pnt.hxx>
#include <gp_Pnt2d.hxx>
#include <gp_Sphere.hxx>
#include <gp_Torus.hxx>
#include <gp_Trsf.hxx>
#include <gp_Vec.hxx>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <exception>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace chudware::doc {

using nlohmann::json;
using namespace session_detail;

// Explode a compound/compsolid into SOLID children; fall back to the shape as-is when
// no solid is present (imported shells / face soups). Used so BRepAlgoAPI_Common sees
// real solids on STEP imports that arrive as TopoDS_Compound.
TopoDS_Shape eval_interference_member_shape(const TopoDS_Shape& raw) {
    if (raw.IsNull()) return raw;
    try {
        const TopAbs_ShapeEnum st = raw.ShapeType();
        if (st == TopAbs_SOLID || st == TopAbs_COMPSOLID) return raw;
        TopTools_IndexedMapOfShape smap;
        TopExp::MapShapes(raw, TopAbs_SOLID, smap);
        if (smap.Extent() == 0) return raw;  // shell / face soup — use as-is
        if (smap.Extent() == 1) return smap.FindKey(1);
        BRep_Builder bb;
        TopoDS_Compound comp;
        bb.MakeCompound(comp);
        for (int i = 1; i <= smap.Extent(); ++i) bb.Add(comp, smap.FindKey(i));
        return comp;
    } catch (const Standard_Failure&) {
        return raw;
    } catch (...) {
        return raw;
    }
}

// Tessellate a Common-overlap shape into positions[]/indices[] (world mm). Coarse
// deflection; cap ~50k tris; never throws — empty arrays on any failure.
json eval_overlap_mesh(const TopoDS_Shape& common_shape) {
    json empty = json{{"positions", json::array()}, {"indices", json::array()}};
    if (common_shape.IsNull()) return empty;
    try {
        Bnd_Box box;
        BRepBndLib::Add(common_shape, box);
        double diag = 1.0;
        if (!box.IsVoid()) {
            double xmn, ymn, zmn, xmx, ymx, zmx;
            box.Get(xmn, ymn, zmn, xmx, ymx, zmx);
            const double dx = xmx - xmn, dy = ymx - ymn, dz = zmx - zmn;
            diag = std::max(1e-6, std::sqrt(dx * dx + dy * dy + dz * dz));
        }
        auto mesh_at = [&](double defl) -> json {
            // The Common result shares every untouched face and edge with the components'
            // bodies, which other assemblies read and mesh on their own threads: mesh a
            // copy without a mesh instead of clearing and re-meshing those in place.
            const TopoDS_Shape meshed =
                BRepBuilderAPI_Copy(common_shape, Standard_False, Standard_False).Shape();
            mesh_new_faces_for_analysis(meshed, defl);
            json positions = json::array();
            json indices = json::array();
            std::size_t n_tris = 0;
            constexpr std::size_t kMaxTris = 50000;
            for (TopExp_Explorer ex(meshed, TopAbs_FACE); ex.More(); ex.Next()) {
                if (n_tris >= kMaxTris) break;
                const TopoDS_Face face = TopoDS::Face(ex.Current());
                TopLoc_Location loc;
                Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);
                if (tri.IsNull() || tri->NbTriangles() == 0) continue;
                const gp_Trsf trsf = loc.Transformation();
                const bool reversed = (face.Orientation() == TopAbs_REVERSED);
                const int base = static_cast<int>(positions.size() / 3);
                for (int ni = 1; ni <= tri->NbNodes(); ++ni) {
                    gp_Pnt p = tri->Node(ni).Transformed(trsf);
                    positions.push_back(p.X());
                    positions.push_back(p.Y());
                    positions.push_back(p.Z());
                }
                for (int ti = 1; ti <= tri->NbTriangles(); ++ti) {
                    if (n_tris >= kMaxTris) break;
                    Standard_Integer n1, n2, n3;
                    tri->Triangle(ti).Get(n1, n2, n3);
                    if (reversed) std::swap(n2, n3);
                    indices.push_back(base + (n1 - 1));
                    indices.push_back(base + (n2 - 1));
                    indices.push_back(base + (n3 - 1));
                    ++n_tris;
                }
            }
            return json{{"positions", std::move(positions)}, {"indices", std::move(indices)},
                        {"_n_tris", n_tris}};
        };

        double defl = std::max(0.5, diag / 80.0);
        json mesh = mesh_at(defl);
        // Coarsen once if over the triangle cap (still return what fits).
        if (mesh.value("_n_tris", 0ull) >= 50000ull) {
            mesh = mesh_at(defl * 2.0);
        }
        mesh.erase("_n_tris");
        return mesh;
    } catch (const Standard_Failure&) {
        return empty;
    } catch (...) {
        return empty;
    }
}

// Build world-space overlap bounds independently of prior mesh deflection.
json eval_overlap_bbox(const TopoDS_Shape& common_shape) {
    try {
        const Bnd_Box box = ::geom::optimal_box(common_shape, false);
        if (box.IsVoid()) return json::array();
        double xmn, ymn, zmn, xmx, ymx, zmx;
        box.Get(xmn, ymn, zmn, xmx, ymx, zmx);
        return json::array({json::array({xmn, ymn, zmn}), json::array({xmx, ymx, zmx})});
    } catch (const Standard_Failure&) {
        return json::array();
    } catch (...) {
        return json::array();
    }
}

namespace {

bool interference_same_transform(const gp_Trsf& a, const gp_Trsf& b) {
    // No tolerance: even a sub-micron relative move can cross a clearance boundary.
    for (int r = 1; r <= 3; ++r)
        for (int c = 1; c <= 4; ++c)
            if (!std::isfinite(a.Value(r, c)) || a.Value(r, c) != b.Value(r, c))
                return false;
    return true;
}

bool interference_rigid_shape(const TopoDS_Shape& shape) {
    if (shape.IsNull()) return false;
    const gp_Trsf& placement = shape.Location().Transformation();
    return placement.ScaleFactor() == 1.0 && !placement.IsNegative();
}

bool interference_same_topology(const TopoDS_Shape& a, const TopoDS_Shape& b) {
    return !a.IsNull() && !b.IsNull() && a.IsPartner(b) &&
           a.Orientation() == b.Orientation();
}

// What only some of the checks of a solid need, made when the first one asks.
class InterferenceDetail {
public:
    const std::vector<::geom::HulledFace>& faces(const TopoDS_Shape& solid) {
        std::call_once(hulled_, [&] {
            try {
                faces_ = ::geom::hulled_faces(solid);
            } catch (const Standard_Failure&) {
                faces_.clear();
            }
        });
        return faces_;
    }
    // False as well when that cannot be told.
    bool outward(const TopoDS_Shape& solid) {
        std::call_once(oriented_, [&] {
            try {
                outward_ = !BOPTools_AlgoTools::IsInvertedSolid(TopoDS::Solid(solid));
            } catch (const Standard_Failure&) {
            }
        });
        return outward_;
    }

private:
    std::once_flag hulled_, oriented_;
    std::vector<::geom::HulledFace> faces_;
    bool outward_ = false;
};

struct InterferenceSolid {
    TopoDS_Shape shape;
    Bnd_Box box;
    std::vector<Bnd_Box> faces;  // of each face, or empty: not known
    std::shared_ptr<const geom::NearPart> part = nullptr;  // null: not known (an overlap piece)
    std::shared_ptr<InterferenceDetail> detail = std::make_shared<InterferenceDetail>();
};

InterferenceSolid interference_solid(const TopoDS_Shape& shape) {
    InterferenceSolid solid{shape, {}, {}};
    // Bounds must include subshape tolerances: a gap may skip a Boolean only
    // when even these conservative boxes do not intersect.
    solid.box = ::geom::optimal_box(shape, true);
    if (solid.box.IsVoid() || solid.box.IsOpen())
        throw std::runtime_error("constituent solid has empty or unbounded bounds");
    double x0, y0, z0, x1, y1, z1;
    solid.box.Get(x0, y0, z0, x1, y1, z1);
    if (!std::isfinite(x0) || !std::isfinite(y0) || !std::isfinite(z0) ||
        !std::isfinite(x1) || !std::isfinite(y1) || !std::isfinite(z1))
        throw std::runtime_error("constituent solid has nonfinite bounds");
    return solid;
}

// The boxes of the faces of a solid, or none when one of them has no extent.
std::vector<Bnd_Box> interference_face_boxes(const TopoDS_Shape& solid) {
    std::vector<Bnd_Box> faces;
    for (TopExp_Explorer it(solid, TopAbs_FACE); it.More(); it.Next()) {
        BRepBndLib::Add(it.Current(), faces.emplace_back(), Standard_False);
        if (faces.back().IsVoid()) return {};
    }
    return faces;
}

std::vector<InterferenceSolid> interference_solids(const TopoDS_Shape& shape) {
    TopTools_IndexedMapOfShape solids;
    TopExp::MapShapes(shape, TopAbs_SOLID, solids);
    std::vector<InterferenceSolid> result;
    result.reserve(solids.Extent());
    for (int i = 1; i <= solids.Extent(); ++i) {
        try {
            result.push_back(interference_solid(solids.FindKey(i)));
            result.back().faces = interference_face_boxes(solids.FindKey(i));
            result.back().part = std::make_shared<const geom::NearPart>(solids.FindKey(i));
        } catch (const std::exception& e) {
            throw std::runtime_error("solid " + std::to_string(i) + ": " + e.what());
        } catch (const Standard_Failure& e) {
            const char* message = e.GetMessageString();
            throw std::runtime_error("solid " + std::to_string(i) + ": " +
                                     (message ? message : "OCCT bounds failed"));
        }
    }
    return result;
}

// Proves that two solids share no material without a Boolean. Where no face of one comes near
// a face of the other their boundaries cannot cross, so either one solid lies inside the other
// or they are apart, and points of each tell which. A part in an open housing is the usual
// case: its box lies in the housing's box, its faces near none of the housing's.
// Faces whose boxes meet can still be proven apart by a plane between their convex hulls. That
// plane has more than the tolerances of both on either side, so faces that touch never pass.
class InterferenceApart {
public:
    bool operator()(const InterferenceSolid& a, const InterferenceSolid& b) {
        if (a.faces.empty() || b.faces.empty()) return false;
        std::vector<std::size_t> close_a;
        for (std::size_t i = 0; i < a.faces.size(); ++i)
            if (!a.faces[i].IsOut(b.box)) close_a.push_back(i);
        for (std::size_t j = 0; j < b.faces.size(); ++j)
            for (const std::size_t i : close_a) {
                if (b.faces[j].IsOut(a.faces[i])) continue;
                const auto &of_a = a.detail->faces(a.shape), &of_b = b.detail->faces(b.shape);
                if (of_a.size() != a.faces.size() || of_b.size() != b.faces.size() ||
                    !::geom::faces_apart(of_a[i], of_b[j])) return false;
            }
        return outside(a, b) && outside(b, a);
    }

private:
    // Each shell lies wholly inside or outside, so one corner tells. Three must agree.
    bool outside(const InterferenceSolid& inner, const InterferenceSolid& outer) {
        const TopoDS_Shape close = outer.part ? outer.part->close_to(inner.box) : outer.shape;
        bool any = false;
        for (TopExp_Explorer shell(inner.shape, TopAbs_SHELL); shell.More(); shell.Next()) {
            TopTools_IndexedMapOfShape corners;
            TopExp::MapShapes(shell.Current(), TopAbs_VERTEX, corners);
            if (corners.IsEmpty()) return false;
            const int count = std::min(3, corners.Extent());
            for (int k = 0; k < count; ++k)
                if (!outside(BRep_Tool::Pnt(TopoDS::Vertex(corners(1 + k * corners.Extent() / count))), close,
                             outer.box))
                    return false;
            any = true;
        }
        return any;
    }
    bool outside(const gp_Pnt& point, const TopoDS_Shape& solid, const Bnd_Box& box) {
        if (box.IsOut(point)) return true;
        try {
            auto known = std::find_if(classifiers_.begin(), classifiers_.end(),
                                      [&](const auto& entry) { return entry.first.IsEqual(solid); });
            if (known == classifiers_.end()) {
                classifiers_.emplace_back(solid, std::make_unique<BRepClass3d_SolidClassifier>(solid));
                known = std::prev(classifiers_.end());
            }
            known->second->Perform(point, Precision::Confusion());
            return known->second->State() == TopAbs_OUT;
        } catch (const Standard_Failure&) {
            return false;
        }
    }

    // Building one costs far more than asking it.
    std::vector<std::pair<TopoDS_Shape, std::unique_ptr<BRepClass3d_SolidClassifier>>> classifiers_;
};

// An UnableToOrientTheShape alert carries the (split, original) pair that
// BOPTools_AlgoTools::IsSplitToReverse could not compare. That comparison is refused by
// design when either edge is degenerated (no 3D curve: a sphere pole, a cone apex, a fillet
// corner patch collapsed to a point), and the face rebuild never needs it: it hands the
// split of a degenerated edge the original orientation (BOPAlgo_Builder_2, the
// bIsDegenerated branches). Only the wire-container image pass reaches the refusal, and a
// Boolean of solids never reads those images. MEASURED on OCCT 7.9.1: a sphere pole or a
// cone apex resting on a box face raises exactly this alert while Common still returns the
// analytic volume. Any other pair (two real edges whose tangents could not be compared)
// can corrupt a face boundary and keeps failing.
bool interference_degenerate_orientation_alert(const Handle(Message_Alert)& alert) {
    const Handle(TopoDS_AlertWithShape) shaped = Handle(TopoDS_AlertWithShape)::DownCast(alert);
    if (shaped.IsNull() || shaped->GetShape().IsNull()) return false;
    int edges = 0;
    for (TopoDS_Iterator piece(shaped->GetShape()); piece.More(); piece.Next()) {
        if (piece.Value().ShapeType() != TopAbs_EDGE ||
            !BRep_Tool::Degenerated(TopoDS::Edge(piece.Value())))
            return false;
        ++edges;
    }
    return edges > 0;
}

// True when the report holds an orientation failure that is not the degenerated-edge case.
bool interference_orientation_failed(const Handle(Message_Report)& report) {
    if (report.IsNull()) return true;
    for (const Handle(Message_Alert)& alert : report->GetAlerts(Message_Warning))
        if (alert->IsKind(STANDARD_TYPE(BOPAlgo_AlertUnableToOrientTheShape)) &&
            !interference_degenerate_orientation_alert(alert))
            return true;
    return false;
}

// What OCCT alerted on, in world space: which operand owns each sub-shape, where it is and
// how coarse its tolerance is, so a failed pair points at the offending body and location
// (query_geometry near=<point> finds the face/feature) instead of only naming an alert class.
// Alert sub-shapes keep the location of the placed operands.
std::string interference_boolean_evidence(const Handle(Message_Report)& report,
                                          const TopoDS_Shape& first, const TopoDS_Shape& second) {
    if (report.IsNull()) return std::string();
    TopTools_IndexedMapOfShape in_first, in_second;
    TopExp::MapShapes(first, in_first);
    TopExp::MapShapes(second, in_second);
    auto point = [](const gp_Pnt& p) {
        char text[96];
        std::snprintf(text, sizeof(text), "(%.6g, %.6g, %.6g)", p.X(), p.Y(), p.Z());
        return std::string(text);
    };
    auto number = [](double v) {
        char text[32];
        std::snprintf(text, sizeof(text), "%.3g", v);
        return std::string(text);
    };
    auto describe = [&](const TopoDS_Shape& piece) {
        const char* owner = in_first.Contains(piece) ? "first operand"
                          : in_second.Contains(piece) ? "second operand" : "new Boolean shape";
        std::string text = std::string(si_shape_kind(piece.ShapeType())) + " of the " + owner + " ";
        if (piece.ShapeType() == TopAbs_EDGE) {
            const TopoDS_Edge& edge = TopoDS::Edge(piece);
            const TopoDS_Vertex v0 = TopExp::FirstVertex(edge, Standard_True);
            const TopoDS_Vertex v1 = TopExp::LastVertex(edge, Standard_True);
            if (!v0.IsNull() && !v1.IsNull())
                text += point(BRep_Tool::Pnt(v0)) + "->" + point(BRep_Tool::Pnt(v1));
            text += ", tolerance " + number(BRep_Tool::Tolerance(edge)) + " mm";
        } else if (piece.ShapeType() == TopAbs_VERTEX) {
            const TopoDS_Vertex& vertex = TopoDS::Vertex(piece);
            text += point(BRep_Tool::Pnt(vertex)) + ", tolerance " +
                    number(BRep_Tool::Tolerance(vertex)) + " mm";
        } else {
            Bnd_Box box;
            BRepBndLib::Add(piece, box, Standard_False);
            if (!box.IsVoid()) {
                double x0, y0, z0, x1, y1, z1;
                box.Get(x0, y0, z0, x1, y1, z1);
                text += "bounds " + point(gp_Pnt(x0, y0, z0)) + "-" + point(gp_Pnt(x1, y1, z1));
            }
        }
        return text;
    };
    std::vector<std::string> lines;
    bool merged = false;
    for (const Handle(Message_Alert)& alert : report->GetAlerts(Message_Warning)) {
        if (alert->IsKind(STANDARD_TYPE(BOPAlgo_AlertUnableToOrientTheShape)) &&
            interference_degenerate_orientation_alert(alert))
            continue;
        merged = merged || alert->IsKind(STANDARD_TYPE(BOPAlgo_AlertAcquiredSelfIntersection));
        std::string line = alert->DynamicType()->Name();
        if (line.rfind("BOPAlgo_Alert", 0) == 0) line.erase(0, 13);
        const Handle(TopoDS_AlertWithShape) shaped = Handle(TopoDS_AlertWithShape)::DownCast(alert);
        if (!shaped.IsNull() && !shaped->GetShape().IsNull()) {
            const TopoDS_Shape& pieces = shaped->GetShape();
            const char* separator = ": ";
            if (pieces.ShapeType() == TopAbs_COMPOUND) {
                for (TopoDS_Iterator piece(pieces); piece.More(); piece.Next()) {
                    line += separator + describe(piece.Value());
                    separator = " | ";
                }
            } else {
                line += separator + describe(pieces);
            }
        }
        if (std::find(lines.begin(), lines.end(), line) == lines.end()) lines.push_back(line);
        if (lines.size() >= 6) break;
    }
    if (lines.empty()) return std::string();
    // The coarsest sub-shape of each operand: tolerance larger than the spacing of the other
    // operand's sub-shapes is what makes OCCT merge them.
    auto coarsest = [&](const TopTools_IndexedMapOfShape& shapes, const char* label) {
        double worst = 0.0;
        gp_Pnt where;
        for (int i = 1; i <= shapes.Extent(); ++i) {
            const TopoDS_Shape& piece = shapes(i);
            double tolerance = 0.0;
            gp_Pnt at;
            if (piece.ShapeType() == TopAbs_VERTEX) {
                tolerance = BRep_Tool::Tolerance(TopoDS::Vertex(piece));
                at = BRep_Tool::Pnt(TopoDS::Vertex(piece));
            } else if (piece.ShapeType() == TopAbs_EDGE) {
                const TopoDS_Vertex v0 = TopExp::FirstVertex(TopoDS::Edge(piece), Standard_True);
                if (v0.IsNull()) continue;
                tolerance = BRep_Tool::Tolerance(TopoDS::Edge(piece));
                at = BRep_Tool::Pnt(v0);
            } else {
                continue;
            }
            if (tolerance > worst) {
                worst = tolerance;
                where = at;
            }
        }
        return std::string(label) + " " + number(worst) + " mm near " + point(where);
    };
    std::string text = "OCCT alerts [";
    for (std::size_t i = 0; i < lines.size(); ++i) text += (i ? "; " : "") + lines[i];
    text += "]; coarsest sub-shape tolerance: " + coarsest(in_first, "first operand") + ", " +
            coarsest(in_second, "second operand");
    if (merged)
        text += "; sub-shapes of one operand closer together than the other operand's "
                "tolerance were merged, so inspect the listed location (query_geometry near=<point>)";
    return text;
}

// `outward`: neither solid is inside out, so the kernel need not find that out again.
template <typename Boolean, bool outward = false>
bool interference_boolean(const char* operation, const TopoDS_Shape& a, const TopoDS_Shape& b,
                          TopoDS_Shape& result, bool& warnings,
                          std::string& reason, std::string& detail, double fuzzy,
                          const Handle(SelfIntersectBudget)& budget) {
    Boolean boolean;
    auto failed = [&](const char* cause) {
        std::ostringstream errors;
        boolean.DumpErrors(errors);
        std::ostringstream message;
        message << operation << " failed (IsDone=" << boolean.IsDone()
                << ", HasErrors=" << boolean.HasErrors() << ")";
        if (cause && *cause) message << ": " << cause;
        if (!errors.str().empty()) message << "; OCCT errors: " << errors.str();
        if (boolean.HasWarnings()) {
            std::ostringstream alerts;
            boolean.DumpWarnings(alerts);
            if (!alerts.str().empty()) message << "; OCCT warnings: " << alerts.str();
        }
        // Retries run swapped and with inflated tolerances; only the exact attempt's
        // operands are the pair's own, so only it can say where the trouble is.
        if (fuzzy <= 0.0) {
            const std::string where = interference_boolean_evidence(boolean.GetReport(), a, b);
            if (!where.empty()) message << "; " << where;
        }
        reason = "boolean_failed";
        detail = message.str();
        return false;
    };
    try {
        TopTools_ListOfShape arguments, tools;
        arguments.Append(a);
        tools.Append(b);
        boolean.SetArguments(arguments);
        boolean.SetTools(tools);
        boolean.SetNonDestructive(Standard_True);
        boolean.SetToFillHistory(Standard_False);
        if (outward) boolean.SetCheckInverted(Standard_False);
        if (fuzzy > 0.0) boolean.SetFuzzyValue(fuzzy);
        if (budget.IsNull()) boolean.Build();
        else boolean.Build(budget->Start());
        if (!boolean.IsDone() || boolean.HasErrors()) return failed(nullptr);
        if (boolean.HasWarnings()) {
            if (boolean.HasWarning(STANDARD_TYPE(BOPAlgo_AlertEmptyShape)) ||
                boolean.HasWarning(STANDARD_TYPE(BOPAlgo_AlertIntersectionOfPairOfShapesFailed)) ||
                boolean.HasWarning(STANDARD_TYPE(BOPAlgo_AlertBuildingPCurveFailed)) ||
                boolean.HasWarning(STANDARD_TYPE(BOPAlgo_AlertShellSplitterFailed)) ||
                (boolean.HasWarning(STANDARD_TYPE(BOPAlgo_AlertUnableToOrientTheShape)) &&
                 interference_orientation_failed(boolean.GetReport())))
                return failed("OCCT reported a failed or incomplete subshape operation");
            // Sub-shapes of one operand were merged through the other operand's coarser
            // tolerance, which moves that operand's boundary: MEASURED on a fillet-toleranced
            // pair, Common reported 0 while Cut and Fuse disagreed with it by 1.7 mm^3. An
            // exact attempt cannot accept that; a fuzzy retry is already marked approximate.
            if (fuzzy <= 0.0 &&
                boolean.HasWarning(STANDARD_TYPE(BOPAlgo_AlertAcquiredSelfIntersection)))
                return failed("OCCT merged near-coincident sub-shapes of one operand "
                              "(acquired self-intersection)");
        }
        result = boolean.Shape();
        if (result.IsNull()) {
            failed("null result");
            reason = "boolean_result_missing";
            return false;
        }
        warnings = warnings || boolean.HasWarnings();
        return true;
    } catch (const Standard_Failure& e) {
        return failed(e.GetMessageString() ? e.GetMessageString() : "OCCT exception");
    } catch (const std::exception& e) {
        return failed(e.what());
    }
}

// A std::function so a test can inject a failure that depends on its operands.
using InterferenceBooleanAttempt = std::function<bool(
    const char*, const TopoDS_Shape&, const TopoDS_Shape&, TopoDS_Shape&, bool&,
    std::string&, std::string&, double, const Handle(SelfIntersectBudget)&)>;

struct InterferenceBooleanOverrides {
    InterferenceBooleanAttempt common = nullptr, cut = nullptr, retry = nullptr;
    double retry_seconds = 10.0, exact_seconds = 60.0;
    bool lines = false;  // measure a failed pair along lines, as without overrides
};

struct InterferenceFallbackBudget {
    // Limits of one pair, across ALL its constituent Commons and deduplication Cuts. Bodies
    // that nearly coincide can keep an exact Boolean busy for minutes.
    double exact_seconds_left = 60.0;
    double seconds_left = 10.0;  // the additional retry work
    double tolerance = 0.0;
    bool common = false, cut = false, extrema = false, clipped = false;
};

enum class InterferenceClip { resolved, failed, timeout };

// Common(a, b) == Common(a, b ∩ box(a)) == Common(a ∩ box(b), b): a solid lies inside its
// own bounds, so material of the other operand outside them cannot overlap it. When the
// direct Common fails because the other operand has a sliver (or a sub-shape closer than
// the first operand's coarse tolerance) just beyond the contact plane, dropping the region
// outside the bounds removes the trouble without approximating anything. Every Boolean here
// keeps the exact attempt's strict acceptance (fuzzy 0, no failure-class alert) and shares
// the pair's retry budget. The bounds are the tight geometric ones (padded only by
// Precision::Confusion): a box padded by the tolerance would keep the offending sliver.
InterferenceClip interference_clipped_common(
    const InterferenceBooleanAttempt& common, const TopoDS_Shape& a, const TopoDS_Shape& b,
    TopoDS_Shape& result, bool& warnings, std::string& detail,
    InterferenceFallbackBudget& budget) {
    const TopoDS_Shape* operands[2] = {&a, &b};
    Bnd_Box bounds[2];
    try {
        for (int i = 0; i < 2; ++i) {
            bounds[i] = ::geom::optimal_box(*operands[i], false);
            if (bounds[i].IsVoid() || bounds[i].IsOpen()) return InterferenceClip::failed;
        }
    } catch (const Standard_Failure&) {
        return InterferenceClip::failed;
    }
    auto contains = [](const Bnd_Box& outer, const Bnd_Box& inner) {
        double o[6], n[6];
        outer.Get(o[0], o[1], o[2], o[3], o[4], o[5]);
        inner.Get(n[0], n[1], n[2], n[3], n[4], n[5]);
        return o[0] <= n[0] && o[1] <= n[1] && o[2] <= n[2] &&
               o[3] >= n[3] && o[4] >= n[4] && o[5] >= n[5];
    };
    enum class Step { ok, failed, timeout };
    auto run = [&](const TopoDS_Shape& x, const TopoDS_Shape& y, TopoDS_Shape& out,
                   bool& step_warnings, std::string& why) {
        if (budget.seconds_left <= 0.0) return Step::timeout;
        const auto start = std::chrono::steady_clock::now();
        Handle(SelfIntersectBudget) progress = new SelfIntersectBudget(budget.seconds_left);
        std::string step_reason;
        const bool ok = common("Common", x, y, out, step_warnings, step_reason, why, 0.0,
                               progress);
        budget.seconds_left -= std::chrono::duration<double>(
            std::chrono::steady_clock::now() - start).count();
        if (progress->broke() || budget.seconds_left <= 0.0) return Step::timeout;
        return ok ? Step::ok : Step::failed;
    };
    // Clip b to a's bounds first, then a to b's; an operand already inside the other's
    // bounds loses nothing, so that variant would only repeat the failed Boolean.
    for (const int target : {1, 0}) {
        const int anchor = 1 - target;
        if (contains(bounds[anchor], bounds[target])) continue;
        TopoDS_Shape clip_box;
        try {
            double lo[3], hi[3];
            bounds[anchor].Get(lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]);
            clip_box = BRepPrimAPI_MakeBox(gp_Pnt(lo[0], lo[1], lo[2]),
                                           gp_Pnt(hi[0], hi[1], hi[2])).Shape();
        } catch (const Standard_Failure&) {
            continue;
        }
        if (clip_box.IsNull()) continue;
        const char* clipped_name = target ? "second" : "first";
        TopoDS_Shape clipped;
        bool step_warnings = false;
        std::string why;
        Step step = run(*operands[target], clip_box, clipped, step_warnings, why);
        if (step == Step::timeout) return InterferenceClip::timeout;
        if (step == Step::failed) {
            detail += std::string(detail.empty() ? "" : "; ") + "clipping the " + clipped_name +
                      " operand to the other's bounds failed: " + why;
            continue;
        }
        // Only solids may reach the final Common (a touching clip can leave lower-dimension
        // residue); none left proves the operand has no material inside the other's bounds.
        TopTools_IndexedMapOfShape clipped_solids;
        TopExp::MapShapes(clipped, TopAbs_SOLID, clipped_solids);
        BRep_Builder builder;
        TopoDS_Compound solids_only;
        builder.MakeCompound(solids_only);
        for (int i = 1; i <= clipped_solids.Extent(); ++i)
            builder.Add(solids_only, clipped_solids(i));
        if (clipped_solids.Extent() == 0) {
            result = solids_only;
            warnings = warnings || step_warnings;
            return InterferenceClip::resolved;
        }
        TopoDS_Shape outcome;
        step = run(target ? a : TopoDS_Shape(solids_only), target ? TopoDS_Shape(solids_only) : b,
                   outcome, step_warnings, why);
        if (step == Step::timeout) return InterferenceClip::timeout;
        if (step == Step::failed) {
            detail += std::string(detail.empty() ? "" : "; ") + "Common with the " +
                      clipped_name + " operand clipped to the other's bounds failed: " + why;
            continue;
        }
        result = outcome;
        warnings = warnings || step_warnings;
        return InterferenceClip::resolved;
    }
    return InterferenceClip::failed;
}

template <typename Boolean>
bool interference_boolean_with_fallback(
    const char* operation, const TopoDS_Shape& a, const TopoDS_Shape& b,
    TopoDS_Shape& result, bool& warnings, std::string& reason, std::string& detail,
    InterferenceFallbackBudget& budget, bool is_common, bool outward,
    const InterferenceBooleanAttempt& exact_override = nullptr,
    const InterferenceBooleanAttempt& retry_override = nullptr) {
    const InterferenceBooleanAttempt exact =
        exact_override ? exact_override : InterferenceBooleanAttempt(&interference_boolean<Boolean>);
    const auto exact_start = std::chrono::steady_clock::now();
    Handle(SelfIntersectBudget) exact_progress = new SelfIntersectBudget(budget.exact_seconds_left);
    const bool exact_ok =
        outward && !exact_override
            ? interference_boolean<Boolean, true>(operation, a, b, result, warnings, reason, detail,
                                                  0.0, exact_progress)
            : exact(operation, a, b, result, warnings, reason, detail, 0.0, exact_progress);
    budget.exact_seconds_left -= std::chrono::duration<double>(
        std::chrono::steady_clock::now() - exact_start).count();
    if (exact_progress->broke()) {
        reason = "pair_timeout";
        detail = std::string(operation) + " ran out of time";
        return false;
    }
    if (exact_ok) return true;

    const std::string exact_reason = reason, exact_detail = detail;
    std::string last_detail;
    // Exact identity, no tolerance inflation: tried before any fuzzy retry.
    std::string clipped_detail;
    if (is_common) {
        TopoDS_Shape candidate;
        bool clipped_warnings = false;
        switch (interference_clipped_common(exact, a, b, candidate, clipped_warnings,
                                            clipped_detail, budget)) {
            case InterferenceClip::resolved:
                result = candidate;
                warnings = warnings || clipped_warnings;
                budget.clipped = true;
                reason.clear();
                detail.clear();
                return true;
            case InterferenceClip::timeout:
                reason = "pair_timeout";
                detail = exact_detail + "; clipped Common retry budget exhausted";
                return false;
            case InterferenceClip::failed:
                break;
        }
    }

    const InterferenceBooleanAttempt retry =
        retry_override ? retry_override : InterferenceBooleanAttempt(&interference_boolean<Boolean>);
    // Swapping Common operands may avoid an asymmetric intersection failure; Cut
    // is directional and must never swap. Fuzzy tolerance can change the result,
    // so even an empty result is explicitly identified as approximate.
    for (double fuzzy : {1e-5, 1e-4, 1e-3}) {
        for (int swapped = 0; swapped < (is_common ? 2 : 1); ++swapped) {
            if (budget.seconds_left <= 0.0) {
                reason = "pair_timeout";
                detail = exact_detail + "; fuzzy Boolean retry budget exhausted";
                return false;
            }
            const auto start = std::chrono::steady_clock::now();
            Handle(SelfIntersectBudget) progress = new SelfIntersectBudget(budget.seconds_left);
            TopoDS_Shape candidate;
            bool retry_warnings = false;
            std::string retry_reason, retry_detail;
            const bool ok = retry(operation, swapped ? b : a, swapped ? a : b, candidate,
                                  retry_warnings, retry_reason, retry_detail, fuzzy, progress);
            const double elapsed = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - start).count();
            budget.seconds_left -= elapsed;
            if (progress->broke() || budget.seconds_left <= 0.0) {
                reason = "pair_timeout";
                detail = exact_detail + "; fuzzy Boolean retry budget exhausted";
                return false;
            }
            if (ok) {
                result = candidate;
                warnings = warnings || retry_warnings;
                budget.tolerance = std::max(budget.tolerance, fuzzy);
                if (is_common) budget.common = true;
                else budget.cut = true;
                reason.clear();
                detail.clear();
                return true;
            }
            last_detail = retry_detail;
        }
    }
    // A positive set distance, including OCCT's solid-containment treatment,
    // proves these constituents disjoint even when their AABBs overlap. This
    // resolves an empty Common (or an unchanged Cut) without guessing a volume.
    if (budget.seconds_left <= 0.0) {
        reason = "pair_timeout";
        detail = exact_detail + "; fallback retry budget exhausted";
        return false;
    }
    const auto start = std::chrono::steady_clock::now();
    Handle(SelfIntersectBudget) progress = new SelfIntersectBudget(budget.seconds_left);
    bool separated = false, touching = false;
    try {
        BRepExtrema_DistShapeShape distance;
        distance.LoadS1(a);
        distance.LoadS2(b);
        distance.Perform(progress->Start());
        if (distance.IsDone() && !distance.InnerSolution()) {
            const double value = distance.Value();
            separated = std::isfinite(value) && value > 1e-6;
            touching = std::isfinite(value) && value <= 1e-6;
        }
    } catch (const Standard_Failure&) {
    } catch (const std::exception&) {
    }
    budget.seconds_left -= std::chrono::duration<double>(
        std::chrono::steady_clock::now() - start).count();
    if (progress->broke() || budget.seconds_left <= 0.0) {
        reason = "pair_timeout";
        detail = exact_detail + "; fallback retry budget exhausted";
        return false;
    }
    if (separated) {
        if (is_common) {
            BRep_Builder builder;
            TopoDS_Compound empty;
            builder.MakeCompound(empty);
            result = empty;
        } else {
            result = a;
        }
        budget.extrema = true;
        reason.clear();
        detail.clear();
        return true;
    }
    reason = exact_reason.empty() ? "boolean_failed" : exact_reason;
    detail = exact_detail;
    if (!clipped_detail.empty()) detail += "; clipped-bounds retry failed: " + clipped_detail;
    detail += "; fuzzy Boolean retries failed: " + last_detail +
              (touching ? "; the operands touch (minimum distance 0 mm), so extrema cannot "
                          "establish separation"
                        : "; extrema did not establish separation");
    return false;
}

// The exact Common of two solids without the holes and bosses of either that lie away from the
// other. False when that leaves nothing out, or the Boolean is not clean: the whole solids decide.
bool interference_near_common(const InterferenceSolid& a, const InterferenceSolid& b,
                              TopoDS_Shape& common, InterferenceFallbackBudget& budget,
                              bool outward, bool overridden) {
    if (overridden || !a.part || !b.part) return false;
    const TopoDS_Shape near_a = a.part->close_to(b.box), near_b = b.part->close_to(a.box);
    if (near_a.IsEqual(a.shape) && near_b.IsEqual(b.shape)) return false;
    const auto start = std::chrono::steady_clock::now();
    Handle(SelfIntersectBudget) progress = new SelfIntersectBudget(budget.exact_seconds_left);
    bool warnings = false;
    std::string reason, detail;
    TopoDS_Shape result;
    const auto common_of = outward ? &interference_boolean<BRepAlgoAPI_Common, true>
                                   : &interference_boolean<BRepAlgoAPI_Common>;
    const bool ok =
        common_of("Common", near_a, near_b, result, warnings, reason, detail, 0.0, progress);
    budget.exact_seconds_left -= std::chrono::duration<double>(
        std::chrono::steady_clock::now() - start).count();
    if (!ok || warnings || progress->broke()) return false;
    common = result;
    return true;
}

enum class InterferenceKind { none, interference, clearance, contact };  // none: failed

// The material that two members share.
struct InterferenceOverlap {
    double volume = 0.0;
    TopoDS_Shape shape;  // null without one worth reporting
    gp_XYZ moment{0.0, 0.0, 0.0};  // volume-weighted centroid sum
    bool nothing = false;  // proven: the members meet in their boundaries at most
    json how = json::object();  // the row's fields on the method that gave the volume
};

// Private to one immutable motion snapshot; never shared between studies or Evaluate
// calls. Retained shapes pin topology identities (including multi-solid compounds).
// Failed evaluations are not cached. Only scalar pair results can be transported:
// overlap meshes and world-space overlap bounds must be rebuilt at the actual pose.
struct InterferenceSweepCache {
    struct Member {
        TopoDS_Shape source, normalized, evaluated;
        Bnd_Box box;
        double volume = 0.0;
        bool valid = false;
    };
    using Kind = InterferenceKind;
    struct Pair {
        TopoDS_Shape a, b;
        gp_Trsf relative;
        json result;  // null: a gap that needs no row
        Kind kind = Kind::none;

        // Whether the result is the one of these two members.
        bool holds(const TopoDS_Shape& first, const TopoDS_Shape& second) const {
            return kind != Kind::none && interference_same_topology(a, first) &&
                   interference_same_topology(b, second) && interference_rigid_shape(first) &&
                   interference_rigid_shape(second) &&
                   interference_same_transform(relative, relative_placement(first, second));
        }
    };
    static gp_Trsf relative_placement(const TopoDS_Shape& a, const TopoDS_Shape& b) {
        return a.Location().Transformation().Inverted() * b.Location().Transformation();
    }
    std::vector<Member> members;
    std::vector<Pair> pairs;

    void prepare(std::size_t n) {
        if (members.size() == n) return;
        members.clear();
        members.resize(n);
        pairs.clear();
        pairs.resize(n < 2 ? 0 : n * (n - 1) / 2);
    }

    TopoDS_Shape world_member(const AsmBodyOut& body, std::size_t i) {
        const gp_Trsf placement = placed_world_trsf(body, std::nullopt);
        if (placement.ScaleFactor() != 1.0 || placement.IsNegative())
            return eval_interference_member_shape(placed_world_shape(body, std::nullopt));
        Member& member = members[i];
        if (member.source.IsNull() || !member.source.IsEqual(body.shape_local)) {
            member.source = body.shape_local;
            member.normalized = eval_interference_member_shape(body.shape_local);
            member.valid = false;
        }
        return member.normalized.IsNull() ? member.normalized :
            member.normalized.Moved(TopLoc_Location(placement));
    }
};

}  // namespace

// The classified pairs of a document's last few interference reports. A check is usually
// repeated after moving or editing one part, which leaves every other pair as it was. A pair
// is found again only by the identity (TShape, orientation) and bit-exact world placement of
// both members under the same request, so its row, including the overlap's world location,
// is the one computing it again would give. Failed pairs are never kept. The material a pair
// shares is the same for every request, so asking with another clearance keeps it.
struct session_detail::InterferenceMemo {
    struct Member {
        TopoDS_Shape shape;  // pins the TShapes its identity names
        std::optional<Bnd_Box> box[2];  // [1]: for a threshold request, and the shape is valid
        double volume = 0.0;
        std::uint64_t used = 0;
    };
    struct Shared {
        TopoDS_Shape a, b;  // as above
        InterferenceOverlap overlap;
        struct {
            TopoDS_Shape source;  // whose faces are counted
            std::set<int> faces;
        } bounding[2];  // the faces of a and of b around the overlap
        std::uint64_t used = 0;
    };
    struct Pair {
        TopoDS_Shape a, b;  // as above
        TopoDS_Shape overlap;
        json row;
        int kind = 0;  // InterferenceKind
        double beyond = 0.0;  // more than 0: no gap in the row, which is larger than this
        std::uint64_t used = 0;
    };
    // Reports an unused entry survives, so checking a few members between two whole
    // checks keeps the other pairs.
    static constexpr std::uint64_t kKeptReports = 4;

    std::string request;
    std::map<std::string, Member> members;
    std::map<std::pair<std::string, std::string>, Shared> shared;
    std::map<std::pair<std::string, std::string>, Pair> pairs;
    std::uint64_t report = 0;

    void begin(std::string requested) {
        if (request != requested) {
            pairs.clear();
            request = std::move(requested);
        }
        ++report;
    }

    void end() {
        const auto drop_unused = [this](auto& entries) {
            for (auto it = entries.begin(); it != entries.end();)
                it = it->second.used + kKeptReports <= report ? entries.erase(it) : std::next(it);
        };
        drop_unused(members);
        drop_unused(shared);
        drop_unused(pairs);
    }

    static std::string identity(const TopoDS_Shape& shape) {
        std::string key;
        const auto add = [&key](const TopoDS_Shape& part) {
            const void* topology = part.TShape().get();
            key.append(reinterpret_cast<const char*>(&topology), sizeof topology);
            key.push_back(static_cast<char>(part.Orientation()));
            const gp_Trsf& placement = part.Location().Transformation();
            for (int row = 1; row <= 3; ++row)
                for (int column = 1; column <= 4; ++column) {
                    const double value = placement.Value(row, column);
                    key.append(reinterpret_cast<const char*>(&value), sizeof value);
                }
        };
        // Every report regroups a multi-solid member into a new compound
        // (eval_interference_member_shape): name it by its solids.
        if (shape.ShapeType() == TopAbs_COMPOUND)
            for (TopoDS_Iterator it(shape); it.More(); it.Next()) add(it.Value());
        else
            add(shape);
        return key;
    }
};

// Pairwise interference report over a list of named (name, shape) members — the shared core
// of engine/doc/evaluate.py::interference (kernel.py::_fit_report). Pairwise overlap
// (BRepAlgoAPI_Common volume) + clearance (BRepExtrema min distance), per-part bbox.
// ok iff every member/pair was checked and nothing interferes. Failures are evidence,
// not zero volume/distance; pairs_checked counts classified pairs, not candidates.
// `include_coincident` (B4, default false) additionally classifies a near-zero-clearance
// pair (common volume < eps AND DistShapeShape distance <= 1e-6) as a `contacts` entry
// instead of a `clearances` one (SW-parity "coincident faces" gap, docs/SW_PARITY_SPEC.md).
// `min_clearance_mm` (B4, default 0) tags a `clearances` entry below it with
// `"warning":"below min clearance"`.
// Threshold mode (also used by motion) classifies requested clearance, not a
// complete minimum-distance table. Bounds are explicitly lower bounds; exact
// distance remains mandatory whenever clearance/contact cannot be decided by them.
// `clearance_rows` (0: all) lists only that many of the tightest clearances, besides every
// touching pair and every pair under or at the minimum clearance. Pairs whose boxes are
// further apart than those rows are counted as clear without being measured.
json interference_report(const std::vector<std::pair<std::string, TopoDS_Shape>>& members,
                         bool include_coincident = false, double min_clearance_mm = 0.0,
                         bool quick = false,
                         const std::vector<std::string>& component_ids = {},
                         bool include_overlap_mesh = true, bool classify_threshold = false,
                         InterferenceSweepCache* sweep_cache = nullptr,
                         const InterferenceBooleanOverrides* overrides = nullptr,
                         std::vector<TopoDS_Shape>* overlap_shapes = nullptr,
                         InterferenceMemo* memo = nullptr, std::size_t clearance_rows = 0) {
    const std::size_t n = members.size();
    // The cache is deliberately confined to motion's fixed, scalar threshold request.
    if (!classify_threshold || include_overlap_mesh || sweep_cache == nullptr ||
        sweep_cache->members.size() != n)
        sweep_cache = nullptr;
    constexpr double INTERFERENCE_EPS = 1e-3;
    constexpr double kCoincidentTol = 1e-6;
    constexpr double kClearanceTol = 1e-6;  // mm; distance/geometry tolerance band
    json parts = json::array();
    json geometry_failures = json::array();
    std::vector<Bnd_Box> boxes(n);
    std::vector<char> usable(n, 0);
    std::vector<std::string> identities(memo ? n : 0);
    if (memo)
        memo->begin(json{include_coincident, min_clearance_mm, quick, classify_threshold}.dump());
    auto component_id = [&](std::size_t i) -> std::string {
        return i < component_ids.size() ? component_ids[i] : members[i].first;
    };
    std::vector<const InterferenceMemo::Member*> remembered(n, nullptr);
    for (std::size_t i = 0; memo && i < n; ++i) {
        if (members[i].second.IsNull()) continue;
        identities[i] = InterferenceMemo::identity(members[i].second);
        const auto found = memo->members.find(identities[i]);
        if (found != memo->members.end()) remembered[i] = &found->second;
    }
    std::vector<json> part_rows(n);
    std::vector<double> volumes(n, 0.0);
    // Each member is read on its own; the shared report and memory are written afterwards.
    chudware::pool::shared().parallel_for(static_cast<int>(n), [&](int index) {
        const auto i = static_cast<std::size_t>(index);
        const TopoDS_Shape& shape = members[i].second;
        auto* cached = sweep_cache ? &sweep_cache->members[i] : nullptr;
        const bool geometry_reused = cached && cached->valid &&
            interference_rigid_shape(shape) &&
            interference_same_topology(cached->evaluated, shape);
        const InterferenceMemo::Member* known = remembered[i];
        const Bnd_Box* known_box =
            known && known->box[classify_threshold] ? &*known->box[classify_threshold] : nullptr;
        const bool checked = geometry_reused || known_box;
        json part = {{"name", members[i].first}, {"component", component_id(i)},
                     {"volume", nullptr}, {"bbox", nullptr}};
        std::string failure;
        try {
            if (shape.IsNull())
                failure = "missing_geometry";
            else if (!checked && !TopExp_Explorer(shape, TopAbs_SOLID).More())
                failure = "geometry_has_no_solids";
            else if (!checked && classify_threshold && !BRepCheck_Analyzer(shape).IsValid())
                failure = "invalid_geometry";
            else {
                double volume;
                if (geometry_reused)
                    volume = cached->volume;
                else if (known)
                    volume = known->volume;
                else {
                    GProp_GProps props;
                    BRepGProp::VolumeProperties(shape, props);
                    volume = std::abs(props.Mass());
                }
                // Rigid placement preserves validity and volume, but not the world AABB.
                // Never clean shared source topology: motion is an immutable snapshot.
                if (geometry_reused && interference_same_transform(
                        cached->evaluated.Location().Transformation(), shape.Location().Transformation()))
                    boxes[i] = cached->box;
                else if (known_box)
                    boxes[i] = *known_box;
                else
                    boxes[i] = ::geom::optimal_box(shape, classify_threshold);
                if (!std::isfinite(volume) || volume <= 0.0)
                    failure = "invalid_geometry_volume";
                else if (boxes[i].IsVoid() || boxes[i].IsOpen())
                    failure = "invalid_geometry_bounds";
                else {
                    double xa, ya, za, xb, yb, zb;
                    boxes[i].Get(xa, ya, za, xb, yb, zb);
                    if (!std::isfinite(xa) || !std::isfinite(ya) || !std::isfinite(za) ||
                        !std::isfinite(xb) || !std::isfinite(yb) || !std::isfinite(zb))
                        failure = "nonfinite_geometry_bounds";
                    else {
                        part["volume"] = volume;
                        part["bbox"] = {{"min", {xa, ya, za}}, {"max", {xb, yb, zb}},
                                        {"size", {xb - xa, yb - ya, zb - za}}};
                        usable[i] = 1;
                        volumes[i] = volume;
                        if (cached) {
                            cached->evaluated = shape;
                            cached->volume = volume;
                            cached->box = boxes[i];
                            cached->valid = interference_rigid_shape(shape);
                        }
                    }
                }
            }
        } catch (const Standard_Failure&) {
            failure = "geometry_evaluation_failed";
        } catch (const std::exception&) {
            failure = "geometry_evaluation_failed";
        }
        if (!failure.empty()) {
            if (cached) cached->valid = false;
            part["reason"] = failure;
        }
        part_rows[i] = std::move(part);
    });
    for (std::size_t i = 0; i < n; ++i) {
        if (usable[i] && memo) {
            InterferenceMemo::Member& kept = memo->members[identities[i]];
            kept.shape = members[i].second;
            kept.box[classify_threshold] = boxes[i];
            kept.volume = volumes[i];
            kept.used = memo->report;
        }
        if (part_rows[i].contains("reason"))
            geometry_failures.push_back({{"name", members[i].first},
                                         {"component", component_id(i)},
                                         {"reason", part_rows[i]["reason"]}});
        parts.push_back(std::move(part_rows[i]));
    }

    // AABB separation is a conservative distance lower bound, not an exact gap.
    // Ordinary Evaluate retains its full distance table (or requested quick mode).
    const double quick_window_mm = std::max(10.0, min_clearance_mm * 2.0);
    json interferences = json::array();
    json clearances = json::array();
    json contacts = json::array();
    json pair_failures = json::array();
    std::size_t pairs_checked = 0;
    std::size_t pairs_reused = 0;
    // Built only for the members of a pair whose distance is measured.
    std::vector<std::unique_ptr<const ::geom::DistanceOperand>> operands(n);
    std::vector<std::once_flag> operand_once(n);
    auto operand_at = [&](std::size_t i) -> const ::geom::DistanceOperand& {
        std::call_once(operand_once[i], [&] {
            operands[i] = std::make_unique<const ::geom::DistanceOperand>(members[i].second);
        });
        return *operands[i];
    };
    // Each placed member's conservative solid bounds are shared by all its
    // candidate pairs, but only computed if its aggregate box overlaps another.
    std::vector<std::vector<InterferenceSolid>> solid_cache(n);
    std::vector<std::once_flag> solids_once(n);
    auto solids_at = [&](std::size_t i) -> const std::vector<InterferenceSolid>& {
        std::call_once(solids_once[i],
                       [&] { solid_cache[i] = interference_solids(members[i].second); });
        return solid_cache[i];
    };
    struct PairCandidate {
        std::size_t i, j, index;
    };
    struct PairOutcome {
        InterferenceKind kind = InterferenceKind::none;
        json row;  // the failure when kind is none
        TopoDS_Shape overlap;
        bool reused = false;
        std::optional<InterferenceOverlap> shared;  // measured here
        enum class Gap { known, open, beyond } gap = Gap::known;
        bool boundaries_only = false;  // how to measure an open gap
        double beyond = 0.0;  // the gap is larger than this, or was when a report left it open
    };
    // Whether only the tightest gaps are listed. The others need not be measured.
    const bool limited = clearance_rows != 0 && (n < 2 ? 0 : n * (n - 1) / 2) > clearance_rows;
    // Fills the row of a pair without an overlap, or returns nothing when the gap is larger than
    // `limit`.
    const auto measure_gap = [&](const PairCandidate& candidate, json& pair, bool boundaries_only,
                                 double limit = std::numeric_limits<double>::max())
        -> std::optional<InterferenceKind> {
        // For proven-disjoint solids the minimum set distance is on
        // their boundaries (also for hollow/multi-solid members).
        const double value = ::geom::minimum_distance(operand_at(candidate.i), operand_at(candidate.j),
                                                      boundaries_only, {}, limit);
        if (value > limit) return std::nullopt;
        pair["distance"] = value;
        if (classify_threshold) pair["distance_status"] = "exact";
        if (min_clearance_mm > 0.0) {
            pair["clearance_tolerance_mm"] = kClearanceTol;
            if (value < min_clearance_mm - kClearanceTol) {
                pair["clearance_status"] = "below";
                pair["warning"] = "below min clearance";
            } else if (value <= min_clearance_mm + kClearanceTol) {
                pair["clearance_status"] = "within_tolerance";
                pair["warning"] = "within min clearance tolerance";
            } else {
                pair["clearance_status"] = "above";
            }
        }
        return include_coincident && value <= kCoincidentTol ? InterferenceKind::contact
                                                             : InterferenceKind::clearance;
    };
    const auto check_pair = [&](const PairCandidate& candidate, bool again = false) -> PairOutcome {
        const std::size_t i = candidate.i, j = candidate.j;
        if (sweep_cache && usable[i] && usable[j]) {
            const auto& known = sweep_cache->pairs[candidate.index];
            if (known.result.is_null() && known.holds(members[i].second, members[j].second))
                return PairOutcome{known.kind, nullptr, {}, true};
        }
        json pair = {{"a", members[i].first}, {"b", members[j].first},
                     {"component_a", component_id(i)}, {"component_b", component_id(j)}};
        auto* cached = sweep_cache ? &sweep_cache->pairs[candidate.index] : nullptr;
        std::optional<InterferenceOverlap> measured;
        auto classified = [&](InterferenceKind kind, TopoDS_Shape overlap_shape = {}) {
            return PairOutcome{kind, std::move(pair), std::move(overlap_shape), false,
                               std::move(measured)};
        };
        auto fail = [&](const char* reason, const std::string& detail = std::string()) {
            if (cached) cached->kind = InterferenceKind::none;
            json failure = pair;
            failure["reason"] = reason;
            if (!detail.empty()) failure["detail"] = detail;
            return PairOutcome{InterferenceKind::none, std::move(failure)};
        };
        if (!usable[i] || !usable[j]) return fail("member_geometry_unavailable");
        if (memo) {
            const auto found = memo->pairs.find({identities[i], identities[j]});
            if (found != memo->pairs.end() && !(found->second.beyond > 0.0 && (again || !limited))) {
                const InterferenceMemo::Pair& known = found->second;
                json row = known.row;
                row.update(pair);  // a member may have been renamed since
                if (include_overlap_mesh && static_cast<InterferenceKind>(known.kind) == InterferenceKind::interference)
                    row["overlap_mesh"] = eval_overlap_mesh(known.overlap);
                PairOutcome outcome{static_cast<InterferenceKind>(known.kind), std::move(row),
                                    known.overlap, true};
                if (known.beyond > 0.0) {
                    outcome.gap = PairOutcome::Gap::open;
                    outcome.beyond = known.beyond;
                }
                return outcome;
            }
        }
        if (cached && cached->holds(members[i].second, members[j].second)) {
            json reused = cached->result;
            reused.update(pair);
            reused["reused"] = true;
            return PairOutcome{cached->kind, std::move(reused), {}, true};
        }
        auto remember = [&](InterferenceKind kind) {
            // A study lists no gap that is large enough, so it needs no row for one.
            if (sweep_cache && kind == InterferenceKind::clearance && !pair.contains("warning"))
                pair = nullptr;
            if (!cached || !interference_rigid_shape(members[i].second) ||
                !interference_rigid_shape(members[j].second)) return;
            cached->a = members[i].second;
            cached->b = members[j].second;
            cached->relative = InterferenceSweepCache::relative_placement(cached->a, cached->b);
            cached->result = pair;
            cached->kind = kind;
        };
        const double gap_lb = boxes[i].Distance(boxes[j]);
        // Threshold members were validated above and their bounds include
        // geometric tolerances. Positive separation therefore excludes both
        // intersection and containment without another solid classifier.
        bool boundary_distance_safe = classify_threshold && gap_lb > 0.0;
        double overlap = 0.0;
        TopoDS_Shape common_shape;
        gp_XYZ overlap_moment(0.0, 0.0, 0.0);  // volume-weighted centroid sum
        const auto use = [&](const InterferenceOverlap& found) {
            overlap = found.volume;
            common_shape = found.shape;
            overlap_moment = found.moment;
            pair.update(found.how);
            boundary_distance_safe = classify_threshold && found.nothing;
        };
        const auto shared = memo ? memo->shared.find({identities[i], identities[j]})
                                 : decltype(memo->shared.end()){};
        if (gap_lb <= 0.0 && memo && shared != memo->shared.end()) {
            use(shared->second.overlap);
        } else if (gap_lb <= 0.0) {
            InterferenceOverlap found;
            InterferenceFallbackBudget fallback;
            if (overrides) {
                fallback.seconds_left = overrides->retry_seconds;
                fallback.exact_seconds_left = overrides->exact_seconds;
            }
            std::string phase = "member a constituent bounds";
            try {
                const auto& solids_a = solids_at(i);
                phase = "member b constituent bounds";
                const auto& solids_b = solids_at(j);
                std::vector<InterferenceSolid> occupied;
                InterferenceApart apart;
                geom::LineMeshes line_meshes;
                std::string reason, detail;
                bool warnings = false, found_solid = false;
                // Set when a Common that reported success has lost material.
                bool lost = false;
                for (std::size_t a = 0; a < solids_a.size() && reason.empty() && !lost; ++a) {
                    for (std::size_t b = 0; b < solids_b.size() && reason.empty() && !lost; ++b) {
                        if (solids_a[a].box.IsOut(solids_b[b].box) ||
                            apart(solids_a[a], solids_b[b])) continue;
                        const std::string constituents =
                            "constituent solids a=" + std::to_string(a + 1) + " (" +
                            members[i].first + "), b=" + std::to_string(b + 1) + " (" +
                            members[j].first + ")";
                        phase = constituents + "; first operand = a, second operand = b";
                        const bool outward = solids_a[a].detail->outward(solids_a[a].shape) &&
                                             solids_b[b].detail->outward(solids_b[b].shape);
                        TopoDS_Shape common;
                        if (!interference_near_common(solids_a[a], solids_b[b], common, fallback,
                                                      outward, overrides != nullptr) &&
                            !interference_boolean_with_fallback<BRepAlgoAPI_Common>(
                                "Common", solids_a[a].shape, solids_b[b].shape,
                                common, warnings, reason, detail, fallback, true, outward,
                                overrides ? overrides->common : nullptr,
                                overrides ? overrides->retry : nullptr))
                            break;
                        if (geom::corrected_common_volume(solids_a[a].shape, solids_b[b].shape,
                                                          common, solids_a[a].faces,
                                                          solids_b[b].faces, &line_meshes)) {
                            lost = true;
                            detail = "Common lost material that both solids hold";
                            break;
                        }
                        TopTools_IndexedMapOfShape common_solids;
                        TopExp::MapShapes(common, TopAbs_SOLID, common_solids);
                        found_solid = found_solid || common_solids.Extent() > 0;
                        for (int k = 1; k <= common_solids.Extent() && reason.empty(); ++k) {
                            std::vector<InterferenceSolid> pending;
                            pending.push_back(interference_solid(common_solids.FindKey(k)));
                            const auto with_faces = [](InterferenceSolid& piece) {
                                if (piece.faces.empty())
                                    piece.faces = interference_face_boxes(piece.shape);
                            };
                            // Successive pairwise intersections may cover the same
                            // material when either member contains overlapping solids.
                            // Subtract the already-counted, disjoint pieces before
                            // appending, never Boolean an overlapping compound as a whole.
                            for (InterferenceSolid& prior : occupied) {
                                if (pending.empty() || !reason.empty()) break;
                                std::vector<InterferenceSolid> remaining;
                                remaining.reserve(pending.size());
                                for (InterferenceSolid& candidate : pending) {
                                    if (candidate.box.IsOut(prior.box)) {
                                        remaining.push_back(std::move(candidate));
                                        continue;
                                    }
                                    // Pieces that are apart have nothing to subtract.
                                    with_faces(candidate);
                                    with_faces(prior);
                                    if (!overrides && InterferenceApart()(candidate, prior)) {
                                        remaining.push_back(std::move(candidate));
                                        continue;
                                    }
                                    phase = constituents + "; deduplicating overlap, first "
                                            "operand = new overlap piece, second operand = "
                                            "earlier overlap piece";
                                    TopoDS_Shape residue;
                                    if (!interference_boolean_with_fallback<BRepAlgoAPI_Cut>(
                                            "Overlap deduplication Cut", candidate.shape,
                                            prior.shape, residue, warnings, reason, detail,
                                            fallback, false, false,
                                            overrides ? overrides->cut : nullptr,
                                            overrides ? overrides->retry : nullptr))
                                        break;
                                    TopTools_IndexedMapOfShape residual_solids;
                                    TopExp::MapShapes(residue, TopAbs_SOLID, residual_solids);
                                    for (int r = 1; r <= residual_solids.Extent(); ++r)
                                        remaining.push_back(interference_solid(
                                            residual_solids.FindKey(r)));
                                }
                                pending = std::move(remaining);
                            }
                            if (reason.empty())
                                occupied.insert(occupied.end(),
                                    std::make_move_iterator(pending.begin()),
                                    std::make_move_iterator(pending.end()));
                        }
                    }
                }
                std::optional<double> by_lines;
                if ((!reason.empty() || lost) && (!overrides || overrides->lines))
                    by_lines = geom::shared_volume_by_lines(members[i].second, members[j].second,
                                                            &line_meshes);
                if (!by_lines && (!reason.empty() || lost))
                    return fail(lost ? "boolean_failed" : reason.c_str(), phase + ": " + detail);
                phase = "overlap volume";
                if (by_lines) {
                    occupied.clear();
                    found.volume = *by_lines;
                    fallback.common = fallback.cut = fallback.extrema = fallback.clipped = false;
                    found.how["method"] = "lines";
                    found.how["approximate"] = true;
                    found.how["volume_approximate"] = true;
                }
                for (const InterferenceSolid& piece : occupied) {
                    GProp_GProps props;
                    BRepGProp::VolumeProperties(piece.shape, props);
                    const double mass = std::abs(props.Mass());
                    found.volume += mass;
                    found.moment += props.CentreOfMass().XYZ() * mass;
                }
                if (!std::isfinite(found.volume)) {
                    return fail("overlap_volume_nonfinite", phase);
                }
                if (fallback.common || fallback.cut) {
                    found.how["method"] = fallback.common && fallback.cut
                        ? "fallback_fuzzy_common_and_cut"
                        : fallback.common ? "fallback_fuzzy_common" : "fallback_fuzzy_cut";
                    found.how["approximate"] = true;
                    found.how["volume_approximate"] = true;
                    found.how["fuzzy_tolerance_mm"] = fallback.tolerance;
                }
                if (fallback.extrema) {
                    if (!found.how.contains("method"))
                        found.how["method"] = "fallback_extrema_disjoint";
                    found.how["fallback_extrema_disjoint"] = true;
                }
                if (fallback.clipped) {
                    if (!found.how.contains("method")) found.how["method"] = "clipped_common";
                    found.how["clipped_common"] = true;
                }
                if (found.volume > INTERFERENCE_EPS && !occupied.empty()) {
                    if (occupied.size() == 1) {
                        found.shape = occupied.front().shape;
                    } else {
                        BRep_Builder builder;
                        TopoDS_Compound combined;
                        builder.MakeCompound(combined);
                        for (const InterferenceSolid& piece : occupied)
                            builder.Add(combined, piece.shape);
                        found.shape = combined;
                    }
                }
                // A tiny contained solid still has zero set distance. Only a
                // warning-free result with no solid from any constituent
                // Common proves boundary-only distance is safe.
                found.nothing = found.volume == 0.0 && !warnings && !found_solid &&
                                !fallback.common && !fallback.cut;
                use(found);
                if (memo) measured = std::move(found);
            } catch (const Standard_Failure& e) {
                return fail("boolean_or_volume_failed", phase + ": " +
                     (e.GetMessageString() ? e.GetMessageString() : "OCCT exception"));
            } catch (const std::exception& e) {
                return fail("boolean_or_volume_failed", phase + ": " + e.what());
            }
        }
        if (overlap > INTERFERENCE_EPS) {
            pair["volume"] = overlap;
            pair["overlap_volume_mm3"] = overlap;
            // Remembered without the overlap's world location: motion reuses a pair at
            // another pose of the same relative placement, where the location moves.
            remember(InterferenceKind::interference);
            // Where the overlap is, so a clash list says which rods or bosses to move
            // without the caller rebuilding both recipes (the hand assembly's 0.13 mm3
            // ring/little metacarpal clash had only a volume).
            if (!common_shape.IsNull()) {
                json bbox = eval_overlap_bbox(common_shape);
                if (bbox.size() == 2) pair["overlap_bbox"] = std::move(bbox);
            }
            const gp_XYZ centre = overlap_moment / overlap;
            if (!common_shape.IsNull() && std::isfinite(centre.X()) && std::isfinite(centre.Y()) &&
                std::isfinite(centre.Z()))
                pair["overlap_centroid"] = json::array({centre.X(), centre.Y(), centre.Z()});
            if (include_overlap_mesh) pair["overlap_mesh"] = eval_overlap_mesh(common_shape);
            return classified(InterferenceKind::interference, common_shape);
        } else if (classify_threshold &&
                   (min_clearance_mm <= 0.0 || gap_lb > min_clearance_mm + kClearanceTol) &&
                   (!include_coincident || gap_lb > kCoincidentTol)) {
            // An overlapping AABB reaches here only after a completed Common
            // proved no interfering volume. With no clearance/contact request,
            // that classification is complete even for nearly touching faces.
            // Overlapping boxes bound the gap by 0 mm, which says nothing: name the
            // pair as overlap-free with its gap not measured rather than "0 mm".
            if (gap_lb > 0.0) {
                pair["distance_lower_bound_mm"] = gap_lb;
                pair["distance_status"] = "lower_bound";
            } else {
                pair["distance_status"] = "not_measured";
            }
            if (min_clearance_mm > 0.0) {
                pair["clearance_tolerance_mm"] = kClearanceTol;
                pair["clearance_status"] = "above";
            }
            remember(InterferenceKind::clearance);
            return classified(InterferenceKind::clearance);
        } else if (!classify_threshold && quick && gap_lb > quick_window_mm) {
            pair["distance"] = gap_lb;
            pair["approx"] = true;
            if (min_clearance_mm > 0.0) {
                pair["clearance_tolerance_mm"] = kClearanceTol;
                pair["clearance_status"] = "above";
            }
            remember(InterferenceKind::clearance);
            return classified(InterferenceKind::clearance);
        } else {
            if (limited && !cached) {
                PairOutcome open = classified(InterferenceKind::clearance);
                open.gap = PairOutcome::Gap::open;
                open.boundaries_only = boundary_distance_safe;
                return open;
            }
            try {
                const auto kind = measure_gap(candidate, pair, boundary_distance_safe);
                if (!kind) return fail("distance_invalid");
                remember(*kind);
                return classified(*kind);
            } catch (const Standard_Failure&) {
                return fail("distance_failed");
            } catch (const std::exception&) {
                return fail("distance_failed");
            }
        }
    };

    std::vector<PairCandidate> candidates;
    candidates.reserve(n < 2 ? 0 : n * (n - 1) / 2);
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = i + 1; j < n; ++j) candidates.push_back({i, j, candidates.size()});
    // The pairs are independent and only read the members (every Boolean is non-destructive),
    // so they run on the pool; the report keeps the pair order.
    std::vector<PairOutcome> outcomes;
    // Tightest clearances not yet listed for another reason, by gap and then pair order.
    std::vector<std::pair<double, std::size_t>> tightest_rows;
    const double always_mm = std::max(kCoincidentTol, min_clearance_mm + kClearanceTol);
    const auto row_gap = [](const json& row) {
        for (const char* key : {"distance", "distance_lower_bound_mm"})
            if (const auto it = row.find(key); it != row.end() && it->is_number())
                return it->get<double>();
        return std::numeric_limits<double>::infinity();
    };
    // Measures the gaps that were left open, those that are surely small first: once enough are
    // known, another one only has to be proven larger than the last that is listed.
    const auto measure_open = [&](std::size_t first, std::size_t last) {
        std::mutex lock;
        std::multiset<double> tightest;
        const auto add = [&](double gap) {
            if (!(gap > always_mm)) return;
            tightest.insert(gap);
            if (tightest.size() > clearance_rows) tightest.erase(std::prev(tightest.end()));
        };
        for (const auto& [gap, pair] : tightest_rows) add(gap);
        struct Open {
            ::geom::DistanceBounds bounds;
            std::size_t k;
        };
        std::vector<Open> open;
        for (std::size_t k = first; k < last; ++k) {
            if (outcomes[k].gap == PairOutcome::Gap::open) open.push_back({{outcomes[k].beyond}, k});
            else if (outcomes[k].kind == InterferenceKind::clearance) add(row_gap(outcomes[k].row));
        }
        chudware::pool::shared().parallel_for(static_cast<int>(open.size()), [&](int index) {
            auto& [bounds, k] = open[index];
            try {
                if (!outcomes[k].reused)
                    bounds = ::geom::distance_bounds(operand_at(candidates[k].i), operand_at(candidates[k].j));
            } catch (const Standard_Failure&) {
            } catch (const std::exception&) {
            }
        });
        // So many pairs are surely listed with a gap of at most this.
        std::vector<double> at_most(tightest.begin(), tightest.end());
        for (const Open& pair : open)
            if (pair.bounds.at_least > always_mm) at_most.push_back(pair.bounds.at_most);
        std::sort(at_most.begin(), at_most.end());
        const double enough = at_most.size() < clearance_rows ? std::numeric_limits<double>::max()
                                                              : at_most[clearance_rows - 1];
        // Parts around or inside each other take the longest search: last.
        std::sort(open.begin(), open.end(), [](const Open& a, const Open& b) {
            const bool a_apart = a.bounds.at_least > 0.0, b_apart = b.bounds.at_least > 0.0;
            return a_apart != b_apart ? a_apart
                                      : std::pair(a.bounds.at_least, a.k) < std::pair(b.bounds.at_least, b.k);
        });
        double enough_now = enough;
        const auto measure = [&](int index) {
            const std::size_t k = open[index].k;
            PairOutcome& outcome = outcomes[k];
            if (outcome.gap == PairOutcome::Gap::beyond) outcome.gap = PairOutcome::Gap::open;
            double limit = enough_now;
            {
                std::lock_guard<std::mutex> guard(lock);
                if (tightest.size() >= clearance_rows) limit = std::min(limit, *tightest.rbegin());
            }
            // A gap as large as the last one listed still counts: the pair order decides.
            if (limit < std::numeric_limits<double>::max()) limit += kClearanceTol;
            if (outcome.reused && limit > outcome.beyond) outcome = check_pair(candidates[k], true);
            if (outcome.gap != PairOutcome::Gap::open) return;
            const auto fail = [&](const char* reason) {
                outcome.kind = InterferenceKind::none;
                outcome.gap = PairOutcome::Gap::known;
                outcome.row["reason"] = reason;
            };
            try {
                const auto kind = outcome.reused ? std::nullopt
                                                 : measure_gap(candidates[k], outcome.row,
                                                               outcome.boundaries_only, limit);
                if (!kind && limit == std::numeric_limits<double>::max())
                    return fail("distance_invalid");
                outcome.gap = kind ? PairOutcome::Gap::known : PairOutcome::Gap::beyond;
                if (!kind) {
                    if (!outcome.reused) outcome.beyond = limit;
                    return;
                }
                outcome.kind = *kind;
            } catch (const Standard_Failure&) {
                return fail("distance_failed");
            } catch (const std::exception&) {
                return fail("distance_failed");
            }
            std::lock_guard<std::mutex> guard(lock);
            add(row_gap(outcome.row));
        };
        const auto pairs = static_cast<int>(open.size());
        chudware::pool::shared().parallel_for(pairs, measure);
        // A pair counted above could not be measured: another one may take its row.
        if (enough < std::numeric_limits<double>::max() && tightest.size() < clearance_rows) {
            enough_now = std::numeric_limits<double>::max();
            chudware::pool::shared().parallel_for(pairs, measure);
        }
    };
    const auto check_from = [&](std::size_t first, std::size_t last) {
        outcomes.resize(last);
        chudware::pool::shared().parallel_for(static_cast<int>(last - first), [&](int k) {
            outcomes[first + k] = check_pair(candidates[first + k]);
        });
        // The retry budget is wall time: a pair that ran out of it beside others gets the
        // whole machine before it is reported as unresolved.
        for (std::size_t k = first; k < last && candidates.size() > 1; ++k)
            if (outcomes[k].kind == InterferenceKind::none &&
                outcomes[k].row.value("reason", std::string()) == "pair_timeout")
                outcomes[k] = check_pair(candidates[k]);
        if (limited) measure_open(first, last);
    };
    std::size_t pairs_far = 0;
    if (!limited) {
        check_from(0, candidates.size());
    } else {
        // Nearest boxes first, until no pair left can be among the rows. A box may leave out
        // the tolerance of its shape.
        std::vector<double> slack(n, 0.0);
        for (std::size_t i = 0; i < n; ++i)
            if (usable[i])
                for (const TopAbs_ShapeEnum kind : {TopAbs_FACE, TopAbs_EDGE, TopAbs_VERTEX})
                    slack[i] = std::max(slack[i], BRep_Tool::MaxTolerance(members[i].second, kind));
        std::vector<double> apart(candidates.size());
        for (const PairCandidate& pair : candidates)
            apart[pair.index] = usable[pair.i] && usable[pair.j]
                ? boxes[pair.i].Distance(boxes[pair.j]) - slack[pair.i] - slack[pair.j] : -1.0;
        std::sort(candidates.begin(), candidates.end(), [&](const auto& a, const auto& b) {
            return std::pair(apart[a.index], a.index) < std::pair(apart[b.index], b.index);
        });
        constexpr std::size_t kBatch = 256;
        std::size_t done = 0;
        while (done < candidates.size()) {
            const double limit = tightest_rows.size() < clearance_rows
                ? std::numeric_limits<double>::infinity()
                : std::max(always_mm, tightest_rows.back().first);
            const std::size_t end = std::min(done + kBatch, candidates.size());
            std::size_t last = done;
            while (last < end && apart[candidates[last].index] <= limit) ++last;
            if (last == done) break;
            check_from(done, last);
            for (; done < last; ++done) {
                if (outcomes[done].kind != InterferenceKind::clearance ||
                    outcomes[done].gap == PairOutcome::Gap::beyond) continue;
                const double gap = row_gap(outcomes[done].row);
                if (gap > always_mm) tightest_rows.emplace_back(gap, candidates[done].index);
            }
            std::sort(tightest_rows.begin(), tightest_rows.end());
            if (tightest_rows.size() > clearance_rows) tightest_rows.resize(clearance_rows);
        }
        pairs_far = candidates.size() - done;
        pairs_checked += pairs_far;
        candidates.resize(done);
        // Back in pair order.
        std::vector<std::size_t> order(done);
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            return candidates[a].index < candidates[b].index;
        });
        std::vector<PairCandidate> sorted_candidates;
        std::vector<PairOutcome> sorted_outcomes;
        for (const std::size_t k : order) {
            sorted_candidates.push_back(candidates[k]);
            sorted_outcomes.push_back(std::move(outcomes[k]));
        }
        candidates.swap(sorted_candidates);
        outcomes.swap(sorted_outcomes);
    }
    std::size_t clearances_unlisted = pairs_far;
    for (std::size_t k = 0; k < candidates.size(); ++k) {
        PairOutcome& outcome = outcomes[k];
        if (outcome.kind == InterferenceKind::none) {
            pair_failures.push_back(std::move(outcome.row));
            continue;
        }
        ++pairs_checked;
        pairs_reused += outcome.reused;
        if (memo) {
            const std::size_t i = candidates[k].i, j = candidates[k].j;
            const std::pair key{identities[i], identities[j]};
            if (outcome.shared)
                memo->shared[key] = {members[i].second, members[j].second,
                                     std::move(*outcome.shared), {}, memo->report};
            else if (const auto known = memo->shared.find(key); known != memo->shared.end())
                known->second.used = memo->report;
            InterferenceMemo::Pair& kept = memo->pairs[key];
            if (!outcome.reused) {
                kept = {members[i].second, members[j].second, outcome.overlap, outcome.row,
                        static_cast<int>(outcome.kind),
                        outcome.gap == PairOutcome::Gap::beyond ? outcome.beyond : 0.0};
                kept.row.erase("overlap_mesh");
            }
            kept.used = memo->report;
        }
        if (outcome.kind == InterferenceKind::interference) {
            interferences.push_back(std::move(outcome.row));
            if (overlap_shapes) overlap_shapes->push_back(outcome.overlap);
        } else if (outcome.kind == InterferenceKind::contact) {
            contacts.push_back(std::move(outcome.row));
        } else if (outcome.gap == PairOutcome::Gap::beyond) {
            ++clearances_unlisted;
        } else if (limited && [&] {
                       const double gap = row_gap(outcome.row);
                       return gap > always_mm &&
                              !std::binary_search(tightest_rows.begin(), tightest_rows.end(),
                                                  std::pair(gap, candidates[k].index));
                   }()) {
            ++clearances_unlisted;
        } else if (!outcome.row.is_null()) {
            clearances.push_back(std::move(outcome.row));
        }
    }
    if (memo) memo->end();

    const bool complete = n > 0 && geometry_failures.empty() && pair_failures.empty();
    std::string summary;
    if (!complete) {
        summary = "Interference check incomplete: " + std::to_string(geometry_failures.size()) +
                  " geometry failure(s), " + std::to_string(pair_failures.size()) +
                  " failed pair(s); " + std::to_string(interferences.size()) +
                  " known interfering pair(s).";
        // Name the first failure: the caller should not need a second call to learn which. A part
        // without usable geometry fails all its pairs, so it comes before them.
        if (!geometry_failures.empty()) {
            const json& first = geometry_failures.front();
            summary += " First geometry failure: " + first.value("name", std::string()) + " (" +
                       first.value("reason", std::string()) +
                       "), so none of its pairs could be checked; repair that part first.";
        }
        const auto pair = std::find_if(pair_failures.begin(), pair_failures.end(), [](const json& f) {
            return f.value("reason", std::string()) != "member_geometry_unavailable";
        });
        if (pair != pair_failures.end())
            summary += " First failed pair: " + pair->value("a", std::string()) + "<->" +
                       pair->value("b", std::string()) + " (" +
                       pair->value("reason", std::string()) + "); pair_failures[].detail "
                       "says where and why.";
    } else if (!interferences.empty()) {
        const auto biggest = std::max_element(interferences.begin(), interferences.end(),
            [](const json& a, const json& b) {
                return a["volume"].get<double>() < b["volume"].get<double>();
            });
        char buf[160];
        std::snprintf(buf, sizeof(buf), "%zu interfering pair(s); largest %s<->%s = %.1f mm^3",
                      interferences.size(), (*biggest)["a"].get<std::string>().c_str(),
                      (*biggest)["b"].get<std::string>().c_str(),
                      (*biggest)["volume"].get<double>());
        summary = buf;
    } else if (classify_threshold) {
        if (n < 2) {
            summary = "No body pairs to check (1 body).";
        } else {
            // Name the outcome here: the report has no separate warnings list to point to.
            std::size_t below = 0, band = 0;
            for (const json* rows : {&clearances, &contacts})
                for (const json& pair : *rows) {
                    const std::string status = pair.value("clearance_status", std::string());
                    below += status == "below";
                    band += status == "within_tolerance";
                }
            summary = "No volumetric interference.";
            if (min_clearance_mm > 0.0)
                summary += " " + std::to_string(below) + " pair(s) below the minimum clearance, " +
                           std::to_string(band) + " within its tolerance band "
                           "(clearance_status on each clearance/contact).";
            summary += " Exact minimum gaps not computed for every pair.";
        }
    } else if (!clearances.empty()) {
        const auto tightest = std::min_element(clearances.begin(), clearances.end(),
            [](const json& a, const json& b) {
                return a["distance"].get<double>() < b["distance"].get<double>();
            });
        char buf[160];
        std::snprintf(buf, sizeof(buf), "No interference. Tightest gap %s<->%s = %.2f mm",
                      (*tightest)["a"].get<std::string>().c_str(),
                      (*tightest)["b"].get<std::string>().c_str(),
                      (*tightest)["distance"].get<double>());
        summary = buf;
        // A 0.00 mm "gap" is a touching pair, not clearance: say so, since without
        // include_coincident it stays in `clearances` and `contacts` is empty.
        std::size_t touching = 0;
        for (const json& pair : clearances)
            if (!pair.value("approx", false) && pair.contains("distance") &&
                pair["distance"].is_number() && pair["distance"].get<double>() <= kCoincidentTol)
                ++touching;
        if (touching)
            summary += "; " + std::to_string(touching) + " pair(s) TOUCH (zero gap) — pass "
                       "include_coincident:true to list them as contacts";
    } else
        summary = n < 2 ? "No body pairs to check (1 body)." : "No interference detected.";
    if (min_clearance_mm > 0.0) {
        std::size_t uncertain = 0;
        for (const auto* rows : {&clearances, &contacts})
            for (const json& pair : *rows)
                if (pair.value("clearance_status", std::string()) == "within_tolerance") ++uncertain;
        if (uncertain)
            summary += " " + std::to_string(uncertain) +
                       " pair(s) are within 0.000001 mm of the clearance threshold (uncertain).";
    }
    const std::size_t clearances_total = clearances.size() + clearances_unlisted;
    return {{"ok", complete && interferences.empty()}, {"complete", complete},
            {"clearances_total", clearances_total},
            {"summary", summary}, {"pairs_checked", pairs_checked},
            {"pairs_reused", pairs_reused},
            {"clearance_mode", classify_threshold ? "threshold" : "exact"},
            {"clearance_tolerance_mm", min_clearance_mm > 0.0 ? json(kClearanceTol) : json(nullptr)},
            {"pairs_total", n < 2 ? 0 : n * (n - 1) / 2},
            {"pair_failures", std::move(pair_failures)},
            {"geometry_failures", std::move(geometry_failures)}, {"parts", std::move(parts)},
            {"interferences", std::move(interferences)}, {"clearances", std::move(clearances)},
            {"contacts", std::move(contacts)}};
}

namespace {
bool interference_injected_failure(const char*, const TopoDS_Shape&, const TopoDS_Shape&,
                                   TopoDS_Shape&, bool&, std::string& reason,
                                   std::string& detail, double,
                                   const Handle(SelfIntersectBudget)&) {
    reason = "boolean_failed";
    detail = "injected Boolean failure";
    return false;
}
}  // namespace

// Test-only, in-process seam: exercise report assembly after a deterministic kernel
// failure without process-global switches or changing the RPC's contract.
json interference_report_with_injected_failure_for_testing(
    const TopoDS_Shape& a, const TopoDS_Shape& b, bool threshold, bool coincident,
    bool fail_common, bool fail_cut, bool fail_retries, double retry_seconds,
    double exact_seconds) {
    InterferenceBooleanOverrides overrides;
    if (fail_common) overrides.common = &interference_injected_failure;
    if (fail_cut) overrides.cut = &interference_injected_failure;
    if (fail_retries) overrides.retry = &interference_injected_failure;
    overrides.retry_seconds = retry_seconds;
    overrides.exact_seconds = exact_seconds;
    overrides.lines = !fail_common && !fail_cut && !fail_retries;
    return interference_report({{"a", a}, {"b", b}}, coincident, 0.0, false,
                               {}, true, threshold, nullptr, &overrides);
}

// Test-only: just the pair's own Common fails (as OCCT does at a contact it cannot
// classify) while every other Boolean, including the clip against the operand bounds, runs
// for real. Fuzzy retries fail as well, so a result can only come from the clipped Common.
json interference_report_with_unclipped_failure_for_testing(
    const TopoDS_Shape& a, const TopoDS_Shape& b, bool threshold) {
    InterferenceBooleanOverrides overrides;
    overrides.common = [&a, &b](const char* operation, const TopoDS_Shape& x,
                                const TopoDS_Shape& y, TopoDS_Shape& result, bool& warnings,
                                std::string& reason, std::string& detail, double fuzzy,
                                const Handle(SelfIntersectBudget)& budget) {
        if (x.IsSame(a) && y.IsSame(b))
            return interference_injected_failure(operation, x, y, result, warnings, reason,
                                                 detail, fuzzy, budget);
        return interference_boolean<BRepAlgoAPI_Common>(operation, x, y, result, warnings,
                                                        reason, detail, fuzzy, budget);
    };
    overrides.retry = &interference_injected_failure;
    return interference_report({{"a", a}, {"b", b}}, false, 0.0, false,
                               {}, true, threshold, nullptr, &overrides);
}

namespace {
json clearance_session_report(const std::string& doc_id, const json& params, bool removal) {
    DocLock lk;
    Session& s = require_session(doc_id);
    std::vector<geom::clearance::Member> members;
    json failures = json::array();
    bool failures_truncated = false;
    auto failure = [&](json item) {
        if (failures.size() < 256) failures.push_back(std::move(item));
        else failures_truncated = true;
    };
    auto add = [&](const std::string& id, const std::string& name, const TopoDS_Shape& shape) {
        for (auto& member : members) {
            if (member.id != id) continue;
            if (member.shape.IsNull() || shape.IsNull()) {
                member.shape.Nullify();
                return;
            }
            BRep_Builder builder;
            TopoDS_Compound compound;
            builder.MakeCompound(compound);
            builder.Add(compound, member.shape);
            builder.Add(compound, shape);
            member.shape = compound;
            return;
        }
        members.push_back({id, name, shape});
    };
    if (s.is_assembly()) {
        ensure_assembly_current(s);
        if (!s.asm_result) {
            failure({{"reason", "assembly_result_unavailable"}});
        } else {
            for (const auto& body : s.asm_result->bodies) {
                TopoDS_Shape world;
                try { world = placed_world_shape(body, std::nullopt); }
                catch (const Standard_Failure&) {}
                add(body.component_id, body.name, world);
            }
            for (const auto& status : s.asm_result->component_status) {
                if (status.ok) continue;
                failure({{"component", status.id}, {"reason", status.error.value_or("component_build_failed")}});
                bool found = false;
                for (auto& m : members) if (m.id == status.id) { m.shape.Nullify(); found = true; }
                if (!found) add(status.id, status.id, TopoDS_Shape());
            }
            for (const auto& status : s.asm_result->feature_status)
                if (!status.ok) failure({{"feature", status.id}, {"reason", "assembly_feature_build_failed"}});
        }
    } else {
        const CompileResult& r = ensure_compiled(s);
        for (std::size_t i = 0; i < r.shapes.size(); ++i) {
            const std::string id = "b" + std::to_string(i + 1);
            add(id, id, r.shapes[i]);
        }
        for (const auto& status : r.statuses)
            if (!status.ok) failure({{"feature", status.id}, {"reason", "part_feature_build_failed"}});
    }
    if (members.empty()) failure({{"reason", "no_members"}});
    try {
        json result = removal ? geom::clearance::removal_report(members, params)
                              : geom::clearance::envelope_report(members, params);
        if (!failures.empty()) {
            result["ok"] = false;
            result["complete"] = false;
            for (auto& row : result["results"]) {
                row["status"] = "not_evaluated";
                if (removal && row["clear"] == true) row["clear"] = nullptr;
            }
        }
        result["source_failures"] = std::move(failures);
        result["source_failures_truncated"] = failures_truncated;
        return result;
    } catch (const std::invalid_argument& e) {
        throw OpError("invalid_op", e.what());
    }
}
}  // namespace

json doc_eval_removal_clearance(const std::string& doc_id, const json& params) {
    return clearance_session_report(doc_id, params, true);
}
json doc_eval_envelope_clearance(const std::string& doc_id, const json& params) {
    return clearance_session_report(doc_id, params, false);
}

// engine/doc/evaluate.py::interference via worker.py::_eval_interference.
//   part doc      -> members = every surviving body, names "b1".."bN" (AICM order).
//   assembly doc  -> members = WORLD-placed component bodies, names = component names (port of
//                    session.py::asm_world_bodies, explode=False). This mirrors the oracle's
//                    s.is_assembly branch — without it an assembly always reported "no interference"
//                    because compile_document(asm).shapes is empty.
// `params` (B4): see the interference_report doc comment for include_coincident/min_clearance_mm.
namespace {

// A point inside `face` (not on its boundary), from a few UV samples; false if none is.
bool interference_face_point(const TopoDS_Face& face, gp_Pnt& out) {
    try {
        double u0, u1, v0, v1;
        BRepTools::UVBounds(face, u0, u1, v0, v1);
        if (!std::isfinite(u0) || !std::isfinite(u1) || !std::isfinite(v0) || !std::isfinite(v1))
            return false;
        BRepAdaptor_Surface surface(face);
        static constexpr double kFractions[] = {0.5, 0.25, 0.75, 0.1, 0.9};
        for (double fu : kFractions)
            for (double fv : kFractions) {
                const gp_Pnt2d uv(u0 + fu * (u1 - u0), v0 + fv * (v1 - v0));
                BRepClass_FaceClassifier classifier(face, uv, Precision::Confusion());
                if (classifier.State() != TopAbs_IN) continue;
                out = surface.Value(uv.X(), uv.Y());
                return true;
            }
    } catch (const Standard_Failure&) {
    }
    return false;
}

// How far a point is at least from a face: its distance to the whole plane, cylinder, cone, sphere
// or torus, less the tolerance that the edges may lie off that. 0 for another surface.
class InterferenceFaceReach {
public:
    explicit InterferenceFaceReach(const TopoDS_Face& face) : surface_(face, Standard_False) {
        tolerance_ = BRep_Tool::Tolerance(face);
        for (TopExp_Explorer it(face, TopAbs_EDGE); it.More(); it.Next())
            tolerance_ = std::max(tolerance_, BRep_Tool::Tolerance(TopoDS::Edge(it.Current())));
        for (TopExp_Explorer it(face, TopAbs_VERTEX); it.More(); it.Next())
            tolerance_ = std::max(tolerance_, BRep_Tool::Tolerance(TopoDS::Vertex(it.Current())));
    }
    double operator()(const gp_Pnt& point) const { return to_surface(point) - tolerance_; }

private:
    double to_surface(const gp_Pnt& point) const {
        const auto along = [&](const gp_Ax3& at) {  // from the axis, and along it
            const gp_Vec to(at.Location(), point);
            const double height = to.Dot(gp_Vec(at.Direction()));
            return std::pair(to.Crossed(gp_Vec(at.Direction())).Magnitude(), height);
        };
        switch (surface_.GetType()) {
            case GeomAbs_Plane: return surface_.Plane().Distance(point);
            case GeomAbs_Sphere:
                return std::abs(point.Distance(surface_.Sphere().Location()) - surface_.Sphere().Radius());
            case GeomAbs_Cylinder:
                return std::abs(along(surface_.Cylinder().Position()).first - surface_.Cylinder().Radius());
            case GeomAbs_Cone: {
                const gp_Cone cone = surface_.Cone();
                const auto [out, height] = along(cone.Position());
                const double c = std::cos(cone.SemiAngle()), s = std::sin(cone.SemiAngle());
                return std::min(std::abs((out - cone.RefRadius()) * c - height * s),
                                std::abs((-out - cone.RefRadius()) * c - height * s));
            }
            case GeomAbs_Torus: {
                const gp_Torus torus = surface_.Torus();
                const auto [out, height] = along(torus.Position());
                return std::min(std::abs(std::hypot(out - torus.MajorRadius(), height) - torus.MinorRadius()),
                                std::abs(std::hypot(out + torus.MajorRadius(), height) - torus.MinorRadius()));
            }
            default: return 0.0;
        }
    }

    BRepAdaptor_Surface surface_;
    double tolerance_ = 0.0;
};

// 1-based TopExp indices of the faces of `member` that the overlap `common` lies on: each
// face of the common solid is part of a face of one operand (or both, where they touch).
std::set<int> interference_bounding_faces(const TopoDS_Shape& member, const TopoDS_Shape& common) {
    std::set<int> found;
    if (member.IsNull() || common.IsNull()) return found;
    try {
        Bnd_Box overlap_box;
        BRepBndLib::Add(common, overlap_box);
        overlap_box.Enlarge(1e-3);
        TopTools_IndexedMapOfShape faces;
        TopExp::MapShapes(member, TopAbs_FACE, faces);
        struct Nearby {
            int face;
            Bnd_Box box;
            InterferenceFaceReach reach;
        };
        std::vector<Nearby> nearby_faces;
        for (int k = 1; k <= faces.Extent(); ++k) {
            Bnd_Box box;
            BRepBndLib::Add(faces.FindKey(k), box);
            box.Enlarge(1e-3);
            if (!box.IsOut(overlap_box))
                nearby_faces.push_back({k, box, InterferenceFaceReach(TopoDS::Face(faces.FindKey(k)))});
        }
        TopTools_IndexedMapOfShape common_faces;
        TopExp::MapShapes(common, TopAbs_FACE, common_faces);
        for (int c = 1; c <= common_faces.Extent(); ++c) {
            gp_Pnt point;
            if (!interference_face_point(TopoDS::Face(common_faces.FindKey(c)), point)) continue;
            const TopoDS_Vertex vertex = BRepBuilderAPI_MakeVertex(point);
            for (const auto& [k, box, reach] : nearby_faces) {
                constexpr double kOn = 1e-4;
                if (found.count(k) || box.IsOut(point) || reach(point) > 2.0 * kOn) continue;
                BRepExtrema_DistShapeShape distance(vertex, faces.FindKey(k));
                if (distance.IsDone() && distance.Value() <= kOn) found.insert(k);
            }
        }
    } catch (const Standard_Failure&) {
    }
    return found;
}

}  // namespace

json doc_eval_interference(const std::string& doc_id, const json& params) {
    DocLock lk;
    Session& s = require_session(doc_id);
    std::string clearance_mode = "exact";
    if (params.contains("clearance_mode")) {
        if (!params["clearance_mode"].is_string())
            throw OpError("invalid_op", "clearance_mode must be 'exact' or 'threshold'");
        clearance_mode = params["clearance_mode"].get<std::string>();
        if (clearance_mode != "exact" && clearance_mode != "threshold")
            throw OpError("invalid_op", "clearance_mode must be 'exact' or 'threshold'");
    }

    std::vector<std::pair<std::string, TopoDS_Shape>> members;
    std::vector<std::string> component_ids;
    // Per member: its index in asm_result->bodies or the compile's shapes (npos: none).
    constexpr std::size_t kNoSource = static_cast<std::size_t>(-1);
    std::vector<std::size_t> sources;
    json source_failures = json::array();
    if (s.is_assembly()) {
        ensure_assembly_current(s);
        const AssemblyResult* ares = s.asm_result.get();
        if (ares) {
            for (const AsmBodyOut& body : ares->bodies) {
                // interference measures the REAL assembly: no explode offset (explode=False).
                TopoDS_Shape world;
                try {
                    world = placed_world_shape(body, std::nullopt);
                } catch (const Standard_Failure&) {
                    // Retain the member so the report records missing-geometry pairs.
                }
                members.emplace_back(body.name, eval_interference_member_shape(world));
                component_ids.push_back(body.component_id);
                sources.push_back(static_cast<std::size_t>(&body - ares->bodies.data()));
            }
            for (const auto& status : ares->component_status) {
                if (status.ok) continue;
                std::string name = status.id;
                for (const auto& component : s.doc["components"])
                    if (component.value("id", std::string()) == status.id)
                        name = component.value("name", status.id);
                source_failures.push_back({{"name", name}, {"component", status.id},
                    {"reason", status.error.value_or("component_build_failed")}});
                if (std::find(component_ids.begin(), component_ids.end(), status.id) ==
                    component_ids.end()) {
                    members.emplace_back(name, TopoDS_Shape());
                    component_ids.push_back(status.id);
                    sources.push_back(kNoSource);
                }
            }
            for (const auto& status : ares->feature_status)
                if (!status.ok)
                    source_failures.push_back({{"feature", status.id},
                                               {"reason", "assembly_feature_build_failed"}});
        }
    } else {
        const CompileResult& r = ensure_compiled(s);
        for (std::size_t i = 0; i < r.shapes.size(); ++i) {
            const std::string id = "b" + std::to_string(i + 1);
            members.emplace_back(id, eval_interference_member_shape(r.shapes[i]));
            component_ids.push_back(id);
            sources.push_back(i);
        }
        for (const auto& status : r.statuses)
            if (!status.ok)
                source_failures.push_back({{"feature", status.id},
                                           {"reason", "part_feature_build_failed"}});
    }
    // Optional exact-name scope. Reject unknown/malformed selectors rather than
    // silently narrowing a requested pair to a clean single-member result.
    json scope = {{"kind", "all"}, {"total_members", members.size()}};
    if (params.contains("members")) {
        const auto& requested = params["members"];
        if (!requested.is_array())
            throw OpError("invalid_op", "members must be an array of exact member names");
        if (!requested.empty()) {
            std::unordered_map<std::string, bool> keep;
            for (const auto& name : requested) {
                if (!name.is_string() || name.get_ref<const std::string&>().empty())
                    throw OpError("invalid_op", "members must contain nonempty member names");
                keep.emplace(name.get<std::string>(), false);
            }
            for (const auto& member : members) {
                const auto found = keep.find(member.first);
                if (found != keep.end()) found->second = true;
            }
            json unknown = json::array();
            for (const auto& entry : keep)
                if (!entry.second) unknown.push_back(entry.first);
            if (!unknown.empty()) {
                json available = json::array();
                for (const auto& member : members) available.push_back(member.first);
                throw OpError("unknown_member", "Interference scope contains unknown member names " +
                                                unknown.dump() + "; valid members: " + available.dump(),
                              {{"unknown", unknown}, {"available", available}});
            }
            scope["kind"] = "members";
            scope["requested_members"] = requested;
            std::vector<std::pair<std::string, TopoDS_Shape>> filtered;
            std::vector<std::string> filtered_ids;
            std::vector<std::size_t> filtered_sources;
            filtered.reserve(members.size());
            for (std::size_t i = 0; i < members.size(); ++i) {
                if (!keep.count(members[i].first)) continue;
                filtered.push_back(std::move(members[i]));
                filtered_ids.push_back(std::move(component_ids[i]));
                filtered_sources.push_back(sources[i]);
            }
            members.swap(filtered);
            component_ids.swap(filtered_ids);
            sources.swap(filtered_sources);
            json filtered_failures = json::array();
            for (auto& failure : source_failures)
                if (!failure.contains("name") || keep.count(failure["name"].get<std::string>()))
                    filtered_failures.push_back(std::move(failure));
            source_failures = std::move(filtered_failures);
        }
    }
    scope["checked_members"] = members.size();
    // An EMPTY document is the trap: `check_interference` on nothing "passes" and the
    // caller records a verified placement. A single body, or a `members`
    // filter that keeps one, is a legitimate no-pair result and stays ok:true with
    // pairs_checked = 0 so nobody mistakes it for a verification.
    if (members.empty())
        return json{{"ok", false}, {"reason", "insufficient_bodies"},
                    {"body_count", 0}, {"complete", false}, {"pairs_checked", 0},
                    {"clearance_mode", clearance_mode},
                    {"scope", scope},
                    {"pair_failures", json::array()}, {"geometry_failures", source_failures},
                    {"summary", "Interference requires bodies; this document has none."}};
    const bool include_coincident = params.contains("include_coincident") &&
                                    params["include_coincident"].is_boolean() &&
                                    params["include_coincident"].get<bool>();
    const double min_clearance_mm = params.contains("min_clearance_mm") &&
                                            params["min_clearance_mm"].is_number()
                                        ? params["min_clearance_mm"].get<double>() : 0.0;
    if (!std::isfinite(min_clearance_mm) || min_clearance_mm < 0.0)
        throw OpError("invalid_op", "min_clearance_mm must be finite and non-negative");
    // `quick` (asm-fea F4, default false = oracle-exact): approximate FAR clearances by
    // their bbox gap ("approx": true) so narration callers don't pay the all-pairs exact
    // distance pass on large assemblies. Fuzzy fallback volumes are marked approximate.
    const bool quick = params.contains("quick") && params["quick"].is_boolean() &&
                       params["quick"].get<bool>();
    // overlap_mesh is the viewport's red overlap preview (GUI evaluate dialog). Agents
    // read volumes and bboxes, and the meshes were ~290 KB of a 628 KB reply on a
    // 22-part assembly, so MCP passes include_overlap_mesh:false (and skips the
    // tessellation). Default stays true for the GUI.
    const bool include_overlap_mesh = !params.contains("include_overlap_mesh") ||
                                      !params["include_overlap_mesh"].is_boolean() ||
                                      params["include_overlap_mesh"].get<bool>();
    std::size_t clearance_rows = 0;
    if (params.contains("clearance_rows")) {
        const json& rows = params["clearance_rows"];
        if (!rows.is_number_integer() || rows.get<long long>() < 1)
            throw OpError("invalid_op", "clearance_rows must be a positive integer");
        clearance_rows = rows.get<std::size_t>();
    }
    std::vector<TopoDS_Shape> overlap_shapes;
    if (!s.interference_memo) s.interference_memo = std::make_shared<InterferenceMemo>();
    json report = interference_report(members, include_coincident, min_clearance_mm, quick,
                                      component_ids, include_overlap_mesh,
                                      clearance_mode == "threshold", nullptr, nullptr,
                                      &overlap_shapes, s.interference_memo.get(),
                                      clearance_rows);
    // The features on each side whose faces bound each overlap, so a clash names the two
    // bosses to move. Interfering pairs only; a member without owners (an imported body,
    // a non-native component) has no list.
    if (report.contains("interferences") && report["interferences"].is_array() &&
        report["interferences"].size() == overlap_shapes.size()) {
        std::map<std::string, std::size_t> by_name;
        for (std::size_t i = 0; i < members.size(); ++i)
            if (!by_name.emplace(members[i].first, i).second) by_name[members[i].first] = kNoSource;
        std::map<std::pair<int, int>, std::string> part_owner;  // (body ordinal, face) -> feature
        const CompileResult* part = s.is_assembly() ? nullptr : &ensure_compiled(s);
        if (part && part->owner_map.is_object())
            for (auto it = part->owner_map.begin(); it != part->owner_map.end(); ++it) {
                if (!it.value().is_object() || !it.value().contains("faces") ||
                    !it.value()["faces"].is_array()) continue;
                for (const json& f : it.value()["faces"])
                    if (f.is_array() && f.size() == 2 && f[0].is_number_integer() &&
                        f[1].is_number_integer())
                        part_owner[{f[0].get<int>(), f[1].get<int>()}] = it.key();
            }
        const AssemblyResult* ares = s.is_assembly() ? s.asm_result.get() : nullptr;
        const std::string base_dir = ares ? component_source_base(s) : std::string();
        json& rows = report["interferences"];
        struct Side {
            std::size_t row;
            const char* key;
            std::size_t source;
            InterferenceMemo::Shared* known;
            TopoDS_Shape shape;
            std::set<int> faces;
        };
        std::vector<Side> sides;
        for (std::size_t k = 0; k < rows.size(); ++k) {
            const json& row = rows[k];
            if (overlap_shapes[k].IsNull() || !row.is_object() || !row.contains("a") ||
                !row.contains("b") || !row["a"].is_string() || !row["b"].is_string()) continue;
            const std::size_t a = by_name.at(row["a"].get_ref<const std::string&>()),
                              b = by_name.at(row["b"].get_ref<const std::string&>());
            InterferenceMemo::Shared* known = nullptr;
            if (a != kNoSource && b != kNoSource) {
                auto& shared = s.interference_memo->shared;
                const auto found = shared.find({InterferenceMemo::identity(members[a].second),
                                                InterferenceMemo::identity(members[b].second)});
                if (found != shared.end()) known = &found->second;
            }
            for (const auto& [member, key] : {std::pair(a, "a_features"), std::pair(b, "b_features")})
                if (member != kNoSource && sources[member] != kNoSource)
                    sides.push_back({k, key, sources[member], known, {}, {}});
        }
        chudware::pool::shared().parallel_for(static_cast<int>(sides.size()), [&](int index) {
            Side& side = sides[index];
            try {
                TopoDS_Shape& shape = side.shape;
                if (part && side.source < part->shapes.size())
                    shape = part->shapes[side.source];
                else if (ares && side.source < ares->bodies.size())
                    shape = placed_world_shape(ares->bodies[side.source], std::nullopt);
                if (side.known) {
                    const auto& before = side.known->bounding[side.key[0] == 'b'];
                    if (!before.source.IsNull() && !shape.IsNull() &&
                        InterferenceMemo::identity(before.source) == InterferenceMemo::identity(shape)) {
                        side.faces = before.faces;
                        return;
                    }
                }
                side.faces = interference_bounding_faces(shape, overlap_shapes[side.row]);
            } catch (const Standard_Failure&) {
            }
        });
        for (const Side& side : sides)
            if (side.known) side.known->bounding[side.key[0] == 'b'] = {side.shape, side.faces};
        // Asking for a component's owners reads its file's state and measures the part, so ask
        // once for all its faces.
        std::map<std::pair<int, int>, std::string> component_owner;  // (source, face) -> feature
        if (ares) {
            std::map<std::size_t, std::set<int>> wanted;
            for (const Side& side : sides)
                if (!side.faces.empty())
                    wanted[side.source].insert(side.faces.begin(), side.faces.end());
            for (const auto& [source, faces] : wanted) {
                const std::vector<int> ids(faces.begin(), faces.end());
                const auto owners =
                    component_pick_owners(s.doc, base_dir, ares->bodies[source], "face", ids);
                for (std::size_t i = 0; i < ids.size(); ++i)
                    component_owner[{static_cast<int>(source), ids[i]}] = owners[i];
            }
        }
        for (const Side& side : sides) {
            const int source = static_cast<int>(side.source);
            std::set<std::string> features;
            for (const int face : side.faces) {
                const auto& known = part ? part_owner : component_owner;
                const auto it = known.find({part ? source + 1 : source, face});
                if (it == known.end()) continue;
                // a split piece -> its feature
                const std::string owner = it->second.substr(0, it->second.find('#'));
                if (!owner.empty()) features.insert(owner);
            }
            if (!features.empty()) rows[side.row][side.key] = features;
        }
    }
    report["scope"] = std::move(scope);
    if (!source_failures.empty()) {
        report["ok"] = false;
        report["complete"] = false;
        for (auto& failure : source_failures)
            report["geometry_failures"].push_back(std::move(failure));
        report["summary"] = "Interference check incomplete: one or more sources failed to build.";
    }
    return report;
}

// ============================================================ kinematic motion study
// (+ optional rigid-body inverse dynamics on the swept trajectory;
//  the math lives in doc/motion_dynamics.{h,cpp}, this file only gathers mass
//  properties, resolved mate geometry and poses, and serialises the result.)

namespace {

// Mate type -> the exact wrench subspace represented by the corresponding
// kinematic constraint. Empty means that this inverse-dynamics model cannot
// honestly represent the mate's conditional/coupled reaction.
std::string mate_to_joint_type(const std::string& mate_type,
                               const std::string& geom_a,
                               const std::string& geom_b) {
    if (mate_type == "angle") return "drive_moment";
    if (mate_type == "distance") return "drive_force";
    if (mate_type == "hinge") return "revolute";
    if (mate_type == "concentric") return "cylindrical";
    if (mate_type == "slot") return "prismatic";
    if (mate_type == "coincident") {
        if (geom_a == "plane" && geom_b == "plane") return "planar";
        if (geom_a == "axis" && geom_b == "axis") return "cylindrical";
        return "spherical";
    }
    if (mate_type == "tangent" || mate_type == "cam_follower") return "contact";
    if (mate_type == "parallel") return "parallel";
    if (mate_type == "perpendicular") return "perpendicular";
    if (mate_type == "lock") return "fixed";
    return std::string();
}

[[noreturn]] void motion_invalid(const std::string& message) {
    throw OpError("invalid_op", "simulate_motion: " + message);
}

Eigen::Vector3d motion_vec3(const json& value, const std::string& name) {
    if (!value.is_array() || value.size() != 3)
        motion_invalid(name + " must be a 3-element array");
    Eigen::Vector3d out;
    for (int i = 0; i < 3; ++i) {
        if (!value[static_cast<size_t>(i)].is_number())
            motion_invalid(name + " must contain only numbers");
        out[i] = value[static_cast<size_t>(i)].get<double>();
        if (!std::isfinite(out[i])) motion_invalid(name + " must contain only finite values");
    }
    return out;
}

// Build + solve inverse dynamics from an immutable assembly snapshot and one
// already-resolved sweep result. `poses` translations arrive in mm.
json build_motion_dynamics(
    const json& assembly_doc,
    const AssemblyResult& assembly,
    const std::vector<std::map<std::string, Eigen::Matrix4d>>& poses,
    double dt_s,
    const json& opts) {
    namespace md = chudware::doc::motiondyn;
    if (!opts.is_object()) motion_invalid("dynamics must be an object");
    if (!std::isfinite(dt_s) || dt_s <= 0.0)
        motion_invalid("dynamics time step must be finite and > 0 s");

    json warnings = json::array();
    std::vector<md::BodyProps> bodies;
    std::vector<md::JointDef> joints;
    std::map<std::string, int> body_idx;
    json bodies_j = json::array();
    json joints_j = json::array();
    bool complete_joint_model = true;

    const size_t nf = poses.size();
    if (nf < 3) motion_invalid("dynamics requires at least 3 solved trajectory frames");
    for (const auto& frame : poses)
        if (frame.size() != poses.front().size())
            motion_invalid("every dynamics frame must contain the same components");

    std::map<std::string, bool> fixed_of;
    if (assembly_doc.contains("components") && assembly_doc["components"].is_array())
        for (const json& c : assembly_doc["components"])
            fixed_of[c.value("id", std::string())] = c.value("fixed", false);

    // Density per component, most specific first: masses[cid] (the mass wins and the density is
    // derived from it) > densities[cid] > the material applied to the component's source part
    // at its registry density > default_density_g_cm3 (caller-given for components without
    // a resolvable material). Never silently substitute an arbitrary material.
    std::optional<double> caller_default_density;
    if (opts.contains("default_density_g_cm3")) {
        if (!opts["default_density_g_cm3"].is_number())
            motion_invalid("default_density_g_cm3 must be numeric");
        const double given = opts["default_density_g_cm3"].get<double>();
        if (!std::isfinite(given) || given <= 0.0)
            motion_invalid("default_density_g_cm3 must be finite and > 0");
        caller_default_density = given;
    }

    json densities = json::object();
    json masses = json::object();
    if (opts.contains("densities")) {
        if (!opts["densities"].is_object()) motion_invalid("densities must be an object");
        densities = opts["densities"];
    }
    if (opts.contains("masses")) {
        if (!opts["masses"].is_object()) motion_invalid("masses must be an object");
        masses = opts["masses"];
    }
    std::set<std::string> component_ids;
    for (const AsmBodyOut& body : assembly.bodies)
        if (body.component_id.find('#') == std::string::npos)
            component_ids.insert(body.component_id);
    auto validate_component_scalars = [&](const json& values, const std::string& name) {
        for (auto it = values.begin(); it != values.end(); ++it) {
            if (!component_ids.count(it.key()))
                motion_invalid(name + " references unknown component '" + it.key() + "'");
            if (!it.value().is_number())
                motion_invalid(name + "['" + it.key() + "'] must be numeric");
            const double v = it.value().get<double>();
            if (!std::isfinite(v) || v <= 0.0)
                motion_invalid(name + "['" + it.key() + "'] must be finite and > 0");
        }
    };
    validate_component_scalars(densities, "densities");
    validate_component_scalars(masses, "masses");

    // ---- per-component mass properties (geometry x density) -----------------
    for (const AsmBodyOut& body : assembly.bodies) {
        const std::string& cid = body.component_id;
        if (cid.find('#') != std::string::npos) continue;
        if (!poses.front().count(cid)) continue;
        for (const auto& frame : poses)
            if (!frame.count(cid))
                motion_invalid("component '" + cid + "' is missing from a dynamics frame");

        GProp_GProps vp;
        BRepGProp::VolumeProperties(body.shape_local, vp);
        const double vol_mm3 = vp.Mass();
        if (!std::isfinite(vol_mm3) || vol_mm3 <= 0.0)
            motion_invalid("component '" + cid + "' has no positive solid volume");
        double density_g_mm3 = 0.0;
        double mass_kg = 0.0;
        std::string density_source;
        std::string material_key;
        if (masses.contains(cid)) {
            mass_kg = masses[cid].get<double>();
            density_g_mm3 = mass_kg * 1e3 / vol_mm3;
            density_source = "masses";
        } else {
            double density_g_cm3 = 0.0;
            if (densities.contains(cid)) {
                density_g_cm3 = densities[cid].get<double>();
                density_source = "densities";
            } else {
                const std::set<std::string> keys(body.body_material_keys.begin(),
                                                 body.body_material_keys.end());
                if (keys.size() > 1)
                    motion_invalid("component '" + cid + "' mixes materials in its source "
                                   "bodies, so one density cannot give its inertia. Give "
                                   "densities['" + cid + "'] (g/cm^3) or masses['" + cid +
                                   "'] (kg)");
                material_key = keys.empty() ? std::string() : *keys.begin();
                std::optional<double> material_density;
                if (!material_key.empty()) {
                    const json d = ::chudware::materials::density(material_key);
                    if (d.is_number() && std::isfinite(d.get<double>()) && d.get<double>() > 0.0)
                        material_density = d.get<double>();
                }
                if (material_density) {
                    density_g_cm3 = *material_density;
                    density_source = "component_material";
                } else if (caller_default_density) {
                    density_g_cm3 = *caller_default_density;
                    density_source = "default_density_g_cm3";
                } else {
                    motion_invalid("component '" + cid + "' has " +
                        (material_key.empty()
                             ? std::string("no applied material")
                             : "material '" + material_key + "' with no registry density") +
                        "; assign a material or pass densities['" + cid +
                        "'], masses['" + cid + "'] or default_density_g_cm3");
                }
            }
            density_g_mm3 = density_g_cm3 * 1e-3;
            mass_kg = vol_mm3 * density_g_mm3 * 1e-3;
        }
        if (!std::isfinite(mass_kg) || mass_kg <= 0.0)
            motion_invalid("component '" + cid + "' mass must be finite and > 0 kg");

        const gp_Pnt com = vp.CentreOfMass();
        const Eigen::Vector3d com_m(com.X() * 1e-3, com.Y() * 1e-3, com.Z() * 1e-3);
        // OCCT MatrixOfInertia() is ALREADY about the centre of mass (GProp_GProps.hxx).
        // Subtracting a parallel-axis term here made translated component geometry acquire
        // negative/non-physical inertia.
        const gp_Mat im = vp.MatrixOfInertia();
        Eigen::Matrix3d inertia_com;
        for (int r = 1; r <= 3; ++r)
            for (int c = 1; c <= 3; ++c)
                inertia_com(r - 1, c - 1) =
                    im.Value(r, c) * density_g_mm3 * 1e-9;  // g*mm^2 -> kg*m^2
        inertia_com = 0.5 * (inertia_com + inertia_com.transpose());

        md::BodyProps bp;
        bp.id = cid;
        bp.mass_kg = mass_kg;
        bp.com_local = com_m;
        bp.inertia_local = inertia_com;
        bp.fixed = fixed_of.count(cid) ? fixed_of[cid] : false;
        bp.poses.reserve(nf);
        for (const auto& frame : poses) {
            Eigen::Matrix4d T = frame.at(cid);
            T.block<3, 1>(0, 3) *= 1e-3;  // mm -> m
            bp.poses.push_back(T);
        }
        const bool fixed = bp.fixed;
        body_idx[cid] = static_cast<int>(bodies.size());
        bodies.push_back(std::move(bp));
        json inertia_j = json::array();
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) inertia_j.push_back(inertia_com(r, c));
        bodies_j.push_back({{"component", cid},
                            {"mass_kg", mass_kg},
                            {"volume_mm3", vol_mm3},
                            {"density_g_cm3", density_g_mm3 * 1e3},
                            {"density_source", density_source},
                            {"material_key", material_key.empty() ? json(nullptr)
                                                                  : json(material_key)},
                            {"com_local_mm", {com.X(), com.Y(), com.Z()}},
                            {"inertia_com_kg_m2", inertia_j},
                            {"fixed", fixed}});
    }
    if (bodies.empty()) motion_invalid("no solid trajectory bodies were available");

    auto world_point = [&](const AsmMateRefGeom& ref, size_t frame) {
        const Eigen::Matrix4d& T = poses[frame].at(ref.component);
        return T.block<3, 3>(0, 0) * ref.geom.point +
               T.block<3, 1>(0, 3);
    };

    // ---- joints from mates + resolved geometry ------------------------------
    const json mates = assembly_doc.contains("mates") && assembly_doc["mates"].is_array()
                           ? assembly_doc["mates"] : json::array();
    for (const json& mate : mates) {
        if (mate.value("suppressed", false)) continue;
        const std::string mid = mate.value("id", std::string());
        const std::string mtype = mate.value("type", std::string());
        auto git = assembly.mate_geometry.find(mid);
        if (git == assembly.mate_geometry.end()) {
            warnings.push_back("mate '" + mid + "' (" + mtype +
                               ") has no resolved geometry — reactions unavailable");
            complete_joint_model = false;
            continue;
        }
        const AsmMateRefGeom* ref0 = nullptr;
        const AsmMateRefGeom* ref1 = nullptr;
        for (const AsmMateRefGeom& ref : git->second) {
            if (ref.ref_index == 0) ref0 = &ref;
            if (ref.ref_index == 1) ref1 = &ref;
        }
        if (!ref0 || !ref1 || !body_idx.count(ref0->component) ||
            !body_idx.count(ref1->component)) {
            warnings.push_back("mate '" + mid + "' (" + mtype +
                               ") does not have two resolved trajectory references");
            complete_joint_model = false;
            continue;
        }
        const std::string jtype =
            mate_to_joint_type(mtype, ref0->geom.kind, ref1->geom.kind);
        if (jtype.empty()) {
            warnings.push_back("mate '" + mid + "' (" + mtype +
                               ") has a conditional/coupled wrench basis that dynamics "
                               "does not model — reaction omitted");
            complete_joint_model = false;
            continue;
        }

        md::JointDef joint;
        joint.id = mid;
        joint.type = jtype;
        joint.body_a = body_idx.at(ref0->component);
        joint.body_b = body_idx.at(ref1->component);
        joint.anchor_local = ref0->geom.point * 1e-3;
        joint.anchor_b_local = ref1->geom.point * 1e-3;
        joint.has_anchor_b = true;

        joint.axis_world_per_frame.reserve(nf);
        for (size_t f = 0; f < nf; ++f) {
            const Eigen::Matrix3d Ra = poses[f].at(ref0->component).block<3, 3>(0, 0);
            const Eigen::Matrix3d Rb = poses[f].at(ref1->component).block<3, 3>(0, 0);
            Eigen::Vector3d axis = Ra * ref0->geom.dir_vector();
            if (jtype == "drive_force") {
                if (ref0->geom.kind == "plane") {
                    axis = Ra * ref0->geom.normal;
                } else if (ref1->geom.kind == "plane") {
                    axis = Rb * ref1->geom.normal;
                } else {
                    axis = world_point(*ref1, f) - world_point(*ref0, f);
                }
            } else if (jtype == "contact") {
                if (ref0->geom.kind == "plane") {
                    axis = Ra * ref0->geom.normal;
                } else if (ref1->geom.kind == "plane") {
                    axis = Rb * ref1->geom.normal;
                } else {
                    axis = world_point(*ref1, f) - world_point(*ref0, f);
                    if (ref0->geom.kind == "axis") {
                        const Eigen::Vector3d cyl_axis = Ra * ref0->geom.direction;
                        axis -= axis.dot(cyl_axis) * cyl_axis;
                    } else if (ref1->geom.kind == "axis") {
                        const Eigen::Vector3d cyl_axis = Rb * ref1->geom.direction;
                        axis -= axis.dot(cyl_axis) * cyl_axis;
                    }
                }
            } else if (jtype == "drive_moment" || jtype == "perpendicular") {
                axis = (Ra * ref0->geom.dir_vector()).cross(
                    Rb * ref1->geom.dir_vector());
                if (axis.norm() <= 1e-10) {
                    const size_t lo = f == 0 ? 0 : f - 1;
                    const size_t hi = f + 1 < nf ? f + 1 : nf - 1;
                    const Eigen::Matrix3d Ra_lo =
                        poses[lo].at(ref0->component).block<3, 3>(0, 0);
                    const Eigen::Matrix3d Ra_hi =
                        poses[hi].at(ref0->component).block<3, 3>(0, 0);
                    const Eigen::Matrix3d Rb_lo =
                        poses[lo].at(ref1->component).block<3, 3>(0, 0);
                    const Eigen::Matrix3d Rb_hi =
                        poses[hi].at(ref1->component).block<3, 3>(0, 0);
                    axis = chudware::mate::mat_to_rotvec(Rb_hi * Rb_lo.transpose()) -
                           chudware::mate::mat_to_rotvec(Ra_hi * Ra_lo.transpose());
                }
            }
            if (!axis.allFinite() || axis.norm() <= 1e-10) {
                warnings.push_back("mate '" + mid +
                                   "' has an indeterminate reaction direction at frame " +
                                   std::to_string(f) + " — reaction omitted");
                complete_joint_model = false;
                joint.axis_world_per_frame.clear();
                break;
            }
            joint.axis_world_per_frame.push_back(axis.normalized());
        }
        if (joint.axis_world_per_frame.size() != nf) continue;
        joint.axis_local =
            poses.front().at(ref0->component).block<3, 3>(0, 0).transpose() *
            joint.axis_world_per_frame.front();
        joints_j.push_back({{"mate_id", mid},
                            {"mate_type", mtype},
                            {"joint_type", joint.type},
                            {"component_a", ref0->component},
                            {"component_b", ref1->component},
                            {"reaction_convention",
                             "force_n/moment_nm act on component_b from component_a"}});
        joints.push_back(std::move(joint));
    }

    // ---- options -------------------------------------------------------------
    md::Options options;
    options.dt = dt_s;
    if (opts.contains("gravity"))
        options.gravity = motion_vec3(opts["gravity"], "dynamics.gravity");
    if (opts.contains("damping")) {
        if (!opts["damping"].is_object()) motion_invalid("damping must be an object");
        const json& damping = opts["damping"];
        if (damping.contains("linear_ns_per_m")) {
            if (!damping["linear_ns_per_m"].is_number())
                motion_invalid("damping.linear_ns_per_m must be numeric");
            options.damping_lin = damping["linear_ns_per_m"].get<double>();
        }
        if (damping.contains("angular_nms_per_rad")) {
            if (!damping["angular_nms_per_rad"].is_number())
                motion_invalid("damping.angular_nms_per_rad must be numeric");
            options.damping_ang = damping["angular_nms_per_rad"].get<double>();
        }
        if (!std::isfinite(options.damping_lin) || options.damping_lin < 0.0 ||
            !std::isfinite(options.damping_ang) || options.damping_ang < 0.0)
            motion_invalid("damping coefficients must be finite and non-negative");
    }
    if (opts.contains("loads")) {
        if (!opts["loads"].is_array()) motion_invalid("loads must be an array");
        for (const json& load : opts["loads"]) {
            if (!load.is_object()) motion_invalid("every load must be an object");
            const std::string cid = load.value("component", std::string());
            auto it = body_idx.find(cid);
            if (it == body_idx.end())
                motion_invalid("applied load references unknown component '" + cid + "'");
            if (bodies[static_cast<size_t>(it->second)].fixed)
                motion_invalid("applied load targets fixed component '" + cid + "'");
            md::AppliedLoad applied;
            applied.body = it->second;
            bool have_load = false;
            if (load.contains("force_n")) {
                applied.force_n = motion_vec3(load["force_n"], "load.force_n");
                have_load = true;
            }
            if (load.contains("torque_nm")) {
                applied.torque_nm = motion_vec3(load["torque_nm"], "load.torque_nm");
                have_load = true;
            }
            if (!have_load)
                motion_invalid("load on component '" + cid +
                               "' must provide force_n and/or torque_nm");
            options.loads.push_back(applied);
        }
    }

    // ---- solve + serialise ---------------------------------------------------
    md::DynResult solved = md::solve_inverse_dynamics(bodies, joints, options);
    for (const std::string& warning : solved.warnings) warnings.push_back(warning);

    json frames_j = json::array();
    json per_joint_worst = json::object();
    json per_joint_worst_moment = json::object();
    json worst_case = nullptr;
    json worst_moment_case = nullptr;
    double worst_force = -1.0;
    double worst_moment = -1.0;
    bool any_nonzero_reaction = false;
    for (size_t f = 0; f < solved.frames.size(); ++f) {
        const md::FrameDyn& frame = solved.frames[f];
        json reactions = json::array();
        for (size_t j = 0; j < joints.size(); ++j) {
            const md::JointReaction& reaction = frame.reactions[j];
            const double force_mag = reaction.force_n.norm();
            const double moment_mag = reaction.moment_nm.norm();
            any_nonzero_reaction =
                any_nonzero_reaction || force_mag > 1e-12 || moment_mag > 1e-12;
            reactions.push_back({
                {"mate_id", joints[j].id},
                {"component_a", joints_j[j]["component_a"]},
                {"component_b", joints_j[j]["component_b"]},
                {"force_n",
                 {reaction.force_n.x(), reaction.force_n.y(), reaction.force_n.z()}},
                {"moment_nm",
                 {reaction.moment_nm.x(), reaction.moment_nm.y(), reaction.moment_nm.z()}},
                {"force_mag_n", force_mag},
                {"moment_mag_nm", moment_mag}});
            const std::string& mid = joints[j].id;
            if (!per_joint_worst.contains(mid) ||
                per_joint_worst[mid].value("force_mag_n", -1.0) < force_mag)
                per_joint_worst[mid] = {
                    {"frame", static_cast<int>(f)}, {"t_s", frame.t},
                    {"force_mag_n", force_mag},
                    {"force_n",
                     {reaction.force_n.x(), reaction.force_n.y(), reaction.force_n.z()}},
                    {"moment_nm",
                     {reaction.moment_nm.x(), reaction.moment_nm.y(), reaction.moment_nm.z()}}};
            if (!per_joint_worst_moment.contains(mid) ||
                per_joint_worst_moment[mid].value("moment_mag_nm", -1.0) < moment_mag)
                per_joint_worst_moment[mid] = {
                    {"frame", static_cast<int>(f)}, {"t_s", frame.t},
                    {"moment_mag_nm", moment_mag},
                    {"moment_nm",
                     {reaction.moment_nm.x(), reaction.moment_nm.y(), reaction.moment_nm.z()}}};
            if (force_mag > worst_force) {
                worst_force = force_mag;
                worst_case = {{"frame", static_cast<int>(f)}, {"t_s", frame.t},
                              {"mate_id", mid}, {"force_mag_n", force_mag}};
            }
            if (moment_mag > worst_moment) {
                worst_moment = moment_mag;
                worst_moment_case = {{"frame", static_cast<int>(f)}, {"t_s", frame.t},
                                     {"mate_id", mid}, {"moment_mag_nm", moment_mag}};
            }
        }
        json motion = json::array();
        for (size_t b = 0; b < bodies.size(); ++b)
            if (!bodies[b].fixed)
                motion.push_back({{"component", bodies[b].id},
                                  {"accel_m_s2", {frame.accel[b].x(), frame.accel[b].y(), frame.accel[b].z()}},
                                  {"omega_rad_s", {frame.omega[b].x(), frame.omega[b].y(), frame.omega[b].z()}},
                                  {"alpha_rad_s2", {frame.alpha[b].x(), frame.alpha[b].y(), frame.alpha[b].z()}}});
        frames_j.push_back({
            {"i", static_cast<int>(f)}, {"t_s", frame.t},
            {"bodies", std::move(motion)},
            {"residual_n", frame.force_residual_n},
            {"force_residual_n", frame.force_residual_n},
            {"moment_residual_nm", frame.moment_residual_nm},
            {"balanced", frame.balanced},
            {"reactions", reactions}});
    }
    if (!any_nonzero_reaction) {
        warnings.push_back("all solved joint reaction wrenches are zero");
        worst_case = nullptr;
        worst_moment_case = nullptr;
    }

    const bool dynamics_ok = solved.ok && complete_joint_model;
    return json{{"ok", dynamics_ok},
                {"force_path_resolved", dynamics_ok},
                {"has_nonzero_reaction", any_nonzero_reaction},
                {"dt_s", dt_s},
                {"duration_s", dt_s * static_cast<double>(nf - 1)},
                {"gravity", {options.gravity.x(), options.gravity.y(), options.gravity.z()}},
                {"bodies", bodies_j},
                {"joints", joints_j},
                {"frames", frames_j},
                {"per_joint_worst", per_joint_worst},
                {"per_joint_worst_moment", per_joint_worst_moment},
                {"worst_case", worst_case},
                {"worst_moment_case", worst_moment_case},
                {"warnings", warnings}};
}

}  // namespace

// Mate types whose scalar `value` field can be swept as a motion driver.
// Mirrors services/mcp/cad_asm_tools.py::_DRIVABLE_MATE_TYPES.
static const std::map<std::string, std::string> k_drivable_mate_types = {
    {"angle", "deg"},
    {"distance", "mm"},
};

// Keep double precision at the RPC seam; viewport consumers may narrow on upload.
// Row-major M[r][c] = flat[r*4+c]; col-major M[r][c] = flat[c*4+r].
static std::array<double, 16> row_to_col_major(const std::vector<double>& rm) {
    std::array<double, 16> cm{};
    if (rm.size() < 16) { cm[0] = 1; cm[5] = 1; cm[10] = 1; cm[15] = 1; return cm; }
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            cm[(size_t)(c * 4 + r)] = rm[(size_t)(r * 4 + c)];
    return cm;
}

struct MotionAxisLine {
    std::string component;
    std::string reference;
    Eigen::Vector3d point = Eigen::Vector3d::Zero();
    Eigen::Vector3d direction = Eigen::Vector3d::Zero();
    Eigen::Matrix4d base = Eigen::Matrix4d::Identity();
    double value = 0.0;
    double sign = 1.0;
};

static Eigen::Matrix4d motion_matrix(const std::vector<double>& values) {
    Eigen::Matrix4d out;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) out(r, c) = values.at(r * 4 + c);
    return out;
}

// A scalar angle supplies ONE rotational equation, not a revolute joint. Motion
// needs a line as well: authored point+axis, the mate's own third axial reference,
// or a concentric/hinge joint to the reference (including another grounded body).
// Grounded bodies share a rigid world frame, not necessarily a local placement.
static MotionAxisLine motion_axis_line(const json& doc, json& driver,
                                       const AssemblyResult& initial) {
    MotionAxisLine line;
    const auto& refs = driver.at("refs");
    const std::string a = refs.at(0).at("component");
    const std::string b = refs.at(1).at("component");
    // Prefer the second measured body; if it is grounded, drive the first with
    // opposite angular sign. Both-floating mechanisms still have a well-defined
    // driver when the mate supplies a line; the full solve and pose check decide
    // whether the network can honor it.
    const bool fb = component_is_fixed(doc, b);
    line.component = fb ? a : b;
    line.reference = fb ? b : a;
    line.sign = fb ? -1.0 : 1.0;
    line.base = motion_matrix(initial.transforms.at(line.component));
    const Eigen::Matrix4d ma = motion_matrix(initial.transforms.at(a));
    json& value = driver["value"];
    if (!value.is_object()) value = {{"value", value}};
    line.value = value.value("value", 0.0);
    const json axis = value.value("axis", value.value("reference_axis", json()));
    const bool authored_axis = !axis.is_null();
    if (authored_axis)
        line.direction = ma.topLeftCorner<3, 3>() * motion_vec3(axis, "value.axis");
    bool have_point = false;
    if (value.contains("axis_point")) {
        line.point = ma.topLeftCorner<3, 3>() *
            motion_vec3(value["axis_point"], "value.axis_point") + ma.topRightCorner<3, 1>();
        have_point = true;
    }
    bool have_measured_axis = false;
    auto take_axis = [&](const AsmMateRefGeom& ref) {
        if (ref.geom.kind != "axis") return false;
        const Eigen::Matrix4d m = motion_matrix(initial.transforms.at(ref.component));
        Eigen::Vector3d dir = m.topLeftCorner<3, 3>() * ref.geom.direction;
        const Eigen::Vector3d point =
            m.topLeftCorner<3, 3>() * ref.geom.point + m.topRightCorner<3, 1>();
        if (!dir.allFinite() || !point.allFinite() || dir.norm() < 1e-12) return false;
        dir.normalize();
        if (authored_axis && line.direction.normalized().cross(dir).norm() > 1e-6)
            return false;
        const double line_tolerance = std::max(1e-6, initial.tolerance);
        if (have_measured_axis) {
            if (line.direction.normalized().cross(dir).norm() > 1e-6 ||
                (line.point - point).cross(dir).norm() > line_tolerance)
                motion_invalid("driver_axis_line_unresolved: ambiguous concentric/hinge axes");
            return true;
        }
        if (have_point && (line.point - point).cross(dir).norm() > line_tolerance)
            return false;
        if (!have_point) {
            line.point = point;
            have_point = true;
        }
        if (!authored_axis) {
            // Match the solver's derived-axis sign convention.
            line.direction = ma.topLeftCorner<3, 3>() *
                chudware::mate::canonical_sign(ma.topLeftCorner<3, 3>().transpose() * dir);
        }
        have_measured_axis = true;
        return true;
    };
    const auto own = initial.mate_geometry.find(driver.at("id").get<std::string>());
    if ((!have_point || !authored_axis) && own != initial.mate_geometry.end())
        for (const auto& ref : own->second)
            if (ref.ref_index >= 2 && take_axis(ref)) break;
    if (!have_point || line.direction.norm() < 1e-12) {
        const bool fixed_reference = component_is_fixed(doc, line.reference);
        for (const json& mate : doc["mates"]) {
            const std::string type = mate.value("type", std::string());
            if (mate.value("suppressed", false) || (type != "concentric" && type != "hinge"))
                continue;
            const auto found = initial.mate_geometry.find(mate.at("id").get<std::string>());
            if (found == initial.mate_geometry.end()) continue;
            bool attached_driven = false, attached_reference = false;
            for (const auto& ref : found->second) {
                attached_driven = attached_driven || ref.component == line.component;
                attached_reference = attached_reference || ref.component == line.reference ||
                    (fixed_reference && component_is_fixed(doc, ref.component));
            }
            if (!attached_driven || !attached_reference) continue;
            // Inspect every eligible line: different grounded pins are not an
            // invitation to pick the first axis, and a floating neighbor is never
            // interchangeable with the driver's reference.
            for (const auto& ref : found->second)
                if (ref.component == line.component) take_axis(ref);
        }
    }
    if (!have_point || !line.point.allFinite() ||
        !line.direction.allFinite() || line.direction.norm() < 1e-12)
        motion_invalid("driver_axis_line_unresolved: angle mate has no hinge line; "
                       "provide value.axis and value.axis_point in the first reference's "
                       "local frame, a third axial reference, or a concentric/hinge mate "
                       "between the driven body and its reference or an equivalent fixed body");
    line.direction.normalize();
    // Keep the axis attached to A in the solver. Store the seed/check in the OTHER
    // component's frame: nested drivers must move with their steering carrier.
    const Eigen::Vector3d local_axis = ma.topLeftCorner<3, 3>().transpose() * line.direction;
    value["axis"] = {local_axis.x(), local_axis.y(), local_axis.z()};
    const Eigen::Matrix4d reference = motion_matrix(initial.transforms.at(line.reference));
    line.point = reference.topLeftCorner<3, 3>().transpose() *
        (line.point - reference.topRightCorner<3, 1>());
    line.direction = reference.topLeftCorner<3, 3>().transpose() * line.direction;
    line.base = reference.inverse() * line.base;
    return line;
}

static json motion_pose_check(const MotionAxisLine& line, const Eigen::Matrix4d& pose,
                               const Eigen::Matrix4d& reference, double requested_value) {
    const Eigen::Matrix4d reference_inverse = reference.inverse();
    const Eigen::Matrix4d delta = reference_inverse * pose * line.base.inverse();
    const Eigen::Matrix3d r = delta.topLeftCorner<3, 3>();
    // Validate relative motion, not an independent fixed-world spin.
    const Eigen::Matrix3d expected_rotation = Eigen::AngleAxisd(
        line.sign * (requested_value - line.value) * M_PI / 180.0,
        line.direction).toRotationMatrix();
    const double tol = 1e-6 * std::max(1.0, line.point.norm());
    const double error = (delta.topRightCorner<3, 1>() -
                         (line.point - r * line.point)).norm();
    const bool translation_ok = error <= tol;
    const bool rotation_ok = (r - expected_rotation).cwiseAbs().maxCoeff() <= 1e-6;
    // Publish the line and affine-coordinate invariant in the current reference's
    // world frame; the relative rotation/translation checks above stay local.
    const Eigen::Vector3d world_point = reference.topLeftCorner<3, 3>() * line.point +
        reference.topRightCorner<3, 1>();
    const Eigen::Vector3d world_direction =
        reference.topLeftCorner<3, 3>() * line.direction;
    json invariant = nullptr;
    bool invariant_ok = true;
    for (int k = 0; k < 3; ++k)
        if ((world_direction - std::copysign(1.0, world_direction[k]) *
             Eigen::Vector3d::Unit(k)).norm() < 1e-12) {
            const Eigen::Matrix4d world_delta = reference * delta * reference_inverse;
            Eigen::RowVector4d row = Eigen::RowVector4d::Zero();
            row[k] = 1.0;
            invariant_ok = (world_delta.row(k) - row).cwiseAbs().maxCoeff() <= 1e-6;
            invariant = {{"axis", std::string(1, "xyz"[k])}, {"ok", invariant_ok}};
        }
    return {{"component", line.component},
            {"reference_component", line.reference}, {"coordinate_frame", "world"},
            {"axis_point", {world_point.x(), world_point.y(), world_point.z()}},
            {"axis_dir", {world_direction.x(), world_direction.y(), world_direction.z()}},
            {"translation_ok", translation_ok}, {"translation_error_mm", error},
            {"rotation_ok", rotation_ok}, {"invariant_coordinate", invariant},
            {"ok", translation_ok && rotation_ok && invariant_ok}};
}

struct MotionDriver {
    std::string id, type, component, reference;
    json* mate = nullptr;
    double start = 0.0, stop = 0.0;
    std::optional<MotionAxisLine> axis;
    AsmMateRefGeom a, b;
    Eigen::Matrix4d base = Eigen::Matrix4d::Identity();
};

// Distance mates measure either a plane-normal gap or point separation, not an
// arbitrary world translation. Return that same scalar and its actual direction.
static double motion_distance(const MotionDriver& driver,
                              const std::map<std::string, Eigen::Matrix4d>& poses,
                              Eigen::Vector3d& direction) {
    const auto& a = poses.at(driver.a.component);
    const auto& b = poses.at(driver.b.component);
    const Eigen::Vector3d pa = a.topLeftCorner<3, 3>() * driver.a.geom.point +
        a.topRightCorner<3, 1>();
    const Eigen::Vector3d pb = b.topLeftCorner<3, 3>() * driver.b.geom.point +
        b.topRightCorner<3, 1>();
    if (driver.a.geom.kind == "plane" || driver.b.geom.kind == "plane") {
        if (driver.a.geom.kind == "plane")
            direction = a.topLeftCorner<3, 3>() * driver.a.geom.normal;
        else
            direction = b.topLeftCorner<3, 3>() * driver.b.geom.normal;
        if (driver.mate->value("align", std::string()) == "anti") direction = -direction;
        return direction.dot(pb - pa);
    }
    direction = pb - pa;
    const double length = direction.norm();
    if (length > 1e-12) direction /= length;
    return length;
}

static void motion_seed_driver(const MotionDriver& driver, double value,
                               std::map<std::string, Eigen::Matrix4d>& poses,
                               chudware::mate::WarmMap& warm) {
    Eigen::Matrix4d pose = poses.at(driver.reference) * driver.base;
    if (driver.axis) {
        const auto& line = *driver.axis;
        Eigen::Matrix4d delta = Eigen::Matrix4d::Identity();
        const Eigen::Matrix3d rotation = chudware::mate::rodrigues(
            line.direction * (line.sign * (value - line.value) * M_PI / 180.0));
        delta.topLeftCorner<3, 3>() = rotation;
        delta.topRightCorner<3, 1>() = line.point - rotation * line.point;
        pose = poses.at(line.reference) * delta * line.base;
    } else {
        poses[driver.component] = pose;
        Eigen::Vector3d direction;
        const double current = motion_distance(driver, poses, direction);
        const double squared = direction.squaredNorm();
        if (squared > 1e-24)
            pose.topRightCorner<3, 1>() +=
                (driver.component == driver.b.component ? 1.0 : -1.0) *
                (value - current) * direction / squared;
    }
    poses[driver.component] = pose;
    warm[driver.component] = {pose.topRightCorner<3, 1>(),
        chudware::mate::mat_to_rotvec(pose.topLeftCorner<3, 3>())};
}

json doc_simulate_motion(const std::string& doc_id,
                         const std::string& mate_id_in,
                         double start, double stop, int steps,
                         bool check_interference,
                         double min_clearance_mm,
                         const json& dynamics, const json& drivers_in) {
    if (steps < 2)
        motion_invalid("steps must be >= 2");
    if (drivers_in.is_null() && (!std::isfinite(start) || !std::isfinite(stop)))
        motion_invalid("start and stop must be finite");
    if (!std::isfinite(min_clearance_mm) || min_clearance_mm < 0.0)
        motion_invalid("min_clearance_mm must be finite and non-negative");
    const bool want_dyn = !dynamics.is_null();
    if (want_dyn && !dynamics.is_object())
        motion_invalid("dynamics must be an object or null");
    if (want_dyn && steps < 3)
        motion_invalid("dynamics requires steps >= 3");
    double duration_s = 1.0;
    if (want_dyn && dynamics.contains("duration_s")) {
        if (!dynamics["duration_s"].is_number())
            motion_invalid("dynamics.duration_s must be numeric");
        duration_s = dynamics["duration_s"].get<double>();
        if (!std::isfinite(duration_s) || duration_s <= 0.0)
            motion_invalid("dynamics.duration_s must be finite and > 0 s");
    }

    // Work on a deep document snapshot and private warm state. A motion study is
    // read-only: it must not bump revision, dirty the document, add undo records,
    // erase a mate expression, or leave the assembly at a sampled pose.
    json sweep_doc;
    std::string base_dir;
    std::optional<chudware::mate::WarmMap> warm;
    {
        DocLock lock;
        Session& live = require_session(doc_id);
        if (!live.is_assembly())
            motion_invalid("document is not an assembly");
        sweep_doc = live.doc;
        base_dir = component_source_base(live);
        if (!live.asm_warm.empty()) warm = live.asm_warm;
    }
    // Legacy migration belongs to the private snapshot, never the live motion source.
    bind_assembly_reference_frames(sweep_doc);

    json requested = drivers_in;
    json& mates = sweep_doc["mates"];
    if (!mates.is_array() || mates.empty())
        motion_invalid("document has no mates. Build an assembly with mates first.");
    if (requested.is_null()) {
        std::string id = mate_id_in;
        if (id.empty())
            for (const json& mate : mates) {
                if (mate.value("suppressed", false) ||
                    !k_drivable_mate_types.count(mate.value("type", std::string()))) continue;
                if (!id.empty())
                    motion_invalid("multiple drivable mates — pass mate_id or drivers explicitly");
                id = mate.value("id", std::string());
            }
        if (id.empty())
            motion_invalid("no drivable dimensional mate found; add an angle or distance mate");
        requested = json::array({{{"mate_id", id}, {"start", start}, {"stop", stop}}});
    }
    if (!requested.is_array() || requested.empty())
        motion_invalid("drivers must be a nonempty array or null");
    std::vector<MotionDriver> drivers;
    json driver_metadata = json::array();
    std::set<std::string> selected;
    for (const json& row : requested) {
        if (!row.is_object() || !row.contains("mate_id") || !row["mate_id"].is_string() ||
            row["mate_id"].get<std::string>().empty() || !row.contains("start") ||
            !row.contains("stop") || !row["start"].is_number() || !row["stop"].is_number())
            motion_invalid("each driver requires mate_id, numeric start and stop");
        MotionDriver driver;
        driver.id = row["mate_id"].get<std::string>();
        driver.start = row["start"].get<double>();
        driver.stop = row["stop"].get<double>();
        if (!std::isfinite(driver.start) || !std::isfinite(driver.stop))
            motion_invalid("driver '" + driver.id + "' bounds must be finite");
        if (!selected.insert(driver.id).second)
            motion_invalid("duplicate driver mate '" + driver.id + "'");
        for (json& mate : mates)
            if (mate.value("id", std::string()) == driver.id) {
                driver.mate = &mate;
                break;
            }
        if (!driver.mate) motion_invalid("mate '" + driver.id + "' not found");
        if (driver.mate->value("suppressed", false))
            motion_invalid("driver mate '" + driver.id + "' is suppressed");
        driver.type = driver.mate->value("type", std::string());
        const auto type = k_drivable_mate_types.find(driver.type);
        if (type == k_drivable_mate_types.end())
            motion_invalid("mate '" + driver.id + "' has no drivable angle or distance value");
        const auto& refs = driver.mate->at("refs");
        if (!refs.is_array() || refs.size() < 2)
            motion_invalid("driver '" + driver.id + "' requires two component references");
        const std::string a = refs.at(0).at("component");
        const std::string b = refs.at(1).at("component");
        if (a == b || (component_is_fixed(sweep_doc, a) && component_is_fixed(sweep_doc, b)))
            motion_invalid("driver '" + driver.id + "' has no moving component");
        const bool reverse = component_is_fixed(sweep_doc, b);
        driver.component = reverse ? a : b;
        driver.reference = reverse ? b : a;
        json& value = (*driver.mate)["value"];
        if (!value.is_object()) value = {{"value", value}};
        if (!value.contains("value") || !value["value"].is_number() ||
            !std::isfinite(value["value"].get<double>()))
            motion_invalid("driver '" + driver.id + "' current value must be finite");
        driver_metadata.push_back({{"mate_id", driver.id}, {"type", driver.type},
            {"unit", type->second}, {"start", driver.start}, {"stop", driver.stop}, {"steps", steps}});
        drivers.push_back(std::move(driver));
    }
    const std::string mate_id = drivers.front().id;
    // A measured pin rounded to six decimals can leave ~1e-7 mm between
    // redundant hinge constraints. Keep the usual solver for distance sweeps
    // and the independent pose check for every driver.
    const bool drives_angle = std::any_of(drivers.begin(), drivers.end(),
        [](const MotionDriver& d) { return d.type == "angle"; });
    const auto solve_frame = [&] {
        auto solved = compile_assembly(sweep_doc, base_dir, warm);
        if (drives_angle && !solved.converged && solved.max_residual > solved.tolerance &&
            solved.max_residual <= 1e-7)
            return compile_assembly(sweep_doc, base_dir, warm, std::nullopt, 1e-7);
        return solved;
    };
    const AssemblyResult initial = solve_frame();
    auto unresolved = [&](const std::string& reason, const std::string& error) -> json {
        json failures = json::array();
        for (const auto& status : initial.component_status)
            if (!status.ok)
                failures.push_back({{"component", status.id},
                    {"reason", status.error.value_or("component_build_failed")}});
        for (const auto& status : initial.feature_status)
            if (!status.ok)
                failures.push_back({{"feature", status.id}, {"reason", "assembly_feature_build_failed"}});
        return {{"ok", false}, {"doc_id", doc_id}, {"mate_id", mate_id},
                {"driver", driver_metadata.front()}, {"drivers", driver_metadata},
                {"reason", reason}, {"error", error}, {"trajectory", json::array()},
                {"pose_check", {{"ok", false}, {"reason", reason}, {"frames", json::array()}}},
                {"interference", {{"checked", check_interference}, {"complete", false},
                    {"frames_checked", 0}, {"pair_failures", json::array()},
                    {"geometry_failures", failures}, {"first_collision_step", nullptr},
                    {"first_collision_value", nullptr}, {"detail", json::array()}}},
                {"summary", error}};
    };
    if (!initial.converged || !initial.complete) {
        std::string why = "assembly must solve completely before driving";
        for (const auto& mate : initial.mate_status)
            if (mate.status != "ok" && !mate.reason.empty())
                why += "; mate '" + mate.id + "' is " + mate.status + ": " + mate.reason;
        return unresolved("driver_initial_pose_unresolved", why);
    }
    warm = initial.warm;
    std::map<std::string, Eigen::Matrix4d> seed_poses;
    for (const auto& [id, transform] : initial.transforms) {
        if (transform.size() != 16 || !motion_matrix(transform).allFinite())
            return unresolved("driver_initial_pose_unresolved", "invalid initial transform");
        seed_poses[id] = motion_matrix(transform);
    }
    try {
        for (auto& driver : drivers) {
            driver.base = seed_poses.at(driver.reference).inverse() * seed_poses.at(driver.component);
            if (driver.type == "angle")
                driver.axis = motion_axis_line(sweep_doc, *driver.mate, initial);
            else {
                bool have_a = false, have_b = false;
                for (const auto& ref : initial.mate_geometry.at(driver.id)) {
                    if (ref.ref_index == 0) { driver.a = ref; have_a = true; }
                    if (ref.ref_index == 1) { driver.b = ref; have_b = true; }
                }
                if (!have_a || !have_b)
                    motion_invalid("distance driver '" + driver.id + "' references unresolved");
                Eigen::Vector3d direction;
                motion_distance(driver, seed_poses, direction);
                if (!direction.allFinite() || direction.norm() < 1e-12)
                    motion_invalid("distance driver '" + driver.id + "' direction unresolved");
            }
        }
    } catch (const std::exception& e) {
        return unresolved("driver_axis_line_unresolved", e.what());
    }
    // Seed a carrier before its driven child even if the request lists spin first.
    // Closed loops retain one deterministic seed pass; the full mate solve, never
    // this ordering or an authored pose, is authoritative for every frame.
    std::vector<std::size_t> seed_order;
    std::set<std::size_t> pending;
    for (std::size_t k = 0; k < drivers.size(); ++k) pending.insert(k);
    while (!pending.empty()) {
        auto next = pending.end();
        for (auto candidate = pending.begin(); candidate != pending.end(); ++candidate) {
            bool waits = false;
            for (std::size_t other : pending)
                waits = waits || (other != *candidate &&
                    drivers[other].component == drivers[*candidate].reference);
            if (!waits) { next = candidate; break; }
        }
        if (next == pending.end()) next = pending.begin();
        seed_order.push_back(*next);
        pending.erase(next);
    }
    json pose_frames = json::array();
    bool all_pose_ok = true;
    const int drive_dof = angle_drive_dof(sweep_doc);

    json trajectory = json::array();
    json reference_bodies = json::array();
    json reference_transforms = json::object();
    json first_overlap_step = nullptr;
    json first_clearance_step = nullptr;
    json first_collision_step = nullptr;
    json first_collision_value = nullptr;
    json first_collision_detail = json::array();
    bool had_collision = false;
    bool all_converged = true;
    int frames_checked = 0;
    json pair_failures = json::array();
    json geometry_failures = json::array();
    std::vector<std::map<std::string, Eigen::Matrix4d>> dyn_poses;
    dyn_poses.reserve(want_dyn ? static_cast<std::size_t>(steps) : 0);
    std::optional<AssemblyResult> dyn_topology;
    InterferenceSweepCache interference_cache;

    // Incremental mechanical mates measure motion from the solve's warm state.
    // Pre-rotating a drive in that state erases the increment they must transmit.
    // Let the solver move coupled drives from the previous solved pose instead.
    const bool incremental_coupling = std::any_of(mates.begin(), mates.end(),
        [](const json& mate) {
            if (mate.value("suppressed", false)) return false;
            const auto& type = mate.at("type").get_ref<const std::string&>();
            return type == "gear" || type == "rack_pinion" || type == "screw";
        });

    for (int i = 0; i < steps; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(steps - 1);
        json driver_values = json::object();
        for (auto& driver : drivers) {
            // Weighted endpoints avoid overflow in stop-start for finite bounds.
            const double sample = i == 0 ? driver.start : i == steps - 1 ? driver.stop :
                (1.0 - t) * driver.start + t * driver.stop;
            driver_values[driver.id] = sample;
            (*driver.mate)["value"]["value"] = sample;
            (*driver.mate)["value"]["expr"] = nullptr;
        }
        const double value = driver_values.at(mate_id).get<double>();
        if (!incremental_coupling) {
            for (std::size_t k : seed_order)
                motion_seed_driver(drivers[k], driver_values.at(drivers[k].id).get<double>(),
                                   seed_poses, *warm);
        }
        AssemblyResult solved = solve_frame();
        // Never replace the warm state with a failed solver result.
        if (solved.converged) warm = solved.warm;
        if (i == 0 && solved.converged) {
            reference_transforms = solved.transforms;
            for (const AsmBodyOut& body : solved.bodies) {
                const TopoDS_Shape world = placed_world_shape(body);
                if (world.IsNull()) continue;
                Bnd_Box box;
                BRepBndLib::Add(world, box);
                if (box.IsVoid()) continue;
                double xa, ya, za, xb, yb, zb;
                box.Get(xa, ya, za, xb, yb, zb);
                reference_bodies.push_back({
                    {"component", body.component_id},
                    {"bbox", {{"min", {xa, ya, za}}, {"max", {xb, yb, zb}}}}});
            }
        }

        bool converged = solved.converged;
        json issues = json::array();
        for (const AsmComponentStatus& status : solved.component_status)
            if (!status.ok) {
                converged = false;
                issues.push_back("component '" + status.id + "' failed to build");
                geometry_failures.push_back({{"i", i}, {"component", status.id},
                    {"reason", status.error.value_or("component_build_failed")}});
            }
        for (const AsmMateStatus& status : solved.mate_status)
            if (status.status == "unresolved" || status.status == "conflicting" ||
                status.status == "unsatisfied") {
                converged = false;
                issues.push_back("mate '" + status.id + "' is " + status.status);
            }
        for (const FeatureStatus& status : solved.feature_status)
            if (!status.ok) {
                issues.push_back("assembly feature failed to build");
                geometry_failures.push_back({{"i", i}, {"feature", status.id},
                                             {"reason", "assembly_feature_build_failed"}});
            }

        json bodies_j = json::array();
        std::map<std::string, Eigen::Matrix4d> frame_poses;
        for (const AsmBodyOut& body : solved.bodies) {
            if (body.transform.size() != 16) {
                converged = false;
                all_converged = false;
                issues.push_back("component '" + body.component_id +
                                 "' returned an invalid transform");
                continue;
            }
            Eigen::Matrix4d transform;
            bool finite = true;
            for (int r = 0; r < 4; ++r)
                for (int c = 0; c < 4; ++c) {
                    const double v = body.transform[static_cast<size_t>(r * 4 + c)];
                    transform(r, c) = v;
                    finite = finite && std::isfinite(v);
                }
            if (!finite) {
                converged = false;
                all_converged = false;
                issues.push_back("component '" + body.component_id +
                                 "' returned a non-finite transform");
                continue;
            }
            auto column_major = row_to_col_major(body.transform);
            json transform_j = json::array();
            for (double entry : column_major) transform_j.push_back(entry);
            bodies_j.push_back({{"name", body.name},
                                {"component", body.component_id},
                                {"transform", transform_j}});
            if (body.component_id.find('#') == std::string::npos)
                frame_poses[body.component_id] = transform;
        }
        json pose_check = {{"ok", true}, {"bodies", json::array()}};
        for (const auto& driver : drivers) {
            json checked = {{"mate_id", driver.id}, {"component", driver.component}, {"ok", false}};
            const auto status = std::find_if(solved.mate_status.begin(), solved.mate_status.end(),
                [&](const AsmMateStatus& entry) { return entry.id == driver.id; });
            const bool residual_ok = status != solved.mate_status.end() &&
                (status->status == "ok" || status->status == "redundant") &&
                std::isfinite(status->residual) && status->residual <= solved.tolerance;
            if (!frame_poses.count(driver.component) || !frame_poses.count(driver.reference))
                checked["reason"] = "driver_pose_missing";
            else if (driver.axis) {
                checked = motion_pose_check(*driver.axis, frame_poses.at(driver.component),
                    frame_poses.at(driver.reference), driver_values.at(driver.id).get<double>());
                checked["mate_id"] = driver.id;
            } else {
                Eigen::Vector3d direction;
                const double measured = motion_distance(driver, frame_poses, direction);
                const double error = std::abs(measured - driver_values.at(driver.id).get<double>());
                checked["measured_value"] = measured;
                checked["translation_error_mm"] = error;
                checked["ok"] = std::isfinite(error) && error <= std::max(1e-6, solved.tolerance);
                checked["reference_component"] = driver.reference;
            }
            checked["residual"] = status == solved.mate_status.end() ? json(nullptr) : json(status->residual);
            checked["tolerance"] = solved.tolerance;
            checked["residual_ok"] = residual_ok;
            checked["ok"] = checked.value("ok", false) && residual_ok;
            if (!checked["ok"].get<bool>()) {
                pose_check["ok"] = false;
                converged = false;
                all_pose_ok = false;
                issues.push_back("driver_pose_mismatch: '" + driver.id + "' did not honor its joint");
            }
            pose_check["bodies"].push_back(std::move(checked));
        }
        all_converged = all_converged && converged;
        if (converged) seed_poses = frame_poses;
        pose_frames.push_back({{"i", i}, {"ok", pose_check["ok"]},
                               {"bodies", pose_check["bodies"]}});

        json frame = {{"i", i},
                      {"value", value},
                      {"driver_values", driver_values},
                      {"max_residual", solved.max_residual},
                      {"worst_mate", solved.worst_mate}, {"tolerance", solved.tolerance},
                      {"dof", solved.dof + drive_dof},
                      {"residual_dof", solved.dof},
                      {"converged", converged},
                      {"bodies", bodies_j}, {"pose_check", pose_check}};
        if (!issues.empty()) frame["issues"] = issues;
        frame["interference"] = nullptr;
        frame["overlap"] = nullptr;
        frame["below_min_clearance"] = nullptr;
        frame["interference_complete"] = false;
        frame["collisions"] = json::array();
        frame["collision_detail"] = json::array();
        frame["pair_failures"] = json::array();

        if (check_interference && converged) {
            std::vector<std::pair<std::string, TopoDS_Shape>> members;
            std::vector<std::string> component_ids;
            members.reserve(solved.bodies.size());
            component_ids.reserve(solved.bodies.size());
            interference_cache.prepare(solved.bodies.size());
            for (const AsmBodyOut& body : solved.bodies) {
                TopoDS_Shape shape;
                try {
                    shape = interference_cache.world_member(body, members.size());
                } catch (const Standard_Failure&) {
                    // A null member records a failed pair rather than disappearing.
                }
                members.emplace_back(body.name, shape);
                component_ids.push_back(body.component_id);
            }
            json report = interference_report(members, false, min_clearance_mm, false,
                                              component_ids, false, true, &interference_cache);
            // The tolerance band is not a proven pass or violation. Preserve its
            // measured pair evidence and prevent motion from reporting a clear
            // sweep merely because the warning is not a definite collision.
            for (const json& pair : report["clearances"]) {
                if (pair.value("clearance_status", std::string()) != "within_tolerance")
                    continue;
                json uncertain = pair;
                uncertain["reason"] = "clearance_within_tolerance";
                report["pair_failures"].push_back(std::move(uncertain));
            }
            const bool complete = report.value("complete", false) && report["pair_failures"].empty();
            if (complete) ++frames_checked;
            frame["interference_complete"] = complete;
            frame["pairs_checked"] = report["pairs_checked"];
            frame["pairs_reused"] = report["pairs_reused"];
            frame["pair_failures"] = report["pair_failures"];
            frame["geometry_failures"] = report["geometry_failures"];
            for (json failure : report["pair_failures"]) {
                failure["i"] = i;
                pair_failures.push_back(std::move(failure));
            }
            for (json failure : report["geometry_failures"]) {
                failure["i"] = i;
                geometry_failures.push_back(std::move(failure));
            }
            json detail = json::array();
            for (const json& pair : report.value("interferences", json::array()))
                detail.push_back(pair);
            for (const json& pair : report.value("clearances", json::array()))
                if (pair.value("warning", std::string()) == "below min clearance")
                    detail.push_back(pair);
            const bool overlap = !report["interferences"].empty();
            const bool below = detail.size() > report["interferences"].size();
            if (overlap && first_overlap_step.is_null()) first_overlap_step = i;
            if (below && first_clearance_step.is_null()) first_clearance_step = i;
            if (overlap || complete) frame["overlap"] = overlap;
            if (below || complete) frame["below_min_clearance"] = below;
            const bool collision = !detail.empty();
            frame["interference"] = collision ? json(true) : complete ? json(false) : json(nullptr);
            frame["collision_detail"] = detail;
            for (const json& pair : detail) {
                json collision_pair = pair;
                collision_pair["overlap_volume_mm3"] = pair.value("overlap_volume_mm3", 0.0);
                frame["collisions"].push_back(std::move(collision_pair));
            }
            if (collision && !had_collision) {
                had_collision = true;
                first_collision_step = i;
                first_collision_value = value;
                first_collision_detail = detail;
            }
        }
        trajectory.push_back(std::move(frame));

        if (want_dyn) {
            dyn_poses.push_back(std::move(frame_poses));
            if (!dyn_topology) dyn_topology = solved;
        }
    }

    json interference = {
        {"checked", check_interference},
        {"complete", check_interference && frames_checked == steps},
        {"frames_checked", frames_checked},
        {"pair_failures", std::move(pair_failures)},
        {"geometry_failures", std::move(geometry_failures)},
        {"first_overlap_step", first_overlap_step},
        {"first_clearance_violation_step", first_clearance_step},
        {"first_collision_step", first_collision_step},
        {"first_collision_value", first_collision_value},
        {"detail", had_collision ? first_collision_detail : json::array()}};

    const bool interference_complete = interference["complete"].get<bool>();
    std::string summary = std::to_string(steps) + " frames | " +
        std::to_string(drivers.size()) + " driver(s) | ";
    if (!all_converged) summary += "one or more frames did not solve";
    else if (!check_interference) summary += "interference not checked";
    else if (!interference_complete) summary += "interference check incomplete";
    else if (!had_collision) summary += "no interference detected";
    if (!first_overlap_step.is_null())
        summary += (summary.back() == ' ' ? "" : " | ") +
            std::string("solid overlap at step ") + first_overlap_step.dump();
    if (!first_clearance_step.is_null())
        summary += (summary.back() == ' ' ? "" : " | ") +
            std::string("below minimum clearance at step ") + first_clearance_step.dump();

    json result = {
        {"ok", all_converged && (!check_interference || interference_complete)},
        {"doc_id", doc_id},
        {"mate_id", mate_id},
        {"driver", driver_metadata.front()},
        {"drivers", driver_metadata},
        {"trajectory", trajectory},
        {"reference_bodies", std::move(reference_bodies)},
        {"reference_transforms", std::move(reference_transforms)},
        {"pose_check", {{"ok", all_pose_ok}, {"frames", pose_frames}}},
        {"interference", interference},
        {"summary", summary}};
    if (!all_converged)
        result["error"] = "motion sweep contains unresolved or non-converged frames";
    else if (check_interference && !interference_complete)
        result["error"] = "motion interference check is incomplete";

    if (want_dyn) {
        if (!all_converged || !dyn_topology) {
            result["dynamics"] = {
                {"ok", false},
                {"force_path_resolved", false},
                {"frames", json::array()},
                {"warnings", json::array(
                    {"dynamics skipped because the kinematic sweep did not fully converge"})}};
        } else {
            const double dt_s = duration_s / static_cast<double>(steps - 1);
            result["dynamics"] = build_motion_dynamics(
                sweep_doc, *dyn_topology, dyn_poses, dt_s, dynamics);
            if (!result["dynamics"].value("ok", false)) {
                result["ok"] = false;
                result["error"] =
                    "motion dynamics did not resolve every requested joint force path";
            }
        }
    }
    return result;
}

}  // namespace chudware::doc
