// Included inside chudware::doc by picks.cpp; evidence is derived only from exact B-rep.
namespace {
using GeometryJson = nlohmann::json;
GeometryJson xyz(const gp_Pnt& p) { return {p.X(), p.Y(), p.Z()}; }
GeometryJson xyz(const gp_Dir& d) { return {d.X(), d.Y(), d.Z()}; }
bool fastener_coaxial(const gp_Ax1& a, const gp_Ax1& b, double tol) {
    return a.Direction().IsParallel(b.Direction(), 1e-8) &&
           gp_Lin(a).Distance(b.Location()) <= tol;
}
// How a neighbour names a face of the body. Measuring one takes a pass over the body, and all
// bores of a plate end in the same two faces.
class FaceNames {
public:
    explicit FaceNames(const TopoDS_Shape& shape) : shape_(shape) {}
    const GeometryJson& of(int id) {
        auto [known, fresh] = names_.try_emplace(id);
        if (fresh) {
            const auto sel = make_pick_selector(shape_, "face", id, std::nullopt);
            known->second = {{"topo", id}, {"sid", sel.value("sid", std::string())},
                             {"type", sel.value("surf", GeometryJson(nullptr))}};
        }
        return known->second;
    }

private:
    const TopoDS_Shape& shape_;
    std::map<int, GeometryJson> names_;
};
GeometryJson fastener_neighbors(FaceNames& names, const TopTools_IndexedMapOfShape& faces,
        const TopTools_IndexedDataMapOfShapeListOfShape& incidence, const TopoDS_Face& face,
        const TopoDS_Edge& edge, bool& complete) {
    GeometryJson out = GeometryJson::array();
    std::set<int> seen;
    if (!incidence.Contains(edge)) { complete = false; return out; }
    for (TopTools_ListIteratorOfListOfShape it(incidence.FindFromKey(edge)); it.More(); it.Next()) {
        if (it.Value().IsSame(face)) continue;
        int id = faces.FindIndex(it.Value());
        if (!id || !seen.insert(id).second) continue;
        if (out.size() == 64) { complete = false; break; }
        out.push_back(names.of(id));
    }
    if (out.size() != 1) complete = false; // open or non-manifold incidence
    return out;
}
GeometryJson fastener_annulus(FaceNames& names, const TopoDS_Face& face,
        const TopTools_IndexedMapOfShape& faces,
        const TopTools_IndexedDataMapOfShapeListOfShape& incidence) {
    BRepAdaptor_Surface surface(face);
    if (surface.GetType() != GeomAbs_Plane) return nullptr;
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(face, TopAbs_EDGE, edges);
    if (edges.Extent() != 2) return nullptr;
    gp_Circ circles[2];
    for (int i = 1; i <= 2; ++i) {
        BRepAdaptor_Curve c(TopoDS::Edge(edges(i)));
        if (c.GetType() != GeomAbs_Circle ||
            std::abs(std::abs(c.LastParameter() - c.FirstParameter()) - 2.0 * M_PI) > 1e-7)
            return nullptr;
        circles[i - 1] = c.Circle();
    }
    const double tol = std::max(1e-7, std::max(circles[0].Radius(), circles[1].Radius()) * 1e-8);
    if (circles[0].Location().Distance(circles[1].Location()) > tol ||
        !circles[0].Axis().Direction().IsParallel(circles[1].Axis().Direction(), 1e-8) ||
        !circles[0].Axis().Direction().IsParallel(surface.Plane().Axis().Direction(), 1e-8))
        return nullptr;
    const double inner = std::min(circles[0].Radius(), circles[1].Radius());
    const double outer = std::max(circles[0].Radius(), circles[1].Radius());
    GProp_GProps props;
    BRepGProp::SurfaceProperties(face, props);
    const double expected = M_PI * (outer * outer - inner * inner);
    if (inner <= tol || expected <= 0 || std::abs(props.Mass() - expected) > expected * 1e-7)
        return nullptr;
    gp_Dir normal = surface.Plane().Axis().Direction();
    if (face.Orientation() == TopAbs_REVERSED) normal.Reverse();
    else if (face.Orientation() != TopAbs_FORWARD) return nullptr;
    GeometryJson adjacent = GeometryJson::array();
    bool complete = true;
    for (int i = 1; i <= 2; ++i)
        for (auto& n : fastener_neighbors(names, faces, incidence, face, TopoDS::Edge(edges(i)), complete))
            adjacent.push_back(n);
    return {{"center", xyz(circles[0].Location())}, {"normal", xyz(normal)},
            {"inner_radius", inner}, {"outer_radius", outer},
            {"adjacent_faces", adjacent}, {"adjacency_complete", complete}};
}
// What the ends of all bores of one body are judged by. Each part of it takes a pass over the
// whole body, and the bores share it.
class BodyOutside {
public:
    explicit BodyOutside(const TopoDS_Shape& shape) : shape_(shape) {}

    // True when `p`, on `axis`, lies at the body's last plane in that direction (its first when
    // `low`).
    bool at_extreme(const gp_Ax1& axis, const gp_Pnt& p, bool low, double tol) {
        const Reach& r = reach(axis);
        const double at = p.XYZ().Dot(axis.Direction().XYZ());
        // AddOptimal makes the box of some bodies, such as one with crossing bores, larger by
        // Precision::Confusion(). Without room for that, rounding decides.
        return r.known && std::abs(at - (low ? r.low : r.high)) <= tol + 2 * Precision::Confusion();
    }
    bool outside(const gp_Pnt& p, double tol) {
        if (!classified_) {
            for (TopExp_Explorer ex(shape_, TopAbs_SOLID); ex.More(); ex.Next())
                solids_.push_back(std::make_unique<BRepClass3d_SolidClassifier>(ex.Current()));
            classified_ = true;
        }
        for (const auto& solid : solids_) {
            solid->Perform(p, tol);
            if (solid->State() != TopAbs_OUT) return false;
        }
        return !solids_.empty();
    }

private:
    struct Reach { gp_XYZ direction; bool known; double low, high; };  // measured from the origin
    const Reach& reach(const gp_Ax1& axis) {
        const gp_XYZ& d = axis.Direction().XYZ();
        for (const Reach& r : reaches_)
            if (d.X() == r.direction.X() && d.Y() == r.direction.Y() && d.Z() == r.direction.Z())
                return r;
        gp_Trsf local;
        local.SetTransformation(gp_Ax3(axis.Location(), axis.Direction()));
        const TopoDS_Shape aligned = BRepBuilderAPI_Transform(shape_, local, true).Shape();
        Bnd_Box box;
        box.SetGap(0.0);
        BRepBndLib::AddOptimal(aligned, box, false, false);
        Reach r{d, !box.IsVoid() && !box.IsOpen(), 0, 0};
        if (r.known) {
            double xmin, ymin, xmax, ymax;
            box.Get(xmin, ymin, r.low, xmax, ymax, r.high);
            const double at = axis.Location().XYZ().Dot(d);
            r.low += at;
            r.high += at;
        }
        reaches_.push_back(r);
        return reaches_.back();
    }
    const TopoDS_Shape& shape_;
    std::vector<Reach> reaches_;
    std::vector<std::unique_ptr<BRepClass3d_SolidClassifier>> solids_;
    bool classified_ = false;
};
// What closes or opens the bore `face` where it ends at `p`, in the plane of the face `next_id`.
std::string bore_end(FaceNames& names, const TopoDS_Face& face,
        const TopTools_IndexedMapOfShape& faces,
        const TopTools_IndexedDataMapOfShapeListOfShape& incidence, BodyOutside& body,
        const gp_Ax1& axis, double radius, const gp_Pnt& p, int next_id, bool low) {
    const double tol = std::max(1e-7, radius * 1e-8);
    const TopoDS_Face next = TopoDS::Face(faces(next_id));
    BRepAdaptor_Surface ns(next);
    if (ns.GetType() != GeomAbs_Plane) return "unknown";
    BRepClass_FaceClassifier classifier(next, p, tol);
    if (classifier.State() == TopAbs_IN) return "closed_bottom";
    const GeometryJson ring = fastener_annulus(names, next, faces, incidence);
    if (ring.is_object() && ring.value("adjacency_complete", false)) {
        for (const auto& ref : ring["adjacent_faces"]) {
            const int id = ref["topo"].get<int>();
            const TopoDS_Face other = TopoDS::Face(faces(id));
            if (other.IsSame(face)) continue;
            BRepAdaptor_Surface other_surface(other);
            if (other_surface.GetType() != GeomAbs_Cylinder) continue;
            const gp_Cylinder other_cylinder = other_surface.Cylinder();
            const auto other_concave = cylinder_face_concave(other);
            if (other_concave && *other_concave &&
                std::abs(other_cylinder.Radius() - radius) > tol &&
                fastener_coaxial(axis, other_cylinder.Axis(), tol))
                return "coaxial_transition";
        }
    }
    // Only certify an opening when the end is at an extreme plane of the
    // whole body along the bore axis. A clear centerline alone would miss a
    // narrower bore or other obstruction around that line.
    return body.at_extreme(axis, p, low, tol) && body.outside(p, tol) ? "open_to_exterior" : "unknown";
}
GeometryJson fastener_cylinder(FaceNames& names, const TopoDS_Face& face,
        const TopTools_IndexedMapOfShape& faces,
        const TopTools_IndexedDataMapOfShapeListOfShape& incidence,
        BodyOutside& body, std::array<std::string, 2>& ends_known) {
    BRepAdaptor_Surface surface(face);
    if (surface.GetType() != GeomAbs_Cylinder) return nullptr;
    const gp_Cylinder cylinder = surface.Cylinder();
    const gp_Ax1 axis = cylinder.Axis();
    const double radius = cylinder.Radius();
    const double tol = std::max(1e-7, radius * 1e-8);
    GeometryJson out = {{"axis_point", xyz(axis.Location())}, {"axis", xyz(axis.Direction())},
        {"radius", radius}, {"axial_start", nullptr}, {"axial_end", nullptr},
        {"complete_cylinder", nullptr}, {"status", "unsupported_trim"},
        {"ends", GeometryJson::array({
            {{"classification", "unknown"}, {"adjacent_faces", GeometryJson::array()}, {"adjacency_complete", false}},
            {{"classification", "unknown"}, {"adjacent_faces", GeometryJson::array()}, {"adjacency_complete", false}}})}};
    const auto concave = cylinder_face_concave(face);
    out["kind"] = concave ? GeometryJson(*concave ? "bore" : "boss") : GeometryJson(nullptr);
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(face, TopAbs_EDGE, edges);
    struct End { double t; double angle; TopoDS_Edge edge; };
    std::vector<End> ends;
    std::vector<std::pair<double, double>> sides;
    auto parameter = [&](const gp_Pnt& p) {
        return gp_Vec(axis.Location(), p).Dot(gp_Vec(axis.Direction()));
    };
    for (int i = 1; i <= edges.Extent(); ++i) {
        const TopoDS_Edge edge = TopoDS::Edge(edges(i));
        if (BRep_Tool::IsClosed(edge, face)) continue;
        BRepAdaptor_Curve curve(edge);
        if (curve.GetType() == GeomAbs_Line) {
            if (!curve.Line().Direction().IsParallel(axis.Direction(), 1e-8)) return out;
            double a = parameter(curve.Value(curve.FirstParameter()));
            double b = parameter(curve.Value(curve.LastParameter()));
            if (b < a) std::swap(a, b);
            sides.emplace_back(a, b);
            continue;
        }
        if (curve.GetType() != GeomAbs_Circle) return out;
        const gp_Circ c = curve.Circle();
        const double angle = std::abs(curve.LastParameter() - curve.FirstParameter());
        if (angle <= 1e-8 || angle > 2.0 * M_PI + 1e-7 ||
            std::abs(c.Radius() - radius) > tol || !fastener_coaxial(axis, c.Axis(), tol))
            return out;
        ends.push_back({parameter(c.Location()), angle, edge});
    }
    if (ends.size() != 2) return out;
    if (ends[1].t < ends[0].t) std::swap(ends[0], ends[1]);
    const double length = ends[1].t - ends[0].t;
    const bool full = std::abs(ends[0].angle - 2.0 * M_PI) < 1e-7 &&
                      std::abs(ends[1].angle - 2.0 * M_PI) < 1e-7;
    if (std::abs(ends[0].angle - ends[1].angle) > 1e-7 ||
        (full ? !sides.empty() : sides.size() != 2)) return out;
    for (const auto& side : sides)
        if (std::abs(side.first - ends[0].t) > tol ||
            std::abs(side.second - ends[1].t) > tol) return out;
    GProp_GProps props;
    BRepGProp::SurfaceProperties(face, props);
    const double expected = ends[0].angle * radius * length;
    if (length <= tol || expected <= 0 || std::abs(props.Mass() - expected) > expected * 1e-7)
        return out;
    out["complete_cylinder"] = full;
    out["status"] = full ? "complete" : "partial_cylinder";
    for (int i = 0; i < 2; ++i) {
        const gp_Pnt p = axis.Location().Translated(gp_Vec(axis.Direction()) * ends[i].t);
        out[i == 0 ? "axial_start" : "axial_end"] = xyz(p);
        bool complete = true;
        auto adjacent = fastener_neighbors(names, faces, incidence, face, ends[i].edge, complete);
        GeometryJson& end = out["ends"][i];
        end["adjacent_faces"] = adjacent;
        end["adjacency_complete"] = complete;
        if (!full || !concave || !*concave || !complete || adjacent.size() != 1) continue;
        std::string& known = ends_known[i];
        if (known.empty())
            known = bore_end(names, face, faces, incidence, body, axis, radius, p,
                             adjacent[0]["topo"].get<int>(), i == 0);
        end["classification"] = known;
    }
    return out;
}
} // namespace

void add_fastener_geometry(const TopoDS_Shape& shape, QueryPicks& picks, BoreEnds* shared) {
    BoreEnds own;
    BoreEnds& ends = shared ? *shared : own;
    if (picks.faces.empty()) return;
    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(shape, TopAbs_FACE, faces);
    TopTools_IndexedDataMapOfShapeListOfShape incidence;
    TopExp::MapShapesAndAncestors(shape, TopAbs_EDGE, TopAbs_FACE, incidence);
    BodyOutside body(shape);
    FaceNames names(shape);
    for (std::size_t i = 0; i < picks.faces.size(); ++i) {
        auto& row = picks.selectors[i];
        row["cylinder"] = nullptr;
        row["bearing_annulus"] = nullptr;
        try {
            row["cylinder"] = fastener_cylinder(names, picks.faces[i], faces, incidence, body,
                ends[{shape.TShape(), faces.FindIndex(picks.faces[i])}]);
            row["bearing_annulus"] = fastener_annulus(names, picks.faces[i], faces, incidence);
        } catch (const Standard_Failure&) {
            row["geometry_error"] = "OCCT could not determine finite face geometry";
        }
    }
}
