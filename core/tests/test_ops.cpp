// OCC_CATCH_SIGNALS below must expand to OCCT's setjmp guard, as it does inside OCCT itself.
#ifndef _WIN32
#define OCC_CONVERT_SIGNALS
#endif
// Wave 2 milestone verification: the modeling OPERATIONS that turn single profiles
// into real multi-feature parts — boolean fuse/cut/common (geom/booleans.h) and
// dress-up fillet/chamfer (geom/dress.h) — composed and round-tripped through the
// HOST loader (host/src/render/aicm_loader = the contract oracle).
//
// It follows the EXACT round-trip pattern of test_profile_extrude.cpp: build a base
// shape with geom::make_box / geom::extrude_face, apply an op, tessellate -> AICM ->
// render::parseAicm, then assert TIGHT, ANALYTIC, OCCT-version-INDEPENDENT invariants:
// the exact solid volume (BRepGProp) the op must produce, plus the surf_type face
// stats that prove the new geometry (hole walls, fillet cylinders, chamfer planes)
// physically exists. The assertions ARE the product, in the SolidWorks-parity
// discipline of the rewrite — they are NOT weakened to pass.
//
// Case 6 is the payoff: extrude a base block, CUT a through-hole, then FILLET the
// outer vertical edges — three ops composing into one part with both the hole's
// cylinder face and the fillet cylinder faces present in the final tessellation.
#include <doctest/doctest.h>
#include "util/source_paths.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <thread>
#include <cstdint>
#include <limits>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <cerrno>
#include <csignal>
#include <new>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <pthread.h>
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <crt_externs.h>
#elif defined(__unix__)
extern char** environ;
#endif

#include <Bnd_Box.hxx>
#include <gp.hxx>
#include <TopoDS_Wire.hxx>
#include <ShapeUpgrade_UnifySameDomain.hxx>
#include <BRepBuilderAPI_Copy.hxx>
#include <BOPDS_DS.hxx>
#include <BOPDS_MapOfPair.hxx>
#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Curve2d.hxx>
#include <BRepAdaptor_CompCurve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepBndLib.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRep_Builder.hxx>
#include <BRepTools.hxx>
#include <BRepBuilderAPI_Transform.hxx>
#include <BRepBuilderAPI_MakeEdge.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_MakePolygon.hxx>
#include <BRepBuilderAPI_MakeWire.hxx>
#include <BRepBuilderAPI_MakeVertex.hxx>
#include <BRepClass3d_SolidClassifier.hxx>
#include <BRepExtrema_DistShapeShape.hxx>
#include <BRepGProp.hxx>
#include <BRepPrimAPI_MakeCone.hxx>
#include <TopLoc_Location.hxx>
#include <TopTools_MapOfShape.hxx>
#include <gp_Elips.hxx>
#include <BRepFilletAPI_MakeChamfer.hxx>
#include <BRepFilletAPI_MakeFillet.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakePrism.hxx>
#include <BRepPrimAPI_MakeRevol.hxx>
#include <Geom_OffsetSurface.hxx>
#include <BRepBuilderAPI_NurbsConvert.hxx>
#include <BRepPrimAPI_MakeTorus.hxx>
#include <BRepPrimAPI_MakeSphere.hxx>
#include <BRepOffsetAPI_MakeOffsetShape.hxx>
#include <BRepOffsetAPI_ThruSections.hxx>
#include <BRepTopAdaptor_FClass2d.hxx>
#include <GProp_GProps.hxx>
#include <GeomAPI_Interpolate.hxx>
#include <GeomAPI_ProjectPointOnSurf.hxx>
#include <GeomConvert.hxx>
#include <Geom_BSplineCurve.hxx>
#include <Geom_BSplineSurface.hxx>
#include <Geom_BezierCurve.hxx>
#include <Message_ProgressIndicator.hxx>
#include <Message_ProgressScope.hxx>
#include <Precision.hxx>
#include <Standard_Failure.hxx>
#include <TColStd_Array1OfInteger.hxx>
#include <TColStd_Array1OfReal.hxx>
#include <TColStd_Array2OfReal.hxx>
#include <TColgp_Array1OfPnt.hxx>
#include <TColgp_Array2OfPnt.hxx>
#include <TColgp_HArray1OfPnt.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Solid.hxx>
#include <TopoDS_Shell.hxx>
#include <gp_Ax2.hxx>
#include <gp_Circ.hxx>
#include <gp_Ax3.hxx>
#include <gp_Cylinder.hxx>
#include <gp_Dir.hxx>
#include <gp_Lin.hxx>
#include <gp_Pnt.hxx>
#include <gp_Trsf.hxx>
#include <gp_Vec.hxx>

#include "geom/aicm.h"
#include "geom/body_parts.h"
#include "geom/booleans.h"
#include "geom/hole.h"
#include "geom/cut_builder.h"
#include "geom/exact_volume.h"
#include "geom/dress.h"
#include "geom/fillet_runoff.h"
#include "geom/op_history.h"
#include "geom/self_check.h"
#include "geom/curves.h"
#include "geom/features.h"
#include "geom/thread.h"
#include "geom/tessellate.h"
#include "geom/text.h"
#include "geom/widened_outline.h"
#include "util/process_isolation.h"
#include "util/platform_paths.h"
#include "util/thread_pool.h"
#include "aicm_loader.h"  // host loader (host/src/render on the include path)

namespace {

// ---- round-trip helper (identical contract to test_profile_extrude.cpp) -----
struct Loaded {
    render::DocMesh doc;
    std::vector<uint8_t> bytes;
};

Loaded roundtrip(const TopoDS_Shape& shape, const std::string& name,
                 const float color[3]) {
    aicm::AicmBody body = geom::tessellate_body(shape, 1, name, color);
    std::vector<aicm::AicmBody> bodies{body};
    std::vector<uint8_t> bytes = aicm::write_aicm(bodies);

    render::DocMesh doc;
    std::string err;
    bool ok = render::parseAicm(bytes.data(), bytes.size(), doc, err);
    REQUIRE_MESSAGE(ok, "host loader rejected AICM: " << err);
    return {std::move(doc), std::move(bytes)};
}

void check_common(const render::BodyMesh& b) {
    CHECK(b.pos.size() == 3ull * b.n_verts);
    CHECK(b.nrm.size() == 3ull * b.n_verts);
    CHECK(b.idx.size() == 3ull * b.n_tris);
    for (uint32_t i : b.idx) CHECK(i < b.n_verts);
    uint32_t running = 0;
    for (const render::FaceRange& f : b.faces) {
        CHECK(f.first_tri == running);
        running += f.tri_count;
    }
    CHECK(running == b.n_tris);
    const uint32_t total_pts = static_cast<uint32_t>(b.edge_pts.size() / 3);
    for (const render::EdgeSegment& e : b.edges) {
        CHECK(e.first_pt + e.pt_count <= total_pts);
    }
}

void bbox(const render::BodyMesh& b, double lo[3], double hi[3]) {
    for (int k = 0; k < 3; ++k) {
        lo[k] = std::numeric_limits<double>::max();
        hi[k] = -std::numeric_limits<double>::max();
    }
    for (uint32_t v = 0; v < b.n_verts; ++v) {
        for (int k = 0; k < 3; ++k) {
            double c = b.pos[3ull * v + k];
            if (c < lo[k]) lo[k] = c;
            if (c > hi[k]) hi[k] = c;
        }
    }
}

double solid_volume(const TopoDS_Shape& s) {
    GProp_GProps p;
    BRepGProp::VolumeProperties(s, p);
    return p.Mass();
}

// Sets an environment variable of this process, or removes it when `value` is null.
void set_environment(const char* name, const char* value) {
#if defined(_WIN32)
    const bool set = ::_putenv_s(name, value ? value : "") == 0;
#else
    const bool set = (value ? ::setenv(name, value, 1) : ::unsetenv(name)) == 0;
#endif
    if (!set) throw std::runtime_error(std::string("could not set ") + name);
}

class ScopedInProcessBlend {
public:
    ScopedInProcessBlend() {
        if (const char* previous = std::getenv("CHUDWARE_BLEND_ISOLATION")) value_ = previous;
        set_environment("CHUDWARE_BLEND_ISOLATION", "0");
    }
    ~ScopedInProcessBlend() {
        set_environment("CHUDWARE_BLEND_ISOLATION", value_ ? value_->c_str() : nullptr);
    }
private:
    std::optional<std::string> value_;
};

geom::FilletValidationResult validate_generated_cap(const TopoDS_Shape& candidate,
                                                   double z, double limit,
                                                   double minimum, double maximum) {
    double cap = std::numeric_limits<double>::infinity();
    for (TopExp_Explorer it(candidate, TopAbs_VERTEX); it.More(); it.Next()) {
        const gp_Pnt p = BRep_Tool::Pnt(TopoDS::Vertex(it.Current()));
        if (std::abs(p.Z() - z) <= 1e-7 && std::abs(p.Y()) <= 1e-7 &&
            p.X() > minimum && p.X() < maximum)
            cap = std::min(cap, p.X());
    }
    if (!std::isfinite(cap) || cap >= limit)
        return {geom::FilletValidationStatus::rejected, "generated end cap exceeds its limit"};
    return {};
}

geom::FilletValidationResult validate_precision_caps(const TopoDS_Shape& candidate,
                                                    double first_z, double last_z) {
    auto first = validate_generated_cap(candidate, first_z, 1.9e-4, 2e-5, 0.01);
    if (first.status != geom::FilletValidationStatus::valid) return first;
    return validate_generated_cap(candidate, last_z, 8e-5, 2e-5, 0.01);
}

int count_surf(const render::BodyMesh& b, uint8_t surf_type) {
    int n = 0;
    for (const render::FaceRange& f : b.faces)
        if (f.surf_type == surf_type) ++n;
    return n;
}

// Translate a shape by (dx,dy,dz) — used to position the second box / the cut cylinder.
TopoDS_Shape translated(const TopoDS_Shape& s, double dx, double dy, double dz) {
    gp_Trsf t;
    t.SetTranslation(gp_Vec(dx, dy, dz));
    return BRepBuilderAPI_Transform(s, t, true).Shape();
}

// A cylinder of radius `r`, length `h`, with its base centre at `base` and its axis
// along +Z (BRepPrimAPI_MakeCylinder on a gp_Ax2). Used as the cut tool for through
// holes — precise axis control is easier here than lifting a solved circle, and the
// spec explicitly allows BRepPrimAPI_MakeCylinder for the boolean cases.
TopoDS_Shape cylinder_z(const gp_Pnt& base, double r, double h) {
    gp_Ax2 ax(base, gp_Dir(0.0, 0.0, 1.0));
    return BRepPrimAPI_MakeCylinder(ax, r, h).Shape();
}

constexpr double PI = 3.14159265358979323846;

}  // namespace

// A fillet corner patch (a cylindrical face with a degenerated edge) next to same-domain
// cylinders, taken from a real part. Merging them made OCCT 7.9.1 dereference a null
// pcurve and killed the daemon on every later boolean of that part.
TEST_CASE("unify_same_domain survives a fillet corner patch beside same-domain faces") {
    TopoDS_Shape patch;
    BRep_Builder builder;
    const auto fixture = chudware::source::path("core/tests/fixtures/fillet_corner_patch.brep");
    REQUIRE(BRepTools::Read(patch, fixture.c_str(), builder));
    const auto area = [](const TopoDS_Shape& shape) {
        GProp_GProps props;
        BRepGProp::SurfaceProperties(shape, props);
        return props.Mass();
    };
    const TopoDS_Shape unified = geom::unify_same_domain(patch);
    REQUIRE_FALSE(unified.IsNull());
    CHECK(area(unified) == doctest::Approx(area(patch)).epsilon(1e-9));
    bool patch_kept = false;
    for (TopExp_Explorer fx(unified, TopAbs_FACE); fx.More() && !patch_kept; fx.Next())
        patch_kept = geom::is_degenerate_patch(TopoDS::Face(fx.Current()));
    CHECK(patch_kept);
}

// A boolean that went wrong upstream leaves a BRepCheck-invalid solid. On such a finger
// part, the next cut's UnifySameDomain merged faces without bound until the kernel killed
// hostd at its 20 GB limit. An invalid shape is handed back untouched.
TEST_CASE("cut_unify leaves a result its caller refuses un-unified") {
    // A flush pocket splits the top face; unify merges the survivors back, a refusal does not.
    const TopoDS_Shape base = BRepPrimAPI_MakeBox(10, 10, 10).Shape();
    const TopoDS_Shape tool = BRepPrimAPI_MakeBox(gp_Pnt(2, 2, 5), 2, 2, 5).Shape();
    int calls = 0;
    bool warned = true;
    const TopoDS_Shape refused = geom::cut_unify(base, tool, [&](const TopoDS_Shape&, bool w) {
        ++calls;
        warned = w;
        return false;
    });
    const TopoDS_Shape unified = geom::cut_unify(base, tool, [](const TopoDS_Shape&, bool) { return true; });
    CHECK(calls == 1);
    CHECK_FALSE(warned);  // a clean cut reports no warnings, so callers can skip their check
    REQUIRE_FALSE(refused.IsNull());
    auto faces = [](const TopoDS_Shape& s) {
        int n = 0;
        for (TopExp_Explorer e(s, TopAbs_FACE); e.More(); e.Next()) ++n;
        return n;
    };
    CHECK(faces(refused) >= faces(unified));
}

TEST_CASE("a cut that leaves nothing to merge keeps the faces it did not touch") {
    // Two spline walls that meet along an edge: only trying tells whether they merge.
    BRepOffsetAPI_ThruSections loft(Standard_True);
    for (const double z : {0.0, 20.0, 50.0}) {
        const gp_Elips ring(gp_Ax2(gp_Pnt(z / 10, 0, z), gp::DZ()), 20 - z / 10, 9 + z / 20);
        loft.AddWire(BRepBuilderAPI_MakeWire(BRepBuilderAPI_MakeEdge(ring, 0, M_PI).Edge(),
                                             BRepBuilderAPI_MakeEdge(ring, M_PI, 2 * M_PI).Edge()).Wire());
    }
    loft.Build();
    const TopoDS_Shape body = loft.Shape();
    const TopoDS_Shape out =
        geom::cut_unify(body, BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(5, 0, -1), gp::DZ()), 2, 60).Shape());
    CHECK_FALSE(geom::nothing_to_unify(out));

    TopTools_MapOfShape before;
    for (TopExp_Explorer ex(body, TopAbs_FACE); ex.More(); ex.Next()) before.Add(ex.Current());
    REQUIRE(before.Extent() == 4);
    int kept = 0, faces = 0;
    for (TopExp_Explorer ex(out, TopAbs_FACE); ex.More(); ex.Next(), ++faces)
        kept += before.Contains(ex.Current());
    CHECK(faces == 5);
    CHECK(kept == 2);  // the walls; the hole goes through both caps
}

TEST_CASE("an edited body is measured from the faces it kept, with the same result") {
    // A box, a cylinder, a cone and a torus face, plus the spline wall of a loft.
    TopoDS_Shape body = BRepPrimAPI_MakeBox(gp_Pnt(300, -40, 7), 60, 50, 40).Shape();
    body = geom::cut(body, BRepPrimAPI_MakeCone(gp_Ax2(gp_Pnt(320, -20, 6), gp::DZ()), 9, 4, 50).Shape());
    body = geom::cut(body, BRepPrimAPI_MakeTorus(gp_Ax2(gp_Pnt(320, -20, 47), gp::DZ()), 12, 3).Shape());
    BRepOffsetAPI_ThruSections loft(Standard_True);
    for (const double z : {5.0, 20.0, 50.0}) {
        const gp_Ax2 at(gp_Pnt(345 + z / 10, -5, z), gp::DZ());
        loft.AddWire(BRepBuilderAPI_MakeWire(BRepBuilderAPI_MakeEdge(
            gp_Elips(at, 9 - z / 10, 3 - z / 25)).Edge()).Wire());
    }
    loft.Build();
    body = geom::cut(body, loft.Shape());

    const auto occt = [](const TopoDS_Shape& s) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(s, props);
        return doctest::Approx(props.Mass()).epsilon(1e-13);
    };
    geom::VolumeParts before;
    CHECK(geom::exact_volume(body, &before) == occt(body));
    CHECK(before.integrated() > 30);
    const int all = before.integrated();
    CHECK(geom::exact_volume(body, &before) == geom::exact_volume(body));
    CHECK(before.integrated() == all);

    // A hole through two faces, away from their outline: its wall is new, and one edge in each.
    const TopoDS_Shape edited =
        geom::cut(body, BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(305, 5, 6), gp::DZ()), 2, 50).Shape());
    const double fresh = geom::exact_volume(edited);
    CHECK(fresh == occt(edited));
    geom::VolumeParts after;
    CHECK(geom::exact_volume(edited, &after, &before) == fresh);  // bit for bit
    CHECK(after.integrated() == 6);

    // The same parts, moved: nothing is taken from the old place.
    gp_Trsf shift;
    shift.SetTranslation(gp_Vec(500, 0, 0));
    const TopoDS_Shape moved = edited.Moved(TopLoc_Location(shift));
    CHECK(geom::exact_volume(moved, nullptr, &after) == occt(moved));
}

// The shortcuts a chain of primitive cuts and bosses takes must answer exactly what the full
// kernel passes would: a feature that merges nothing skips the unify, the validity check
// looks at the new faces only, and the volume is BRepGProp's but for rounding.
TEST_CASE("shortcuts along a chain of cuts and bosses agree with the full kernel passes") {
    const auto count = [](const TopoDS_Shape& s, TopAbs_ShapeEnum kind) {
        TopTools_IndexedMapOfShape map;
        TopExp::MapShapes(s, kind, map);
        return map.Extent();
    };
    int skipped = 0, merged = 0;
    const auto check_unify = [&](const TopoDS_Shape& raw) {
        BRepBuilderAPI_Copy copy(raw, Standard_False, Standard_False);
        ShapeUpgrade_UnifySameDomain full(copy.Shape(), true, true, false);
        full.Build();
        const bool same = count(full.Shape(), TopAbs_FACE) == count(raw, TopAbs_FACE) &&
                          count(full.Shape(), TopAbs_EDGE) == count(raw, TopAbs_EDGE);
        if (geom::nothing_to_unify(raw)) {
            CHECK(same);
            CHECK(geom::unify_same_domain(raw).IsSame(raw));
            ++skipped;
        } else if (!same) {
            ++merged;
        }
    };
    const auto check_volume = [](const TopoDS_Shape& s) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(s, props);
        CHECK(geom::exact_volume(s) == doctest::Approx(props.Mass()).epsilon(1e-13));
    };

    TopoDS_Shape body = BRepPrimAPI_MakeBox(120, 80, 10).Shape();
    for (int i = 0; i < 36; ++i) {  // through holes, blind pockets and bosses
        const double x = 8 + 9 * (i % 12), y = 15 + 25 * (i / 12);
        const gp_Ax2 at(gp_Pnt(x, y, i % 3 == 1 ? 6 : -1), gp::DZ());
        const TopoDS_Shape tool = i % 3 == 2
            ? BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(x, y, 9), gp::DZ()), 2.5, 6).Shape()
            : BRepPrimAPI_MakeCylinder(at, 2.0 + 0.05 * i, 12).Shape();
        const TopoDS_Shape raw = i % 3 == 2 ? geom::fuse(body, tool) : geom::cut(body, tool);
        REQUIRE_FALSE(raw.IsNull());
        check_unify(raw);
        CHECK(geom::valid_except_shared_faces(raw, body));
        CHECK(BRepCheck_Analyzer(raw).IsValid());
        const bool outward = body.ShapeType() == TopAbs_SOLID;
        const TopoDS_Shape next = i % 3 == 2
            ? geom::fuse_unify(body, tool, geom::BooleanAccept(), outward)
            : geom::cut_unify(body, tool, geom::BooleanAccept(), outward);
        CHECK(count(next, TopAbs_FACE) == count(raw, TopAbs_FACE));
        check_volume(next);
        body = next;
    }
    CHECK(skipped == 36);
    CHECK(count(body, TopAbs_FACE) > 48);  // large enough that the volume runs on the pool

    // Flush and concentric neighbours do merge, and are never skipped.
    const TopoDS_Shape block = BRepPrimAPI_MakeBox(10, 10, 10).Shape();
    check_unify(geom::fuse(block, BRepPrimAPI_MakeBox(gp_Pnt(10, 0, 0), 5, 10, 10).Shape()));
    check_unify(geom::fuse(BRepPrimAPI_MakeCylinder(4, 10).Shape(),
        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 0, 10), gp::DZ()), 4, 5).Shape()));
    CHECK(merged == 2);

    // An invalid new face is reported: a face whose wire is left open.
    BRep_Builder builder;
    TopoDS_Shell shell;
    builder.MakeShell(shell);
    bool broken = false;
    for (TopExp_Explorer fx(block, TopAbs_FACE); fx.More(); fx.Next()) {
        if (broken) {
            builder.Add(shell, fx.Current());
            continue;
        }
        TopoDS_Face open = TopoDS::Face(fx.Current().EmptyCopied());
        TopoDS_Wire wire;
        builder.MakeWire(wire);
        TopExp_Explorer ex(fx.Current(), TopAbs_EDGE);
        for (ex.Next(); ex.More(); ex.Next()) builder.Add(wire, ex.Current());
        builder.Add(open, wire);
        builder.Add(shell, open);
        broken = true;
    }
    TopoDS_Solid solid;
    builder.MakeSolid(solid);
    builder.Add(solid, shell);
    CHECK_FALSE(BRepCheck_Analyzer(solid).IsValid());
    CHECK_FALSE(geom::valid_except_shared_faces(solid, block));

    // Only the faces that reach the box are near it.
    Bnd_Box corner;
    corner.Update(9, 9, 9, 12, 12, 12);
    CHECK(count(geom::faces_near(block, corner), TopAbs_FACE) == 3);
    Bnd_Box away;
    away.Update(20, 20, 20, 21, 21, 21);
    CHECK(geom::faces_near(block, away).IsNull());
}

TEST_CASE("a solid whose shell does not close is told from one that does") {
    const TopoDS_Shape plain = geom::make_box(10, 10, 10);
    const TopoDS_Shape round = cylinder_z(gp_Pnt(0, 0, 0), 5, 10);
    const TopoDS_Shape beside = translated(geom::make_box(10, 10, 10), 50, 0, 0);
    TopoDS_Compound none;
    BRep_Builder().MakeCompound(none);
    // The faces of `from` but for the first `skip`, the next `turn` of them inside out, in a shell.
    const auto solid = [](const std::vector<TopoDS_Shape>& from, int skip, int turn, bool twice) {
        BRep_Builder builder;
        TopoDS_Shell shell;
        builder.MakeShell(shell);
        for (const TopoDS_Shape& s : from)
            for (TopExp_Explorer ex(s, TopAbs_FACE); ex.More(); ex.Next()) {
                if (skip-- > 0) continue;
                builder.Add(shell, turn-- > 0 ? ex.Current().Reversed() : ex.Current());
                if (twice) builder.Add(shell, ex.Current());
                twice = false;
            }
        shell.Closed(Standard_True);
        TopoDS_Solid out;
        builder.MakeSolid(out);
        builder.Add(out, shell);
        return TopoDS_Shape(out);
    };
    struct Case {
        const char* name;
        TopoDS_Shape shape;
        bool valid;
    };
    for (const Case& c : std::vector<Case>{
             {"box", solid({plain}, 0, 0, false), true},
             {"cylinder", solid({round}, 0, 0, false), true},
             {"sphere", geom::make_sphere(5), true},
             {"no lid", solid({plain}, 1, 0, false), false},
             {"no side", solid({round}, 1, 0, false), false},
             {"one face inside out", solid({plain}, 0, 1, false), false},
             {"a face twice", solid({plain}, 0, 0, true), false},
             {"two boxes in one shell", solid({plain, beside}, 0, 0, false), false}}) {
        CAPTURE(std::string(c.name));
        CHECK(BRepCheck_Analyzer(c.shape).IsValid() == c.valid);
        CHECK(geom::valid_except_shared_faces(c.shape, none) == c.valid);
    }
}

TEST_CASE("surely_apart: a tool that touches a body is apart from it, one that reaches in is not") {
    const auto box = [](double x, double y, double z, double l, double w, double h) {
        return geom::make_box_at(x, y, z, l, w, h);
    };
    const auto both = [](const TopoDS_Shape& a, const TopoDS_Shape& b) {
        BRep_Builder builder;
        TopoDS_Compound out;
        builder.MakeCompound(out);
        builder.Add(out, a);
        builder.Add(out, b);
        return TopoDS_Shape(out);
    };
    const TopoDS_Shape block = box(0, 0, 0, 40, 30, 20);
    const TopoDS_Shape on_top = box(5, 5, 20, 5, 5, 5), inside = box(5, 5, 5, 5, 5, 5);
    CHECK(geom::surely_apart(block, on_top));
    CHECK(geom::surely_apart(block, box(100, 0, 0, 5, 5, 5)));
    CHECK(geom::surely_apart(block, cylinder_z(gp_Pnt(20, 15, 20), 3, 20)));
    CHECK(geom::surely_apart(block, both(on_top, box(15, 5, 20, 5, 5, 5))));
    CHECK_FALSE(geom::surely_apart(block, inside));
    CHECK_FALSE(geom::surely_apart(block, box(5, 5, 19.99, 5, 5, 5)));
    CHECK_FALSE(geom::surely_apart(block, box(-1, -1, -1, 50, 50, 50)));
    CHECK_FALSE(geom::surely_apart(block, both(on_top, inside)));
    CHECK_FALSE(geom::surely_apart(both(box(100, 0, 0, 5, 5, 5), block), inside));
    CHECK_FALSE(geom::surely_apart(block, TopoDS_Compound()));

    // In the hole of a body is outside it; in the material around the hole is not.
    const TopoDS_Shape pipe = geom::cut(block, box(10, 10, -1, 20, 10, 30));
    CHECK(geom::surely_apart(pipe, box(12, 12, 5, 5, 5, 5)));
    CHECK_FALSE(geom::surely_apart(pipe, box(2, 2, 5, 5, 5, 5)));
}

// Flat faces with very many holes are checked in parts and triangulated by a sweep.
TEST_CASE("a plate with many holes is checked and meshed like any other") {
    const auto ring = [](double x, double y, double r) {
        const gp_Ax2 axis(gp_Pnt(x, y, 0), gp::DZ());
        return TopoDS::Wire(BRepBuilderAPI_MakeWire(
            BRepBuilderAPI_MakeEdge(gp_Circ(axis, r)).Edge()).Wire().Reversed());
    };
    // 100 holes in a 100 x 100 x 5 plate, tilted, and perhaps one more
    const auto plate = [&](const TopoDS_Wire& extra) {
        BRepBuilderAPI_MakePolygon outline(gp_Pnt(0, 0, 0), gp_Pnt(100, 0, 0), gp_Pnt(100, 100, 0),
                                           gp_Pnt(0, 100, 0), Standard_True);
        BRepBuilderAPI_MakeFace face(gp_Pln(gp::XOY()), outline.Wire());
        for (int i = 0; i < 100; ++i) face.Add(ring(5 + 10 * (i % 10), 5 + 10 * (i / 10), 3));
        if (!extra.IsNull()) face.Add(extra);
        const TopoDS_Shape solid = BRepPrimAPI_MakePrism(face.Face(), gp_Vec(0, 0, 5)).Shape();
        gp_Trsf tilt;
        tilt.SetRotation(gp_Ax1(gp_Pnt(3, 4, 5), gp_Dir(1, 2, 3)), 0.7);
        return BRepBuilderAPI_Transform(solid, tilt, Standard_True).Shape();
    };
    TopoDS_Compound none;
    BRep_Builder().MakeCompound(none);

    const TopoDS_Shape good = plate({});
    REQUIRE(BRepCheck_Analyzer(good).IsValid());
    CHECK(geom::valid_except_shared_faces(good, none));
    CHECK(geom::brep_valid(good));
    CHECK(geom::brep_valid(plate(ring(10, 10, 0.5))));
    // The faces of a plate before its extra hole, the only one narrower than 5, was made.
    const auto before = [&](const TopoDS_Shape& after) {
        const auto extra = [](const TopoDS_Shape& s) {
            const BRepAdaptor_Curve curve(TopoDS::Edge(TopExp_Explorer(s, TopAbs_EDGE).Current()));
            return curve.GetType() == GeomAbs_Circle && curve.Circle().Radius() < 2.5;
        };
        BRep_Builder builder;
        TopoDS_Compound faces;
        builder.MakeCompound(faces);
        for (TopExp_Explorer ex(after, TopAbs_FACE); ex.More(); ex.Next()) {
            TopoDS_Shape face = ex.Current().EmptyCopied();
            bool side = false;
            for (TopoDS_Iterator wire(ex.Current()); wire.More(); wire.Next())
                if (!extra(wire.Value())) builder.Add(face, wire.Value());
                else side = ex.Current().NbChildren() == 1;
            if (!side) builder.Add(faces, face);
        }
        return faces;
    };
    const TopoDS_Shape drilled = plate(ring(10, 10, 0.5));
    REQUIRE(BRepCheck_Analyzer(before(drilled)).IsValid());
    CHECK(geom::valid_except_shared_faces(drilled, before(drilled)));
    // holes that cross, lie one in the other, cross the outline or lie outside it
    for (const TopoDS_Wire& extra :
         {ring(8, 5, 2), ring(5, 5, 1), ring(100, 10, 0.5), ring(150, 10, 2)}) {
        const TopoDS_Shape bad = plate(extra);
        REQUIRE_FALSE(BRepCheck_Analyzer(bad).IsValid());
        CHECK_FALSE(geom::valid_except_shared_faces(bad, none));
        REQUIRE(BRepCheck_Analyzer(before(bad)).IsValid());
        CHECK_FALSE(geom::valid_except_shared_faces(bad, before(bad)));
        CHECK_FALSE(geom::brep_valid(bad));
    }

    geom::mesh_body(good, 0.01, 0.1);
    int flat = 0;
    for (TopExp_Explorer ex(good, TopAbs_FACE); ex.More(); ex.Next()) {
        const TopoDS_Face face = TopoDS::Face(ex.Current());
        if (face.NbChildren() < 100) continue;
        ++flat;
        TopLoc_Location at;
        const Handle(Poly_Triangulation) mesh = BRep_Tool::Triangulation(face, at);
        REQUIRE_FALSE(mesh.IsNull());
        // every node is on the boundary: n - 2 + 2 * holes triangles
        CHECK(mesh->NbTriangles() == mesh->NbNodes() - 2 + 200);
        double area = 0.0;
        for (int i = 1; i <= mesh->NbTriangles(); ++i) {
            int a, b, c;
            mesh->Triangle(i).Get(a, b, c);
            area += 0.5 * gp_Vec(mesh->Node(a), mesh->Node(b))
                              .Crossed(gp_Vec(mesh->Node(a), mesh->Node(c))).Magnitude();
        }
        CHECK(area == doctest::Approx(10000.0 - 900.0 * M_PI).epsilon(5e-3));
    }
    CHECK(flat == 2);
}

// With a set of known valid bodies only the faces a step touched are checked. A body in the set
// must pass the full check, and the result must be the one the full check leads to.
TEST_CASE("a chain of merging steps keeps track of its valid bodies") {
    const auto faces = [](const TopoDS_Shape& s) {
        TopTools_IndexedMapOfShape map;
        TopExp::MapShapes(s, TopAbs_FACE, map);
        return map.Extent();
    };
    const geom::BooleanAccept any;
    TopTools_MapOfShape valid;
    TopoDS_Shape body = BRepPrimAPI_MakeBox(60, 40, 10).Shape();
    int known = 0;
    for (int i = 0; i < 12; ++i) {  // blocks flush with the end, slots flush with the floor
        const bool boss = i % 2 == 0;
        const TopoDS_Shape tool = boss
            ? BRepPrimAPI_MakeBox(gp_Pnt(60 + 5 * i, 0, 0), 10, 40, 10).Shape()
            : BRepPrimAPI_MakeBox(gp_Pnt(6 * i - 6, -1, 6), 12, 10, 5).Shape();
        const TopoDS_Shape plain = boss ? geom::fuse_unify(body, tool) : geom::cut_unify(body, tool);
        const TopoDS_Shape next = boss ? geom::fuse_unify(body, tool, any, true, &valid)
                                       : geom::cut_unify(body, tool, any, true, &valid);
        CHECK(faces(next) == faces(plain));
        CHECK(geom::exact_volume(next) == doctest::Approx(geom::exact_volume(plain)).epsilon(1e-12));
        if (valid.Contains(next)) {
            ++known;
            CHECK(BRepCheck_Analyzer(next).IsValid());
        }
        body = next;
    }
    CHECK(known >= 10);

    // Cavities that stay as they were are not placed again; one moved outside is reported.
    const auto cube = [](double x, double size) {
        return BRepPrimAPI_MakeBox(gp_Pnt(x, 0, 0), size, size, size).Shape();
    };
    const auto shell_of = [](const TopoDS_Shape& s) {
        return TopExp_Explorer(s, TopAbs_SHELL).Current();
    };
    const auto hollow = [&](const TopoDS_Shape& outer, const TopoDS_Shape& a, const TopoDS_Shape& b) {
        BRep_Builder make;
        TopoDS_Solid out;
        make.MakeSolid(out);
        make.Add(out, shell_of(outer));
        make.Add(out, shell_of(a).Reversed());
        make.Add(out, shell_of(b).Reversed());
        return out;
    };
    const TopoDS_Shape outer = BRepPrimAPI_MakeBox(gp_Pnt(-1, -1, -1), 40, 12, 12).Shape();
    const TopoDS_Shape inside = cube(0, 5), beside = cube(10, 5), outside = cube(60, 5);
    const TopoDS_Shape good = hollow(outer, inside, beside);
    REQUIRE(BRepCheck_Analyzer(good).IsValid());
    CHECK(geom::valid_except_shared_faces(good, good));
    CHECK(geom::valid_except_shared_faces(good, outer));
    const TopoDS_Shape bad = hollow(outer, inside, outside);
    REQUIRE_FALSE(BRepCheck_Analyzer(bad).IsValid());
    CHECK_FALSE(geom::valid_except_shared_faces(bad, good));

    // An open solid is neither unified nor remembered, even on a target that is known.
    BRep_Builder builder;
    TopoDS_Shell shell;
    builder.MakeShell(shell);
    for (TopExp_Explorer ex(body, TopAbs_FACE); ex.More(); ex.Next())
        if (shell.NbChildren() < 3) builder.Add(shell, ex.Current());
    TopoDS_Solid open;
    builder.MakeSolid(open);
    builder.Add(open, shell);
    REQUIRE_FALSE(BRepCheck_Analyzer(open).IsValid());
    valid.Add(body);
    CHECK(geom::unify_same_domain(open, body, valid).IsSame(open));
    CHECK_FALSE(valid.Contains(open));
}

TEST_CASE("unify_same_domain leaves an invalid solid alone") {
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(10.0, 10.0, 10.0).Shape();
    BRep_Builder builder;
    TopoDS_Shell open_shell;
    builder.MakeShell(open_shell);
    int kept = 0;
    for (TopExp_Explorer fx(box, TopAbs_FACE); fx.More(); fx.Next())
        if (kept++ < 5) builder.Add(open_shell, fx.Current());  // drop one face
    TopoDS_Solid broken;
    builder.MakeSolid(broken);
    builder.Add(broken, open_shell);
    REQUIRE_FALSE(BRepCheck_Analyzer(broken).IsValid());
    CHECK(geom::unify_same_domain(broken).IsSame(broken));
    // a valid shape is still unified (a copy comes back)
    CHECK_FALSE(geom::unify_same_domain(box).IsNull());
}

// The servo_lever screw-hole cut: the cut result has a planar face carrying a degenerated
// edge beside a coplanar face. Merging them made OCCT ask the planar reference face for
// the degenerated edge's pcurve, which it derives from a 3D curve the edge lacks, and
// dereference the null result (daemon SIGSEGV in ComputeMinEdgeSize).
TEST_CASE("unify_same_domain survives a planar face with a degenerated edge") {
    TopoDS_Shape body;
    BRep_Builder builder;
    const auto fixture = chudware::source::path("core/tests/fixtures/planar_degenerate_patch.brep");
    REQUIRE(BRepTools::Read(body, fixture.c_str(), builder));
    const auto volume = [](const TopoDS_Shape& shape) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(shape, props);
        return props.Mass();
    };
    const TopoDS_Shape unified = geom::unify_same_domain(body);
    REQUIRE_FALSE(unified.IsNull());
    CHECK(volume(unified) == doctest::Approx(volume(body)).epsilon(1e-9));
}

// Two coaxial R3 cylinder faces whose axes run in opposite directions, cut from the TBOT
// btn_clamp_R pad after a sketch edit made the pad arc exactly concentric with a hole.
// Merging them never returned on Fedora's OCCT (7.9.1 sources): one engine thread spun
// in RelocatePCurvesToNewUorigin for over 20 minutes. They must stay two faces.
TEST_CASE("unify_same_domain keeps reversed coaxial cylinders apart instead of hanging") {
    TopoDS_Shape pair;
    BRep_Builder builder;
    const auto fixture = chudware::source::path("core/tests/fixtures/reversed_coaxial_cylinders.brep");
    REQUIRE(BRepTools::Read(pair, fixture.c_str(), builder));
    CHECK(geom::has_unsafe_merge(pair));
    const auto area = [](const TopoDS_Shape& shape) {
        GProp_GProps props;
        BRepGProp::SurfaceProperties(shape, props);
        return props.Mass();
    };
    const TopoDS_Shape unified = geom::unify_same_domain(pair);
    REQUIRE_FALSE(unified.IsNull());
    int faces = 0;
    for (TopExp_Explorer fx(unified, TopAbs_FACE); fx.More(); fx.Next()) ++faces;
    CHECK(faces == 2);
    CHECK(area(unified) == doctest::Approx(area(pair)).epsilon(1e-9));
}

// The guard above must not cost ordinary merges: stacked coaxial cylinders running the
// same way still fuse into one lateral face.
TEST_CASE("unify_same_domain still merges coaxial cylinders that run the same way") {
    const TopoDS_Shape lower =
        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1)), 3.0, 5.0).Shape();
    const TopoDS_Shape upper =
        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 0, 5), gp_Dir(0, 0, 1)), 3.0, 5.0).Shape();
    const TopoDS_Shape fused = geom::fuse_unify(lower, upper);
    REQUIRE_FALSE(fused.IsNull());
    CHECK_FALSE(geom::has_unsafe_merge(fused));
    int cylinders = 0;
    for (TopExp_Explorer fx(fused, TopAbs_FACE); fx.More(); fx.Next())
        if (BRepAdaptor_Surface(TopoDS::Face(fx.Current())).GetType() == GeomAbs_Cylinder)
            ++cylinders;
    CHECK(cylinders == 1);
}

// 1. FUSE two overlapping boxes. Box A: 20x20x20 at the origin. Box B: 20x20x20
//    translated by (+10,+10,+10) -> the two overlap in a 10x10x10 cube. The union
//    volume must be V_A + V_B - V_overlap = 8000 + 8000 - 1000 = 15000, and the
//    result must be a SINGLE solid (one shell -> a connected body).
TEST_CASE("fuse: two overlapping boxes -> union volume, single solid") {
    const double S = 20.0, OFF = 10.0;
    TopoDS_Shape a = geom::make_box(S, S, S);
    TopoDS_Shape b = translated(geom::make_box(S, S, S), OFF, OFF, OFF);

    TopoDS_Shape u = geom::fuse(a, b);
    REQUIRE_FALSE(u.IsNull());

    const float color[3] = {0.71f, 0.76f, 0.82f};
    Loaded ld = roundtrip(u, "Fuse", color);
    REQUIRE(ld.doc.bodies.size() == 1);
    const render::BodyMesh& bm = ld.doc.bodies[0];
    check_common(bm);

    const double overlap = OFF * OFF * OFF;                    // 10x10x10 = 1000
    const double expected = S * S * S + S * S * S - overlap;   // 15000
    const double vol = solid_volume(u);
    double lo[3], hi[3];
    bbox(bm, lo, hi);
    MESSAGE("fuse: faces=" << bm.faces.size() << " planar=" << count_surf(bm, 0)
            << " volume=" << vol << " (expected " << expected << ")"
            << " bbox=" << (hi[0]-lo[0]) << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2]));

    CHECK(vol == doctest::Approx(expected).epsilon(1e-3));
    // The union of two overlapping boxes is one connected solid: an L-shaped step
    // block, all-planar, with the staircase union bbox spanning 0..(S+OFF) on each axis.
    for (const render::FaceRange& f : bm.faces) CHECK(f.surf_type == 0);  // all planar
    CHECK((hi[0] - lo[0]) == doctest::Approx(S + OFF).epsilon(1e-4));
    CHECK((hi[1] - lo[1]) == doctest::Approx(S + OFF).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(S + OFF).epsilon(1e-4));
}

// fuse_all skips the boolean for parts that cannot meet. The solids, their order and the
// faces of the untouched ones must stay what folding fuse_unify gives.
TEST_CASE("fuse_all gives what fusing the parts one by one gives") {
    const auto cylinder = [](double x, double y, double r, double h) {
        return TopoDS_Shape(
            BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(x, y, 0), gp::DZ()), r, h).Shape());
    };
    std::vector<TopoDS_Shape> parts;
    for (int i = 0; i < 12; ++i) parts.push_back(cylinder(10.0 * (i % 4), 10.0 * (i / 4), 3, 8));
    const std::vector<TopoDS_Shape> apart = parts;
    parts.push_back(cylinder(14, 0, 2, 8));                                // joins the second
    parts.push_back(translated(geom::make_box(4, 4, 8), 60, 0, 0));
    parts.push_back(translated(geom::make_box(4, 4, 8), 64, 0, 0));        // shares a side face
    parts.push_back(cylinder(60, 40, 9, 8));
    parts.push_back(cylinder(60, 40, 2, 4));                               // inside the last
    parts.push_back(translated(geom::make_box(8, 8, 8), 34, 24, 0));       // clear of all by 1
    for (double x : {80.0, 90.0})  // two slabs already welded, as a two-direction extrude is
        parts.push_back(geom::fuse_unify(translated(geom::make_box(4, 4, 8), x, 0, 0),
                                         translated(geom::make_box(4, 4, 2), x, 0, 8)));
    parts.push_back(cylinder(100, 0, 3, 8));
    for (const std::vector<TopoDS_Shape>& set : {apart, parts}) {
        TopoDS_Shape fold = set.front();
        for (std::size_t i = 1; i < set.size(); ++i) fold = geom::fuse_unify(fold, set[i]);
        const TopoDS_Shape all = geom::fuse_all(set);
        REQUIRE_FALSE(all.IsNull());
        CHECK(all.ShapeType() == fold.ShapeType());
        std::vector<TopoDS_Shape> want, got;
        for (TopExp_Explorer ex(fold, TopAbs_SOLID); ex.More(); ex.Next()) want.push_back(ex.Current());
        for (TopExp_Explorer ex(all, TopAbs_SOLID); ex.More(); ex.Next()) got.push_back(ex.Current());
        REQUIRE(got.size() == want.size());
        CHECK(want.size() == (set.size() == 12 ? 12 : 18));
        for (std::size_t i = 0; i < want.size(); ++i) {
            CAPTURE(i);
            GProp_GProps a, b;
            BRepGProp::VolumeProperties(want[i], a);
            BRepGProp::VolumeProperties(got[i], b);
            CHECK(b.Mass() == doctest::Approx(a.Mass()).epsilon(1e-12));
            CHECK(a.CentreOfMass().Distance(b.CentreOfMass()) < 1e-9);
            CHECK(got[i].Orientation() == want[i].Orientation());
            TopExp_Explorer fa(want[i], TopAbs_FACE), fb(got[i], TopAbs_FACE);
            for (; fa.More() && fb.More(); fa.Next(), fb.Next())
                if (set.size() == 12) CHECK(fa.Current().IsEqual(fb.Current()));
            CHECK(fa.More() == fb.More());
        }
    }
    CHECK(geom::fuse_all({}).IsNull());
    CHECK(geom::fuse_all({apart[0], TopoDS_Shape()}).IsNull());
    CHECK(geom::fuse_all({apart[0]}).IsEqual(apart[0]));
}

// 2. CUT a box minus a fully-penetrating cylinder -> a drilled block. Box 30x30x20 at
//    the origin; cylinder r=6, axis +Z through the centre, length 20 (flush through the
//    top & bottom faces). Volume = box - pi r^2 h = 30*30*20 - pi*36*20. The hole wall
//    must appear as a cylindrical face (surf_type==1) in the tessellation.
TEST_CASE("cut: box minus a through-cylinder -> drilled hole, cyl wall present") {
    const double W = 30.0, H = 30.0, D = 20.0, R = 6.0;
    TopoDS_Shape box = geom::make_box(W, H, D);
    // Base at the box's centre on the bottom face; full depth D so it exits the top.
    TopoDS_Shape drill = cylinder_z(gp_Pnt(W / 2, H / 2, 0.0), R, D);

    TopoDS_Shape part = geom::cut(box, drill);
    REQUIRE_FALSE(part.IsNull());

    const float color[3] = {0.6f, 0.6f, 0.6f};
    Loaded ld = roundtrip(part, "Cut", color);
    REQUIRE(ld.doc.bodies.size() == 1);
    const render::BodyMesh& bm = ld.doc.bodies[0];
    check_common(bm);

    const double expected = W * H * D - PI * R * R * D;
    const double vol = solid_volume(part);
    MESSAGE("cut: faces=" << bm.faces.size() << " cylinder=" << count_surf(bm, 1)
            << " planar=" << count_surf(bm, 0)
            << " volume=" << vol << " (expected " << expected << ")");

    CHECK(vol == doctest::Approx(expected).epsilon(1e-3));
    CHECK(count_surf(bm, 1) >= 1);  // the cylindrical hole wall
    CHECK(count_surf(bm, 0) >= 6);  // the box's 6 planar faces survive (2 with a hole)
}

TEST_CASE("CutOperation gives what the kernel's own cut gives, to the byte") {
    const auto box = [](double x, double y, double z, double l, double w, double h) {
        return geom::make_box_at(x, y, z, l, w, h);
    };
    const auto gather = [](const std::vector<TopoDS_Shape>& shapes) {
        BRep_Builder builder;
        TopoDS_Compound all;
        builder.MakeCompound(all);
        for (const TopoDS_Shape& s : shapes) builder.Add(all, s);
        return TopoDS_Shape(all);
    };
    const auto grid = [](int n, const std::function<TopoDS_Shape(double, double)>& one) {
        std::vector<TopoDS_Shape> out;
        for (int i = 0; i < n; ++i)
            for (int j = 0; j < n; ++j) out.push_back(one(10.0 * i + 10, 10.0 * j + 10));
        return out;
    };
    const auto hole = [](double x, double y) { return cylinder_z(gp_Pnt(x, y, -1), 3.0, 12.0); };
    const auto pocket = [&](double x, double y) { return box(x - 2, y - 3, 5, 4, 6, 3); };
    const TopoDS_Shape plate = box(0, 0, 0, 70, 70, 8), block = box(0, 0, 0, 40, 30, 20);
    const TopoDS_Shape left = box(0, 0, 0, 20, 30, 20), right = box(20, 0, 0, 20, 30, 20);
    struct Case {
        const char* name;
        std::vector<TopoDS_Shape> target, tools;
        double volume;
    };
    const double disc = PI * 9;
    const std::vector<Case> cases{
        {"holes", {plate}, {gather(grid(6, hole))}, 39200 - 36 * disc * 8},
        {"holes, one by one", {plate}, grid(6, hole), 39200 - 36 * disc * 8},
        {"pockets flush with the top", {plate}, {gather(grid(6, pocket))}, 39200 - 36 * 72},
        {"blind hole", {block}, {cylinder_z(gp_Pnt(20, 15, 12), 3, 20)}, 24000 - disc * 8},
        {"hollow", {block}, {box(10, 10, 5, 5, 5, 5)}, 23875},
        {"split in two", {block}, {box(15, -1, -1, 5, 40, 40)}, 21000},
        {"corner", {block}, {box(0, 0, 0, 10, 10, 20)}, 22000},
        {"touching from outside", {block}, {box(10, 10, 20, 10, 10, 20)}, 24000},
        {"missed", {block}, {box(100, 0, 0, 5, 5, 5)}, 24000},
        {"swallowed", {block}, {box(-1, -1, -1, 50, 50, 50)}, 0},
        {"side by side", {block}, {box(10, 10, 5, 5, 5, 15), box(15, 10, 5, 5, 5, 15)}, 23250},
        {"overlapping", {block}, {box(10, 10, 5, 8, 5, 15), box(15, 10, 5, 5, 5, 15)}, 23250},
        {"touching bodies", {left, right}, {box(10, 10, 5, 10, 10, 10)}, 23000},
        {"across two bodies", {left, right}, {box(15, 10, 5, 10, 10, 15)}, 22500},
    };
    const auto list = [](const std::vector<TopoDS_Shape>& shapes) {
        TopTools_ListOfShape out;
        for (const TopoDS_Shape& s : shapes) out.Append(s);
        return out;
    };
    const auto text = [](const TopoDS_Shape& s) {
        std::ostringstream out;
        BRepTools::Write(s, out);
        return out.str();
    };
    for (const Case& c : cases) {
        CAPTURE(std::string(c.name));
        BRepAlgoAPI_Cut kernel;
        geom::CutOperation ours;
        for (BRepAlgoAPI_Cut* op : {&kernel, static_cast<BRepAlgoAPI_Cut*>(&ours)}) {
            op->SetArguments(list(c.target));
            op->SetTools(list(c.tools));
            op->SetNonDestructive(Standard_True);
            op->Build();
            REQUIRE(op->IsDone());
        }
        CHECK(solid_volume(ours.Shape()) == doctest::Approx(c.volume).epsilon(1e-9));
        CHECK(BRepCheck_Analyzer(ours.Shape()).IsValid());
        CHECK(text(ours.Shape()) == text(kernel.Shape()));
        for (const auto* inputs : {&c.target, &c.tools})
            for (const TopoDS_Shape& input : *inputs)
                for (TopExp_Explorer ex(input, TopAbs_FACE); ex.More(); ex.Next()) {
                    const TopoDS_Shape& face = ex.Current();
                    CHECK(ours.IsDeleted(face) == kernel.IsDeleted(face));
                    CHECK(ours.Modified(face).Extent() == kernel.Modified(face).Extent());
                }
    }
}

TEST_CASE("cuts in a row give the kernel's own result and remember the earlier holes") {
    const auto text = [](const TopoDS_Shape& s) {
        std::ostringstream out;
        BRepTools::Write(s, out);
        return out.str();
    };
    // Round and square holes through a plate, blind ones from above and, last, ones that run
    // into the others, into the rim and into each other.
    std::vector<TopoDS_Shape> tools;
    for (int i = 0; i < 24; ++i) {
        const double x = 10.0 * (i % 6) + 10, y = 10.0 * (i / 6) + 10;
        if (i % 3 == 1) tools.push_back(geom::make_box_at(x - 2, y - 3, -1, 4, 6, 20));
        else tools.push_back(cylinder_z(gp_Pnt(x, y, i % 3 ? 5 : -1), 3.0, 20.0));
    }
    const std::size_t apart = tools.size();
    for (const auto& [x, y] : {std::pair{15.0, 12.0}, {0.0, 20.0}, {33.0, 41.0}, {70.0, 50.0}})
        tools.push_back(cylinder_z(gp_Pnt(x, y, -1), 4.0, 20.0));
    TopoDS_Shape ours = geom::make_box_at(0, 0, 0, 70, 50, 8), kernel = ours;
    const geom::CutMemory memory;
    const auto cut = [](BRepAlgoAPI_Cut&& op, const TopoDS_Shape& body, const TopoDS_Shape& tool) {
        TopTools_ListOfShape target, tools;
        target.Append(body);
        tools.Append(tool);
        op.SetArguments(target);
        op.SetTools(tools);
        op.SetNonDestructive(Standard_True);
        op.Build();
        REQUIRE(op.IsDone());
        return op.Shape();
    };
    for (std::size_t i = 0; i < tools.size(); ++i) {
        CAPTURE(i);
        ours = cut(geom::CutOperation(), ours, tools[i]);
        kernel = cut(BRepAlgoAPI_Cut(), kernel, tools[i]);
        CHECK(text(ours) == text(kernel));
        // The outline, the plug and the hole for each cut and side, and not every earlier hole.
        if (i + 1 == apart) CHECK(memory.classified() < 4 * static_cast<int>(apart));
    }
    CHECK(memory.classified() > 0);
}

TEST_CASE("faces_valid finds one bad face among many") {
    std::vector<TopoDS_Face> faces;
    for (int i = 0; i < 100; ++i)
        faces.push_back(BRepBuilderAPI_MakeFace(gp_Pln(), i, i + 1, 0, 1).Face());
    CHECK(geom::faces_valid(faces));
    CHECK(geom::faces_valid({}));
    // Its outline crosses itself.
    BRepBuilderAPI_MakePolygon bow(gp_Pnt(0, 0, 0), gp_Pnt(4, 4, 0), gp_Pnt(4, 0, 0),
                                   gp_Pnt(0, 3, 0), Standard_True);
    const TopoDS_Face crossed = BRepBuilderAPI_MakeFace(gp_Pln(), bow.Wire(), Standard_True).Face();
    CHECK_FALSE(geom::faces_valid({crossed}));
    faces[70] = crossed;
    CHECK_FALSE(geom::faces_valid(faces));
}

// 3. COMMON of two overlapping boxes -> exactly the shared volume. Same geometry as
//    case 1 (A at origin, B at +10,+10,+10), so the intersection is precisely the
//    10x10x10 overlap cube: volume = 1000, a 6-plane box spanning 10..20 on each axis.
TEST_CASE("common: two overlapping boxes -> exact overlap cube") {
    const double S = 20.0, OFF = 10.0;
    TopoDS_Shape a = geom::make_box(S, S, S);
    TopoDS_Shape b = translated(geom::make_box(S, S, S), OFF, OFF, OFF);

    TopoDS_Shape x = geom::common(a, b);
    REQUIRE_FALSE(x.IsNull());

    const float color[3] = {0.5f, 0.55f, 0.6f};
    Loaded ld = roundtrip(x, "Common", color);
    REQUIRE(ld.doc.bodies.size() == 1);
    const render::BodyMesh& bm = ld.doc.bodies[0];
    check_common(bm);

    const double expected = OFF * OFF * OFF;  // 10x10x10 = 1000
    const double vol = solid_volume(x);
    double lo[3], hi[3];
    bbox(bm, lo, hi);
    MESSAGE("common: faces=" << bm.faces.size() << " planar=" << count_surf(bm, 0)
            << " volume=" << vol << " (expected " << expected << ")"
            << " bbox=" << (hi[0]-lo[0]) << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2]));

    CHECK(vol == doctest::Approx(expected).epsilon(1e-4));
    // The intersection is an axis-aligned cube: 6 planar faces, OFF on a side.
    CHECK(bm.faces.size() == 6);
    for (const render::FaceRange& f : bm.faces) CHECK(f.surf_type == 0);
    CHECK((hi[0] - lo[0]) == doctest::Approx(OFF).epsilon(1e-4));
    CHECK((hi[1] - lo[1]) == doctest::Approx(OFF).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(OFF).epsilon(1e-4));
}

// 4. FILLET the 4 vertical edges of a box (dir=+Z) by radius r. Each vertical edge
//    becomes a quarter-cylinder, replacing a square corner column (side r, area r^2)
//    with a quarter-disc (area pi r^2 / 4). The 4 corners together remove
//    (4 - pi) r^2 of cross-section over the full depth D: volume = W*H*D - (4-pi) r^2 D.
//    The round must introduce >= 4 cylindrical faces (one per filleted edge).
TEST_CASE("fillet: 4 vertical box edges -> rounded corners, cyl faces present") {
    const double W = 40.0, H = 30.0, D = 20.0, R = 5.0;  // R well under H/2, W/2
    TopoDS_Shape box = geom::make_box(W, H, D);

    const geom::FilletResult rounded = geom::fillet_edges(box, R, Eigen::Vector3d(0, 0, 1));
    CHECK(rounded.failure == geom::FilletFailure::none);
    CHECK(rounded.requested_radius == R);
    CHECK(rounded.effective_radius == R);
    CHECK(rounded.probes == 1);
    CHECK(rounded.selected_edges == 4);
    CHECK(rounded.covered_edges == 4);
    TopoDS_Shape part = rounded.shape;
    REQUIRE_FALSE(part.IsNull());

    const float color[3] = {0.4f, 0.5f, 0.6f};
    Loaded ld = roundtrip(part, "Fillet", color);
    REQUIRE(ld.doc.bodies.size() == 1);
    const render::BodyMesh& bm = ld.doc.bodies[0];
    check_common(bm);

    const double expected = W * H * D - (4.0 - PI) * R * R * D;
    const double vol = solid_volume(part);
    double lo[3], hi[3];
    bbox(bm, lo, hi);
    MESSAGE("fillet: faces=" << bm.faces.size() << " cylinder=" << count_surf(bm, 1)
            << " planar=" << count_surf(bm, 0)
            << " volume=" << vol << " (expected " << expected << ")"
            << " bbox=" << (hi[0]-lo[0]) << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2]));

    CHECK(vol == doctest::Approx(expected).epsilon(1e-3));
    CHECK(count_surf(bm, 1) >= 4);  // 4 quarter-cylinder corner faces
    // Rounding stays within the original box bbox (corners removed, extents unchanged).
    CHECK((hi[0] - lo[0]) == doctest::Approx(W).epsilon(1e-4));
    CHECK((hi[1] - lo[1]) == doctest::Approx(H).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(D).epsilon(1e-4));
}

// 5. CHAMFER the 4 vertical edges of a box (dir=+Z) by setback d. Each vertical edge
//    loses a right-triangular prism of cross-section 1/2 d^2; 4 corners remove 2 d^2
//    over the depth D: volume = W*H*D - 2 d^2 D. The bevel must introduce new PLANAR
//    faces (one per chamfered edge) so the face count exceeds the plain box's 6.
TEST_CASE("chamfer: 4 vertical box edges -> beveled corners, extra planar faces") {
    const double W = 40.0, H = 30.0, D = 20.0, DD = 5.0;
    TopoDS_Shape box = geom::make_box(W, H, D);

    TopoDS_Shape part = geom::chamfer_edges(box, DD, Eigen::Vector3d(0, 0, 1));
    REQUIRE_FALSE(part.IsNull());

    const float color[3] = {0.55f, 0.5f, 0.45f};
    Loaded ld = roundtrip(part, "Chamfer", color);
    REQUIRE(ld.doc.bodies.size() == 1);
    const render::BodyMesh& bm = ld.doc.bodies[0];
    check_common(bm);

    const double expected = W * H * D - 2.0 * DD * DD * D;
    const double vol = solid_volume(part);
    MESSAGE("chamfer: faces=" << bm.faces.size() << " planar=" << count_surf(bm, 0)
            << " cylinder=" << count_surf(bm, 1)
            << " volume=" << vol << " (expected " << expected << ")");

    CHECK(vol == doctest::Approx(expected).epsilon(1e-3));
    // A chamfer is all-planar; the 4 new bevel facets push the face count above 6.
    CHECK(bm.faces.size() > 6);
    CHECK(count_surf(bm, 0) >= 10);  // 6 box faces (4 truncated) + 4 bevel facets
    CHECK(count_surf(bm, 1) == 0);   // no curved faces from a chamfer
}

// 6. COMPOSED MULTI-FEATURE PART (the payoff). Build a base block, CUT a through-hole
//    (a bore), then FILLET the outer vertical edges. This proves the ops COMPOSE into a
//    real part: the final volume = box - pi r_hole^2 D - (4 - pi) r_fillet^2 D, and the
//    tessellation carries BOTH the hole's cylinder wall AND the 4 fillet cylinder faces
//    (>= 5 cylindrical faces total).
TEST_CASE("composed: block + through-hole + filleted outer edges -> real part") {
    const double W = 50.0, H = 40.0, D = 25.0;
    const double R_HOLE = 8.0, R_FILLET = 6.0;

    // Base block (built through the prism path, like a real extrude feature).
    TopoDS_Shape block = geom::extrude_rect(W, H, D);

    // Bore a clean through-hole on the +Z axis at the block centre.
    TopoDS_Shape drill = cylinder_z(gp_Pnt(W / 2, H / 2, 0.0), R_HOLE, D);
    TopoDS_Shape bored = geom::cut(block, drill);
    REQUIRE_FALSE(bored.IsNull());

    // Round the 4 outer vertical edges. The inner hole wall is curved, so the dir=+Z
    // line filter selects ONLY the 4 straight outer vertical edges — not the bore.
    TopoDS_Shape part = geom::fillet_edges(bored, R_FILLET, Eigen::Vector3d(0, 0, 1)).shape;
    REQUIRE_FALSE(part.IsNull());

    const float color[3] = {0.71f, 0.76f, 0.82f};
    Loaded ld = roundtrip(part, "Part", color);
    REQUIRE(ld.doc.bodies.size() == 1);
    const render::BodyMesh& bm = ld.doc.bodies[0];
    check_common(bm);

    const double expected = W * H * D
                          - PI * R_HOLE * R_HOLE * D
                          - (4.0 - PI) * R_FILLET * R_FILLET * D;
    const double vol = solid_volume(part);
    double lo[3], hi[3];
    bbox(bm, lo, hi);
    MESSAGE("composed: faces=" << bm.faces.size() << " cylinder=" << count_surf(bm, 1)
            << " planar=" << count_surf(bm, 0)
            << " volume=" << vol << " (expected " << expected << ")"
            << " bbox=" << (hi[0]-lo[0]) << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2]));

    CHECK(vol == doctest::Approx(expected).epsilon(1e-3));
    // >= 5 cylindrical faces: 1 hole wall + 4 fillet quarter-cylinders.
    CHECK(count_surf(bm, 1) >= 5);
    // Outer extents are unchanged (the fillets only remove the corners, the hole is interior).
    CHECK((hi[0] - lo[0]) == doctest::Approx(W).epsilon(1e-4));
    CHECK((hi[1] - lo[1]) == doctest::Approx(H).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(D).epsilon(1e-4));
}

// Regression (3-way corner): all three selected edges must be covered. Also
// exercise the full 12-edge round (every vertex is a 3-way corner) and chamfer parity.
// Explicit geometry keeps selection resolution out of this regression.
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Vertex.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <BRep_Tool.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_ListIteratorOfListOfShape.hxx>
TEST_CASE("fillet explains a tangent seam on an existing fillet") {
    const TopoDS_Shape box = geom::make_box(20, 20, 20);
    TopExp_Explorer edges(box, TopAbs_EDGE);
    REQUIRE(edges.More());
    BRepFilletAPI_MakeFillet first(box);
    first.Add(2.0, TopoDS::Edge(edges.Current()));
    first.Build();
    REQUIRE(first.IsDone());
    const TopoDS_Shape rounded = first.Shape();
    TopTools_IndexedDataMapOfShapeListOfShape edge_faces;
    TopExp::MapShapesAndAncestors(rounded, TopAbs_EDGE, TopAbs_FACE, edge_faces);
    TopoDS_Edge seam;
    for (int i = 1; i <= edge_faces.Extent(); ++i) {
        const auto& faces = edge_faces.FindFromIndex(i);
        if (faces.Extent() != 2) continue;
        bool plane = false, cylinder = false;
        for (TopTools_ListIteratorOfListOfShape it(faces); it.More(); it.Next()) {
            const auto type = BRepAdaptor_Surface(TopoDS::Face(it.Value())).GetType();
            plane |= type == GeomAbs_Plane;
            cylinder |= type == GeomAbs_Cylinder;
        }
        if (plane && cylinder) {
            seam = TopoDS::Edge(edge_faces.FindKey(i));
            break;
        }
    }
    REQUIRE_FALSE(seam.IsNull());
    std::optional<double> radius2;
    SUBCASE("constant radius") {}
    SUBCASE("variable radius") { radius2 = 1.5; }
    const auto result = geom::fillet_edges(rounded, 1.0, std::vector<TopoDS_Edge>{seam}, radius2);
    CHECK(result.shape.IsNull());
    CHECK(result.failure == geom::FilletFailure::unsupported_topology);
    CHECK(result.covered_edges == 0);
    CHECK(result.reason.find("selected edge 1: joins two tangent faces") != std::string::npos);
    CHECK(result.reason.find("Pick a sharp edge instead, or edit the existing fillet") != std::string::npos);
}

TEST_CASE("fillet: 3-way corner (3 edges at one vertex) all round") {
    const double W = 40.0, H = 30.0, D = 20.0, R = 4.0;  // R well under every half-extent
    TopoDS_Shape box = geom::make_box(W, H, D);
    const gp_Pnt corner(W, H, D);

    // The 3 unique edges touching the (W,H,D) corner vertex.
    TopTools_IndexedMapOfShape emap;
    TopExp::MapShapes(box, TopAbs_EDGE, emap);
    std::vector<TopoDS_Edge> corner_edges;
    for (int i = 1; i <= emap.Extent(); ++i) {
        TopoDS_Edge e = TopoDS::Edge(emap(i));
        TopoDS_Vertex v1, v2;
        TopExp::Vertices(e, v1, v2);
        gp_Pnt p1 = BRep_Tool::Pnt(v1), p2 = BRep_Tool::Pnt(v2);
        if (p1.Distance(corner) < 1e-6 || p2.Distance(corner) < 1e-6)
            corner_edges.push_back(e);
    }
    REQUIRE(corner_edges.size() == 3);

    const geom::FilletResult corner_round = geom::fillet_edges(box, R, corner_edges);
    REQUIRE_FALSE(corner_round.shape.IsNull());
    CHECK(corner_round.selected_edges == 3);
    CHECK(corner_round.covered_edges == 3);
    CHECK(corner_round.effective_radius == R);

    // Full 12-edge round: every one of the 8 vertices is a 3-way corner.
    std::vector<TopoDS_Edge> all_edges;
    for (int i = 1; i <= emap.Extent(); ++i) all_edges.push_back(TopoDS::Edge(emap(i)));
    REQUIRE(all_edges.size() == 12);
    const geom::FilletResult full = geom::fillet_edges(box, R, all_edges);
    REQUIRE_FALSE(full.shape.IsNull());
    CHECK(full.selected_edges == 12);
    CHECK(full.covered_edges == 12);
    CHECK(full.effective_radius == R);

    // Parity: CHAMFER must drop nothing on the same 3-way corner and full-edge sets.
    int cdrop = -1;
    TopoDS_Shape cpart = geom::chamfer_edges(box, R, corner_edges, &cdrop);
    MESSAGE("chamfer 3-way corner: dropped=" << cdrop << " null=" << cpart.IsNull());
    CHECK(cdrop == 0);
    REQUIRE_FALSE(cpart.IsNull());
    int cdrop12 = -1;
    TopoDS_Shape cfull = geom::chamfer_edges(box, R, all_edges, &cdrop12);
    MESSAGE("chamfer full 12-edge: dropped=" << cdrop12 << " null=" << cfull.IsNull());
    CHECK(cdrop12 == 0);
    // Two-distance (asymmetric) chamfer now drop-failing too.
    int cdrop2 = -1;
    TopoDS_Shape ctwo = geom::chamfer_edges_two_distance(box, R, R * 0.5, corner_edges, &cdrop2);
    MESSAGE("two-distance chamfer 3-way: dropped=" << cdrop2 << " null=" << ctwo.IsNull());
    CHECK(cdrop2 == 0);
    REQUIRE_FALSE(ctwo.IsNull());
}

TEST_CASE("fillet: isolated OCCT fault is a failed feature and process survives") {
    TopoDS_Shape box = geom::make_box(40.0, 30.0, 20.0);
    TopTools_IndexedMapOfShape emap;
    TopExp::MapShapes(box, TopAbs_EDGE, emap);
    std::vector<TopoDS_Edge> one{TopoDS::Edge(emap(1))};
    // The injected fault only exists inside the worker process.
    REQUIRE(chudware::util::strict_shape_isolation_enabled());
    set_environment("CHUDWARE_TEST_BLEND_SIGSEGV", "1");
    const auto failed = geom::fillet_edges(box, 4.0, one);
    set_environment("CHUDWARE_TEST_BLEND_SIGSEGV", nullptr);
    CHECK(failed.shape.IsNull());
    CHECK(failed.failure == geom::FilletFailure::isolation_failed);
    CHECK(failed.covered_edges == 0);
    CHECK(failed.probes == 1);
    // The same process remains usable after the isolated child dies.
    const auto healthy = geom::fillet_edges(box, 4.0, one);
    CHECK_FALSE(healthy.shape.IsNull());
    CHECK(healthy.covered_edges == 1);

    // The whole-body ("round every edge") overload is isolated too — it reaches the same
    // OCCT corner resolver, so an unguarded build there would kill the daemon just as dead.
    set_environment("CHUDWARE_TEST_BLEND_SIGSEGV", "1");
    const auto allFailed = geom::fillet_edges(box, 2.0, std::nullopt);
    set_environment("CHUDWARE_TEST_BLEND_SIGSEGV", nullptr);
    CHECK(allFailed.shape.IsNull());
    CHECK(allFailed.failure == geom::FilletFailure::isolation_failed);
    CHECK(allFailed.covered_edges == 0);
    CHECK(allFailed.probes == 1);
    const auto allHealthy = geom::fillet_edges(box, 2.0, std::nullopt);
    CHECK_FALSE(allHealthy.shape.IsNull());
}

TEST_CASE("fillet: a worker started ahead of its job does it like a new one") {
#if defined(_WIN32)
    REQUIRE(chudware::util::strict_shape_isolation_enabled());
    const TopoDS_Shape box = geom::make_box(40.0, 30.0, 20.0);
    const auto rounded = [&](double radius) {
        return geom::fillet_edges(box, radius, Eigen::Vector3d(0, 0, 1));
    };
    const auto exact = [&](double radius) {
        return doctest::Approx(solid_volume(box) - (4.0 - PI) * radius * radius * 20.0).epsilon(1e-6);
    };
    // Each fillet has the next worker started.
    const auto wait_for_next = [] {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (!chudware::util::shape_worker_waiting() && std::chrono::steady_clock::now() < end)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        REQUIRE(chudware::util::shape_worker_waiting());
    };
    for (const double radius : {2.0, 3.0, 4.0}) {
        const auto result = rounded(radius);
        REQUIRE_MESSAGE(result.failure == geom::FilletFailure::none, result.reason);
        CHECK(result.covered_edges == 4);
        CHECK(result.probes == 1);
        CHECK(solid_volume(result.shape) == exact(radius));
        wait_for_next();
    }
    // One that waits with another environment is not used: neither the healthy one that waits
    // now, nor the faulty one started next.
    set_environment("CHUDWARE_TEST_BLEND_SIGSEGV", "1");
    const auto failed = rounded(2.0);
    wait_for_next();
    set_environment("CHUDWARE_TEST_BLEND_SIGSEGV", nullptr);
    CHECK(failed.failure == geom::FilletFailure::isolation_failed);
    CHECK(failed.shape.IsNull());
    const auto healthy = rounded(2.0);
    REQUIRE_MESSAGE(healthy.failure == geom::FilletFailure::none, healthy.reason);
    CHECK(solid_volume(healthy.shape) == exact(2.0));
#endif
}

TEST_CASE("fillet remains isolated after a legacy blend timeout") {
#if defined(__unix__) || defined(__APPLE__)
    // Exercise the process-wide legacy retirement in a fresh executable so it cannot
    // contaminate the other geometry tests. A timed-out chamfer-style build must not
    // silently turn the next fillet's crash containment into an in-process build.
    if (std::getenv("CHUDWARE_TEST_FILLET_AFTER_RETIREMENT")) {
        REQUIRE(::setenv("CHUDWARE_BLEND_ISOLATION", "1", 1) == 0);
        const TopoDS_Shape box = geom::make_box(40.0, 30.0, 20.0);
        const double source_volume = solid_volume(box);
        const auto legacy = chudware::util::isolate_shape_build([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            return box;
        }, std::chrono::milliseconds(1));
        REQUIRE(legacy.ok);
        REQUIRE_FALSE(chudware::util::shape_isolation_active());

        REQUIRE(::setenv("CHUDWARE_TEST_BLEND_SIGSEGV", "1", 1) == 0);
        const auto crashed = geom::fillet_edges(box, 2.0, Eigen::Vector3d(0, 0, 1));
        ::unsetenv("CHUDWARE_TEST_BLEND_SIGSEGV");
        CHECK(crashed.failure == geom::FilletFailure::isolation_failed);
        CHECK(crashed.shape.IsNull());
        CHECK(crashed.covered_edges == 0);
        CHECK(crashed.probes == 1);

        const auto healthy = geom::fillet_edges(box, 2.0, Eigen::Vector3d(0, 0, 1));
        REQUIRE_MESSAGE(healthy.failure == geom::FilletFailure::none, healthy.reason);
        REQUIRE_FALSE(healthy.shape.IsNull());
        CHECK(healthy.selected_edges == 4);
        CHECK(healthy.covered_edges == 4);
        CHECK(healthy.probes == 1);
        CHECK(BRepCheck_Analyzer(healthy.shape).IsValid());
        CHECK(solid_volume(healthy.shape) ==
              doctest::Approx(source_volume - (4.0 - PI) * 4.0 * 20.0).epsilon(1e-6));
        CHECK(solid_volume(box) == doctest::Approx(source_volume));
        return;
    }

    const std::string executable = chudware::platform::executablePath();
    REQUIRE_FALSE(executable.empty());
    const std::string filter = "--test-case=fillet remains isolated after a legacy blend timeout";
    char* argv[] = {const_cast<char*>(executable.c_str()),
                    const_cast<char*>(filter.c_str()), nullptr};
    std::vector<char*> environment;
#if defined(__APPLE__)
    char** inherited = *_NSGetEnviron();
#else
    char** inherited = environ;
#endif
    for (char** item = inherited; item && *item; ++item)
        environment.push_back(*item);
    environment.push_back(const_cast<char*>("CHUDWARE_TEST_FILLET_AFTER_RETIREMENT=1"));
    environment.push_back(nullptr);
    pid_t pid = -1;
    REQUIRE(::posix_spawn(&pid, executable.c_str(), nullptr, nullptr, argv,
                          environment.data()) == 0);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    int status = 0;
    pid_t waited = 0;
    do {
        waited = ::waitpid(pid, &status, WNOHANG);
        if (waited == 0 || (waited < 0 && errno == EINTR))
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while ((waited == 0 || (waited < 0 && errno == EINTR)) &&
             std::chrono::steady_clock::now() < deadline);
    if (waited == 0 || (waited < 0 && errno == EINTR)) {
        ::kill(pid, SIGKILL);
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }
    REQUIRE_MESSAGE(waited == pid, "isolated regression process did not complete");
    REQUIRE(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
#endif
}

// Allocator pressure must not make a successful isolated blend lose crash
// containment or silently retry a timed-out build in the host process.
TEST_CASE("fillet: isolated blend survives allocator pressure from other threads") {
#if defined(__unix__) || defined(__APPLE__)
    std::atomic<bool> stop{false};
    std::vector<std::thread> hammers;
    for (int i = 0; i < 4; ++i)
        hammers.emplace_back([&stop] {
            while (!stop.load(std::memory_order_relaxed)) {
                // Churn the allocator so a fork is likely to land while the arena lock is held.
                std::vector<std::string> junk;
                junk.reserve(64);
                for (int k = 0; k < 64; ++k) junk.emplace_back(256, 'x');
            }
        });

    TopoDS_Shape box = geom::make_box(60.0, 40.0, 10.0);
    TopTools_IndexedMapOfShape emap;
    TopExp::MapShapes(box, TopAbs_EDGE, emap);
    std::vector<TopoDS_Edge> edges;
    for (int i = 1; i <= emap.Extent(); ++i) edges.push_back(TopoDS::Edge(emap(i)));

    const auto t0 = std::chrono::steady_clock::now();
    const auto rounded = geom::fillet_edges(box, 3.0, edges);
    const double ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - t0).count();
    stop.store(true, std::memory_order_relaxed);
    for (auto& t : hammers) t.join();

    MESSAGE("threaded isolated fillet: " << ms << " ms");
    REQUIRE_FALSE(rounded.shape.IsNull());
    CHECK(rounded.covered_edges == static_cast<int>(edges.size()));
    CHECK(ms < 4000.0);
#endif
}

namespace {

TopoDS_Edge edge_between(const TopoDS_Shape& shape, const gp_Pnt& a, const gp_Pnt& b) {
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(shape, TopAbs_EDGE, edges);
    for (int i = 1; i <= edges.Extent(); ++i) {
        const TopoDS_Edge e = TopoDS::Edge(edges(i));
        const TopoDS_Vertex first = TopExp::FirstVertex(e);
        const TopoDS_Vertex last = TopExp::LastVertex(e);
        if (first.IsNull() || last.IsNull()) continue;
        const gp_Pnt p = BRep_Tool::Pnt(first), q = BRep_Tool::Pnt(last);
        if ((p.Distance(a) < 1e-6 && q.Distance(b) < 1e-6) ||
            (p.Distance(b) < 1e-6 && q.Distance(a) < 1e-6)) return e;
    }
    return {};
}

bool has_vertex_near(const TopoDS_Shape& shape, const gp_Pnt& p, double tolerance = 1e-5) {
    for (TopExp_Explorer it(shape, TopAbs_VERTEX); it.More(); it.Next())
        if (BRep_Tool::Pnt(TopoDS::Vertex(it.Current())).Distance(p) <= tolerance) return true;
    return false;
}

int cylinders_at_radius(const TopoDS_Shape& shape, double radius) {
    int count = 0;
    for (TopExp_Explorer it(shape, TopAbs_FACE); it.More(); it.Next()) {
        BRepAdaptor_Surface surface(TopoDS::Face(it.Current()));
        if (surface.GetType() == GeomAbs_Cylinder &&
            std::abs(surface.Cylinder().Radius() - radius) <= std::max(1e-7, radius * 1e-5))
            ++count;
    }
    return count;
}

double first_cylinder_radius(const TopoDS_Shape& shape) {
    for (TopExp_Explorer it(shape, TopAbs_FACE); it.More(); it.Next()) {
        BRepAdaptor_Surface surface(TopoDS::Face(it.Current()));
        if (surface.GetType() == GeomAbs_Cylinder) return surface.Cylinder().Radius();
    }
    return 0.0;
}

std::vector<TopoDS_Edge> narrow_box_vertical_edges(const TopoDS_Shape& box) {
    std::vector<TopoDS_Edge> edges;
    for (double x : {0.0, 40.0})
        for (double y : {0.0, 6.0})
            edges.push_back(edge_between(box, gp_Pnt(x, y, 0), gp_Pnt(x, y, 20)));
    return edges;
}

double nonplanar_face_tolerance(const TopoDS_Shape& shape, int& count) {
    double tolerance = 0.0;
    count = 0;
    for (TopExp_Explorer it(shape, TopAbs_FACE); it.More(); it.Next()) {
        const TopoDS_Face face = TopoDS::Face(it.Current());
        if (BRepAdaptor_Surface(face).GetType() == GeomAbs_Plane) continue;
        ++count;
        tolerance = std::max(tolerance, BRep_Tool::Tolerance(face));
    }
    return tolerance;
}

std::array<double, 2> nonplanar_endpoint_tolerance(const TopoDS_Shape& shape,
                                                    const TopoDS_Edge& source, int& count) {
    const TopoDS_Vertex first = TopExp::FirstVertex(source, Standard_True);
    const TopoDS_Vertex last = TopExp::LastVertex(source, Standard_True);
    const gp_Pnt start = BRep_Tool::Pnt(first), end = BRep_Tool::Pnt(last);
    std::array<double, 2> tolerance{0.0, 0.0};
    count = 0;
    auto mask = [&](const TopoDS_Vertex& vertex) {
        if (vertex.IsNull()) return 3;
        const gp_Pnt p = BRep_Tool::Pnt(vertex);
        const double d1 = p.Distance(start), d2 = p.Distance(end);
        const double tol = std::max({1e-7, BRep_Tool::Tolerance(first),
                                     BRep_Tool::Tolerance(last), BRep_Tool::Tolerance(vertex)});
        return std::abs(d1 - d2) <= tol ? 3 : (d1 < d2 ? 1 : 2);
    };
    auto add = [&](int endpoints, double tol) {
        if (endpoints & 1) tolerance[0] = std::max(tolerance[0], tol);
        if (endpoints & 2) tolerance[1] = std::max(tolerance[1], tol);
    };
    for (TopExp_Explorer it(shape, TopAbs_FACE); it.More(); it.Next()) {
        const TopoDS_Face face = TopoDS::Face(it.Current());
        if (BRepAdaptor_Surface(face).GetType() == GeomAbs_Plane) continue;
        ++count;
        add(3, BRep_Tool::Tolerance(face));
        TopTools_IndexedMapOfShape edges, vertices;
        TopExp::MapShapes(face, TopAbs_EDGE, edges);
        TopExp::MapShapes(face, TopAbs_VERTEX, vertices);
        for (int i = 1; i <= edges.Extent(); ++i) {
            const TopoDS_Edge edge = TopoDS::Edge(edges(i));
            add(mask(TopExp::FirstVertex(edge)) | mask(TopExp::LastVertex(edge)),
                BRep_Tool::Tolerance(edge));
        }
        for (int i = 1; i <= vertices.Extent(); ++i) {
            const TopoDS_Vertex vertex = TopoDS::Vertex(vertices(i));
            add(mask(vertex), BRep_Tool::Tolerance(vertex));
        }
    }
    return tolerance;
}


int count_solids(const TopoDS_Shape& shape) {
    int count = 0;
    for (TopExp_Explorer it(shape, TopAbs_SOLID); it.More(); it.Next()) ++count;
    return count;
}

bool inside_any_solid(const TopoDS_Shape& shape, const gp_Pnt& point) {
    for (TopExp_Explorer it(shape, TopAbs_SOLID); it.More(); it.Next()) {
        Bnd_Box bounds;
        BRepBndLib::Add(it.Current(), bounds, Standard_False);
        if (!bounds.IsVoid() && bounds.IsOut(point)) continue;
        BRepClass3d_SolidClassifier classifier(it.Current(), point, 1e-7);
        if (classifier.State() == TopAbs_IN) return true;
    }
    return false;
}

int free_blend_edges(const TopoDS_Shape& shape) {
    TopTools_IndexedDataMapOfShapeListOfShape faces;
    TopExp::MapShapesAndAncestors(shape, TopAbs_EDGE, TopAbs_FACE, faces);
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(shape, TopAbs_EDGE, edges);
    int count = 0;
    for (int i = 1; i <= edges.Extent(); ++i) {
        const TopoDS_Edge edge = TopoDS::Edge(edges(i));
        if (BRep_Tool::Degenerated(edge)) continue;
        if (!faces.Contains(edge)) { ++count; continue; }
        const auto& adjacent = faces.FindFromKey(edge);
        if (adjacent.Extent() >= 2) continue;
        bool seam = false;
        for (TopTools_ListIteratorOfListOfShape it(adjacent); it.More(); it.Next())
            seam = seam || BRep_Tool::IsClosed(edge, TopoDS::Face(it.Value()));
        if (!seam) ++count;
    }
    return count;
}

TopoDS_Shape shallow_stock(double left_y) {
    BRepBuilderAPI_MakePolygon polygon;
    for (const gp_Pnt& p : {gp_Pnt(0, 0, 0), gp_Pnt(40, 0, 0), gp_Pnt(40, 20, 0),
                            gp_Pnt(20, 20, 0), gp_Pnt(0, left_y, 0)})
        polygon.Add(p);
    polygon.Close();
    const TopoDS_Face face = BRepBuilderAPI_MakeFace(polygon.Wire()).Face();
    return BRepPrimAPI_MakePrism(face, gp_Vec(0, 0, 20)).Shape();
}

TopoDS_Shape shallow_spline_stock() {
    const gp_Pnt p0(0, 0, 0), p1(40, 0, 0), p2(40, 20, 0);
    const gp_Pnt corner(20, 20, 0), end(0, 18, 0);
    TColgp_Array1OfPnt poles(1, 3);
    poles.SetValue(1, corner);
    poles.SetValue(2, gp_Pnt(10, 19.1, 0));
    poles.SetValue(3, end);
    // Keep the quadratic exactly, expressed as the B-spline extrusion used by
    // the saved stock. OCCT 7.9.1's SI checker itself fails on the equivalent
    // unmodified Bezier-surface prism, before any fillet is applied.
    const Handle(Geom_BezierCurve) bezier = new Geom_BezierCurve(poles);
    const Handle(Geom_BSplineCurve) spline = GeomConvert::CurveToBSplineCurve(bezier);
    BRepBuilderAPI_MakeWire wire;
    wire.Add(BRepBuilderAPI_MakeEdge(p0, p1).Edge());
    wire.Add(BRepBuilderAPI_MakeEdge(p1, p2).Edge());
    wire.Add(BRepBuilderAPI_MakeEdge(p2, corner).Edge());
    wire.Add(BRepBuilderAPI_MakeEdge(spline).Edge());
    wire.Add(BRepBuilderAPI_MakeEdge(end, p0).Edge());
    const TopoDS_Face face = BRepBuilderAPI_MakeFace(wire.Wire()).Face();
    return BRepPrimAPI_MakePrism(face, gp_Vec(0, 0, 20)).Shape();
}
}  // namespace

TEST_CASE("fillet covers a shallow C0 crease as well as an ordinary edge") {
    // The stock regression's rejected crease has a 5.16-degree face-normal
    // angle. This reduced prism has a 5.14-degree crease and the same radius.
    const TopoDS_Shape stock = shallow_stock(18.2);
    const TopoDS_Edge shallow = edge_between(stock, gp_Pnt(20, 20, 0), gp_Pnt(20, 20, 20));
    const TopoDS_Edge sharp = edge_between(stock, gp_Pnt(40, 0, 0), gp_Pnt(40, 0, 20));
    REQUIRE_FALSE(shallow.IsNull());
    REQUIRE_FALSE(sharp.IsNull());
    const double radius = 8.0;
    const auto rounded = geom::fillet_edges(stock, radius, std::vector<TopoDS_Edge>{shallow, sharp});
    REQUIRE_MESSAGE(rounded.failure == geom::FilletFailure::none, rounded.reason);
    REQUIRE_FALSE(rounded.shape.IsNull());
    CHECK(rounded.selected_edges == 2);
    CHECK(rounded.covered_edges == 2);
    CHECK(rounded.effective_radius == radius);
    CHECK(BRepCheck_Analyzer(rounded.shape).IsValid());
    CHECK(free_blend_edges(rounded.shape) == 0);
    CHECK(cylinders_at_radius(rounded.shape, radius) >= 2);

    const double angle = std::atan(1.8 / 20.0);
    const double shallow_area = radius * radius * (std::tan(angle / 2.0) - angle / 2.0);
    const double square_area = radius * radius * (1.0 - PI / 4.0);
    const double expected = (40.0 * 20.0 - 0.5 * 20.0 * 1.8 - shallow_area - square_area) * 20.0;
    CHECK(solid_volume(rounded.shape) == doctest::Approx(expected).epsilon(1e-7));
    CHECK(solid_volume(stock) - solid_volume(rounded.shape) > square_area * 20.0 + 0.02);
}

TEST_CASE("fillet rounds a shallow line to spline extrusion crease") {
    const TopoDS_Shape stock = shallow_spline_stock();
    const TopoDS_Edge shallow = edge_between(stock, gp_Pnt(20, 20, 0), gp_Pnt(20, 20, 20));
    const TopoDS_Edge sharp = edge_between(stock, gp_Pnt(40, 0, 0), gp_Pnt(40, 0, 20));
    REQUIRE_FALSE(shallow.IsNull());
    REQUIRE_FALSE(sharp.IsNull());
    const auto rounded = geom::fillet_edges(stock, 8.0, std::vector<TopoDS_Edge>{shallow, sharp});
    REQUIRE_MESSAGE(rounded.failure == geom::FilletFailure::none, rounded.reason);
    REQUIRE_FALSE(rounded.shape.IsNull());
    CHECK(rounded.selected_edges == 2);
    CHECK(rounded.covered_edges == 2);
    CHECK(rounded.effective_radius == 8.0);
    CHECK(BRepCheck_Analyzer(rounded.shape).IsValid());
    CHECK(free_blend_edges(rounded.shape) == 0);
    CHECK(cylinders_at_radius(rounded.shape, 8.0) >= 2);
    TopTools_IndexedDataMapOfShapeListOfShape edge_faces;
    TopExp::MapShapesAndAncestors(rounded.shape, TopAbs_EDGE, TopAbs_FACE, edge_faces);
    bool checked_tangency = false;
    for (int i = 1; i <= edge_faces.Extent(); ++i) {
        const TopTools_ListOfShape& adjacent = edge_faces.FindFromIndex(i);
        if (adjacent.Extent() != 2) continue;
        TopTools_ListIteratorOfListOfShape it(adjacent);
        const TopoDS_Face f1 = TopoDS::Face(it.Value());
        it.Next();
        const TopoDS_Face f2 = TopoDS::Face(it.Value());
        BRepAdaptor_Surface s1(f1), s2(f2);
        const bool pair = (s1.GetType() == GeomAbs_Cylinder &&
                           s2.GetType() == GeomAbs_SurfaceOfExtrusion) ||
                          (s2.GetType() == GeomAbs_Cylinder &&
                           s1.GetType() == GeomAbs_SurfaceOfExtrusion);
        if (!pair) continue;
        const TopoDS_Edge edge = TopoDS::Edge(edge_faces.FindKey(i));
        std::array<gp_Vec, 2> normals;
        int k = 0;
        for (const TopoDS_Face& face : {f1, f2}) {
            BRepAdaptor_Curve2d curve(edge, face);
            const gp_Pnt2d uv = curve.Value((curve.FirstParameter() + curve.LastParameter()) * 0.5);
            BRepAdaptor_Surface surface(face);
            gp_Pnt point;
            gp_Vec du, dv;
            surface.D1(uv.X(), uv.Y(), point, du, dv);
            normals[k] = du.Crossed(dv);
            REQUIRE(normals[k].Magnitude() > 0.0);
            normals[k++].Normalize();
        }
        CHECK(std::abs(normals[0].Dot(normals[1])) > 1.0 - 1e-8);
        checked_tangency = true;
    }
    CHECK(checked_tangency);
    const double square_volume = 64.0 * (1.0 - PI / 4.0) * 20.0;
    CHECK(solid_volume(stock) - solid_volume(rounded.shape) > square_volume + 0.02);
}

TEST_CASE("fillet covers both sides of a shallow propagated contour") {
    const TopoDS_Shape stock = shallow_stock(18.2);
    const TopoDS_Edge shallow = edge_between(stock, gp_Pnt(20, 20, 0), gp_Pnt(20, 20, 20));
    const TopoDS_Edge left = edge_between(stock, gp_Pnt(0, 18.2, 20), gp_Pnt(20, 20, 20));
    const TopoDS_Edge right = edge_between(stock, gp_Pnt(20, 20, 20), gp_Pnt(40, 20, 20));
    REQUIRE_FALSE(shallow.IsNull());
    REQUIRE_FALSE(left.IsNull());
    REQUIRE_FALSE(right.IsNull());
    const double radius = 2.0;
    const auto rounded = geom::fillet_edges(stock, radius,
                                            std::vector<TopoDS_Edge>{left, right, shallow});
    REQUIRE_MESSAGE(rounded.failure == geom::FilletFailure::none, rounded.reason);
    REQUIRE_FALSE(rounded.shape.IsNull());
    CHECK(rounded.selected_edges == 3);
    CHECK(rounded.covered_edges == 3);
    CHECK(rounded.effective_radius == radius);
    CHECK(BRepCheck_Analyzer(rounded.shape).IsValid());
    for (const gp_Pnt& p : {gp_Pnt(10, 19.1, 20), gp_Pnt(30, 20, 20)}) {
        const TopoDS_Vertex vertex = BRepBuilderAPI_MakeVertex(p);
        BRepExtrema_DistShapeShape distance(vertex, rounded.shape);
        REQUIRE(distance.IsDone());
        CHECK(distance.Value() == doctest::Approx(radius * (std::sqrt(2.0) - 1.0)).epsilon(1e-4));
    }
}

TEST_CASE("a truly tangent selected edge cannot be reported as a shallow fillet") {
    const TopoDS_Shape stock = shallow_stock(20.0);
    const TopoDS_Edge smooth = edge_between(stock, gp_Pnt(20, 20, 0), gp_Pnt(20, 20, 20));
    const TopoDS_Edge sharp = edge_between(stock, gp_Pnt(40, 0, 0), gp_Pnt(40, 0, 20));
    REQUIRE_FALSE(smooth.IsNull());
    REQUIRE_FALSE(sharp.IsNull());
    const auto rounded = geom::fillet_edges(stock, 8.0, std::vector<TopoDS_Edge>{sharp, smooth});
    CHECK(rounded.shape.IsNull());
    CHECK(rounded.failure == geom::FilletFailure::unsupported_topology);
    CHECK(rounded.covered_edges == 0);
}

TEST_CASE("fillet correction retains all vertical edges and sound geometry") {
    const TopoDS_Shape box = geom::make_box(40, 30, 20);
    const auto rounded = geom::fillet_edges(box, 100.0, Eigen::Vector3d(0, 0, 1));
    REQUIRE_FALSE(rounded.shape.IsNull());
    CHECK(rounded.failure == geom::FilletFailure::none);
    CHECK(rounded.requested_radius == 100.0);
    CHECK(rounded.effective_radius > 14.0);
    CHECK(rounded.effective_radius < 15.0);
    CHECK(rounded.selected_edges == 4);
    CHECK(rounded.covered_edges == 4);
    CHECK(rounded.probes > 1);
    CHECK(rounded.tolerance_mm > 0.0);
    CHECK(BRepCheck_Analyzer(rounded.shape).IsValid());
    CHECK(cylinders_at_radius(rounded.shape, rounded.effective_radius) >= 4);
    const double expected = 40.0 * 30.0 * 20.0 -
        (4.0 - PI) * rounded.effective_radius * rounded.effective_radius * 20.0;
    CHECK(solid_volume(rounded.shape) == doctest::Approx(expected).epsilon(1e-4));
}

TEST_CASE("a fillet's likely limits are the sizes of the faces it rolls on") {
    const auto limits = [](const TopoDS_Shape& body, const std::vector<TopoDS_Edge>& edges) {
        TopTools_IndexedDataMapOfShapeListOfShape edge_faces;
        TopExp::MapShapesAndAncestors(body, TopAbs_EDGE, TopAbs_FACE, edge_faces);
        std::vector<double> out = geom::fillet_size_limits(edges, edge_faces, 100.0);
        CHECK(std::is_sorted(out.begin(), out.end()));
        for (double& limit : out) limit = std::round(limit * 1e6) / 1e6;
        return out;
    };
    const auto has = [](const std::vector<double>& all, double limit) {
        return std::any_of(all.begin(), all.end(),
                           [&](double one) { return std::abs(one - limit) < 1e-5; });
    };
    // Blends on both sides of a face share its width; one alone has all of it.
    const TopoDS_Shape box = geom::make_box(40, 30, 20);
    const std::vector<TopoDS_Edge> upright{
        edge_between(box, gp_Pnt(40, 30, 0), gp_Pnt(40, 30, 20)),
        edge_between(box, gp_Pnt(40, 0, 0), gp_Pnt(40, 0, 20))};
    for (const TopoDS_Edge& edge : upright) REQUIRE_FALSE(edge.IsNull());
    CHECK(has(limits(box, upright), 15.0));
    CHECK(has(limits(box, upright), 40.0));
    CHECK_FALSE(has(limits(box, {upright.front()}), 15.0));
    CHECK(has(limits(box, {upright.front()}), 30.0));

    // The side a 3 mm chamfer leaves between two blended ones: it is 3 sqrt(2) long, and each
    // blend takes tan(22.5 deg) of its radius.
    BRepBuilderAPI_MakePolygon outline;
    for (const gp_Pnt& p : {gp_Pnt(0, 0, 0), gp_Pnt(40, 0, 0), gp_Pnt(40, 27, 0), gp_Pnt(37, 30, 0),
                            gp_Pnt(0, 30, 0)})
        outline.Add(p);
    outline.Close();
    const TopoDS_Shape prism =
        BRepPrimAPI_MakePrism(BRepBuilderAPI_MakeFace(outline.Wire()).Face(), gp_Vec(0, 0, 25));
    std::vector<TopoDS_Edge> top;
    for (TopExp_Explorer ex(prism, TopAbs_EDGE); ex.More(); ex.Next()) {
        const TopoDS_Edge edge = TopoDS::Edge(ex.Current());
        const BRepAdaptor_Curve curve(edge);
        if (std::abs(curve.Value(curve.FirstParameter()).Z() - 25) < 1e-9 &&
            std::abs(curve.Value(curve.LastParameter()).Z() - 25) < 1e-9 &&
            std::none_of(top.begin(), top.end(), [&](const auto& e) { return e.IsSame(edge); }))
            top.push_back(edge);
    }
    REQUIRE(top.size() == 5);
    const double side = 3.0 * std::sqrt(2.0) / (2.0 * std::tan(PI / 8.0));
    CHECK(has(limits(prism, top), side));
    const auto rounded = geom::fillet_edges(prism, 12.0, top);
    REQUIRE_MESSAGE(rounded.failure == geom::FilletFailure::none, rounded.reason);
    CHECK(rounded.effective_radius < side);
    CHECK(rounded.effective_radius > side - 2.0 * rounded.tolerance_mm);
    CHECK(rounded.probes < 12);

    // Two pins 12 mm apart on a disc: half the gap, the gap, and their own radius.
    const auto pin = [](double x, double radius, double bottom, double height) {
        return BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(x, 0, bottom), gp_Dir(0, 0, 1)), radius, height)
            .Shape();
    };
    const TopoDS_Shape pins =
        geom::fuse(geom::fuse(pin(0, 30, -5, 10), pin(-6, 4, 0, 20)), pin(6, 4, 0, 20));
    std::vector<TopoDS_Edge> feet;
    for (TopExp_Explorer ex(pins, TopAbs_EDGE); ex.More(); ex.Next()) {
        const TopoDS_Edge edge = TopoDS::Edge(ex.Current());
        const BRepAdaptor_Curve curve(edge);
        if (curve.GetType() == GeomAbs_Circle && curve.Circle().Radius() < 5 &&
            curve.Circle().Location().Z() < 6 &&
            std::none_of(feet.begin(), feet.end(), [&](const auto& e) { return e.IsSame(edge); }))
            feet.push_back(edge);
    }
    REQUIRE(feet.size() == 2);
    const std::vector<double> between = limits(pins, feet);
    CHECK(has(between, 2.0));
    CHECK(has(between, 4.0));
    CHECK(has(between, 20.0));  // to the disc's edge
}

TEST_CASE("a corrected fillet ends one step below its limit in a few attempts") {
    const TopoDS_Shape box = geom::make_box(40, 30, 20);
    const auto rounded = geom::fillet_edges(box, 100.0, Eigen::Vector3d(0, 0, 1));
    REQUIRE_MESSAGE(rounded.failure == geom::FilletFailure::none, rounded.reason);
    CHECK(rounded.effective_radius < 15.0);
    CHECK(rounded.effective_radius >= 15.0 - 2.0 * rounded.tolerance_mm);
    CHECK(rounded.probes <= 10);
}

TEST_CASE("oversize fillet clamps multiple spline edges") {
    const auto picks = [](const TopoDS_Shape& stock) {
        return std::vector<TopoDS_Edge>{
            edge_between(stock, gp_Pnt(20, 20, 20), gp_Pnt(0, 18, 20)),
            edge_between(stock, gp_Pnt(20, 20, 0), gp_Pnt(0, 18, 0))};
    };
    const TopoDS_Shape stock = shallow_spline_stock();
    const auto edges = picks(stock);
    for (const TopoDS_Edge& edge : edges) {
        REQUIRE_FALSE(edge.IsNull());
        CHECK(BRepAdaptor_Curve(edge).GetType() == GeomAbs_BSplineCurve);
    }
    const double requested = 100.0;
    const auto result = geom::fillet_edges(stock, requested, edges);
    INFO("failure=" << static_cast<int>(result.failure) << ", reason=" << result.reason
         << ", probes=" << result.probes << ", effective=" << result.effective_radius);
    REQUIRE_MESSAGE(result.failure == geom::FilletFailure::none, result.reason);
    REQUIRE_FALSE(result.shape.IsNull());
    CHECK(result.requested_radius == requested);
    CHECK(result.effective_radius > 0.0);
    CHECK(result.effective_radius < requested);
    CHECK(result.selected_edges == 2);
    CHECK(result.covered_edges == 2);
    CHECK(result.probes > 1);
    CHECK(BRepCheck_Analyzer(result.shape).IsValid());
    CHECK(free_blend_edges(result.shape) == 0);
}

TEST_CASE("fillet searches between rejected sizes after a multi-edge construction failure") {
    const ScopedInProcessBlend isolation;
    const TopoDS_Shape box = geom::make_box(40, 6, 20);
    const std::vector<TopoDS_Edge> edges = narrow_box_vertical_edges(box);
    for (const TopoDS_Edge& edge : edges) REQUIRE_FALSE(edge.IsNull());
    const double requested = 100.0;
    const TopoDS_Shape direct_box = geom::make_box(40, 6, 20);
    const std::vector<TopoDS_Edge> direct_edges = narrow_box_vertical_edges(direct_box);
    bool construction_failed = false;
    try {
        BRepFilletAPI_MakeFillet direct(direct_box);
        for (const TopoDS_Edge& edge : direct_edges) direct.Add(requested, edge);
        direct.Build();
        construction_failed = !direct.IsDone();
    } catch (const Standard_Failure&) {
        construction_failed = true;
    }
    REQUIRE(construction_failed);

    // A non-monotonic acceptance interval models a local face restriction:
    // plain halving skips it, but the actual candidates are real four-edge blends.
    const geom::FilletValidation validate{geom::FilletValidationPolicy::basic_solid,
        [](const TopoDS_Shape& candidate, const TopoDS_Shape&) -> geom::FilletValidationResult {
            const double radius = first_cylinder_radius(candidate);
            if (radius <= 1.75 || radius >= 2.25)
                return {geom::FilletValidationStatus::rejected, "outside local face interval"};
            return {};
        }};
    const auto result = geom::fillet_edges(box, requested, edges, std::nullopt, validate);
    INFO("failure=" << static_cast<int>(result.failure) << ", reason=" << result.reason
         << ", probes=" << result.probes << ", effective=" << result.effective_radius);
    REQUIRE_MESSAGE(result.failure == geom::FilletFailure::none, result.reason);
    REQUIRE_FALSE(result.shape.IsNull());
    CHECK(result.requested_radius == requested);
    CHECK(result.effective_radius > 2.20);
    CHECK(result.effective_radius < 2.25);
    CHECK(result.selected_edges == 4);
    CHECK(result.covered_edges == 4);
    CHECK(result.probes > 1);
    CHECK(result.probes <= 72);
    CHECK(cylinders_at_radius(result.shape, result.effective_radius) >= 4);
    CHECK(BRepCheck_Analyzer(result.shape).IsValid());
    CHECK(free_blend_edges(result.shape) == 0);
}

TEST_CASE("a validation timeout fails the fillet even after a corrected radius validated") {
    const ScopedInProcessBlend isolation;
    const TopoDS_Shape box = geom::make_box(40, 6, 20);
    const std::vector<TopoDS_Edge> edges = narrow_box_vertical_edges(box);
    for (const TopoDS_Edge& edge : edges) REQUIRE_FALSE(edge.IsNull());
    static bool saw_timeout = false;
    saw_timeout = false;
    const geom::FilletValidation validate{geom::FilletValidationPolicy::basic_solid,
        [](const TopoDS_Shape& candidate, const TopoDS_Shape&) -> geom::FilletValidationResult {
            const double radius = first_cylinder_radius(candidate);
            if (radius > 2.6) {
                saw_timeout = true;
                return {geom::FilletValidationStatus::timed_out, "validation timed out"};
            }
            if (radius <= 0.0)
                return {geom::FilletValidationStatus::rejected, "missing blend face"};
            return {};
        }};
    const auto result = geom::fillet_edges(box, 100.0, edges, std::nullopt, validate);
    INFO("failure=" << static_cast<int>(result.failure) << ", reason=" << result.reason
         << ", probes=" << result.probes << ", effective=" << result.effective_radius);
    REQUIRE(saw_timeout);
    // Which radius had validated before the timeout depends on how far the search got, so
    // keeping it would make the result depend on machine speed: the fillet fails instead.
    CHECK(result.failure == geom::FilletFailure::timed_out);
    CHECK(result.shape.IsNull());
    CHECK(result.requested_radius == 100.0);
    CHECK(result.effective_radius == 100.0);
    CHECK(result.covered_edges == 0);
    CHECK(result.reason.find("validation timed out") != std::string::npos);
}

TEST_CASE("fillet returns failure when no selected-edge candidate validates") {
    const ScopedInProcessBlend isolation;
    const TopoDS_Shape box = geom::make_box(0.1, 0.05, 0.1);
    static bool inspected_candidate = false;
    inspected_candidate = false;
    const geom::FilletValidation validate{geom::FilletValidationPolicy::basic_solid,
        [](const TopoDS_Shape&, const TopoDS_Shape&) -> geom::FilletValidationResult {
            inspected_candidate = true;
            return {geom::FilletValidationStatus::rejected, "no valid blend"};
        }};
    const auto result = geom::fillet_edges(box, 0.06, Eigen::Vector3d(0, 0, 1),
                                           std::nullopt, validate);
    CHECK(inspected_candidate);
    CHECK(result.failure != geom::FilletFailure::none);
    CHECK(result.shape.IsNull());
    CHECK(result.selected_edges == 4);
    CHECK(result.covered_edges == 0);
    CHECK(result.probes > 1);
}

TEST_CASE("fillet correction never accepts a radius below the real-fillet minimum") {
    const ScopedInProcessBlend isolation;
    // 40x30x20 block, 2 mm request: the minimum is min(0.05, 0.1% of 20, 0.2) = 0.02 mm.
    const TopoDS_Shape box = geom::make_box(40, 30, 20);
    static double largest_valid = 0.0;
    static double smallest_probed = 0.0;
    smallest_probed = std::numeric_limits<double>::max();
    const geom::FilletValidation validate{geom::FilletValidationPolicy::basic_solid,
        [](const TopoDS_Shape& candidate, const TopoDS_Shape&) -> geom::FilletValidationResult {
            const double radius = first_cylinder_radius(candidate);
            smallest_probed = std::min(smallest_probed, radius);
            if (radius > largest_valid)
                return {geom::FilletValidationStatus::rejected, "local face restriction"};
            return {};
        }};
    SUBCASE("only smaller candidates would validate") {
        largest_valid = 0.015;
        const auto result = geom::fillet_edges(box, 2.0, Eigen::Vector3d(0, 0, 1),
                                               std::nullopt, validate);
        CHECK(result.failure != geom::FilletFailure::none);
        CHECK(result.shape.IsNull());
        CHECK(result.covered_edges == 0);
        CHECK(smallest_probed >= 0.02 - 1e-9);
        // The reply carries the cause observed at the requested radius.
        CHECK(result.reason.find("local face restriction") != std::string::npos);
    }
    SUBCASE("a candidate at or above the minimum is kept") {
        largest_valid = 0.03;
        const auto result = geom::fillet_edges(box, 2.0, Eigen::Vector3d(0, 0, 1),
                                               std::nullopt, validate);
        REQUIRE_MESSAGE(result.failure == geom::FilletFailure::none, result.reason);
        CHECK(result.effective_radius >= 0.02);
        CHECK(result.effective_radius <= 0.03);
        CHECK(result.covered_edges == 4);
        CHECK(cylinders_at_radius(result.shape, result.effective_radius) >= 4);
    }
}

TEST_CASE("a fillet build failure names the failing selected edge where it is") {
    const ScopedInProcessBlend isolation;
    // 100 mm on a 6 mm-thick box cannot start on any vertical edge; refusing every
    // smaller candidate makes the reply report the failure at the request.
    const TopoDS_Shape box = geom::make_box(40, 6, 20);
    const std::vector<TopoDS_Edge> edges = narrow_box_vertical_edges(box);
    for (const TopoDS_Edge& edge : edges) REQUIRE_FALSE(edge.IsNull());
    const geom::FilletValidation validate{geom::FilletValidationPolicy::basic_solid,
        [](const TopoDS_Shape&, const TopoDS_Shape&) -> geom::FilletValidationResult {
            return {geom::FilletValidationStatus::rejected, "refused"};
        }};
    const auto result = geom::fillet_edges(box, 100.0, edges, std::nullopt, validate);
    INFO("reason=" << result.reason);
    REQUIRE(result.failure != geom::FilletFailure::none);
    const auto at = result.reason.find("blend along selected edge ");
    REQUIRE(at != std::string::npos);
    int pick = 0;
    double x = 0, y = 0, z = 0;
    REQUIRE(std::sscanf(result.reason.c_str() + at,
                        "blend along selected edge %d near (%lf, %lf, %lf)",
                        &pick, &x, &y, &z) == 4);
    REQUIRE(pick >= 1);
    REQUIRE(pick <= static_cast<int>(edges.size()));
    BRepExtrema_DistShapeShape distance(BRepBuilderAPI_MakeVertex(gp_Pnt(x, y, z)).Vertex(),
                                        edges[pick - 1]);
    REQUIRE(distance.IsDone());
    CHECK(distance.Value() < 2e-3);
}

TEST_CASE("fillet lower correction creates real geometry without a fixed floor") {
    const TopoDS_Shape box = geom::make_box(40, 30, 20);
    double request = 0.0;
    SUBCASE("zero") { request = 0.0; }
    SUBCASE("negative") { request = -1.0; }
    SUBCASE("sub-tolerance") { request = 1e-10; }
    const auto rounded = geom::fillet_edges(box, request, Eigen::Vector3d(0, 0, 1));
    REQUIRE_FALSE(rounded.shape.IsNull());
    CHECK(rounded.requested_radius == request);
    CHECK(rounded.effective_radius > request);
    CHECK(rounded.effective_radius > 0.0);
    CHECK(rounded.effective_radius < 0.2);
    CHECK(rounded.selected_edges == 4);
    CHECK(rounded.covered_edges == 4);
    CHECK(rounded.probes >= 1);
    CHECK(BRepCheck_Analyzer(rounded.shape).IsValid());
    CHECK(cylinders_at_radius(rounded.shape, rounded.effective_radius) >= 4);
}

TEST_CASE("variable fillet preserves unequal radii at the picked edge endpoints") {
    const TopoDS_Shape box = geom::make_box(40, 30, 20);
    const TopoDS_Edge edge = edge_between(box, gp_Pnt(0, 0, 0), gp_Pnt(0, 0, 20));
    REQUIRE_FALSE(edge.IsNull());
    const double r1 = 2.0, r2 = 5.0;
    const auto rounded = geom::fillet_edges(box, r1, std::vector<TopoDS_Edge>{edge}, r2);
    REQUIRE_FALSE(rounded.shape.IsNull());
    CHECK(rounded.effective_radius == r1);
    REQUIRE(rounded.effective_radius2.has_value());
    CHECK(*rounded.effective_radius2 == r2);
    CHECK(rounded.selected_edges == 1);
    CHECK(rounded.covered_edges == 1);
    CHECK(rounded.probes == 1);
    const gp_Pnt first = BRep_Tool::Pnt(TopExp::FirstVertex(edge, Standard_True));
    const gp_Pnt last = BRep_Tool::Pnt(TopExp::LastVertex(edge, Standard_True));
    CHECK(has_vertex_near(rounded.shape, gp_Pnt(r1, 0, first.Z())));
    CHECK(has_vertex_near(rounded.shape, gp_Pnt(r2, 0, last.Z())));
    const auto small = geom::fillet_edges(box, r1, std::vector<TopoDS_Edge>{edge});
    const auto large = geom::fillet_edges(box, r2, std::vector<TopoDS_Edge>{edge});
    REQUIRE_FALSE(small.shape.IsNull());
    REQUIRE_FALSE(large.shape.IsNull());
    CHECK(solid_volume(large.shape) < solid_volume(rounded.shape));
    CHECK(solid_volume(rounded.shape) < solid_volume(small.shape));
}

TEST_CASE("variable correction preserves a feasible endpoint and both picked edges") {
    const TopoDS_Shape box = geom::make_box(40, 30, 20);
    const TopoDS_Edge first = edge_between(box, gp_Pnt(0, 0, 0), gp_Pnt(0, 0, 20));
    const TopoDS_Edge second = edge_between(box, gp_Pnt(40, 30, 0), gp_Pnt(40, 30, 20));
    REQUIRE_FALSE(first.IsNull());
    REQUIRE_FALSE(second.IsNull());
    const auto rounded = geom::fillet_edges(box, 100.0, std::vector<TopoDS_Edge>{first, second}, 2.0);
    REQUIRE_FALSE(rounded.shape.IsNull());
    CHECK(rounded.effective_radius < 100.0);
    REQUIRE(rounded.effective_radius2.has_value());
    CHECK(*rounded.effective_radius2 == 2.0);
    CHECK(rounded.selected_edges == 2);
    CHECK(rounded.covered_edges == 2);
    CHECK(BRepCheck_Analyzer(rounded.shape).IsValid());
}

TEST_CASE("variable lower correction keeps the valid endpoint and applies the other") {
    const TopoDS_Shape box = geom::make_box(40, 30, 20);
    const TopoDS_Edge edge = edge_between(box, gp_Pnt(0, 0, 0), gp_Pnt(0, 0, 20));
    REQUIRE_FALSE(edge.IsNull());
    double requested2 = 0.0;
    SUBCASE("zero end radius") { requested2 = 0.0; }
    SUBCASE("negative end radius") { requested2 = -2.0; }
    const auto rounded = geom::fillet_edges(box, 2.0, std::vector<TopoDS_Edge>{edge}, requested2);
    REQUIRE_FALSE(rounded.shape.IsNull());
    CHECK(rounded.effective_radius == 2.0);
    REQUIRE(rounded.effective_radius2.has_value());
    CHECK(*rounded.effective_radius2 > 0.0);
    CHECK(*rounded.effective_radius2 < 0.2);
    CHECK(rounded.covered_edges == 1);
    const double start_z = BRep_Tool::Pnt(TopExp::FirstVertex(edge, Standard_True)).Z();
    const double end_z = BRep_Tool::Pnt(TopExp::LastVertex(edge, Standard_True)).Z();
    CHECK(has_vertex_near(rounded.shape, gp_Pnt(2.0, 0, start_z)));
    CHECK(has_vertex_near(rounded.shape, gp_Pnt(*rounded.effective_radius2, 0, end_z)));
}

TEST_CASE("equal variable endpoints remain equal after lower correction") {
    const TopoDS_Shape box = geom::make_box(40, 30, 20);
    const TopoDS_Edge edge = edge_between(box, gp_Pnt(0, 0, 0), gp_Pnt(0, 0, 20));
    REQUIRE_FALSE(edge.IsNull());
    const auto rounded = geom::fillet_edges(box, 0.0, std::vector<TopoDS_Edge>{edge}, 0.0);
    REQUIRE_FALSE(rounded.shape.IsNull());
    REQUIRE(rounded.effective_radius2.has_value());
    CHECK(rounded.effective_radius > 0.0);
    CHECK(rounded.effective_radius == *rounded.effective_radius2);
    CHECK(rounded.covered_edges == 1);
    CHECK(cylinders_at_radius(rounded.shape, rounded.effective_radius) >= 1);
}

TEST_CASE("variable fillet corrects only endpoints below local model precision") {
    const TopoDS_Shape box = geom::make_box(40, 30, 20);
    TopoDS_Edge edge = edge_between(box, gp_Pnt(0, 0, 0), gp_Pnt(0, 0, 20));
    REQUIRE_FALSE(edge.IsNull());
    double requested1 = 1e-12, requested2 = 3.0;
    bool both_small = false, raise_first_tolerance = false;
    SUBCASE("tiny first") {}
    SUBCASE("tiny first on reversed edge") { edge.Reverse(); }
    SUBCASE("tiny second") { requested1 = 3.0; requested2 = 1e-12; }
    SUBCASE("source vertex tolerance") {
        raise_first_tolerance = true;
        requested1 = 5e-4;
    }
    SUBCASE("both positive and subresolution") {
        requested1 = 1e-12;
        requested2 = 2e-12;
        both_small = true;
    }
    const TopoDS_Vertex first = TopExp::FirstVertex(edge, Standard_True);
    const TopoDS_Vertex last = TopExp::LastVertex(edge, Standard_True);
    REQUIRE_FALSE(first.IsNull());
    REQUIRE_FALSE(last.IsNull());
    if (raise_first_tolerance) {
        BRep_Builder builder;
        builder.UpdateVertex(first, 1e-3);
    }
    const auto result = geom::fillet_edges(box, requested1, std::vector<TopoDS_Edge>{edge}, requested2);
    INFO("failure=" << static_cast<int>(result.failure) << ", reason=" << result.reason
         << ", probes=" << result.probes << ", first=" << result.effective_radius
         << ", second=" << result.effective_radius2.value_or(0.0));
    REQUIRE_FALSE(result.shape.IsNull());
    REQUIRE(result.effective_radius2.has_value());
    CHECK(result.selected_edges == 1);
    CHECK(result.covered_edges == 1);
    CHECK(result.probes > 1);
    CHECK(result.effective_radius > BRep_Tool::Tolerance(first));
    CHECK(*result.effective_radius2 > BRep_Tool::Tolerance(last));
    CHECK(result.effective_radius > BRep_Tool::Tolerance(edge));
    CHECK(*result.effective_radius2 > BRep_Tool::Tolerance(edge));
    TopTools_IndexedDataMapOfShapeListOfShape source_faces;
    TopExp::MapShapesAndAncestors(box, TopAbs_EDGE, TopAbs_FACE, source_faces);
    REQUIRE(source_faces.Contains(edge));
    for (TopTools_ListIteratorOfListOfShape it(source_faces.FindFromKey(edge)); it.More(); it.Next()) {
        const double tolerance = BRep_Tool::Tolerance(TopoDS::Face(it.Value()));
        CHECK(result.effective_radius > tolerance);
        CHECK(*result.effective_radius2 > tolerance);
    }
    CHECK(BRepCheck_Analyzer(result.shape).IsValid());
    CHECK(free_blend_edges(result.shape) == 0);
    int generated_faces = 0;
    const auto generated_tolerance = nonplanar_endpoint_tolerance(result.shape, edge, generated_faces);
    CHECK(generated_faces >= 1);
    CHECK(result.effective_radius > generated_tolerance[0]);
    CHECK(*result.effective_radius2 > generated_tolerance[1]);
    if (!both_small) CHECK(solid_volume(result.shape) < solid_volume(box));
    if (both_small) {
        CHECK(result.effective_radius > requested1);
        CHECK(*result.effective_radius2 > requested2);
        CHECK(result.effective_radius != *result.effective_radius2);
    } else if (requested1 < requested2) {
        CHECK(result.effective_radius > requested1);
        CHECK(*result.effective_radius2 == requested2);
        const double end_z = BRep_Tool::Pnt(last).Z();
        CHECK(has_vertex_near(result.shape, gp_Pnt(requested2, 0, end_z)));
    } else {
        CHECK(result.effective_radius == requested1);
        CHECK(*result.effective_radius2 > requested2);
        const double start_z = BRep_Tool::Pnt(first).Z();
        CHECK(has_vertex_near(result.shape, gp_Pnt(requested1, 0, start_z)));
    }
}

TEST_CASE("variable correction searches between local precision and a rejected radius") {
    const ScopedInProcessBlend isolation;
    const TopoDS_Shape box = geom::make_box(40, 30, 20);
    const TopoDS_Edge edge = edge_between(box, gp_Pnt(0, 0, 0), gp_Pnt(0, 0, 20));
    REQUIRE_FALSE(edge.IsNull());
    const TopoDS_Vertex first = TopExp::FirstVertex(edge, Standard_True);
    const TopoDS_Vertex last = TopExp::LastVertex(edge, Standard_True);
    REQUIRE_FALSE(first.IsNull());
    REQUIRE_FALSE(last.IsNull());
    bool second_small = false, equal_small = false, unequal_small = false;
    SUBCASE("first endpoint") {}
    SUBCASE("second endpoint") { second_small = true; }
    SUBCASE("equal endpoints") { equal_small = true; }
    SUBCASE("both unequal endpoints") { unequal_small = true; }
    const TopoDS_Vertex limited = second_small ? last : first;
    const double z = BRep_Tool::Pnt(limited).Z();
    const double local_precision = 1e-3;
    BRep_Builder builder;
    builder.UpdateVertex(limited, local_precision);
    if (equal_small || unequal_small) builder.UpdateVertex(last, local_precision);
    // Inspect real generated caps while testing the in-process search policy.
    const geom::FilletValidationFn validate_start = [](const TopoDS_Shape& candidate, const TopoDS_Shape&) {
        return validate_generated_cap(candidate, 0.0, 1.9e-3, 1e-5, 1.0);
    };
    const geom::FilletValidationFn validate_end = [](const TopoDS_Shape& candidate, const TopoDS_Shape&) {
        return validate_generated_cap(candidate, 20.0, 1.9e-3, 1e-5, 1.0);
    };
    const geom::FilletValidation validate{
        geom::FilletValidationPolicy::basic_solid, z < 10.0 ? validate_start : validate_end};
    const double requested1 = second_small ? 3.0 : 1e-12;
    const double requested2 = unequal_small ? 2e-12 : ((second_small || equal_small) ? 1e-12 : 3.0);
    const auto result = geom::fillet_edges(box, requested1, std::vector<TopoDS_Edge>{edge},
                                           requested2, validate);
    INFO("failure=" << static_cast<int>(result.failure) << ", reason=" << result.reason
         << ", probes=" << result.probes << ", first=" << result.effective_radius
         << ", second=" << result.effective_radius2.value_or(0.0));
    REQUIRE_FALSE(result.shape.IsNull());
    REQUIRE(result.effective_radius2.has_value());
    const double corrected = second_small ? *result.effective_radius2 : result.effective_radius;
    CHECK(corrected > local_precision);
    CHECK(corrected < 2.0 * local_precision);
    if (equal_small) CHECK(result.effective_radius == *result.effective_radius2);
    else if (unequal_small) {
        CHECK(*result.effective_radius2 > local_precision);
        CHECK(*result.effective_radius2 < 2.0 * local_precision);
        CHECK(result.effective_radius != *result.effective_radius2);
    } else CHECK((second_small ? result.effective_radius : *result.effective_radius2) == 3.0);
    CHECK(result.selected_edges == 1);
    CHECK(result.covered_edges == 1);
    CHECK(result.probes > 1);
    CHECK(BRepCheck_Analyzer(result.shape).IsValid());
    CHECK(free_blend_edges(result.shape) == 0);
}

TEST_CASE("variable descent probes a precision interval before changing the opposite endpoint") {
    const ScopedInProcessBlend isolation;
    const TopoDS_Shape box = geom::make_box(40, 30, 20);
    const TopoDS_Edge edge = edge_between(box, gp_Pnt(0, 0, 0), gp_Pnt(0, 0, 20));
    REQUIRE_FALSE(edge.IsNull());
    const TopoDS_Vertex first = TopExp::FirstVertex(edge, Standard_True);
    const TopoDS_Vertex last = TopExp::LastVertex(edge, Standard_True);
    REQUIRE_FALSE(first.IsNull());
    REQUIRE_FALSE(last.IsNull());
    const double first_z = BRep_Tool::Pnt(first).Z();
    const double last_z = BRep_Tool::Pnt(last).Z();
    const double local_precision = 1e-4;
    BRep_Builder builder;
    builder.UpdateVertex(first, local_precision);
    const geom::FilletValidationFn forward = [](const TopoDS_Shape& candidate, const TopoDS_Shape&) {
        return validate_precision_caps(candidate, 0.0, 20.0);
    };
    const geom::FilletValidationFn reversed = [](const TopoDS_Shape& candidate, const TopoDS_Shape&) {
        return validate_precision_caps(candidate, 20.0, 0.0);
    };
    const geom::FilletValidation validate{
        geom::FilletValidationPolicy::basic_solid, first_z < last_z ? forward : reversed};
    const auto result = geom::fillet_edges(box, 8e-4, std::vector<TopoDS_Edge>{edge}, 2.4e-3, validate);
    INFO("failure=" << static_cast<int>(result.failure) << ", reason=" << result.reason
         << ", probes=" << result.probes << ", first=" << result.effective_radius
         << ", second=" << result.effective_radius2.value_or(0.0));
    REQUIRE_FALSE(result.shape.IsNull());
    REQUIRE(result.effective_radius2.has_value());
    CHECK(result.effective_radius > local_precision);
    CHECK(result.effective_radius < 1.9e-4);
    CHECK(*result.effective_radius2 < 8e-5);
    CHECK(result.selected_edges == 1);
    CHECK(result.covered_edges == 1);
    CHECK(BRepCheck_Analyzer(result.shape).IsValid());
    CHECK(free_blend_edges(result.shape) == 0);
}

TEST_CASE("variable correction descends both oversized endpoints within the probe budget") {
    const TopoDS_Shape box = geom::make_box(0.1, 0.1, 1000);
    const auto result = geom::fillet_edges(box, 1000.0, Eigen::Vector3d(0, 0, 1), 500.0);
    INFO("failure=" << static_cast<int>(result.failure) << ", reason=" << result.reason
         << ", probes=" << result.probes << ", first=" << result.effective_radius
         << ", second=" << result.effective_radius2.value_or(0.0));
    REQUIRE_FALSE(result.shape.IsNull());
    REQUIRE(result.effective_radius2.has_value());
    CHECK(result.failure == geom::FilletFailure::none);
    CHECK(result.effective_radius > 0.0);
    CHECK(result.effective_radius < 0.1);
    CHECK(*result.effective_radius2 > 0.0);
    CHECK(*result.effective_radius2 < 0.1);
    CHECK(result.selected_edges == 4);
    CHECK(result.covered_edges == 4);
    CHECK(result.probes <= 72);
    CHECK(BRepCheck_Analyzer(result.shape).IsValid());
    CHECK(free_blend_edges(result.shape) == 0);
}

TEST_CASE("tiny variable endpoint correction retains all selected box edges") {
    const TopoDS_Shape box = geom::make_box(40, 30, 20);
    const auto result = geom::fillet_edges(box, 1e-12, Eigen::Vector3d(0, 0, 1), 3.0);
    INFO("failure=" << static_cast<int>(result.failure) << ", reason=" << result.reason
         << ", probes=" << result.probes << ", first=" << result.effective_radius
         << ", second=" << result.effective_radius2.value_or(0.0));
    REQUIRE_FALSE(result.shape.IsNull());
    REQUIRE(result.effective_radius2.has_value());
    CHECK(result.effective_radius > 1e-12);
    CHECK(*result.effective_radius2 == 3.0);
    CHECK(result.selected_edges == 4);
    CHECK(result.covered_edges == 4);
    CHECK(result.probes > 1);
    CHECK(BRepCheck_Analyzer(result.shape).IsValid());
    CHECK(free_blend_edges(result.shape) == 0);
    int generated_faces = 0;
    const double generated_tolerance = nonplanar_face_tolerance(result.shape, generated_faces);
    CHECK(generated_faces >= 4);
    CHECK(result.effective_radius > generated_tolerance);
    CHECK(solid_volume(result.shape) < solid_volume(box));
}

TEST_CASE("contact and ordinary picks are both covered or neither is committed") {
    const TopoDS_Shape first = geom::make_box(10, 10, 10);
    const TopoDS_Shape second = translated(geom::make_box(10, 10, 10), 10, 0, 10);
    const TopoDS_Shape body = geom::fuse(first, second);
    REQUIRE_FALSE(body.IsNull());
    const TopoDS_Edge contact = edge_between(body, gp_Pnt(10, 0, 10), gp_Pnt(10, 10, 10));
    const TopoDS_Edge ordinary = edge_between(body, gp_Pnt(0, 0, 0), gp_Pnt(0, 10, 0));
    REQUIRE_FALSE(contact.IsNull());
    REQUIRE_FALSE(ordinary.IsNull());
    std::vector<TopoDS_Edge> picks;
    SUBCASE("contact first") { picks = {contact, ordinary}; }
    SUBCASE("ordinary first") { picks = {ordinary, contact}; }
    const auto joined = geom::fillet_edges(body, 2.0, picks);
    INFO("failure=" << static_cast<int>(joined.failure) << ", reason=" << joined.reason
         << ", probes=" << joined.probes << ", selected=" << joined.selected_edges
         << ", covered=" << joined.covered_edges);
    REQUIRE_FALSE(joined.shape.IsNull());
    CHECK(joined.selected_edges == 2);
    CHECK(joined.covered_edges == 2);
    CHECK(joined.effective_radius == 2.0);
    CHECK(joined.probes == 1);
    CHECK(count_solids(joined.shape) == 1);
    CHECK(free_blend_edges(joined.shape) == 0);
    CHECK(BRepCheck_Analyzer(joined.shape).IsValid());
    CHECK(solid_volume(joined.shape) ==
          doctest::Approx(2000.0 + 4.0 * (1.0 - PI / 4.0) * 10.0).epsilon(1e-5));
    // Net volume alone can hide a missing contact corner and a missing ordinary cut.
    for (const gp_Pnt& point : {gp_Pnt(10.2, 5, 9.8), gp_Pnt(9.8, 5, 10.2)}) {
        CHECK_FALSE(inside_any_solid(body, point));
        CHECK(inside_any_solid(joined.shape, point));
    }
    const gp_Pnt removed(0.2, 5, 0.2);
    CHECK(inside_any_solid(body, removed));
    CHECK_FALSE(inside_any_solid(joined.shape, removed));
    const auto variable = geom::fillet_edges(body, 2.0,
                                              std::vector<TopoDS_Edge>{contact, ordinary}, 3.0);
    CHECK(variable.shape.IsNull());
    CHECK(variable.covered_edges == 0);
    CHECK(variable.failure == geom::FilletFailure::unsupported_topology);
}

TEST_CASE("a contact join preserves an unrelated solid") {
    const TopoDS_Shape first = geom::make_box(10, 10, 10);
    const TopoDS_Shape second = translated(geom::make_box(10, 10, 10), 10, 0, 10);
    const TopoDS_Shape contact_body = geom::fuse(first, second);
    REQUIRE_FALSE(contact_body.IsNull());
    const TopoDS_Shape other = translated(geom::make_box(10, 10, 10), 50, 0, 0);
    BRep_Builder builder;
    TopoDS_Compound body;
    builder.MakeCompound(body);
    builder.Add(body, contact_body);
    builder.Add(body, other);
    const TopoDS_Edge contact = edge_between(body, gp_Pnt(10, 0, 10), gp_Pnt(10, 10, 10));
    REQUIRE_FALSE(contact.IsNull());
    const auto joined = geom::fillet_edges(body, 2.0, std::vector<TopoDS_Edge>{contact});
    INFO("failure=" << static_cast<int>(joined.failure) << ", reason=" << joined.reason
         << ", probes=" << joined.probes << ", selected=" << joined.selected_edges
         << ", covered=" << joined.covered_edges);
    REQUIRE_FALSE(joined.shape.IsNull());
    CHECK(joined.selected_edges == 1);
    CHECK(joined.covered_edges == 1);
    CHECK(joined.effective_radius == 2.0);
    CHECK(joined.probes == 1);
    CHECK(count_solids(joined.shape) == 2);
    CHECK(BRepCheck_Analyzer(joined.shape).IsValid());
    CHECK(free_blend_edges(joined.shape) == 0);
    CHECK(inside_any_solid(joined.shape, gp_Pnt(55, 5, 5)));
    CHECK(inside_any_solid(joined.shape, gp_Pnt(10.2, 5, 9.8)));
    CHECK(inside_any_solid(joined.shape, gp_Pnt(9.8, 5, 10.2)));
    CHECK(solid_volume(joined.shape) ==
          doctest::Approx(3000.0 + 8.0 * (1.0 - PI / 4.0) * 10.0).epsilon(1e-5));
}

TEST_CASE("multiple selected contacts all join their own source bodies") {
    const TopoDS_Shape a = geom::make_box(10, 10, 10);
    const TopoDS_Shape b = translated(geom::make_box(10, 10, 10), 10, 0, 10);
    const TopoDS_Shape c = translated(geom::make_box(10, 10, 10), 20, 0, 20);
    const TopoDS_Shape ab = geom::fuse(a, b);
    REQUIRE_FALSE(ab.IsNull());
    const TopoDS_Shape body = geom::fuse(ab, c);
    REQUIRE_FALSE(body.IsNull());
    const TopoDS_Edge first = edge_between(body, gp_Pnt(10, 0, 10), gp_Pnt(10, 10, 10));
    const TopoDS_Edge second = edge_between(body, gp_Pnt(20, 0, 20), gp_Pnt(20, 10, 20));
    REQUIRE_FALSE(first.IsNull());
    REQUIRE_FALSE(second.IsNull());
    const auto joined = geom::fillet_edges(body, 1.0, std::vector<TopoDS_Edge>{first, second});
    INFO("failure=" << static_cast<int>(joined.failure) << ", reason=" << joined.reason
         << ", probes=" << joined.probes << ", selected=" << joined.selected_edges
         << ", covered=" << joined.covered_edges);
    REQUIRE_FALSE(joined.shape.IsNull());
    CHECK(joined.selected_edges == 2);
    CHECK(joined.covered_edges == 2);
    CHECK(joined.effective_radius == 1.0);
    CHECK(joined.probes == 1);
    CHECK(count_solids(joined.shape) == 1);
    CHECK(BRepCheck_Analyzer(joined.shape).IsValid());
    CHECK(free_blend_edges(joined.shape) == 0);
    for (double x : {10.0, 20.0}) {
        for (const gp_Pnt& point : {gp_Pnt(x + 0.1, 5, x - 0.1),
                                     gp_Pnt(x - 0.1, 5, x + 0.1)}) {
            CHECK_FALSE(inside_any_solid(body, point));
            CHECK(inside_any_solid(joined.shape, point));
        }
    }
    CHECK(solid_volume(joined.shape) ==
          doctest::Approx(3000.0 + 40.0 * (1.0 - PI / 4.0)).epsilon(1e-5));
}

TEST_CASE("oversize join on long narrow contact corrects to the local face width") {
    const TopoDS_Shape first = geom::make_box(0.1, 1000, 0.1);
    const TopoDS_Shape second = translated(geom::make_box(0.1, 1000, 0.1), 0.1, 0, 0.1);
    const TopoDS_Shape body = geom::fuse(first, second);
    REQUIRE_FALSE(body.IsNull());
    const TopoDS_Edge contact = edge_between(body, gp_Pnt(0.1, 0, 0.1), gp_Pnt(0.1, 1000, 0.1));
    REQUIRE_FALSE(contact.IsNull());
    double requested = 1000.0;
    SUBCASE("full-length request") { requested = 1000.0; }
    SUBCASE("intermediate oversize request") { requested = 31.25; }
    const auto joined = geom::fillet_edges(body, requested, std::vector<TopoDS_Edge>{contact});
    INFO("failure=" << static_cast<int>(joined.failure) << ", reason=" << joined.reason
         << ", probes=" << joined.probes << ", selected=" << joined.selected_edges
         << ", covered=" << joined.covered_edges << ", effective=" << joined.effective_radius
         << ", tolerance=" << joined.tolerance_mm);
    CHECK(joined.failure != geom::FilletFailure::unsupported_topology);
    REQUIRE_FALSE(joined.shape.IsNull());
    CHECK(joined.requested_radius == requested);
    CHECK(joined.effective_radius > 0.05);
    CHECK(joined.effective_radius < 0.1);
    CHECK(joined.selected_edges == 1);
    CHECK(joined.covered_edges == 1);
    CHECK(joined.probes > 1);
    CHECK(count_solids(joined.shape) == 1);
    CHECK(free_blend_edges(joined.shape) == 0);
    CHECK(BRepCheck_Analyzer(joined.shape).IsValid());
    const double d = 0.1 * joined.effective_radius;
    for (double y : {100.0, 500.0, 900.0}) {
        for (const gp_Pnt& point : {gp_Pnt(0.1 + d, y, 0.1 - d),
                                     gp_Pnt(0.1 - d, y, 0.1 + d)}) {
            CHECK_FALSE(inside_any_solid(body, point));
            CHECK(inside_any_solid(joined.shape, point));
        }
    }
    const double expected = 20.0 + 2.0 * joined.effective_radius * joined.effective_radius *
                            (1.0 - PI / 4.0) * 1000.0;
    CHECK(solid_volume(joined.shape) == doctest::Approx(expected).epsilon(1e-4));
}

TEST_CASE("overlapping solids sharing topology are rejected as contact joins") {
    const TopoDS_Shape first = geom::make_box(10, 10, 10);
    BRep_Builder builder;
    TopoDS_Solid duplicate;
    builder.MakeSolid(duplicate);
    for (TopExp_Explorer it(first, TopAbs_SHELL); it.More(); it.Next())
        builder.Add(duplicate, it.Current());
    TopoDS_Compound overlapping;
    builder.MakeCompound(overlapping);
    builder.Add(overlapping, first);
    builder.Add(overlapping, duplicate);
    const TopoDS_Edge edge = edge_between(overlapping, gp_Pnt(0, 0, 0), gp_Pnt(0, 10, 0));
    REQUIRE_FALSE(edge.IsNull());
    const auto result = geom::fillet_edges(overlapping, 2.0, std::vector<TopoDS_Edge>{edge});
    INFO("failure=" << static_cast<int>(result.failure) << ", reason=" << result.reason
         << ", probes=" << result.probes << ", selected=" << result.selected_edges
         << ", covered=" << result.covered_edges);
    CHECK(result.shape.IsNull());
    CHECK(result.failure == geom::FilletFailure::unsupported_topology);
    CHECK(result.selected_edges == 1);
    CHECK(result.covered_edges == 0);
}

TEST_CASE("fillet rejects invalid selected topology without returning a partial shape") {
    const TopoDS_Shape box = geom::make_box(40, 30, 20);
    const TopoDS_Edge edge = edge_between(box, gp_Pnt(0, 0, 0), gp_Pnt(0, 0, 20));
    REQUIRE_FALSE(edge.IsNull());
    SUBCASE("duplicate") {
        const auto result = geom::fillet_edges(box, 2, std::vector<TopoDS_Edge>{edge, edge});
        CHECK(result.failure == geom::FilletFailure::invalid_selection);
        CHECK(result.shape.IsNull());
        CHECK(result.covered_edges == 0);
    }
    SUBCASE("foreign edge") {
        const TopoDS_Shape other = geom::make_box(10, 10, 10);
        const TopoDS_Edge foreign = edge_between(other, gp_Pnt(0, 0, 0), gp_Pnt(0, 0, 10));
        REQUIRE_FALSE(foreign.IsNull());
        const auto result = geom::fillet_edges(box, 2, std::vector<TopoDS_Edge>{edge, foreign});
        CHECK(result.failure == geom::FilletFailure::invalid_selection);
        CHECK(result.shape.IsNull());
        CHECK(result.covered_edges == 0);
    }
    SUBCASE("non-finite radius") {
        const auto result = geom::fillet_edges(box, std::numeric_limits<double>::infinity(),
                                               std::vector<TopoDS_Edge>{edge});
        CHECK(result.failure == geom::FilletFailure::invalid_input);
        CHECK(result.shape.IsNull());
        CHECK(result.probes == 0);
    }
    const auto healthy = geom::fillet_edges(box, 2, std::vector<TopoDS_Edge>{edge});
    CHECK_FALSE(healthy.shape.IsNull());
    CHECK(healthy.covered_edges == 1);
}

TEST_CASE("explicit seam and degenerate edges are classified instead of skipped") {
    SUBCASE("cylinder seam") {
        const TopoDS_Shape cylinder = cylinder_z(gp_Pnt(0, 0, 0), 10, 20);
        TopTools_IndexedDataMapOfShapeListOfShape edge_faces;
        TopExp::MapShapesAndAncestors(cylinder, TopAbs_EDGE, TopAbs_FACE, edge_faces);
        TopoDS_Edge seam;
        for (int i = 1; i <= edge_faces.Extent() && seam.IsNull(); ++i) {
            const TopoDS_Edge e = TopoDS::Edge(edge_faces.FindKey(i));
            for (TopTools_ListIteratorOfListOfShape f(edge_faces.FindFromIndex(i)); f.More(); f.Next())
                if (BRep_Tool::IsClosed(e, TopoDS::Face(f.Value()))) { seam = e; break; }
        }
        REQUIRE_FALSE(seam.IsNull());
        const auto result = geom::fillet_edges(cylinder, 2, std::vector<TopoDS_Edge>{seam});
        CHECK(result.failure == geom::FilletFailure::unsupported_topology);
        CHECK(result.shape.IsNull());
        CHECK(result.covered_edges == 0);
    }
    SUBCASE("sphere degenerate edge") {
        const TopoDS_Shape sphere = geom::make_sphere(10);
        TopoDS_Edge degenerate;
        for (TopExp_Explorer it(sphere, TopAbs_EDGE); it.More(); it.Next()) {
            const TopoDS_Edge e = TopoDS::Edge(it.Current());
            if (BRep_Tool::Degenerated(e)) { degenerate = e; break; }
        }
        REQUIRE_FALSE(degenerate.IsNull());
        const auto result = geom::fillet_edges(sphere, 2, std::vector<TopoDS_Edge>{degenerate});
        CHECK(result.failure == geom::FilletFailure::unsupported_topology);
        CHECK(result.shape.IsNull());
        CHECK(result.covered_edges == 0);
    }
}

TEST_CASE("incomplete fillet validation is terminal without correcting the radius") {
    const ScopedInProcessBlend isolation;
    const TopoDS_Shape box = geom::make_box(40, 30, 20);
    const TopoDS_Edge edge = edge_between(box, gp_Pnt(0, 0, 0), gp_Pnt(0, 0, 20));
    REQUIRE_FALSE(edge.IsNull());
    const geom::FilletValidation validate{geom::FilletValidationPolicy::basic_solid,
        [](const TopoDS_Shape& candidate, const TopoDS_Shape&) -> geom::FilletValidationResult {
            constexpr double original_volume = 40.0 * 30.0 * 20.0;
            if (!BRepCheck_Analyzer(candidate).IsValid() || solid_volume(candidate) >= original_volume)
                return {geom::FilletValidationStatus::rejected, "candidate geometry was not built"};
            return {geom::FilletValidationStatus::timed_out, "self-intersection validation incomplete"};
        }};
    const auto result = geom::fillet_edges(box, 2.0, std::vector<TopoDS_Edge>{edge},
                                           std::nullopt, validate);
    INFO("failure=" << static_cast<int>(result.failure) << ", reason=" << result.reason
         << ", probes=" << result.probes << ", effective=" << result.effective_radius);
    CHECK(result.failure == geom::FilletFailure::timed_out);
    CHECK(result.requested_radius == 2.0);
    CHECK(result.effective_radius == 2.0);
    CHECK(result.selected_edges == 1);
    CHECK(result.covered_edges == 0);
    CHECK(result.probes == 1);
    CHECK(result.shape.IsNull());
}

TEST_CASE("a slow isolated fillet probe within the search budget is not failed") {
#if defined(__unix__) || defined(__APPLE__)
    if (chudware::util::shape_isolation_active()) {
        // A sound build that takes longer than five seconds (a large spline body plus
        // full-solid validation) must build the same on a busy machine as on an idle one.
        const TopoDS_Shape box = geom::make_box(40, 30, 20);
        const TopoDS_Edge edge = edge_between(box, gp_Pnt(0, 0, 0), gp_Pnt(0, 0, 20));
        REQUIRE_FALSE(edge.IsNull());
        setenv("CHUDWARE_TEST_BLEND_DELAY_MS", "5500", 1);
        const auto slow = geom::fillet_edges(box, 2, std::vector<TopoDS_Edge>{edge});
        unsetenv("CHUDWARE_TEST_BLEND_DELAY_MS");
        INFO("failure=" << static_cast<int>(slow.failure) << ", reason=" << slow.reason);
        CHECK(slow.failure == geom::FilletFailure::none);
        REQUIRE_FALSE(slow.shape.IsNull());
        CHECK(slow.effective_radius == 2.0);
        CHECK(slow.probes == 1);
        CHECK(cylinders_at_radius(slow.shape, 2.0) >= 1);
    }
#endif
}

TEST_CASE("advisory isolation returns payload without changing parent inputs") {
    using namespace std::chrono_literals;
    using chudware::util::IsolatedTaskStatus;
    int source = 7;
    std::string expected = "candidate diagnostics";
    SUBCASE("text payload") { expected = "candidate diagnostics"; }
    SUBCASE("empty payload") { expected.clear(); }
    SUBCASE("binary payload") { expected = std::string("a\0b", 3); }
    SUBCASE("payload larger than the pipe buffer") { expected.assign(128 * 1024, 'x'); }
    const auto result = chudware::util::isolate_task([&] {
        source = 99;
        return expected;
    }, std::chrono::steady_clock::now() + 2s);
#if defined(__unix__) || defined(__APPLE__)
    REQUIRE(result.status == IsolatedTaskStatus::completed);
    CHECK(result.payload == expected);
#else
    CHECK(result.status == IsolatedTaskStatus::unavailable);
#endif
    CHECK(source == 7);
}

TEST_CASE("advisory isolation kills cumulative slow probes without a parent fallback") {
#if defined(__unix__) || defined(__APPLE__)
    using namespace std::chrono_literals;
    struct Shared {
        std::atomic<long> child{0};
        std::atomic<int> completed{0};
    };
    void* memory = ::mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE,
                          MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    REQUIRE(memory != MAP_FAILED);
    auto* shared = new (memory) Shared;
    const auto started = std::chrono::steady_clock::now();
    int source = 7;
    const auto result = chudware::util::isolate_task([&] {
        shared->child.store(static_cast<long>(::getpgrp()));
        source = 99;
        for (int probe = 0; probe < 20; ++probe) {
            // Every probe individually fits, but their cumulative work does not.
            chudware::util::isolate_shape_build([&] {
                std::this_thread::sleep_for(100ms);
                shared->completed.fetch_add(1);
                return TopoDS_Shape();
            }, 2s);
        }
        return std::string("must not finish");
    }, started + 250ms);
    const long child = shared->child.load();
    CHECK(result.status == chudware::util::IsolatedTaskStatus::timed_out);
    CHECK(result.payload.empty());
    CHECK(source == 7);
    CHECK(shared->completed.load() < 20);
    CHECK(std::chrono::steady_clock::now() - started < 3s);
    if (child > 0) {
        CHECK(::kill(static_cast<pid_t>(child), 0) == -1);
        CHECK(errno == ESRCH);
        int status;
        CHECK(::waitpid(static_cast<pid_t>(child), &status, WNOHANG) == -1);
        CHECK(errno == ECHILD);
    }
    const int finished = shared->completed.load();
    std::this_thread::sleep_for(150ms);
    CHECK(shared->completed.load() == finished);  // no surviving native probe
    shared->~Shared();
    ::munmap(memory, sizeof(Shared));
    // A timeout does not retire isolation or launch an unbounded retry.
    const auto healthy = chudware::util::isolate_task([] { return std::string("ok"); },
                                                     std::chrono::steady_clock::now() + 2s);
    CHECK(healthy.status == chudware::util::IsolatedTaskStatus::completed);
    CHECK(healthy.payload == "ok");
#endif
}

#if defined(__unix__) || defined(__APPLE__)
namespace {
std::atomic<int> g_forking{0}, g_most_forking{0};
std::atomic<bool> g_watch_forks{false};
}  // namespace
#endif

TEST_CASE("isolated tasks started together fork one at a time") {
#if defined(__unix__) || defined(__APPLE__)
    using namespace std::chrono_literals;
    // OpenBLAS stops its threads in such a handler, and hangs when two forks run it at once.
    REQUIRE(::pthread_atfork([] {
        if (!g_watch_forks) return;
        const int now = ++g_forking;
        for (int most = g_most_forking; now > most && !g_most_forking.compare_exchange_weak(most, now);) {}
        std::this_thread::sleep_for(20ms);
        --g_forking;
    }, nullptr, nullptr) == 0);
    g_watch_forks = true;
    std::atomic<int> completed{0};
    std::vector<std::thread> callers;
    for (int i = 0; i < 6; ++i)
        callers.emplace_back([&] {
            const auto result = chudware::util::isolate_task([] { return std::string("ok"); },
                                                             std::chrono::steady_clock::now() + 60s);
            completed += result.status == chudware::util::IsolatedTaskStatus::completed;
        });
    for (std::thread& caller : callers) caller.join();
    g_watch_forks = false;
    CHECK(completed == 6);
    CHECK(g_most_forking == 1);
#endif
}

TEST_CASE("advisory isolation never waits for threads the copy does not have") {
#if defined(__unix__) || defined(__APPLE__)
    using namespace std::chrono_literals;
    // Start both sets of worker threads, so the copies inherit pools with no threads.
    chudware::pool::shared().set_max_workers(4);
    std::atomic<int> warmed{0};
    chudware::pool::shared().parallel_for(64, [&](int) { warmed.fetch_add(1); });
    CHECK(warmed.load() == 64);
    const auto mesh = [](double size) {
        const TopoDS_Shape box = BRepPrimAPI_MakeBox(size, 20.0, 10.0).Shape();
        geom::mesh_body(box, 0.1, 0.2);
        TopLoc_Location loc;
        TopExp_Explorer face(box, TopAbs_FACE);
        return !BRep_Tool::Triangulation(TopoDS::Face(face.Current()), loc).IsNull();
    };
    for (int i = 0; i < 100; ++i) {
        REQUIRE(mesh(30.0 + i));  // TBB's lock state at the fork decides whether it hangs
        const auto result = chudware::util::isolate_task([&] {
            std::atomic<int> ran{0};
            chudware::pool::shared().parallel_for(64, [&](int) { ran.fetch_add(1); });
            chudware::pool::shared().submit([&] { ran.fetch_add(1); }).get();
            return ran.load() == 65 && mesh(40.0 + i) ? std::string("ok") : std::string("bad");
        }, std::chrono::steady_clock::now() + 5s);
        REQUIRE(result.status == chudware::util::IsolatedTaskStatus::completed);
        REQUIRE(result.payload == "ok");
    }
#endif
}

TEST_CASE("advisory isolation contains crashes and rejects oversized output") {
#if defined(__unix__) || defined(__APPLE__)
    using namespace std::chrono_literals;
    std::function<std::string()> task;
    SUBCASE("native crash") {
        task = [] {
            ::raise(SIGSEGV);
            return std::string("must not escape");
        };
    }
    SUBCASE("callback exception") {
        task = []() -> std::string { throw std::runtime_error("isolated failure"); };
    }
    SUBCASE("payload exceeds the result limit") {
        task = [] { return std::string(16 * 1024 * 1024 + 1, 'x'); };
    }
    const auto started = std::chrono::steady_clock::now();
    const auto result = chudware::util::isolate_task(task, started + 60s);  // a crash is slow to write down on a loaded machine
    CHECK(result.status == chudware::util::IsolatedTaskStatus::failed);
    CHECK(result.payload.empty());
    CHECK(std::chrono::steady_clock::now() - started < 50s);  // told when it happens, not at the deadline
    const auto healthy = chudware::util::isolate_task([] { return std::string("ok"); },
                                                     std::chrono::steady_clock::now() + 60s);
    CHECK(healthy.status == chudware::util::IsolatedTaskStatus::completed);
    CHECK(healthy.payload == "ok");
#endif
}

TEST_CASE("thread: full-length M12 cuts a sound helical groove along the whole shaft") {
    constexpr double radius = 6.0, height = 10.0, pitch = 1.75;
    const TopoDS_Shape cylinder = cylinder_z(gp_Pnt(0, 0, 0), radius, height);
    const double original_volume = solid_volume(cylinder);
    auto tolerances = [](const TopoDS_Shape& shape) {
        std::vector<double> values;
        for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next())
            values.push_back(BRep_Tool::Tolerance(TopoDS::Face(ex.Current())));
        for (TopExp_Explorer ex(shape, TopAbs_EDGE); ex.More(); ex.Next())
            values.push_back(BRep_Tool::Tolerance(TopoDS::Edge(ex.Current())));
        for (TopExp_Explorer ex(shape, TopAbs_VERTEX); ex.More(); ex.Next())
            values.push_back(BRep_Tool::Tolerance(TopoDS::Vertex(ex.Current())));
        return values;
    };
    const std::vector<double> original_tolerances = tolerances(cylinder);
    const geom::ThreadResult result = geom::cut_thread(
        cylinder, gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1), radius, pitch, 12.0,
        height, 1, false, false, false, 0.0);
    REQUIRE_MESSAGE(result.ok, result.warning);
    CHECK_FALSE(result.fell_back);
    REQUIRE_FALSE(result.shape.IsNull());
    CHECK(BRepCheck_Analyzer(result.shape).IsValid());
    CHECK(count_solids(result.shape) == 1);
    const double volume = solid_volume(result.shape);
    CHECK(volume < original_volume * 0.99);
    CHECK(volume > original_volume * 0.5);
    // The original cached input must remain unchanged by the boolean.
    CHECK(solid_volume(cylinder) == doctest::Approx(original_volume).epsilon(1e-10));
    CHECK(BRepCheck_Analyzer(cylinder).IsValid());
    const std::vector<double> after_tolerances = tolerances(cylinder);
    REQUIRE(after_tolerances.size() == original_tolerances.size());
    for (std::size_t i = 0; i < after_tolerances.size(); ++i)
        CHECK(after_tolerances[i] == original_tolerances[i]);

    // At the groove centre, a point well inside the original skin is removed;
    // opposite it the thread crest and the core remain. Check near both ends and
    // through the middle, not just total volume, to detect incomplete runs.
    const gp_Ax3 frame(gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1));
    const gp_Vec x(frame.XDirection()), y(frame.YDirection());
    for (double z : {0.2, 2.5, 5.0, 7.5, 9.8}) {
        const double angle = 2.0 * PI * z / pitch;
        const gp_Vec radial = x.Multiplied(std::cos(angle)) + y.Multiplied(std::sin(angle));
        const gp_Pnt groove((radius - 0.35) * radial.X(), (radius - 0.35) * radial.Y(), z);
        const gp_Pnt crest(-(radius - 0.35) * radial.X(), -(radius - 0.35) * radial.Y(), z);
        CHECK(inside_any_solid(cylinder, groove));
        CHECK_FALSE(inside_any_solid(result.shape, groove));
        CHECK(inside_any_solid(result.shape, crest));
        CHECK(inside_any_solid(result.shape, gp_Pnt(0, 0, z)));
    }
}

TEST_CASE("thread: incomplete or invalid real construction is not successful") {
    const TopoDS_Shape cylinder = cylinder_z(gp_Pnt(0, 0, 0), 6.0, 10.0);
    SUBCASE("turn cap cannot cover the run") {
        const geom::ThreadResult result = geom::cut_thread(
            cylinder, gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1), 6.0, 1.75, 12.0,
            10.0, 1, false, false, false, 1.0);
        CHECK_FALSE(result.ok);
        CHECK(result.fell_back);
        CHECK_FALSE(result.warning.empty());
        CHECK(result.shape.IsSame(cylinder));
    }
    SUBCASE("degenerate pitch") {
        const geom::ThreadResult result = geom::cut_thread(
            cylinder, gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1), 6.0, 0.0, 12.0,
            10.0, 1, false, false, false, 0.0);
        CHECK_FALSE(result.ok);
        CHECK(result.fell_back);
        CHECK_FALSE(result.warning.empty());
        CHECK(result.shape.IsSame(cylinder));
    }
    SUBCASE("multi-start work exceeds the bounded section budget") {
        const geom::ThreadResult result = geom::cut_thread(
            cylinder, gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1), 6.0, 1.75, 12.0,
            10.0, 129, false, false, false, 0.0);
        CHECK_FALSE(result.ok);
        CHECK(result.fell_back);
        CHECK_FALSE(result.warning.empty());
        CHECK(result.shape.IsSame(cylinder));
    }
    SUBCASE("disjoint helical tool removes no material") {
        const double before = solid_volume(cylinder);
        const geom::ThreadResult result = geom::cut_thread(
            cylinder, gp_Pnt(100, 0, 0), gp_Dir(0, 0, 1), 6.0, 1.75, 12.0,
            10.0, 1, false, false, false, 0.0);
        CHECK_FALSE(result.ok);
        CHECK(result.fell_back);
        CHECK_FALSE(result.warning.empty());
        CHECK(result.shape.IsSame(cylinder));
        CHECK(solid_volume(cylinder) == doctest::Approx(before).epsilon(1e-10));
        CHECK(BRepCheck_Analyzer(cylinder).IsValid());
    }
}

TEST_CASE("thread: over-long run on an oblique cylinder respects its axial extent") {
    constexpr double radius = 6.0, height = 10.0, pitch = 1.75;
    const gp_Pnt origin(2, 3, 4);
    const gp_Dir axis(1, 1, 1);
    const TopoDS_Shape cylinder =
        BRepPrimAPI_MakeCylinder(gp_Ax2(origin, axis), radius, height).Shape();
    // The requested run overhangs the body, but its actual ten-millimetre
    // extent plus the end extensions fits in eight turns.
    const geom::ThreadResult result = geom::cut_thread(
        cylinder, origin, axis, radius, pitch, 12.0, 80.0, 1, false, false, false, 8.0);
    REQUIRE_MESSAGE(result.ok, result.warning);
    REQUIRE_FALSE(result.shape.IsNull());
    CHECK(BRepCheck_Analyzer(result.shape).IsValid());
    CHECK(count_solids(result.shape) == 1);
    CHECK(solid_volume(result.shape) < solid_volume(cylinder) * 0.99);
    const gp_Ax3 frame(origin, axis);
    const gp_Vec x(frame.XDirection()), y(frame.YDirection()), z_axis(axis);
    for (double z : {0.2, 9.8}) {
        const double angle = 2.0 * PI * z / pitch;
        const gp_Vec radial = x.Multiplied(std::cos(angle)) + y.Multiplied(std::sin(angle));
        const gp_Pnt p = origin.Translated(
            z_axis.Multiplied(z) + radial.Multiplied(radius - 0.35));
        CHECK(inside_any_solid(cylinder, p));
        CHECK_FALSE(inside_any_solid(result.shape, p));
    }
}

TEST_CASE("thread: partial run stops at the requested boundary") {
    constexpr double radius = 6.0, pitch = 1.75;
    const TopoDS_Shape cylinder = cylinder_z(gp_Pnt(0, 0, 0), radius, 10.0);
    const double original_volume = solid_volume(cylinder);
    const geom::ThreadResult result = geom::cut_thread(
        cylinder, gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1), radius, pitch, 12.0,
        4.0, 1, false, false, false, 0.0);
    REQUIRE_MESSAGE(result.ok, result.warning);
    REQUIRE_FALSE(result.shape.IsNull());
    CHECK(BRepCheck_Analyzer(result.shape).IsValid());
    CHECK(count_solids(result.shape) == 1);
    CHECK(solid_volume(result.shape) < original_volume - 1.0);
    CHECK(solid_volume(cylinder) == doctest::Approx(original_volume).epsilon(1e-10));
    CHECK(BRepCheck_Analyzer(cylinder).IsValid());
    const gp_Ax3 frame(gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1));
    const gp_Vec x(frame.XDirection()), y(frame.YDirection());
    auto at_groove = [&](double z) {
        const double angle = 2.0 * PI * z / pitch;
        const gp_Vec r = x.Multiplied(std::cos(angle)) + y.Multiplied(std::sin(angle));
        return gp_Pnt((radius - 0.35) * r.X(), (radius - 0.35) * r.Y(), z);
    };
    CHECK_FALSE(inside_any_solid(result.shape, at_groove(3.7)));
    CHECK(inside_any_solid(result.shape, at_groove(4.3)));
}

TEST_CASE("thread: left-handed two-start cut has both reversed helices") {
    constexpr double radius = 6.0, pitch = 1.75, lead = 2.0 * pitch;
    double height = 10.0;
    SUBCASE("one section") {}
    SUBCASE("crossing a section boundary") { height = 30.0; }
    const TopoDS_Shape cylinder = cylinder_z(gp_Pnt(0, 0, 0), radius, height);
    const geom::ThreadResult result = geom::cut_thread(
        cylinder, gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1), radius, pitch, 12.0,
        height, 2, true, false, false, 0.0);
    REQUIRE_MESSAGE(result.ok, result.warning);
    REQUIRE_FALSE(result.shape.IsNull());
    CHECK(BRepCheck_Analyzer(result.shape).IsValid());
    CHECK(count_solids(result.shape) == 1);
    CHECK(solid_volume(result.shape) < solid_volume(cylinder) - 1.0);
    const gp_Ax3 frame(gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1));
    const gp_Vec x(frame.XDirection()), y(frame.YDirection());
    // The eight-turn boundary is at z=28; test both sides as well as a
    // position that distinguishes a left-handed helix from a right-handed one.
    for (double z : {2.1875, 27.8, 28.2, 29.8}) {
        if (z >= height) continue;
        CAPTURE(height);
        CAPTURE(z);
        const double angle = -2.0 * PI * z / lead;
        auto point = [&](double a) {
            const gp_Vec r = x.Multiplied(std::cos(a)) + y.Multiplied(std::sin(a));
            return gp_Pnt((radius - 0.35) * r.X(), (radius - 0.35) * r.Y(), z);
        };
        CHECK_FALSE(inside_any_solid(result.shape, point(angle)));
        CHECK_FALSE(inside_any_solid(result.shape, point(angle + PI)));
        CHECK(inside_any_solid(result.shape, point(angle + 0.5 * PI)));
    }
}

TEST_CASE("thread: form, bore and raised geometry produce valid material changes") {
    geom::ThreadForm form = geom::ThreadForm::V60;
    bool internal = false, raised = false;
    double height = 10.0;
    SUBCASE("ACME") { form = geom::ThreadForm::ACME; }
    SUBCASE("trapezoidal") { form = geom::ThreadForm::TRAP; }
    SUBCASE("square") { form = geom::ThreadForm::SQUARE; }
    SUBCASE("internal") { internal = true; }
    SUBCASE("raised") { raised = true; }
    SUBCASE("ACME across sections") { form = geom::ThreadForm::ACME; height = 16.0; }

    const TopoDS_Shape shaft = cylinder_z(gp_Pnt(0, 0, 0), 6.0, height);
    const TopoDS_Shape body = internal
        ? geom::cut(cylinder_z(gp_Pnt(0, 0, 0), 9.0, height), shaft) : shaft;
    REQUIRE_FALSE(body.IsNull());
    REQUIRE(BRepCheck_Analyzer(body).IsValid());
    const double before = solid_volume(body);
    const geom::ThreadResult result = geom::cut_thread(
        body, gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1), 6.0, 1.75, 12.0,
        height, 1, false, internal, raised, 0.0, form);
    REQUIRE_MESSAGE(result.ok, result.warning);
    CHECK_FALSE(result.fell_back);
    REQUIRE_FALSE(result.shape.IsNull());
    CHECK(BRepCheck_Analyzer(result.shape).IsValid());
    CHECK(count_solids(result.shape) == 1);
    const double after = solid_volume(result.shape);
    if (raised) CHECK(after > before + 1.0);
    else CHECK(after < before - 1.0);
}

TEST_CASE("thread: segmented internal cut continues across the section boundary") {
    constexpr double radius = 6.0, height = 16.0, pitch = 1.75;
    const TopoDS_Shape inner = cylinder_z(gp_Pnt(0, 0, 0), radius, height);
    const TopoDS_Shape body = geom::cut(cylinder_z(gp_Pnt(0, 0, 0), 9.0, height), inner);
    REQUIRE_FALSE(body.IsNull());
    const geom::ThreadResult result = geom::cut_thread(
        body, gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1), radius, pitch, 12.0,
        height, 1, false, true, false, 0.0);
    REQUIRE_MESSAGE(result.ok, result.warning);
    REQUIRE_FALSE(result.shape.IsNull());
    CHECK(BRepCheck_Analyzer(result.shape).IsValid());
    CHECK(count_solids(result.shape) == 1);
    CHECK(solid_volume(result.shape) < solid_volume(body) - 1.0);
    const gp_Ax3 frame(gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1));
    const gp_Vec x(frame.XDirection()), y(frame.YDirection());
    for (double z : {0.2, 13.8, 14.2, 15.8}) {
        const double angle = 2.0 * PI * z / pitch;
        const gp_Vec radial = x.Multiplied(std::cos(angle)) + y.Multiplied(std::sin(angle));
        const gp_Pnt groove((radius + 0.35) * radial.X(), (radius + 0.35) * radial.Y(), z);
        const gp_Pnt crest(-(radius + 0.35) * radial.X(), -(radius + 0.35) * radial.Y(), z);
        CHECK(inside_any_solid(body, groove));
        CHECK_FALSE(inside_any_solid(result.shape, groove));
        CHECK(inside_any_solid(result.shape, crest));
    }
}

#include <BRepAlgoAPI_BuilderAlgo.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopoDS_Shell.hxx>

namespace {

// 40 x 30 x 10 block with a 2 x 2 mm relief slot open at its x = 0 end and at the bottom
// (x -1..25, y 12..14, z -1..2): the slot ceiling (z = 2) meets the end wall (x = 0) along a
// 2 mm edge, like the ear relief of servo_bracket_L. `imprinted` also carries an edge
// imprinted INTO its top face by a general fuse, which is what a boss tangent to that face
// leaves behind: an INTERNAL edge of the face with no skin use.
TopoDS_Shape relief_block(bool imprinted) {
    const TopoDS_Shape slotted = geom::cut(
        BRepPrimAPI_MakeBox(40.0, 30.0, 10.0).Shape(),
        BRepPrimAPI_MakeBox(gp_Pnt(-1, 12, -1), 26.0, 2.0, 3.0).Shape());
    REQUIRE_FALSE(slotted.IsNull());
    if (!imprinted) return slotted;
    TopTools_ListOfShape args;
    args.Append(slotted);
    args.Append(BRepBuilderAPI_MakeEdge(gp_Pnt(10, 10, 10), gp_Pnt(30, 20, 10)).Edge());
    BRepAlgoAPI_BuilderAlgo imprint;
    imprint.SetArguments(args);
    imprint.Build();
    REQUIRE(imprint.IsDone());
    TopExp_Explorer solids(imprint.Shape(), TopAbs_SOLID);
    REQUIRE(solids.More());
    return solids.Current();
}

int internal_edge_uses(const TopoDS_Shape& shape) {
    int uses = 0;
    for (TopExp_Explorer f(shape, TopAbs_FACE); f.More(); f.Next())
        for (TopExp_Explorer e(f.Current(), TopAbs_EDGE); e.More(); e.Next())
            if (e.Current().Orientation() == TopAbs_INTERNAL) ++uses;
    return uses;
}

}  // namespace

TEST_CASE("is_watertight: seams and boolean imprints keep a body closed, a missing face opens it") {
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(10.0, 10.0, 10.0).Shape();
    CHECK(geom::is_watertight(box));
    CHECK(geom::is_watertight(cylinder_z(gp_Pnt(0, 0, 0), 4.0, 10.0)));  // seam + apex-free skin
    CHECK(geom::is_watertight(relief_block(false)));

    const TopoDS_Shape imprinted = relief_block(true);
    REQUIRE(internal_edge_uses(imprinted) == 1);
    CHECK(geom::is_watertight(imprinted));
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(imprinted, TopAbs_EDGE, edges);
    int embedded_only = 0;
    const auto uses = geom::edge_boundary_uses(imprinted, edges);
    for (int i = 1; i <= edges.Extent(); ++i)
        if (uses[static_cast<std::size_t>(i)].boundary == 0 &&
            uses[static_cast<std::size_t>(i)].embedded)
            ++embedded_only;
    CHECK(embedded_only == 1);  // the imprint is embedded, never free

    // Negative control: five of the six faces is a genuinely open shell.
    BRep_Builder builder;
    TopoDS_Shell open_shell;
    builder.MakeShell(open_shell);
    int added = 0;
    for (TopExp_Explorer f(box, TopAbs_FACE); f.More() && added < 5; f.Next(), ++added)
        builder.Add(open_shell, f.Current());
    CHECK_FALSE(geom::is_watertight(open_shell));
    CHECK_FALSE(geom::is_watertight(TopoDS_Shape()));
}

// servo_bracket_L: an earlier boss left a 0.1 mm boolean imprint INTERNAL to an ear face. The
// closure check counted ancestor faces, so it read that imprint as a free edge in every
// chamfer result and rejected the chamfer of the ear relief's end edge at ANY distance (down
// to 0.1 mm) as "could not construct a valid closed blend ... size feasibility is
// undetermined". Symmetric, two-distance and distance-angle chamfers share the check.
TEST_CASE("chamfer: an internal imprint elsewhere on the body does not fail a shallow relief edge") {
    const TopoDS_Shape body = relief_block(true);
    REQUIRE(internal_edge_uses(body) == 1);
    REQUIRE(count_solids(body) == 1);

    TopoDS_Edge relief_edge;
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(body, TopAbs_EDGE, edges);
    for (int i = 1; i <= edges.Extent(); ++i) {
        const TopoDS_Edge edge = TopoDS::Edge(edges(i));
        BRepAdaptor_Curve curve(edge);
        if (curve.GetType() != GeomAbs_Line) continue;
        const gp_Pnt mid = curve.Value(0.5 * (curve.FirstParameter() + curve.LastParameter()));
        if (mid.Distance(gp_Pnt(0, 13, 2)) < 1e-6) relief_edge = edge;
    }
    REQUIRE_FALSE(relief_edge.IsNull());
    const std::vector<TopoDS_Edge> picked{relief_edge};
    const double before = solid_volume(body);

    // Each chamfer removes a right-triangle prism along the 2 mm edge.
    int dropped = -1;
    const auto check = [&](const TopoDS_Shape& out, double removed) {
        REQUIRE_FALSE(out.IsNull());
        CHECK(dropped == 0);
        CHECK(geom::is_watertight(out));
        CHECK(BRepCheck_Analyzer(out).IsValid());
        CHECK(count_solids(out) == 1);
        CHECK(internal_edge_uses(out) == 1);  // the unrelated imprint is carried through
        CHECK(before - solid_volume(out) == doctest::Approx(removed).epsilon(1e-6));
    };
    SUBCASE("symmetric 2 x 2 mm") {
        check(geom::chamfer_edges(body, 2.0, picked, &dropped), 4.0);
    }
    SUBCASE("two-distance 2 x 1 mm") {
        check(geom::chamfer_edges_two_distance(body, 2.0, 1.0, picked, &dropped), 2.0);
    }
    SUBCASE("distance-angle 2 mm at 45 degrees") {
        check(geom::chamfer_edges_distance_angle(body, 2.0, PI / 4.0, picked, std::nullopt, &dropped),
              4.0);
    }
}

// ---- inside-corner fillets wider than the faces they roll on ---------------------------
//
// Each body is a 60 x 40 x 5 plate with a feature standing on it. Expected volumes come from
// the rolling-ball profile, not from a kernel result: a radius-R blend between a wall and a
// floor leaves, at distance t from the wall, a gap g(t) = R - sqrt(R^2 - (R - t)^2) above
// the floor (and, by symmetry, a width g(y) at height y).
namespace {

double blend_gap(double radius, double t) {
    return radius - std::sqrt(std::max(0.0, radius * radius - (radius - t) * (radius - t)));
}

// Cross-section between wall, floor and blend, out to `reach` from the wall.
double blend_area(double radius, double reach) {
    constexpr int kSteps = 200000;
    double area = 0.0;
    for (int i = 0; i < kSteps; ++i) area += blend_gap(radius, (i + 0.5) * reach / kSteps);
    return area * reach / kSteps;
}

// Volume of the blend around a cylinder of radius `boss`, up to `height` above the floor.
double boss_blend_volume(double boss, double radius, double height) {
    constexpr int kSteps = 200000;
    double volume = 0.0;
    for (int i = 0; i < kSteps; ++i) {
        const double w = blend_gap(radius, (i + 0.5) * height / kSteps);
        volume += PI * (2.0 * boss * w + w * w);
    }
    return volume * height / kSteps;
}

TopoDS_Shape plate_with(const TopoDS_Shape& feature) {
    return geom::unify_same_domain(geom::fuse(geom::make_box(60, 40, 5), feature));
}

// The edges where a feature meets the plate's top face (z = 5), not the plate's own rim.
// `min_x` leaves out edges nearer the x = 0 side, such as the rim of an edge break.
std::vector<TopoDS_Edge> foot_edges(const TopoDS_Shape& body, double min_x = 1e-6) {
    std::vector<TopoDS_Edge> out;
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(body, TopAbs_EDGE, edges);
    for (int i = 1; i <= edges.Extent(); ++i) {
        const TopoDS_Edge edge = TopoDS::Edge(edges(i));
        const BRepAdaptor_Curve curve(edge);
        bool flat = true;
        for (const double f : {0.0, 0.5, 1.0}) {
            const gp_Pnt p = curve.Value(curve.FirstParameter() +
                                         f * (curve.LastParameter() - curve.FirstParameter()));
            flat = flat && std::abs(p.Z() - 5.0) < 1e-6;
        }
        const gp_Pnt mid = curve.Value(0.5 * (curve.FirstParameter() + curve.LastParameter()));
        if (flat && mid.X() > min_x && mid.X() < 60 - 1e-6 && mid.Y() > 1e-6 && mid.Y() < 40 - 1e-6)
            out.push_back(edge);
    }
    return out;
}

// The plain kernel fillet at the full radius must fail, or the test proves nothing.
bool plain_fillet_fails(const TopoDS_Shape& body, const std::vector<TopoDS_Edge>& edges,
                        double radius) {
    try {
        BRepFilletAPI_MakeFillet plain(body);
        for (const TopoDS_Edge& edge : edges) plain.Add(radius, edge);
        plain.Build();
        return !plain.IsDone() || plain.Shape().IsNull() ||
               !BRepCheck_Analyzer(plain.Shape()).IsValid();
    } catch (const Standard_Failure&) {
        return true;
    }
}

void check_runoff(const geom::FilletResult& result, const TopoDS_Shape& body, double radius,
                  double added_volume) {
    INFO("failure=" << static_cast<int>(result.failure) << ", reason=" << result.reason
         << ", probes=" << result.probes << ", effective=" << result.effective_radius);
    REQUIRE(result.failure == geom::FilletFailure::none);
    REQUIRE_FALSE(result.shape.IsNull());
    CHECK(result.effective_radius == radius);  // the request itself, not a corrected size
    CHECK(result.covered_edges == result.selected_edges);
    CHECK(count_solids(result.shape) == 1);
    CHECK(geom::is_watertight(result.shape));
    CHECK(BRepCheck_Analyzer(result.shape).IsValid());
    CHECK(solid_volume(result.shape) - solid_volume(body) ==
          doctest::Approx(added_volume).epsilon(2e-3));
}

}  // namespace

TEST_CASE("a fillet taller than its boss ends flush with the boss top at the requested radius") {
    constexpr double kBoss = 8.0, kHeight = 3.0, kRadius = 5.0;
    const TopoDS_Shape body = plate_with(cylinder_z(gp_Pnt(30, 20, 5), kBoss, kHeight));
    const auto edges = foot_edges(body);
    REQUIRE(edges.size() == 1);
    REQUIRE(plain_fillet_fails(body, edges, kRadius));
    check_runoff(geom::fillet_edges(body, kRadius, edges), body, kRadius,
                 boss_blend_volume(kBoss, kRadius, kHeight));
}

TEST_CASE("fillets taller than a low rib end flush with its top on both sides") {
    constexpr double kRadius = 5.0;
    const TopoDS_Shape body = plate_with(geom::make_box_at(28.5, 0, 5, 3, 40, 3));
    const auto edges = foot_edges(body);
    REQUIRE(edges.size() == 2);
    REQUIRE(plain_fillet_fails(body, edges, kRadius));
    check_runoff(geom::fillet_edges(body, kRadius, edges), body, kRadius,
                 2.0 * 40.0 * blend_area(kRadius, 3.0));
}

TEST_CASE("a fillet wider than the strip of plate beside a rib runs off the plate edge") {
    constexpr double kRadius = 4.0;
    // The rib's left foot is 2 mm from the plate edge: the blend reaches 4 mm, so only the
    // part inside the plate stays. Its right foot has room for the whole blend.
    const TopoDS_Shape body = plate_with(geom::make_box_at(2, 0, 5, 3, 40, 15));
    const auto edges = foot_edges(body);
    REQUIRE(edges.size() == 2);
    REQUIRE(plain_fillet_fails(body, edges, kRadius));
    check_runoff(geom::fillet_edges(body, kRadius, edges), body, kRadius,
                 40.0 * (blend_area(kRadius, kRadius) + blend_area(kRadius, 2.0)));
}

TEST_CASE("an inside-corner fillet taller than its wall runs off the wall top") {
    constexpr double kRadius = 30.0;
    // L bracket: a 35 mm base beside a wall that rises only 25 mm above it.
    const TopoDS_Shape body = geom::unify_same_domain(geom::fuse(
        geom::make_box_at(0, 0, 0, 40, 20, 5), geom::make_box_at(0, 0, 0, 5, 20, 30)));
    const TopoDS_Edge corner = edge_between(body, gp_Pnt(5, 0, 5), gp_Pnt(5, 20, 5));
    REQUIRE_FALSE(corner.IsNull());
    const std::vector<TopoDS_Edge> edges{corner};
    REQUIRE(plain_fillet_fails(body, edges, kRadius));
    check_runoff(geom::fillet_edges(body, kRadius, edges), body, kRadius,
                 20.0 * blend_area(kRadius, 25.0));
}

TEST_CASE("blends that collide when built together merge where they meet") {
    constexpr double kBoss = 8.0, kHeight = 15.0, kRadius = 5.0;
    // Two bosses 4 mm apart: each blend alone fits, but the two overlap.
    const TopoDS_Shape first = cylinder_z(gp_Pnt(15, 20, 5), kBoss, kHeight);
    const TopoDS_Shape second = cylinder_z(gp_Pnt(35, 20, 5), kBoss, kHeight);
    const TopoDS_Shape body = plate_with(geom::fuse(first, second));
    const auto edges = foot_edges(body);
    REQUIRE(edges.size() == 2);
    REQUIRE(plain_fillet_fails(body, edges, kRadius));

    // The merged blend is the union of the two blends built one at a time.
    const auto alone = [&](const TopoDS_Edge& edge) {
        const auto one = geom::fillet_edges(body, kRadius, std::vector<TopoDS_Edge>{edge});
        REQUIRE(one.failure == geom::FilletFailure::none);
        return one.shape;
    };
    const double united = solid_volume(geom::fuse(alone(edges[0]), alone(edges[1])));
    const double single = boss_blend_volume(kBoss, kRadius, kRadius);
    REQUIRE(united - solid_volume(body) < 2.0 * single - 1.0);  // the blends really overlap
    geom::OpHistoryScope history(true);
    const auto result = geom::fillet_edges(body, kRadius, edges);
    check_runoff(result, body, kRadius, united - solid_volume(body));

    // Every original face survives the two blends, including the shortened
    // cylinders and the trimmed top of the plate. They must remain selectable.
    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(result.shape, TopAbs_FACE, faces);
    for (TopExp_Explorer it(body, TopAbs_FACE); it.More(); it.Next()) {
        TopTools_ListOfShape images;
        geom::op_history_images(it.Current(), history.histories(), images);
        bool found = false;
        for (TopTools_ListIteratorOfListOfShape image(images); image.More(); image.Next())
            if (faces.Contains(image.Value())) found = true;
        CHECK(found);
    }
}

// A rebuild must give the same shape however busy the machine is. The fillet search is
// bounded by its probes; its wall-clock limit is only a safety stop, and a search that stop
// interrupts must fail rather than return another radius. Each case runs once at the default
// limit, then under limits that cut the same search short at different points.
namespace {

class ScopedFilletSafetyLimit {
public:
    explicit ScopedFilletSafetyLimit(std::chrono::milliseconds limit) {
        geom::set_fillet_safety_limit(limit);
    }
    ~ScopedFilletSafetyLimit() { geom::set_fillet_safety_limit(std::chrono::milliseconds(0)); }
};

void check_same_result_or_timed_out(const std::function<geom::FilletResult()>& build) {
    using Clock = std::chrono::steady_clock;
    const auto started = Clock::now();
    const geom::FilletResult reference = build();
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
    INFO("reference: failure=" << static_cast<int>(reference.failure) << ", reason="
         << reference.reason << ", probes=" << reference.probes << ", effective="
         << reference.effective_radius << ", took=" << took.count() << " ms");
    REQUIRE(reference.failure == geom::FilletFailure::none);
    const double volume = solid_volume(reference.shape);
    for (const double fraction : {0.0, 0.3, 0.7}) {
        const auto limit = std::max(std::chrono::milliseconds(1), std::chrono::milliseconds(
            static_cast<long long>(static_cast<double>(took.count()) * fraction)));
        const ScopedFilletSafetyLimit scoped(limit);
        const geom::FilletResult stopped = build();
        INFO("limit=" << limit.count() << " ms: failure=" << static_cast<int>(stopped.failure)
             << ", reason=" << stopped.reason << ", probes=" << stopped.probes
             << ", effective=" << stopped.effective_radius);
        if (stopped.failure == geom::FilletFailure::none) {
            CHECK(stopped.effective_radius == reference.effective_radius);
            CHECK(stopped.probes == reference.probes);
            CHECK(stopped.tolerance_mm == reference.tolerance_mm);
            REQUIRE_FALSE(stopped.shape.IsNull());
            CHECK(solid_volume(stopped.shape) == doctest::Approx(volume).epsilon(1e-9));
        } else {
            CHECK(stopped.failure == geom::FilletFailure::timed_out);
            CHECK(stopped.shape.IsNull());
            CHECK(stopped.reason.find("fillet search stopped") != std::string::npos);
        }
    }
}

}  // namespace

TEST_CASE("a fillet search cut short by its safety limit fails instead of changing the radius") {
    SUBCASE("run-off of blends that collide") {
        const TopoDS_Shape body = plate_with(geom::fuse(cylinder_z(gp_Pnt(15, 20, 5), 8.0, 15.0),
                                                        cylinder_z(gp_Pnt(35, 20, 5), 8.0, 15.0)));
        const auto edges = foot_edges(body);
        REQUIRE(edges.size() == 2);
        check_same_result_or_timed_out([&] { return geom::fillet_edges(body, 5.0, edges); });
    }
    SUBCASE("radius correction of an oversize contact join") {
        const TopoDS_Shape body = geom::fuse(
            geom::make_box(0.1, 1000, 0.1), translated(geom::make_box(0.1, 1000, 0.1), 0.1, 0, 0.1));
        const TopoDS_Edge contact = edge_between(body, gp_Pnt(0.1, 0, 0.1), gp_Pnt(0.1, 1000, 0.1));
        REQUIRE_FALSE(contact.IsNull());
        check_same_result_or_timed_out([&] {
            return geom::fillet_edges(body, 31.25, std::vector<TopoDS_Edge>{contact});
        });
    }
    SUBCASE("radius correction of outside edges") {
        const TopoDS_Shape box = geom::make_box(40, 30, 20);
        check_same_result_or_timed_out([&] {
            return geom::fillet_edges(box, 20.0, Eigen::Vector3d(0, 0, 1));
        });
    }
}

TEST_CASE("run-off continues over a chamfered plate edge") {
    constexpr double kRadius = 4.0;
    // The plate's x = 0 top edge is chamfered 1 mm, so its top face ends at x = 1. The rib's
    // left foot is 2 mm beyond that: the blend runs off over the chamfer and is cut back
    // flush with the plane through the rim.
    TopoDS_Shape plate = geom::make_box(60, 40, 5);
    const TopoDS_Edge lip = edge_between(plate, gp_Pnt(0, 0, 5), gp_Pnt(0, 40, 5));
    REQUIRE_FALSE(lip.IsNull());
    BRepFilletAPI_MakeChamfer chamfer(plate);
    chamfer.Add(1.0, lip);
    chamfer.Build();
    REQUIRE(chamfer.IsDone());
    const TopoDS_Shape body = geom::unify_same_domain(
        geom::fuse(chamfer.Shape(), geom::make_box_at(3, 0, 5, 3, 40, 15)));
    const auto edges = foot_edges(body, 2.5);
    REQUIRE(edges.size() == 2);
    REQUIRE(plain_fillet_fails(body, edges, kRadius));
    check_runoff(geom::fillet_edges(body, kRadius, edges), body, kRadius,
                 40.0 * (blend_area(kRadius, kRadius) + blend_area(kRadius, 2.0)));
}

// ---- blends whose end vertex joins more than one other face -----------------------------
//
// A hook finger stands against a wall's end face (y = 0, material at y < 0). Its tip is the
// intersection of two radius-2.2 cylinders, one along z (the hook's outer curve, tangent to
// the wall's front face x = 1.6) and one along x (the rounded tip, whose top line meets the
// wall at z = kTop). The inside corner along that top line, from x = 0 to x = 1.6, ends at
// (1.6, 0, kTop) where the wall's front face, the hook's curve and the tip all meet: the
// kernel builder cannot close the blend there (it "succeeds" with a tolerance tens of
// millimetres wide). The blend's cross-section is constant along the edge, so it is swept.
namespace {

constexpr double kHookTop = 10.0, kHookRadius = 2.2;

TopoDS_Shape hook_against_wall() {
    const TopoDS_Shape wall = geom::make_box_at(0, -10, 0, 1.6, 10, kHookTop + 5);
    // The flat part of the finger (y < 0) ends level with the tip's top line, tangent to it.
    const TopoDS_Shape flat = geom::make_box_at(-2.8, -1, -5, 4.4, 1, kHookTop + 5);
    const TopoDS_Shape curve = BRepPrimAPI_MakeCylinder(
        gp_Ax2(gp_Pnt(-0.6, 0, -5), gp_Dir(0, 0, 1)), kHookRadius, kHookTop + 5).Shape();
    const TopoDS_Shape tip = BRepPrimAPI_MakeCylinder(
        gp_Ax2(gp_Pnt(-3, 0, kHookTop - kHookRadius), gp_Dir(1, 0, 0)), kHookRadius, 4.6).Shape();
    const TopoDS_Shape round = geom::common(geom::common(curve, tip),
                                            geom::make_box_at(-3, 0, -5, 5, 3, kHookTop + 5));
    return geom::unify_same_domain(geom::fuse(geom::fuse(wall, flat), round));
}

// The inside corner along the tip's top line, where it meets the wall.
TopoDS_Edge hook_root_edge(const TopoDS_Shape& body) {
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(body, TopAbs_EDGE, edges);
    for (int i = 1; i <= edges.Extent(); ++i) {
        const BRepAdaptor_Curve curve(TopoDS::Edge(edges(i)));
        if (curve.GetType() != GeomAbs_Line) continue;
        const gp_Pnt a = curve.Value(curve.FirstParameter()), b = curve.Value(curve.LastParameter());
        if (a.Distance(gp_Pnt(0, 0, kHookTop)) + b.Distance(gp_Pnt(1.6, 0, kHookTop)) < 1e-6 ||
            b.Distance(gp_Pnt(0, 0, kHookTop)) + a.Distance(gp_Pnt(1.6, 0, kHookTop)) < 1e-6)
            return TopoDS::Edge(edges(i));
    }
    return {};
}

// The kernel builder alone either fails or bridges the corner with a tolerance no blend of
// this size needs; otherwise the test proves nothing.
bool plain_blend_unusable(const TopoDS_Shape& body, const TopoDS_Edge& edge, double radius) {
    try {
        BRepFilletAPI_MakeFillet plain(body);
        plain.Add(radius, edge);
        plain.Build();
        if (!plain.IsDone() || plain.Shape().IsNull()) return true;
        double worst = 0.0;
        for (TopExp_Explorer it(plain.Shape(), TopAbs_VERTEX); it.More(); it.Next())
            worst = std::max(worst, BRep_Tool::Tolerance(TopoDS::Vertex(it.Current())));
        return worst > 0.05 * radius || !BRepCheck_Analyzer(plain.Shape()).IsValid();
    } catch (const Standard_Failure&) {
        return true;
    }
}

}  // namespace

TEST_CASE("an inside-corner fillet ending where three faces meet the tip of a hook is built at its radius") {
    constexpr double kRadius = 1.0;
    const TopoDS_Shape body = hook_against_wall();
    REQUIRE(count_solids(body) == 1);
    const TopoDS_Edge edge = hook_root_edge(body);
    REQUIRE_FALSE(edge.IsNull());
    REQUIRE(plain_blend_unusable(body, edge, kRadius));

    const geom::FilletResult result = geom::fillet_edges(body, kRadius, std::vector<TopoDS_Edge>{edge});
    INFO("failure=" << static_cast<int>(result.failure) << ", reason=" << result.reason);
    REQUIRE(result.failure == geom::FilletFailure::none);
    CHECK(result.effective_radius == kRadius);
    CHECK(count_solids(result.shape) == 1);
    CHECK(BRepCheck_Analyzer(result.shape).IsValid());

    // The rolling-ball centre stays kRadius from the wall and kHookRadius + kRadius from the
    // tip's axis; the blend face is that cylinder.
    const double centre_z = kHookTop - kHookRadius +
        std::sqrt((kHookRadius + kRadius) * (kHookRadius + kRadius) - kRadius * kRadius);
    bool blend_face = false;
    for (TopExp_Explorer it(result.shape, TopAbs_FACE); it.More(); it.Next()) {
        BRepAdaptor_Surface surface(TopoDS::Face(it.Current()));
        if (surface.GetType() != GeomAbs_Cylinder) continue;
        const gp_Cylinder cylinder = surface.Cylinder();
        if (std::abs(cylinder.Radius() - kRadius) < 1e-6 &&
            cylinder.Axis().Direction().IsParallel(gp_Dir(1, 0, 0), 1e-9) &&
            gp_Lin(cylinder.Axis()).Distance(gp_Pnt(0, kRadius, centre_z)) < 1e-6)
            blend_face = true;
    }
    CHECK(blend_face);

    // The blend adds its cross-section along the 1.6 mm edge, less the sliver beyond the
    // hook's curve at the far end.
    const double contact = kRadius * kHookRadius / (kHookRadius + kRadius);
    constexpr int kSteps = 20000;
    double area = 0.0;
    for (int i = 0; i < kSteps; ++i) {
        const double y = (i + 0.5) * contact / kSteps;
        const double arc = centre_z - std::sqrt(kRadius * kRadius - (y - kRadius) * (y - kRadius));
        const double tip = kHookTop - kHookRadius + std::sqrt(kHookRadius * kHookRadius - y * y);
        area += arc - tip;
    }
    area *= contact / kSteps;
    const double added = solid_volume(result.shape) - solid_volume(body);
    CHECK(added < area * 1.6);
    CHECK(added > area * 1.6 * 0.95);
}

TEST_CASE("a chamfer on the hook's inside corner keeps its edge") {
    const TopoDS_Shape body = hook_against_wall();
    const TopoDS_Edge edge = hook_root_edge(body);
    REQUIRE_FALSE(edge.IsNull());
    int dropped = -1;
    const TopoDS_Shape out = geom::chamfer_edges(body, 1.0, std::vector<TopoDS_Edge>{edge}, &dropped);
    REQUIRE_FALSE(out.IsNull());
    CHECK(dropped == 0);
    CHECK(count_solids(out) == 1);
    CHECK(BRepCheck_Analyzer(out).IsValid());
    // Setbacks of 1 mm along the wall and along the tip's arc: the triangle they span with
    // the corner, less the arc's bulge into it, along the 1.6 mm edge (less the end sliver).
    const double theta = 1.0 / kHookRadius;
    const double triangle = 0.5 * kHookRadius * std::sin(theta);
    const double bulge = 0.5 * kHookRadius * kHookRadius * (theta - std::sin(theta));
    const double added = solid_volume(out) - solid_volume(body);
    CHECK(added < (triangle - bulge) * 1.6 * 1.001);
    CHECK(added > (triangle - bulge) * 1.6 * 0.95);
}

TEST_CASE("both top edges of a wall rounded at half its thickness make a full round") {
    // A 1.6 mm wall, 20 mm long, standing on a plate: rounding both top edges at 0.8 mm
    // consumes the whole top face.
    constexpr double kRadius = 0.8, kLength = 20.0;
    const TopoDS_Shape body = geom::unify_same_domain(
        geom::fuse(geom::make_box(30, 20, 3), geom::make_box_at(5, 9.2, 3, kLength, 1.6, 8)));
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(body, TopAbs_EDGE, edges);
    std::vector<TopoDS_Edge> top;
    for (int i = 1; i <= edges.Extent(); ++i) {
        const BRepAdaptor_Curve curve(TopoDS::Edge(edges(i)));
        const gp_Pnt m = curve.Value(0.5 * (curve.FirstParameter() + curve.LastParameter()));
        if (std::abs(m.Z() - 11) < 1e-6 && std::abs(m.X() - 15) < 1e-6) top.push_back(TopoDS::Edge(edges(i)));
    }
    REQUIRE(top.size() == 2);
    const geom::FilletResult result = geom::fillet_edges(body, kRadius, top);
    INFO("failure=" << static_cast<int>(result.failure) << ", reason=" << result.reason);
    REQUIRE(result.failure == geom::FilletFailure::none);
    CHECK(result.effective_radius == kRadius);
    CHECK(count_solids(result.shape) == 1);
    CHECK(BRepCheck_Analyzer(result.shape).IsValid());
    // Each round removes the square corner less its quarter disc.
    CHECK(solid_volume(body) - solid_volume(result.shape) ==
          doctest::Approx(2.0 * kLength * kRadius * kRadius * (1.0 - PI / 4.0)).epsilon(1e-3));
    // The wall's top is one half cylinder about the wall's mid-plane: the rounds share their
    // axis and together cover half a turn, with no strip of the old top face left between.
    double round_area = 0.0;
    for (TopExp_Explorer it(result.shape, TopAbs_FACE); it.More(); it.Next()) {
        BRepAdaptor_Surface surface(TopoDS::Face(it.Current()));
        if (surface.GetType() == GeomAbs_Plane) {
            const bool old_top = surface.Plane().Axis().Direction().IsParallel(gp_Dir(0, 0, 1), 1e-9) &&
                                 std::abs(surface.Plane().Location().Z() - 11.0) < 1e-6;
            CHECK_FALSE(old_top);
            continue;
        }
        if (surface.GetType() != GeomAbs_Cylinder) continue;
        const gp_Cylinder cylinder = surface.Cylinder();
        CHECK(cylinder.Radius() == doctest::Approx(kRadius));
        CHECK(gp_Lin(cylinder.Axis()).Distance(gp_Pnt(15, 10.0, 11.0 - kRadius)) < 1e-6);
        GProp_GProps props;
        BRepGProp::SurfaceProperties(it.Current(), props);
        round_area += props.Mass();
    }
    CHECK(round_area == doctest::Approx(PI * kRadius * kLength).epsilon(1e-4));
}

namespace {

// The corner patch MSVC's OCCT 7.9.3 builds where fillet f106 of the TBOT carrier_R part
// meets two earlier rounds: a rational B-spline whose last V row of poles is one point.
// OCCT's own face self-intersection pass spends 40-180 s on it (the GCC build of the same
// fillet yields a patch it clears in 0.02 s), which ran out the fillet's validation budget.
TopoDS_Face collapsed_row_corner_patch() {
    constexpr double kTolerance = 2.5413692496934157e-05;
    constexpr double kPoles[3][16][4] = {
        {{430.40000000000003, -37.800000000000097, 41.199999999999996, 1},
         {430.39999999999992, -37.819634864198704, 41.199999999999996, 0.99999999999999367},
         {430.40567777127262, -37.839404060171994, 41.199554794035777, 1.0000000000000222},
         {430.41744212491602, -37.860759440298153, 41.198669486298257, 0.99999999999996725},
         {430.43168168950677, -37.88991841985996, 41.197179331749403, 1.0000000000000291},
         {430.4486367257428, -37.922772749956124, 41.193503504819937, 0.99999999999998335},
         {430.45482225334649, -37.981069736288823, 41.189072162223596, 1.0000000000000062},
         {430.45593370732831, -38.065700905302663, 41.170124016815855, 0.99999999999999878},
         {430.45768215429291, -38.26730388582763, 41.090710198309175, 1.0000000000000018},
         {430.45822810578585, -38.384405934458705, 41.030304636726385, 0.99999999999999367},
         {430.46412995150723, -38.508319709554428, 40.941509617986647, 1.0000000000000087},
         {430.48018914989598, -38.619615184235357, 40.823692974863228, 0.99999999999998745},
         {430.50490128035358, -38.707933945417686, 40.682918341388039, 1.0000000000000129},
         {430.53446330870349, -38.769489439577733, 40.527327967204037, 0.99999999999999156},
         {430.56727522633543, -38.799999999999997, 40.363623868322925, 1.0000000000000027},
         {430.60000000000002, -38.799999999999997, 40.199999999999996, 1}},
        {{429.60000000000002, -37.79999999999945, 41.199999999999996, 0.70710678118654757},
         {429.60000000000002, -37.898174320993213, 41.200000000000003, 0.70710678118657699},
         {429.60409515298574, -37.997562525986851, 41.195904847014504, 0.70257022387720103},
         {429.61165658433606, -38.102572078289214, 41.188343415662573, 0.69245644675702156},
         {429.62736015642173, -38.212479368505683, 41.172639843580832, 0.68219523928991899},
         {429.64820401767912, -38.33668937274993, 41.151795982318731, 0.66676542884026568},
         {429.69078736156877, -38.447851391802082, 41.109212638432048, 0.66598861376932872},
         {429.75807530883236, -38.537841345216684, 41.041924691167644, 0.68496804956062629},
         {429.92047094214087, -38.669709765974588, 40.879529057859123, 0.75147366845140584},
         {430.00750757313585, -38.710610927141801, 40.792492426864442, 0.79914410903211586},
         {430.09991313012159, -38.736919575254539, 40.700086869878149, 0.85652869269493193},
         {430.19699552022405, -38.760780715134587, 40.603004479775841, 0.91038047909706532},
         {430.29814077249688, -38.781193362883904, 40.501859227503296, 0.95387794142904092},
         {430.40058533681957, -38.793641053180345, 40.399414663180423, 0.98477397892339524},
         {430.50182567900623, -38.799999999999997, 40.298174320993745, 0.99999999999999956},
         {430.60000000000002, -38.799999999999997, 40.199999999999996, 1}},
        {{429.60000000000002, -37.799999999999898, 40.399999999999991, 1},
         {429.60000000000002, -37.819634864198683, 40.400000000000041, 0.99999999999999367},
         {429.60044520596398, -37.839404060171915, 40.394322228727468, 1.0000000000000222},
         {429.60133051370241, -37.860759440298331, 40.382557875084011, 0.99999999999996725},
         {429.60282066824982, -37.889918419859775, 40.368318310492981, 1.0000000000000291},
         {429.60649649518058, -37.922772749956287, 40.351363274257558, 0.99999999999998335},
         {429.61092783777627, -37.981069736288767, 40.34517774665332, 1.0000000000000062},
         {429.62987598318421, -38.065700905302656, 40.344066292671769, 0.99999999999999878},
         {429.70928980169083, -38.267303885827623, 40.342317845707129, 1.0000000000000018},
         {429.76969536327351, -38.384405934458655, 40.341771894213856, 0.99999999999999367},
         {429.85849038201349, -38.508319709554442, 40.335870048493099, 1.0000000000000087},
         {429.97630702513675, -38.619615184235357, 40.319810850104126, 0.99999999999998745},
         {430.11708165861182, -38.707933945417679, 40.295098719646148, 1.0000000000000129},
         {430.27267203279615, -38.769489439577747, 40.265536691296688, 0.99999999999999156},
         {430.43637613167709, -38.799999999999997, 40.232724773664565, 1.0000000000000027},
         {430.60000000000002, -38.799999999999997, 40.199999999999996, 1}},
    };
    constexpr double kUKnots[] = {0, 1.9100988945193293};
    constexpr int kUMults[] = {3, 3};
    constexpr double kVKnots[] = {55.04136849859853, 55.996417945858198, 56.951467393117859};
    constexpr int kVMults[] = {9, 7, 9};
    TColgp_Array2OfPnt poles(1, 3, 1, 16);
    TColStd_Array2OfReal weights(1, 3, 1, 16);
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 16; ++j) {
            poles(i + 1, j + 1) = gp_Pnt(kPoles[i][j][0], kPoles[i][j][1], kPoles[i][j][2]);
            weights(i + 1, j + 1) = kPoles[i][j][3];
        }
    TColStd_Array1OfReal u_knots(1, 2), v_knots(1, 3);
    TColStd_Array1OfInteger u_mults(1, 2), v_mults(1, 3);
    for (int i = 0; i < 2; ++i) { u_knots(i + 1) = kUKnots[i]; u_mults(i + 1) = kUMults[i]; }
    for (int i = 0; i < 3; ++i) { v_knots(i + 1) = kVKnots[i]; v_mults(i + 1) = kVMults[i]; }
    Handle(Geom_BSplineSurface) surface =
        new Geom_BSplineSurface(poles, weights, u_knots, v_knots, u_mults, v_mults, 2, 8);
    TopoDS_Face face = BRepBuilderAPI_MakeFace(surface, Precision::Confusion()).Face();
    BRep_Builder().UpdateFace(face, kTolerance);
    return face;
}

// A cone from a looped planar cubic to an apex: the sheet crosses itself along the
// segment from the loop's crossing to the apex, and its apex row of poles is collapsed.
TopoDS_Face looped_cone(bool apex_first) {
    const double x[] = {-6, 6, 6, -6, -6, 6};
    const double y[] = {-3, 3, -3, 3, -3, 3};
    TColgp_Array2OfPnt poles(1, 6, 1, 2);
    for (int i = 1; i <= 6; ++i) {
        poles(i, apex_first ? 2 : 1) = gp_Pnt(x[i - 1], y[i - 1] + (i - 1) * 0.4, 0);
        poles(i, apex_first ? 1 : 2) = gp_Pnt(0, 1, 8);
    }
    TColStd_Array1OfReal u_knots(1, 4), v_knots(1, 2);
    TColStd_Array1OfInteger u_mults(1, 4), v_mults(1, 2);
    for (int i = 1; i <= 4; ++i) u_knots(i) = i - 1;
    u_mults(1) = u_mults(4) = 4;
    u_mults(2) = u_mults(3) = 1;
    v_knots(1) = 0; v_knots(2) = 1;
    v_mults(1) = v_mults(2) = 2;
    Handle(Geom_BSplineSurface) surface =
        new Geom_BSplineSurface(poles, u_knots, v_knots, u_mults, v_mults, 3, 1);
    return BRepBuilderAPI_MakeFace(surface, Precision::Confusion()).Face();
}

class SelfCheckDeadline : public Message_ProgressIndicator {
public:
    explicit SelfCheckDeadline(std::chrono::seconds budget)
        : deadline_(std::chrono::steady_clock::now() + budget) {}
    bool broke() const { return broke_.load(); }
protected:
    Standard_Boolean UserBreak() override {
        if (std::chrono::steady_clock::now() < deadline_) return Standard_False;
        broke_.store(true);
        return Standard_True;
    }
    void Show(const Message_ProgressScope&, const Standard_Boolean) override {}
private:
    std::chrono::steady_clock::time_point deadline_;
    std::atomic<bool> broke_{false};
};

struct SelfCheckOutcome { bool errors = false, broke = false; int face_self = 0, other = 0; };

template <class Checker>
SelfCheckOutcome self_check(const TopoDS_Shape& shape, std::chrono::seconds budget) {
    Checker checker;
    TopTools_ListOfShape args;
    args.Append(shape);
    checker.SetArguments(args);
    checker.SetLevelOfCheck(9);
    checker.SetNonDestructive(Standard_True);
    Handle(SelfCheckDeadline) deadline = new SelfCheckDeadline(budget);
    checker.Perform(deadline->Start());
    SelfCheckOutcome out;
    out.broke = deadline->broke();
    out.errors = checker.HasErrors();
    if (checker.PDS() == nullptr) return out;
    for (BOPDS_MapOfPair::Iterator it(checker.PDS()->Interferences()); it.More(); it.Next()) {
        Standard_Integer a = 0, b = 0;
        it.Value().Indices(a, b);
        if (checker.PDS()->IsNewShape(a) || checker.PDS()->IsNewShape(b)) continue;
        ++(a == b ? out.face_self : out.other);
    }
    return out;
}

TopoDS_Shape read_fixture(const char* name) {
    TopoDS_Shape shape;
    BRep_Builder builder;
    const auto path = chudware::source::path(std::string("core/tests/fixtures/") + name);
    REQUIRE(BRepTools::Read(shape, path.c_str(), builder));
    return shape;
}

}  // namespace

TEST_CASE("leaving out bodies that are apart does not change the self-intersection check") {
    std::mt19937 random(20261224);
    const auto between = [&](double low, double high) {
        return std::uniform_real_distribution<double>(low, high)(random);
    };
    int interfering = 0, clear = 0;
    for (int round = 0; round < 60; ++round) {
        TopoDS_Compound group;
        BRep_Builder builder;
        builder.MakeCompound(group);
        for (int i = 0; i < 4; ++i) {
            const double r = between(2, 5);
            TopoDS_Shape body;
            switch (random() % 5) {
                case 0: body = BRepPrimAPI_MakeBox(r, between(2, 8), between(2, 8)).Shape(); break;
                case 1: body = BRepPrimAPI_MakeCylinder(r, between(2, 8)).Shape(); break;
                case 2: body = BRepPrimAPI_MakeCone(r, 0.5 * r, between(2, 8)).Shape(); break;
                case 3: body = BRepPrimAPI_MakeSphere(r).Shape(); break;
                default: body = BRepPrimAPI_MakeTorus(r, 0.3 * r).Shape();
            }
            if (round % 3 == 0) {  // a loose corner reaches as far as its tolerance says
                TopExp_Explorer corner(body, TopAbs_VERTEX);
                if (corner.More()) builder.UpdateVertex(TopoDS::Vertex(corner.Current()), 1.0);
            }
            gp_Trsf turn, move;
            turn.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0),
                                    gp_Dir(between(-1, 1), between(-1, 1), between(0.1, 1))),
                             round % 2 ? between(0, 6) : 0.0);
            move.SetTranslation(gp_Vec(between(0, 14), between(0, 14), between(0, 14)));
            builder.Add(group, BRepBuilderAPI_Transform(body, move * turn, Standard_True).Shape());
        }
        CAPTURE(round);
        const auto stock = self_check<BOPAlgo_CheckerSI>(group, std::chrono::seconds(60));
        const auto own = self_check<geom::SelfIntersectionChecker>(group, std::chrono::seconds(60));
        REQUIRE_FALSE(stock.broke);
        CHECK(own.errors == stock.errors);
        CHECK(own.face_self == stock.face_self);
        CHECK(own.other == stock.other);
        ++(stock.other ? interfering : clear);
    }
    CHECK(interfering > 10);
    CHECK(clear > 5);
}

TEST_CASE("self-intersection check clears a fillet corner patch with a collapsed pole row") {
    const TopoDS_Face patch = collapsed_row_corner_patch();
    REQUIRE(BRepCheck_Analyzer(patch).IsValid());
    // OCCT's own pass needs over 40 s here; the whole check must fit well inside the
    // 20 s dress validation budget.
    const SelfCheckOutcome out =
        self_check<geom::SelfIntersectionChecker>(patch, std::chrono::seconds(10));
    CHECK_FALSE(out.broke);
    CHECK_FALSE(out.errors);
    CHECK(out.face_self == 0);
    CHECK(out.other == 0);
}

TEST_CASE("self-intersection check still rejects a self-crossing face with a collapsed pole row") {
    for (const bool apex_first : {false, true}) {
        CAPTURE(apex_first);
        const TopoDS_Face cone = looped_cone(apex_first);
        const SelfCheckOutcome stock =
            self_check<BOPAlgo_CheckerSI>(cone, std::chrono::seconds(30));
        const SelfCheckOutcome ours =
            self_check<geom::SelfIntersectionChecker>(cone, std::chrono::seconds(30));
        REQUIRE_FALSE(stock.broke);
        REQUIRE(stock.face_self == 1);
        CHECK_FALSE(ours.broke);
        CHECK_FALSE(ours.errors);
        CHECK(ours.face_self == 1);
    }
}

// RoboArm6 forearm_upper f109 (R1.5): the corner patch the round ends in (a degree-8
// B-spline with a collapsed pole row) and the earlier R1.5 round it runs into, sharing
// one edge. OCCT 7.9.3's face-against-face pass walks the patch's singular row for 62-75 s
// on this pair, so the fillet ran out its validation budget and the part lost the feature.
TEST_CASE("self-intersection check clears a corner patch against the round it runs into") {
    const TopoDS_Shape pair = read_fixture("fillet_corner_patch_pair.brep");
    const auto start = std::chrono::steady_clock::now();
    const SelfCheckOutcome out =
        self_check<geom::SelfIntersectionChecker>(pair, std::chrono::seconds(10));
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
    CHECK_FALSE(out.broke);
    CHECK_FALSE(out.errors);
    CHECK(out.face_self == 0);
    CHECK(out.other == 0);
}

// A wire of radius 1 wound two turns: at pitch 6 the turns stand apart, at pitch 1.5 each runs
// through the next. The tube is one face of many spans, walked against itself.
TEST_CASE("self-intersection check tells a coil whose turns overlap from one whose turns do not") {
    for (const double pitch : {6.0, 1.5}) {
        CAPTURE(pitch);
        const TopoDS_Wire spine = geom::make_helix(pitch, 2 * pitch, 10.0, 0.0, 0.0, false);
        const gp_Circ section(gp_Ax2(gp_Pnt(10, 0, 0), gp_Dir(0, 1, 0)), 1.0);
        const TopoDS_Face profile = BRepBuilderAPI_MakeFace(
            BRepBuilderAPI_MakeWire(BRepBuilderAPI_MakeEdge(section).Edge()).Wire(), Standard_True);
        const TopoDS_Shape coil = geom::sweep_profile(profile, spine);
        REQUIRE_FALSE(coil.IsNull());
        const auto start = std::chrono::steady_clock::now();
        const SelfCheckOutcome ours =
            self_check<geom::SelfIntersectionChecker>(coil, std::chrono::seconds(120));
        const double ours_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        const SelfCheckOutcome stock = self_check<BOPAlgo_CheckerSI>(coil, std::chrono::seconds(120));
        MESSAGE("pitch " << pitch << ": " << ours_s << " s");
        CHECK_FALSE(ours.broke);
        CHECK_FALSE(ours.errors);
        CHECK(ours.face_self == (pitch < 2.0 ? 1 : 0));
        CHECK(ours.face_self == stock.face_self);
        CHECK(ours.other == stock.other);
    }
}

TEST_CASE("self-intersection check still reports a face crossing a collapsed-row patch") {
    BRepBuilderAPI_MakePolygon square(gp_Pnt(-10, -10, 4), gp_Pnt(10, -10, 4),
                                      gp_Pnt(10, 10, 4), gp_Pnt(-10, 10, 4), Standard_True);
    const TopoDS_Face plane = BRepBuilderAPI_MakeFace(square.Wire(), Standard_True).Face();
    for (const bool apex_first : {false, true}) {
        CAPTURE(apex_first);
        TopoDS_Compound both;
        BRep_Builder builder;
        builder.MakeCompound(both);
        builder.Add(both, looped_cone(apex_first));
        builder.Add(both, plane);
        const SelfCheckOutcome stock =
            self_check<BOPAlgo_CheckerSI>(both, std::chrono::seconds(30));
        const SelfCheckOutcome ours =
            self_check<geom::SelfIntersectionChecker>(both, std::chrono::seconds(30));
        REQUIRE_FALSE(stock.broke);
        REQUIRE(stock.other >= 1);
        CHECK_FALSE(ours.broke);
        CHECK_FALSE(ours.errors);
        CHECK(ours.other == stock.other);
        CHECK(ours.face_self == stock.face_self);
    }
}

// A 0.75 mm floor fillet of an enclosure and the 1 mm root fillet of the standoff it runs
// into. OCCT 7.9.3's face-against-face pass walks their contact for over five minutes.
TEST_CASE("a body whose faces stall OCCT's self-intersection check is still answered") {
    using namespace std::chrono_literals;
    const TopoDS_Shape pair = read_fixture("fillet_blend_root_pair.brep");
    REQUIRE(chudware::util::strict_shape_isolation_enabled());
    const auto start = std::chrono::steady_clock::now();
    SUBCASE("by turning the patch that stalls") {
        const geom::SelfCheckResult out = geom::check_self_intersection(pair, start + 20s);
        CHECK(std::chrono::steady_clock::now() - start < 20s);
        CHECK(out.status == geom::SelfCheckStatus::clear);
        CHECK(out.error == "");
    }
    SUBCASE("or given up at the deadline") {
        const geom::SelfCheckResult out = geom::check_self_intersection(pair, start + 1s);
        CHECK(std::chrono::steady_clock::now() - start < 5s);
        CHECK(out.status == geom::SelfCheckStatus::incomplete);
    }
}

TEST_CASE("self-intersections found in the worker come back as they were found") {
    BRepBuilderAPI_MakePolygon square(gp_Pnt(-10, -10, 4), gp_Pnt(10, -10, 4),
                                      gp_Pnt(10, 10, 4), gp_Pnt(-10, 10, 4), Standard_True);
    TopoDS_Compound both;
    BRep_Builder builder;
    builder.MakeCompound(both);
    builder.Add(both, collapsed_row_corner_patch());
    Bnd_Box box;
    BRepBndLib::Add(both, box);
    double x0, y0, z0, x1, y1, z1;
    box.Get(x0, y0, z0, x1, y1, z1);
    gp_Trsf through;
    through.SetTranslation(gp_Vec((x0 + x1) / 2, (y0 + y1) / 2, (z0 + z1) / 2 - 4));
    builder.Add(both, BRepBuilderAPI_MakeFace(square.Wire(), Standard_True).Face().Moved(through));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    const geom::SelfCheckResult out = geom::check_self_intersection(both, deadline);
    const SelfCheckOutcome here =
        self_check<geom::SelfIntersectionChecker>(both, std::chrono::seconds(30));
    REQUIRE(here.other >= 1);
    CHECK(out.status == geom::SelfCheckStatus::interfering);
    CHECK(static_cast<int>(out.found.size()) == here.other + here.face_self);

    geom::SelfCheckResult back;
    REQUIRE(geom::decode_self_check(geom::encode_self_check(out), back));
    CHECK(back.status == out.status);
    REQUIRE(back.found.size() == out.found.size());
    for (std::size_t i = 0; i < out.found.size(); ++i) {
        CHECK(back.found[i].first == out.found[i].first);
        CHECK(back.found[i].second == out.found[i].second);
        CHECK(back.found[i].first_at == out.found[i].first_at);
        CHECK(back.found[i].second_at == out.found[i].second_at);
    }
    for (const char* text : {"", "0 0", "9 0\n", "0 1\n", "1 0\n", "1 1 4 4 0 0 0\n", "x\n"}) {
        CAPTURE(text);
        CHECK_FALSE(geom::decode_self_check(text, back));
    }
}

// geom::enclosing_box is what lets a multi-body subtract skip a tool without losing a cut.
// BRepBndLib samples revolved and offset free-form surfaces, and on a narrow bulge its box
// ends far inside the real surface (18% of the diagonal for the cubic bulge below, 26% for
// the quadratic one, with OCCT 7.9), so any margin added to it is a guess.
namespace {
// A solid of revolution of a clamped B-spline profile whose middle pole is pushed out.
TopoDS_Shape revolved_bulge(int degree, double tilt_deg) {
    const int n = 60;
    TColgp_Array1OfPnt poles(1, n + 1);
    for (int i = 0; i <= n; ++i)
        poles(i + 1) = gp_Pnt(i == n / 2 + 1 ? 400.0 : 100.0, 0.0, 400.0 * i / n);
    const int knots_n = n + 1 - degree + 1;
    TColStd_Array1OfReal knots(1, knots_n);
    TColStd_Array1OfInteger mults(1, knots_n);
    for (int i = 1; i <= knots_n; ++i) {
        knots(i) = i - 1;
        mults(i) = (i == 1 || i == knots_n) ? degree + 1 : 1;
    }
    Handle(Geom_BSplineCurve) profile = new Geom_BSplineCurve(poles, knots, mults, degree);
    const gp_Pnt top(0, 0, 400), bottom(0, 0, 0);
    const TopoDS_Face section = BRepBuilderAPI_MakeFace(BRepBuilderAPI_MakeWire(
        BRepBuilderAPI_MakeEdge(profile), BRepBuilderAPI_MakeEdge(profile->EndPoint(), top),
        BRepBuilderAPI_MakeEdge(top, bottom),
        BRepBuilderAPI_MakeEdge(bottom, profile->StartPoint())).Wire());
    gp_Trsf tilt;
    tilt.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0), gp_Dir(1, 1, 1)), tilt_deg * std::acos(-1.0) / 180.0);
    return BRepBuilderAPI_Transform(
        BRepPrimAPI_MakeRevol(section, gp_Ax1(gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1))).Shape(),
        tilt, true).Shape();
}

// Check that every sampled point of every face lies in the enclosing box; return the
// largest x reached and how far BRepBndLib's box falls short of it.
double check_enclosed(const TopoDS_Shape& shape, Bnd_Box& box) {
    REQUIRE(geom::enclosing_box(shape, box));
    double lo[3], hi[3];
    box.Get(lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]);
    double outside = 0.0, xmax = -1e300;
    for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next()) {
        const TopoDS_Face& face = TopoDS::Face(ex.Current());
        BRepAdaptor_Surface surface(face);
        BRepTopAdaptor_FClass2d inside(face, 1e-9);
        double u0, u1, v0, v1;
        BRepTools::UVBounds(face, u0, u1, v0, v1);
        for (int i = 0; i <= 250; ++i)
            for (int j = 0; j <= 250; ++j) {
                const gp_Pnt2d uv(u0 + (u1 - u0) * i / 250, v0 + (v1 - v0) * j / 250);
                if (inside.Perform(uv) == TopAbs_OUT) continue;
                const gp_Pnt p = surface.Value(uv.X(), uv.Y());
                const double x[3] = {p.X(), p.Y(), p.Z()};
                for (int k = 0; k < 3; ++k) outside = std::max({outside, lo[k] - x[k], x[k] - hi[k]});
                xmax = std::max(xmax, p.X());
            }
    }
    CHECK(outside == 0.0);
    Bnd_Box sampled;
    BRepBndLib::Add(shape, sampled, Standard_False);
    MESSAGE("BRepBndLib box ends " << xmax - sampled.CornerMax().X() << " mm short in x");
    return xmax;
}
}  // namespace

TEST_CASE("enclosing_box holds revolved, offset and rational surfaces that BRepBndLib samples short") {
    for (int degree : {3, 2}) {
        CAPTURE(degree);
        const TopoDS_Shape bulge = revolved_bulge(degree, 13.0);
        REQUIRE(BRepCheck_Analyzer(bulge).IsValid());
        Bnd_Box box;
        const double xmax = check_enclosed(bulge, box);

        // A slab reaching 40 mm into the bulge, beyond BRepBndLib's box, must not be
        // proven apart, and it does cut.
        const TopoDS_Shape slab =
            BRepPrimAPI_MakeBox(gp_Pnt(xmax - 40.0, -500, -500), 100, 1000, 1500).Shape();
        Bnd_Box slab_box;
        REQUIRE(geom::enclosing_box(slab, slab_box));
        CHECK_FALSE(box.IsOut(slab_box));
        // Volume integration misses the narrow bulge too, so check the cut by its extent:
        // nothing of the result may remain past the slab's face.
        const TopoDS_Shape cut = geom::cut(bulge, slab);
        REQUIRE(BRepCheck_Analyzer(cut).IsValid());
        Bnd_Box cut_box;
        CHECK(check_enclosed(cut, cut_box) < xmax - 39.0);

        // A distant tool is still proven apart, so the skip keeps its speed.
        Bnd_Box far_box;
        REQUIRE(geom::enclosing_box(BRepPrimAPI_MakeBox(gp_Pnt(2000, 0, 0), 10, 10, 10).Shape(), far_box));
        CHECK(box.IsOut(far_box));
    }

    // An offset of the bulge: Geom_OffsetSurface over the revolved surface.
    BRepOffsetAPI_MakeOffsetShape offset;
    offset.PerformBySimple(revolved_bulge(3, 13.0), 5.0);
    REQUIRE(offset.IsDone());
    bool has_offset_surface = false;
    for (TopExp_Explorer ex(offset.Shape(), TopAbs_FACE); ex.More(); ex.Next())
        has_offset_surface |= !Handle(Geom_OffsetSurface)::DownCast(
            BRep_Tool::Surface(TopoDS::Face(ex.Current()))).IsNull();
    CHECK(has_offset_surface);
    Bnd_Box offset_box;
    check_enclosed(offset.Shape(), offset_box);

    // Rational B-spline faces with unequal weights: a tilted sphere and torus as NURBS.
    for (const TopoDS_Shape& analytic : {BRepPrimAPI_MakeSphere(gp_Pnt(10, 20, 30), 50).Shape(),
                                         BRepPrimAPI_MakeTorus(80, 25).Shape()}) {
        gp_Trsf tilt;
        tilt.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0), gp_Dir(1, 2, 3)), 0.4);
        const TopoDS_Shape nurbs =
            BRepBuilderAPI_NurbsConvert(BRepBuilderAPI_Transform(analytic, tilt, true).Shape()).Shape();
        bool rational = false;
        for (TopExp_Explorer ex(nurbs, TopAbs_FACE); ex.More(); ex.Next()) {
            const auto bs = Handle(Geom_BSplineSurface)::DownCast(BRep_Tool::Surface(TopoDS::Face(ex.Current())));
            rational |= !bs.IsNull() && (bs->IsURational() || bs->IsVRational());
        }
        CHECK(rational);
        Bnd_Box nurbs_box;
        check_enclosed(nurbs, nurbs_box);
    }
}

// Seven closed airfoil sections of a 3.5" propeller blade, the way an agent sketches them: 5 to
// 7 interpolated points each, chord 10.5 mm at the root to 1.8 mm at the tip, 0.35 mm thick at
// the tip, twisted 25 degrees from root to tip and stacked along +X from x = 5 to x = 44.45.
namespace {

std::vector<TopoDS_Wire> propeller_blade_sections() {
    static const std::vector<std::vector<std::array<double, 2>>> foils = {
        {{-0.5, 0.0}, {-0.3, 0.9}, {0.1, 0.8}, {0.5, 0.0}, {0.1, -0.15}, {-0.3, -0.35}},
        {{-0.5, 0.0}, {-0.25, 0.85}, {0.2, 0.7}, {0.5, 0.0}, {0.0, -0.25}},
        {{-0.5, 0.0}, {-0.35, 0.8}, {-0.05, 0.95}, {0.3, 0.55}, {0.5, 0.0}, {0.15, -0.15},
         {-0.3, -0.3}},
    };
    const double radii[] = {5.0, 11.0, 17.5, 24.0, 31.0, 38.0, 44.45};
    std::vector<TopoDS_Wire> sections;
    for (int s = 0; s < 7; ++s) {
        const double f = (radii[s] - radii[0]) / (radii[6] - radii[0]);
        const double chord = 10.5 + (1.8 - 10.5) * f;
        const double thick = std::max(0.35, 0.12 * chord);
        const double pitch = (30.0 - 25.0 * f) * PI / 180.0;
        const auto& foil = foils[static_cast<std::size_t>(s % 3)];
        Handle(TColgp_HArray1OfPnt) points =
            new TColgp_HArray1OfPnt(1, static_cast<int>(foil.size()));
        for (int k = 0; k < points->Length(); ++k) {
            const double y = foil[k][0] * chord, z = foil[k][1] * thick;
            points->SetValue(k + 1, gp_Pnt(radii[s], y * std::cos(pitch) - z * std::sin(pitch),
                                           3.0 + y * std::sin(pitch) + z * std::cos(pitch)));
        }
        GeomAPI_Interpolate interpolate(points, Standard_True, 1e-6);
        interpolate.Perform();
        REQUIRE(interpolate.IsDone());
        sections.push_back(BRepBuilderAPI_MakeWire(
            BRepBuilderAPI_MakeEdge(interpolate.Curve()).Edge()).Wire());
    }
    return sections;
}

// Sections of a camera housing that fades from a clamp profile into a rounded square, the way an
// agent sketches them: two interpolated splines of 31 and 19 points in each plane x = const.
std::vector<TopoDS_Wire> housing_sections(const std::vector<std::array<double, 2>>& stations) {
    constexpr double cy = -42.0, cz = 36.5;
    static const double side[][3] = {  // y, z on the clamp profile; z on the housing's side
        {-20.7, 50, 50},     {-19.6, 45.5, 47}, {-17, 40.5, 44},    {-12.5, 36, 41},
        {-6.5, 33.2, 38.5},  {0, 32.1, 36.5},   {6, 31.9, 34.8},    {9.6, 31.3, 33.2},
        {11.5, 29.3, 31.6},  {11.3, 27.5, 30.2}, {9.3, 26.4, 29},   {4, 26.2, 28},
        {-4, 26.2, 27.1},    {-12, 26.2, 26.3}, {-17, 25.8, 25.4},  {-19.7, 24.2, 23.8},
        {-20.7, 21.5, 21.5}};
    static const double corner[] = {90, 79, 67, 56, 50, 45, 40};
    static const double back[] = {270, 259, 247, 236, 230, 225, 220, 205, 192, 180,
                                  168, 155, 140, 135, 130, 124, 113, 101, 90};
    static const double taper[][2] = {{94, 1}, {103, 0.8}, {111, 0.45}, {117.6, 0}};
    std::vector<TopoDS_Wire> sections;
    for (const auto& [x, drop] : stations) {
        double t = x <= taper[0][0] ? 1.0 : 0.0;
        for (int i = 0; i < 3; ++i)
            if (x > taper[i][0] && x <= taper[i + 1][0])
                t = taper[i][1] + (taper[i + 1][1] - taper[i][1]) * (x - taper[i][0]) /
                                      (taper[i + 1][0] - taper[i][0]);
        const double half = 14.0 + 7.1 * t, radius = 13.9 - 9.9 * t;
        const auto on_square = [&](double angle) {  // where a ray from the centre leaves it
            const double c = std::cos(angle), s = std::sin(angle), flat = half - radius;
            double k = half / std::max(std::abs(c), std::abs(s));
            if (std::abs(k * c) > flat && std::abs(k * s) > flat) {
                const double qy = std::copysign(flat, c), qz = std::copysign(flat, s);
                const double b = c * qy + s * qz;
                k = b + std::sqrt(std::max(b * b - (qy * qy + qz * qz - radius * radius), 0.0));
            }
            return gp_Pnt(x, cy + k * c, cz + k * s);
        };
        double u = std::clamp((115.5 - x) / 29.0, 0.0, 1.0);
        u = u * u * u * (u * (6 * u - 15) + 10);
        std::vector<gp_Pnt> front, rear;
        for (double degrees : corner) front.push_back(on_square(degrees * PI / 180));
        for (const auto& row : side) {
            const double z = row[1] - (row[1] > 32 ? drop * std::min(1.0, (row[1] - 32) / 8.5) : 0);
            const gp_Pnt base = on_square(std::atan2(row[2] - cz, 21.1));
            front.push_back(gp_Pnt(x, base.Y() + u * (row[0] + 20.9), base.Z() + u * (z - row[2])));
        }
        for (int i = 6; i >= 0; --i) front.push_back(on_square(-corner[i] * PI / 180));
        for (double degrees : back) rear.push_back(on_square(degrees * PI / 180));
        rear.front() = front.back();
        rear.back() = front.front();
        BRepBuilderAPI_MakeWire wire;
        for (const std::vector<gp_Pnt>& side_points : {front, rear}) {
            Handle(TColgp_HArray1OfPnt) points =
                new TColgp_HArray1OfPnt(1, static_cast<int>(side_points.size()));
            for (int i = 0; i < points->Length(); ++i) points->SetValue(i + 1, side_points[i]);
            GeomAPI_Interpolate interpolate(points, Standard_False, 1e-6);
            interpolate.Perform();
            REQUIRE(interpolate.IsDone());
            wire.Add(BRepBuilderAPI_MakeEdge(interpolate.Curve()).Edge());
        }
        sections.push_back(wire.Wire());
    }
    return sections;
}

// The largest distance from the sections to the lofted sides.
double loft_deviation(const TopoDS_Shape& loft, const std::vector<TopoDS_Wire>& sections) {
    std::vector<Handle(Geom_Surface)> sides;
    for (TopExp_Explorer face(loft, TopAbs_FACE); face.More(); face.Next())
        if (BRepAdaptor_Surface(TopoDS::Face(face.Current())).GetType() != GeomAbs_Plane)
            sides.push_back(BRep_Tool::Surface(TopoDS::Face(face.Current())));
    double deviation = 0.0;
    for (const TopoDS_Wire& section : sections) {
        BRepAdaptor_CompCurve curve(section);
        for (int k = 0; k < 48; ++k) {
            const double t = curve.FirstParameter() +
                             (curve.LastParameter() - curve.FirstParameter()) * k / 48.0;
            double nearest = std::numeric_limits<double>::infinity();
            for (const auto& side : sides) {
                GeomAPI_ProjectPointOnSurf projection(curve.Value(t), side);
                if (projection.NbPoints() > 0) nearest = std::min(nearest, projection.LowerDistance());
            }
            deviation = std::max(deviation, nearest);
        }
    }
    return deviation;
}

}  // namespace

// ScopeCam housing: with OCCT's loft smoothing the seven sections took 15 s and came back as one
// crumpled face that the display mesher refined for an hour, and the eight crashed the engine.
TEST_CASE("a loft through sections of a housing is quick and does not fold or crash") {
    using Clock = std::chrono::steady_clock;
    const std::vector<std::vector<std::array<double, 2>>> cases{
        {{70, 6}, {83, .8}, {91, 0}, {98, 0}, {105, 0}, {111.5, 0}, {117.6, 0}},
        {{87, 0}, {91, 0}, {95, 0}, {99, 0}, {103, 0}, {107, 0}, {111, 0}, {114.5, 0}}};
    for (const auto& stations : cases) {
        CAPTURE(stations.size());
        const std::vector<TopoDS_Wire> sections = housing_sections(stations);
        const auto built = Clock::now();
        const TopoDS_Shape housing = geom::loft_sections(sections, false);
        CHECK(std::chrono::duration<double>(Clock::now() - built).count() < 5.0);
        REQUIRE_FALSE(housing.IsNull());
        CHECK(BRepCheck_Analyzer(housing).IsValid());
        CHECK(loft_deviation(housing, sections) < 1e-5);
        CHECK(geom::check_self_intersection(housing, Clock::now() + std::chrono::seconds(60)).status ==
              geom::SelfCheckStatus::clear);
    }
}

// Lofted as one degree-6 span, the seven blade sections cross their own upper and lower skin
// near the tip: the blade was self-intersecting and took seconds to check.
TEST_CASE("a loft through seven airfoil sections passes through them without folding") {
    using Clock = std::chrono::steady_clock;
    const std::vector<TopoDS_Wire> sections = propeller_blade_sections();
    const auto built = Clock::now();
    const TopoDS_Shape blade = geom::loft_sections(sections, false);
    const double loft_seconds = std::chrono::duration<double>(Clock::now() - built).count();
    REQUIRE_FALSE(blade.IsNull());
    CHECK(BRepCheck_Analyzer(blade).IsValid());
    CHECK(loft_deviation(blade, sections) < 1e-5);
    const auto checked = Clock::now();
    const geom::SelfCheckResult check =
        geom::check_self_intersection(blade, Clock::now() + std::chrono::seconds(60));
    const double check_seconds = std::chrono::duration<double>(Clock::now() - checked).count();
    INFO("loft " << loft_seconds << " s, check " << check_seconds << " s");
    CHECK(check.status == geom::SelfCheckStatus::clear);
    CHECK(check_seconds < std::max(1.0, 2.0 * loft_seconds));
}

// The in-app agent's propeller: a fillet on the hub was "rejected: fillet validation timed out"
// because every probe re-checked the whole body, including the blade lofts. A fillet changes a
// few faces; an interference between two faces it left alone was there before it. Here the
// blade is a degree-6 loft that folds near its tip, so the body was self-intersecting before
// the fillet and every candidate failed validation.
TEST_CASE("a fillet is validated on the faces it changes, not on an old fold elsewhere") {
    using Clock = std::chrono::steady_clock;
    const ScopedInProcessBlend isolation;
    BRepOffsetAPI_ThruSections loft(Standard_True, Standard_False, 1.0e-6);
    for (const TopoDS_Wire& section : propeller_blade_sections()) loft.AddWire(section);
    loft.Build();
    REQUIRE(loft.IsDone());
    // A hub reaching 3 mm below the blade, so its bottom rim is clear of the blade root.
    const TopoDS_Shape hub =
        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 0, -3), gp_Dir(0, 0, 1)), 7.0, 9.0).Shape();
    const auto fused = Clock::now();
    const TopoDS_Shape body = geom::fuse(hub, loft.Shape());
    const double fuse_seconds = std::chrono::duration<double>(Clock::now() - fused).count();
    REQUIRE_FALSE(body.IsNull());
    REQUIRE(geom::check_self_intersection(body, Clock::now() + std::chrono::seconds(60)).status ==
            geom::SelfCheckStatus::interfering);
    // The hub's bottom rim, well away from the blade root.
    TopoDS_Edge rim;
    for (TopExp_Explorer it(body, TopAbs_EDGE); it.More(); it.Next()) {
        Bnd_Box box;
        BRepBndLib::Add(it.Current(), box);
        double x0, y0, z0, x1, y1, z1;
        box.Get(x0, y0, z0, x1, y1, z1);
        if (z1 < -3.0 + 1e-3 && x1 - x0 > 13.0) rim = TopoDS::Edge(it.Current());
    }
    REQUIRE_FALSE(rim.IsNull());

    BRepFilletAPI_MakeFillet direct(body);
    direct.Add(0.5, rim);
    direct.Build();
    REQUIRE(direct.IsDone());
    const geom::FaceFocus changed = geom::changed_faces(direct.Shape(), body);
    CHECK(std::count(changed.begin(), changed.end(), 1) == 3);  // the round and its two faces
    CHECK(changed.size() > 3);

    const auto filleted = Clock::now();
    const geom::FilletResult result = geom::fillet_edges(body, 0.5, std::vector<TopoDS_Edge>{rim});
    const double fillet_seconds = std::chrono::duration<double>(Clock::now() - filleted).count();
    INFO("fuse " << fuse_seconds << " s, fillet " << fillet_seconds << " s, " << result.reason);
    REQUIRE(result.failure == geom::FilletFailure::none);
    CHECK(result.effective_radius == 0.5);
    CHECK(result.probes == 1);
    CHECK(fillet_seconds < std::max(2.0, 4.0 * fuse_seconds));
}

#ifndef _WIN32
#include <Standard_ErrorHandler.hxx>
#include <Standard_Failure.hxx>
#include <csignal>

// A fault inside an OCCT algorithm (ProjLib_ComputeApprox reading a null approximation in a
// boolean's face-face intersection) killed hostd on Linux. With OCCT's handler installed it
// reaches the nearest OCC_CATCH_SIGNALS as a Standard_Failure, and SIGTERM stays ours.
TEST_CASE("a SIGSEGV inside an OCCT guard becomes a Standard_Failure") {
    struct sigaction before {}, doctest_segv {}, dfl {};
    sigaction(SIGTERM, nullptr, &before);
    // doctest has its own SIGSEGV handler, which install leaves in place; hostd has none.
    dfl.sa_handler = SIG_DFL;
    sigaction(SIGSEGV, &dfl, &doctest_segv);
    geom::install_kernel_signal_handlers();
    geom::install_kernel_signal_handlers();  // idempotent
    bool caught = false;
    try {
        OCC_CATCH_SIGNALS
        std::raise(SIGSEGV);
    } catch (const Standard_Failure&) {
        caught = true;
    }
    sigaction(SIGSEGV, &doctest_segv, nullptr);
    CHECK(caught);
    struct sigaction after {};
    sigaction(SIGTERM, nullptr, &after);
    CHECK(after.sa_handler == before.sa_handler);
}
#endif

TEST_CASE("an outward shell with an opening is the exact wall around the part") {
    const double kPi = std::acos(-1.0), L = 100, W = 70, H = 30;
    const auto volume = [](const TopoDS_Shape& s) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(s, props);
        return props.Mass();
    };
    const auto ends = [](const TopoDS_Shape& s, bool top, bool bottom) {
        std::vector<TopoDS_Face> out;
        Bnd_Box whole;
        BRepBndLib::Add(s, whole);
        for (TopExp_Explorer ex(s, TopAbs_FACE); ex.More(); ex.Next()) {
            Bnd_Box box;
            BRepBndLib::Add(ex.Current(), box);
            if ((bottom && box.CornerMax().Z() < whole.CornerMin().Z() + 0.01) ||
                (top && box.CornerMin().Z() > whole.CornerMax().Z() - 0.01))
                out.push_back(TopoDS::Face(ex.Current()));
        }
        return out;
    };
    const auto check = [&](const TopoDS_Shape& body, double t,
                           const std::vector<TopoDS_Face>& open, double expected) {
        std::string why;
        const TopoDS_Shape wall = geom::shell_solid(body, t, true, open, &why);
        REQUIRE_MESSAGE(!wall.IsNull(), why);
        CHECK(BRepCheck_Analyzer(wall).IsValid());
        CHECK(volume(wall) == doctest::Approx(expected).epsilon(1e-9));
        CHECK(volume(geom::common(wall, body)) == doctest::Approx(0.0));
    };
    const auto drilled = [&](double r, int holes) {
        TopoDS_Shape body = BRepPrimAPI_MakeBox(L, W, H).Shape();
        for (int i = 0; i < holes; ++i)
            body = geom::cut(body, BRepPrimAPI_MakeCylinder(
                gp_Ax2(gp_Pnt(20 + 20 * i, 35, -5), gp::DZ()), r, 40).Shape());
        return TopExp_Explorer(body, TopAbs_SOLID).Current();
    };

    // The wall rounds the outside corners: quarter cylinders along the edges, and an eighth of a
    // ball at each corner.
    const auto box_wall = [&](double t) {
        return t * (L * W + 2 * H * (L + W)) + kPi * t * t / 4 * (2 * (L + W) + 4 * H) +
               2 * kPi * t * t * t / 3;
    };
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(L, W, H).Shape();
    for (const double t : {0.5, 2.0, 20.0})  // smaller and larger than the box itself
        check(box, t, ends(box, false, true), box_wall(t));
    check(box, 2, ends(box, true, true), 2 * 2 * H * (L + W) + kPi * 4 * H);

    // A quarter round of radius t around a circle of radius r, on its outside or its inside.
    const auto ring = [&](double r, double t, int side) {
        return kPi * kPi * t * t * r / 2 + side * 2 * kPi * t * t * t / 3;
    };
    const double R = 20, h = 50, t = 2;
    const TopoDS_Shape cylinder = BRepPrimAPI_MakeCylinder(R, h).Shape();
    for (const bool top : {false, true})
        check(cylinder, t, ends(cylinder, top, !top),
              kPi * R * R * t + kPi * ((R + t) * (R + t) - R * R) * h + ring(R, t, 1));

    // A wall inside each hole too, which narrows it.
    for (const double r : {5.0, 2.5}) {
        const TopoDS_Shape body = drilled(r, 4);
        const double lining = kPi * (r * r - (r - t) * (r - t)) * H;
        check(body, t, ends(body, false, true),
              box_wall(t) + 4 * (lining - kPi * r * r * t + ring(r, t, -1)));
    }

    // Too narrow for a wall on every side, the kernel turns the lining inside out and calls the
    // result valid.
    const TopoDS_Shape narrow = drilled(1.5, 2);
    std::string why;
    CHECK(geom::shell_solid(narrow, t, true, ends(narrow, false, true), &why).IsNull());
    CHECK(why.find("runs into itself") != std::string::npos);

    // Under a wide arc of radius `radius`, from its axis out to `d`.
    const auto under = [](double radius, double d) {
        return (d * std::sqrt(radius * radius - d * d) + radius * radius * std::asin(d / radius)) / 2;
    };

    // Holes chamfered at both mouths: the chamfer beside the opening leans out over it, and its
    // wall would lie wholly beyond.
    {
        const double r = 2.5, c = 0.6;
        const TopoDS_Shape body = drilled(r, 2);
        BRepFilletAPI_MakeChamfer mk(body);
        TopTools_IndexedMapOfShape edges;
        TopExp::MapShapes(body, TopAbs_EDGE, edges);
        for (int e = 1; e <= edges.Extent(); ++e)
            if (BRepAdaptor_Curve(TopoDS::Edge(edges(e))).GetType() == GeomAbs_Circle)
                mk.Add(c, TopoDS::Edge(edges(e)));
        mk.Build();
        const TopoDS_Shape part = TopExp_Explorer(mk.Shape(), TopAbs_SOLID).Current();
        // At 2.4 the kernel's own wall is wrong by 0.4 mm3 a hole, and it calls that valid.
        for (const double wide : {2.0, 2.4}) {
            // An eighth of a round at each end of the far chamfer, `d` from its corner to its
            // middle.
            const double turn = kPi / 8, d = 2 * wide * std::sin(turn) / (3 * turn);
            const double lining = kPi * (r * r - (r - wide) * (r - wide)) * (H - 2 * c);
            const double rounds = 2 * kPi * kPi * wide * wide / 8 *
                                  (2 * r + c - d * (std::cos(turn) + std::cos(3 * turn)));
            const double slope = 2 * kPi * (r + c / 2 - wide / std::sqrt(8.0)) * c *
                                 std::sqrt(2.0) * wide;
            const double at_opening = kPi * (r * c * c + 2 * c * c * c / 3 - wide * wide * c +
                                             2 * r * under(wide, c));
            const double expected = box_wall(wide) + 2 * (lining + rounds + slope + at_opening -
                                                          kPi * (r + c) * (r + c) * wide);
            const std::vector<TopoDS_Face> open = ends(part, false, true);
            check(part, wide, open, expected);
            check(part, wide, {TopoDS::Face(open.front().Reversed())}, expected);
        }
    }

    // Every edge rounded, so the opening lies among fillets.
    {
        const double r = 3, l = L - 2 * r, w = W - 2 * r;
        BRepFilletAPI_MakeFillet mk(box);
        for (TopExp_Explorer ex(box, TopAbs_EDGE); ex.More(); ex.Next())
            mk.Add(r, TopoDS::Edge(ex.Current()));
        mk.Build();
        const TopoDS_Shape part = TopExp_Explorer(mk.Shape(), TopAbs_SOLID).Current();
        // A box of l x w grown by `radius`, over the last `d` below its rounding's axis.
        const auto rounded = [&](double radius, double d) {
            return l * w * d + 2 * (l + w) * under(radius, d) +
                   kPi * (radius * radius * d - d * d * d / 3);
        };
        const auto grown = [&](double radius) {  // cut off at the opening
            return (l * w + 2 * (l + w) * radius + kPi * radius * radius) * (H - 2 * r) +
                   rounded(radius, radius) + rounded(radius, r);
        };
        check(part, t, ends(part, false, true), grown(r + t) - grown(r));
    }

    // A foot no taller than the wall: the kernel leaves its end bare, or under too thin a wall,
    // and calls the result valid. Another strategy covers it, with sharp corners.
    for (const double low : {1.5, 2.0}) {
        const auto foot = [&](double x, double height) {
            return BRepPrimAPI_MakeBox(gp_Pnt(x, 10, -height), 15, 15, height + 5).Shape();
        };
        const TopoDS_Shape body = TopExp_Explorer(
            geom::fuse(geom::fuse(box, foot(10, 6)), foot(60, low)), TopAbs_SOLID).Current();
        check(body, t, ends(body, false, true),
              (L + 2 * t) * (W + 2 * t) * (H + 2 * t) + 19 * 19 * (6 - t + low) -
                  (L * W * H + 15 * 15 * (6 + low)));
    }
}

TEST_CASE("an inward shell passes the seats of counterbored holes with drill points") {
    const double kPi = std::acos(-1.0), t = 1.2, bore = 1.5, wide = 2.5;
    const auto volume = [](const TopoDS_Shape& s) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(s, props);
        return props.Mass();
    };
    geom::HoleDims dims;
    dims.diameter = 2 * bore;
    dims.depth = 5.0;
    dims.tip_angle_deg = 118.0;
    dims.cbore_d = 2 * wide;
    const std::vector<Eigen::Vector3d> at{{15, 20, 12}, {28.3, 20, 12}, {15, 32.7, 12}};
    const auto drilled = [&](geom::HoleStyle style) {
        const TopoDS_Shape body = geom::cut(
            geom::make_box_at(0, 0, 0, 60, 50, 12),
            geom::combine_tools(geom::make_hole_tools(at, -Eigen::Vector3d::UnitZ(), style, dims)));
        return TopExp_Explorer(body, TopAbs_SOLID).Current();
    };
    const auto cavity = [&](const TopoDS_Shape& body, bool sealed) {
        std::vector<TopoDS_Face> open;
        for (TopExp_Explorer ex(body, TopAbs_FACE); ex.More() && !sealed; ex.Next()) {
            Bnd_Box box;
            BRepBndLib::Add(ex.Current(), box);
            if (box.CornerMax().Z() < 0.01) open.push_back(TopoDS::Face(ex.Current()));
        }
        std::string why;
        const TopoDS_Shape wall = geom::shell_solid(body, t, false, open, &why);
        REQUIRE_MESSAGE(!wall.IsNull(), why);
        CHECK(BRepCheck_Analyzer(wall).IsValid());
        return volume(body) - volume(wall);
    };
    // How far the inside keeps off a seat, beyond what it keeps off the bore: straight down beside
    // the seat, then rounded about its edge until the wall around the bore takes over.
    const auto round = [&](double x) {
        const double s = std::sqrt(t * t - x * x);
        return (wide * wide - (bore + t) * (bore + t)) * x +
               wide * (x * s + t * t * std::asin(x / t)) + t * t * x - x * x * x / 3;
    };
    const double end = std::sqrt(t * t - (bore + t - wide) * (bore + t - wide));
    for (const double seat : {1.0, 2.5}) {  // less deep than the wall, and deeper
        dims.cbore_depth = seat;
        const double beside = std::max(0.0, seat - t) *
                              ((wide + t) * (wide + t) - (bore + t) * (bore + t));
        const double around = kPi * (beside + round(end) - round(std::max(0.0, t - seat)));
        for (const bool sealed : {false, true}) {
            CAPTURE(seat);
            CAPTURE(sealed);
            CHECK(cavity(drilled(geom::HoleStyle::Cbore), sealed) ==
                  doctest::Approx(cavity(drilled(geom::HoleStyle::Simple), sealed) - 3 * around)
                      .epsilon(1e-9));
        }
    }
}

TEST_CASE("an inward shell keeps the full wall under a recess no deeper than itself") {
    const double kPi = std::acos(-1.0), L = 100, W = 70, H = 30, t = 2;
    const auto volume = [](const TopoDS_Shape& s) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(s, props);
        return props.Mass();
    };
    const auto bottom = [](const TopoDS_Shape& s) {
        std::vector<TopoDS_Face> out;
        for (TopExp_Explorer ex(s, TopAbs_FACE); ex.More(); ex.Next()) {
            Bnd_Box box;
            BRepBndLib::Add(ex.Current(), box);
            if (box.CornerMax().Z() < 0.01) out.push_back(TopoDS::Face(ex.Current()));
        }
        return out;
    };
    const auto solid = [](const TopoDS_Shape& s) {
        return TopExp_Explorer(s, TopAbs_SOLID).Current();
    };
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(L, W, H).Shape();
    // The box without its cavity, which is `around` smaller for each mm a recess is deep.
    const auto check = [&](const TopoDS_Shape& body, double deep, double around) {
        for (const bool sealed : {false, true}) {
            CAPTURE(deep);
            CAPTURE(sealed);
            std::string why;
            const TopoDS_Shape wall = geom::shell_solid(
                body, t, false, sealed ? std::vector<TopoDS_Face>() : bottom(body), &why);
            REQUIRE_MESSAGE(!wall.IsNull(), why);
            CHECK(BRepCheck_Analyzer(wall).IsValid());
            const double cavity = (L - 2 * t) * (W - 2 * t) * (H - (sealed ? 2 : 1) * t);
            CHECK(volume(wall) ==
                  doctest::Approx(volume(body) - cavity + around * deep).epsilon(1e-9));
        }
    };

    // The kernel's quick offset of the top runs straight on under the recess and calls that valid.
    const auto recess = [&](double deep) {
        return BRepPrimAPI_MakeBox(gp_Pnt(40, 25, H - deep), 20, 20, deep + 5).Shape();
    };
    for (const double deep : {1.0, 1.5, 2.0}) {
        check(solid(geom::cut(box, recess(deep))), deep, 24 * 24);
        const TopoDS_Shape round =
            BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(50, 35, H - deep), gp::DZ()), 10, 10).Shape();
        // Left in the compound that the cut returns, as a document does.
        check(geom::cut(box, round), deep, kPi * 12 * 12);
    }

    // Deeper than the wall the quick offset is right, with rounded inside corners.
    {
        const double deep = 2.5, step = deep - t;
        const TopoDS_Shape body = solid(geom::cut(box, recess(deep)));
        const TopoDS_Shape wall = geom::shell_solid(body, t, false, bottom(body));
        REQUIRE_FALSE(wall.IsNull());
        const double grown = 20 * 20 * deep + 4 * 20 * (t * step + kPi * t * t / 4) +
                             kPi * t * t * step + 2 * kPi * t * t * t / 3;
        CHECK(volume(wall) == doctest::Approx(volume(body) - 96 * 66 * 28 + grown).epsilon(1e-9));
    }

    // The same with the mouth of the recess chamfered, where the kernel's other strategies crash or
    // take far too long, and with chamfered holes beside it.
    for (const int holes : {0, 2}) {
        CAPTURE(holes);
        TopoDS_Shape body = solid(geom::cut(box, recess(t)));
        for (int i = 0; i < holes; ++i)
            body = solid(geom::cut(body, BRepPrimAPI_MakeCylinder(
                gp_Ax2(gp_Pnt(15 + 15 * i, 12, -5), gp::DZ()), 3, 40).Shape()));
        BRepFilletAPI_MakeChamfer mk(body);
        TopTools_IndexedMapOfShape edges;
        TopExp::MapShapes(body, TopAbs_EDGE, edges);
        for (int e = 1; e <= edges.Extent(); ++e) {
            Bnd_Box at;
            BRepBndLib::Add(edges(e), at);
            if (at.CornerMin().Z() > H - 0.01 && at.CornerMin().X() > 1 && at.CornerMax().X() < L - 1)
                mk.Add(0.5, TopoDS::Edge(edges(e)));
        }
        mk.Build();
        const TopoDS_Shape part = solid(mk.Shape());
        CHECK(volume(body) - volume(part) > 1);
        for (const bool sealed : {false, true}) {
            CAPTURE(sealed);
            std::string why;
            const TopoDS_Shape wall = geom::shell_solid(
                part, t, false, sealed ? std::vector<TopoDS_Face>() : bottom(part), &why);
            REQUIRE_MESSAGE(!wall.IsNull(), why);
            CHECK(BRepCheck_Analyzer(wall).IsValid());
            const double high = H - (sealed ? 2 : 1) * t;
            CHECK(volume(wall) == doctest::Approx(
                volume(part) - (96 * 66 - holes * kPi * 5 * 5) * high + 24 * 24 * t).epsilon(1e-9));
        }
    }

    // Outward, a sealed wall in a hole too narrow for it comes out inside out, and valid.
    const TopoDS_Shape narrow = solid(geom::cut(box, BRepPrimAPI_MakeCylinder(
        gp_Ax2(gp_Pnt(50, 35, -5), gp::DZ()), 1.5, 40).Shape()));
    std::string why;
    CHECK(geom::shell_solid(narrow, t, true, {}, &why).IsNull());
    CHECK(why.find("runs into itself") != std::string::npos);
}

TEST_CASE("a flat outline is widened by the same distance all round") {
    const double kPi = std::acos(-1.0);
    const auto area = [](const TopoDS_Shape& s) {
        GProp_GProps props;
        BRepGProp::SurfaceProperties(s, props);
        return props.Mass();
    };
    const auto polygon = [](const std::vector<gp_Pnt>& points) {
        BRepBuilderAPI_MakePolygon wire;
        for (const gp_Pnt& p : points) wire.Add(p);
        wire.Close();
        return BRepBuilderAPI_MakeFace(wire.Wire(), true).Face();
    };
    const auto rectangle = [&](double x, double y, double w, double h) {
        return polygon({{x, y, 3}, {x + w, y, 3}, {x + w, y + h, 3}, {x, y + h, 3}});
    };
    const auto disc = [](double x, double r, double hole) {
        const auto circle = [&](double radius) {
            return BRepBuilderAPI_MakeWire(BRepBuilderAPI_MakeEdge(
                gp_Circ(gp_Ax2(gp_Pnt(x, 0, 3), gp::DZ()), radius)).Edge()).Wire();
        };
        BRepBuilderAPI_MakeFace face(circle(r), true);
        if (hole > 0) face.Add(TopoDS::Wire(circle(hole).Reversed()));
        return face.Face();
    };
    // The area of `faces` widened by 2, in as many faces as `pieces`.
    const auto check = [&](const std::vector<TopoDS_Face>& faces, std::size_t pieces, double want) {
        CAPTURE(want);
        for (const bool reversed : {false, true}) {
            CAPTURE(reversed);
            std::vector<TopoDS_Face> turned;
            for (const TopoDS_Face& f : faces)
                turned.push_back(reversed ? TopoDS::Face(f.Reversed()) : f);
            const std::vector<TopoDS_Face> wide = geom::widened_outline(turned, 2);
            CHECK(wide.size() == pieces);
            double got = 0;
            for (const TopoDS_Face& f : wide) {
                CHECK(BRepCheck_Analyzer(f).IsValid());
                got += area(f);
            }
            CHECK(got == doctest::Approx(want).epsilon(1e-8));
        }
    };

    check({rectangle(0, 0, 20, 10)}, 1, 24 * 14);
    check({disc(0, 10, 0)}, 1, kPi * 12 * 12);
    check({disc(0, 10, 5)}, 1, kPi * (12 * 12 - 3 * 3));
    check({disc(0, 10, 1.5)}, 1, kPi * 12 * 12);  // nothing is left of the hole
    // Corners sharper than 90 degrees are rounded.
    check({polygon({{0, 0, 3}, {20, 0, 3}, {10, 10 * std::sqrt(3.0), 3}})}, 1,
          100 * std::sqrt(3.0) + 60 * 2 + kPi * 2 * 2);
    // A notch 3 wide closes up, one 8 wide stays 4 wide.
    for (const double wide : {3.0, 8.0})
        check({polygon({{0, 0, 3}, {30, 0, 3}, {30, 20, 3}, {10 + wide, 20, 3}, {10 + wide, 10, 3},
                        {10, 10, 3}, {10, 20, 3}, {0, 20, 3}})},
              1, 34 * 24 - (wide > 4 ? (wide - 4) * 10 : 0));
    // Apart, close enough to run together, in line, and one in the hole of another.
    check({rectangle(0, 0, 20, 10), rectangle(30, 0, 20, 10)}, 2, 2 * 24 * 14);
    check({rectangle(0, 0, 20, 10), rectangle(23, 0, 20, 10)}, 1, 47 * 14);
    check({rectangle(0, 0, 20, 10), rectangle(23, 5, 20, 10)}, 1, 2 * 24 * 14 - 1 * 9);
    check({disc(0, 20, 12), disc(0, 5, 0)}, 2, kPi * (22 * 22 - 10 * 10 + 7 * 7));
}

TEST_CASE("an inward shell keeps the full wall under engraved text") {
    const double L = 100, W = 40, t = 2;
    const std::string font = geom::resolve_font_path("");
    struct Case {
        std::string text;
        double deep, pocket;  // the last around the text
        bool sealed;
    };
    for (const Case& c : {Case{"CHUD42", 0.5, 0, false}, Case{"R&", 2.0, 0, true},
                          Case{"LOT", 0.5, 1, false}}) {
        CAPTURE(c.text);
        CAPTURE(c.sealed);
        const double H = 20 - c.pocket;  // where the text starts
        TopoDS_Shape body = BRepPrimAPI_MakeBox(L, W, 20).Shape();
        if (c.pocket > 0)
            body = geom::cut(body, BRepPrimAPI_MakeBox(gp_Pnt(15, 5, H), 70, 30, 9).Shape());
        const geom::TextResult marked = geom::emboss_text(body, gp_Pnt(L / 2, W / 2, H), gp::DZ(),
                                                          gp::DX(), c.text, font, 12, c.deep, true, 1, 1);
        REQUIRE_MESSAGE(!marked.fell_back, marked.warning);
        std::vector<TopoDS_Face> bottom;
        BRep_Builder builder;
        TopoDS_Compound floors;
        builder.MakeCompound(floors);
        for (TopExp_Explorer ex(marked.shape, TopAbs_FACE); ex.More(); ex.Next()) {
            Bnd_Box at;
            BRepBndLib::Add(ex.Current(), at);
            if (at.CornerMax().Z() < 0.01 && !c.sealed) bottom.push_back(TopoDS::Face(ex.Current()));
            if (at.CornerMin().Z() > H - c.deep - 0.01 && at.CornerMax().Z() < H - c.deep + 0.01)
                builder.Add(floors, ex.Current());
        }
        std::string why;
        const TopoDS_Shape wall = geom::shell_solid(marked.shape, t, false, bottom, &why);
        REQUIRE_MESSAGE(!wall.IsNull(), why);
        CHECK(BRepCheck_Analyzer(wall).IsValid());
        // Just under the inside of the top it is wall within 2 mm of the text, sharp corners
        // included, and hollow everywhere else.
        BRepClass3d_SolidClassifier in(TopExp_Explorer(wall, TopAbs_SOLID).Current());
        int solid = 0, hollow = 0, wrong = 0;
        for (double x = 20.3; x < 80; x += 2.7) {
            for (double y = 8.2; y < 32; y += 2.7) {
                const gp_Pnt p(x, y, H - t - 0.9 * c.deep);
                const double off = BRepExtrema_DistShapeShape(
                    BRepBuilderAPI_MakeVertex(gp_Pnt(x, y, H - c.deep)).Vertex(), floors).Value();
                in.Perform(p, 1e-7);
                const bool filled = in.State() == TopAbs_IN;
                ++(filled ? solid : hollow);
                if (filled ? off > t * std::sqrt(2.0) + 1e-3 : off < t - 1e-3) ++wrong;
            }
        }
        CHECK(wrong == 0);
        CHECK(solid > 20);
        CHECK(hollow > 50);
    }
}

TEST_CASE("a shell of a part with several small chamfers is exact") {
    // Holes along a block, their mouths chamfered; the kernel alone takes half a minute a pair.
    const double kPi = std::acos(-1.0), r = 2.0, t = 1.5;
    const auto block = [&](const std::vector<double>& chamfers, bool both_ends) {
        TopoDS_Shape body = BRepPrimAPI_MakeBox(80, 60, 20).Shape();
        for (std::size_t i = 0; i < chamfers.size(); ++i)
            body = geom::cut(body, BRepPrimAPI_MakeCylinder(
                gp_Ax2(gp_Pnt(10 + 14.0 * i, 30, -5), gp::DZ()), r, 40).Shape());
        BRepFilletAPI_MakeChamfer mk(body);
        TopTools_IndexedMapOfShape edges;
        TopExp::MapShapes(body, TopAbs_EDGE, edges);
        for (int e = 1; e <= edges.Extent(); ++e) {
            const BRepAdaptor_Curve curve(TopoDS::Edge(edges(e)));
            if (curve.GetType() != GeomAbs_Circle) continue;
            const gp_Pnt at = curve.Circle().Location();
            if (at.Z() > 19 || both_ends)
                mk.Add(chamfers[std::lround((at.X() - 10) / 14)], TopoDS::Edge(edges(e)));
        }
        mk.Build();
        return TopExp_Explorer(mk.Shape(), TopAbs_SOLID).Current();
    };
    const auto volume = [](const TopoDS_Shape& s) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(s, props);
        return props.Mass();
    };
    const auto faces = [](const TopoDS_Shape& s) {
        TopTools_IndexedMapOfShape map;
        TopExp::MapShapes(s, TopAbs_FACE, map);
        return map.Extent();
    };
    const auto bottom = [](const TopoDS_Shape& s) {
        std::vector<TopoDS_Face> out;
        for (TopExp_Explorer ex(s, TopAbs_FACE); ex.More(); ex.Next()) {
            Bnd_Box box;
            BRepBndLib::Add(ex.Current(), box);
            if (box.CornerMax().Z() < 1) out.push_back(TopoDS::Face(ex.Current()));
        }
        return out;
    };
    const auto cavity = [&](int holes, double height) {
        return (77.0 * 57.0 - holes * kPi * (r + t) * (r + t)) * height;
    };

    const TopoDS_Shape three = block({0.5, 0.5, 0.8}, false);
    const TopoDS_Shape open = geom::shell_solid(three, t, false, bottom(three));
    REQUIRE_FALSE(open.IsNull());
    CHECK(BRepCheck_Analyzer(open).IsValid());
    CHECK(volume(open) == doctest::Approx(volume(three) - cavity(3, 18.5)).epsilon(1e-9));
    CHECK(faces(open) == 11 + 4 * 3);  // outside, mouth rims, inside

    const TopoDS_Shape two = block({0.5, 0.5}, true);
    const TopoDS_Shape sealed = geom::shell_solid(two, t, false, {});
    REQUIRE_FALSE(sealed.IsNull());
    CHECK(BRepCheck_Analyzer(sealed).IsValid());
    CHECK(volume(sealed) == doctest::Approx(volume(two) - cavity(2, 17)).epsilon(1e-9));

    // A chamfer wide enough to show on the inside keeps its own inner face.
    const TopoDS_Shape wide = block({1.2, 1.2}, false);
    const TopoDS_Shape bevelled = geom::shell_solid(wide, t, false, bottom(wide));
    REQUIRE_FALSE(bevelled.IsNull());
    CHECK(faces(bevelled) == 11 + 5 * 2);
    CHECK(volume(bevelled) > volume(wide) - cavity(2, 18.5) + 0.1);

    // The same block with bosses instead, its top outline chamfered with their tops, and perhaps
    // their feet: chamfers in an inside corner show on the inside and have to stay.
    const auto bossed = [&](int bosses, bool tops, bool feet) {
        TopoDS_Shape body = BRepPrimAPI_MakeBox(80, 60, 20).Shape();
        for (int i = 0; i < bosses; ++i)
            body = geom::fuse(body, BRepPrimAPI_MakeCylinder(
                gp_Ax2(gp_Pnt(20 + 30 * i, 30, 15), gp::DZ()), 4, 11).Shape());
        BRepFilletAPI_MakeChamfer mk(body);
        TopTools_IndexedMapOfShape edges;
        TopExp::MapShapes(body, TopAbs_EDGE, edges);
        for (int e = 1; e <= edges.Extent(); ++e) {
            const BRepAdaptor_Curve curve(TopoDS::Edge(edges(e)));
            const double low = std::min(curve.Value(curve.FirstParameter()).Z(),
                                        curve.Value(curve.LastParameter()).Z());
            const bool foot = curve.GetType() == GeomAbs_Circle && low < 21;
            const bool seam = curve.GetType() == GeomAbs_Line &&
                              std::abs(curve.Line().Direction().Z()) > 0.5;
            if (low > 19 && !seam && (foot ? feet : tops))
                mk.Add(0.5, TopoDS::Edge(edges(e)));
        }
        if (mk.NbContours() == 0) return TopExp_Explorer(body, TopAbs_SOLID).Current();
        mk.Build();
        return TopExp_Explorer(mk.Shape(), TopAbs_SOLID).Current();
    };
    for (const bool feet : {false, true}) {
        // The kernel alone shells the part before its narrow chamfers were made.
        const TopoDS_Shape before = bossed(2, false, feet), after = bossed(2, true, feet);
        const TopoDS_Shape whole = geom::shell_solid(before, t, false, bottom(before));
        const TopoDS_Shape walls = geom::shell_solid(after, t, false, bottom(after));
        REQUIRE_FALSE(whole.IsNull());
        REQUIRE_FALSE(walls.IsNull());
        CHECK(BRepCheck_Analyzer(walls).IsValid());
        CHECK(volume(before) - volume(after) > 1);
        CHECK(volume(whole) - volume(walls) ==
              doctest::Approx(volume(before) - volume(after)).epsilon(1e-6));
        CHECK(faces(walls) == faces(whole) + 4 + 2);
    }
    const TopoDS_Shape lid = bossed(0, true, false);  // the kernel alone crashes on this one
    const TopoDS_Shape box = geom::shell_solid(lid, t, false, bottom(lid));
    REQUIRE_FALSE(box.IsNull());
    CHECK(BRepCheck_Analyzer(box).IsValid());
    CHECK(volume(box) == doctest::Approx(volume(lid) - cavity(0, 18.5)).epsilon(1e-9));
    CHECK(faces(box) == 15);
}

namespace {
// A 110 x 110 x 12 mm plate, its top at z = 0, with 7 x 7 holes, bosses and stepped holes in it.
// `last` is the depth of the holes in the last column.
TopoDS_Shape many_featured_plate(double thickness, double last) {
    const auto rod = [](double x, double y, double z, double r, double h) {
        return BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(x, y, z), gp::DZ()), r, h).Shape();
    };
    std::vector<TopoDS_Shape> holes, bosses;
    for (int i = 0; i < 49; ++i) {
        const double x = 13 + 14 * (i % 7), y = 13 + 14 * (i / 7);
        const double depth = i % 7 == 6 ? last : 5;
        if (i % 3 == 0) bosses.push_back(rod(x, y, -1, 2.5, 5));
        else holes.push_back(rod(x, y, -depth, 2.5, depth + 1));
        if (i % 3 == 1) holes.push_back(rod(x, y, -depth - 2, 1.5, 4));
    }
    TopoDS_Shape body = BRepPrimAPI_MakeBox(gp_Pnt(0, 0, -thickness), 110, 110, thickness).Shape();
    for (const TopoDS_Shape& tool : bosses) body = geom::fuse(body, tool);
    for (const TopoDS_Shape& tool : holes) body = geom::cut(body, tool);
    return TopExp_Explorer(body, TopAbs_SOLID).Current();
}

// The rims in the plate's top face, but not those of every fifth hole or boss.
std::vector<TopoDS_Edge> many_rims(const TopoDS_Shape& plate) {
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(plate, TopAbs_EDGE, edges);
    std::vector<TopoDS_Edge> out;
    for (int i = 1; i <= edges.Extent(); ++i) {
        const BRepAdaptor_Curve curve(TopoDS::Edge(edges(i)));
        if (curve.GetType() == GeomAbs_Circle && std::abs(curve.Circle().Location().Z()) < 1e-9 &&
            i % 5 != 0)
            out.push_back(TopoDS::Edge(edges(i)));
    }
    return out;
}

// `made` is sound and has what OCCT makes of the whole body.
void check_same_body(const TopoDS_Shape& made, const TopoDS_Shape& whole) {
    CHECK(BRepCheck_Analyzer(made).IsValid());
    CHECK(solid_volume(made) == doctest::Approx(solid_volume(whole)).epsilon(1e-12));
    // References to faces and edges count on their order, so that has to be the same too.
    for (const TopAbs_ShapeEnum kind : {TopAbs_FACE, TopAbs_EDGE, TopAbs_VERTEX}) {
        TopTools_IndexedMapOfShape ours, theirs;
        TopExp::MapShapes(made, kind, ours);
        TopExp::MapShapes(whole, kind, theirs);
        REQUIRE(ours.Extent() == theirs.Extent());
        int moved = 0;
        for (int i = 1; i <= ours.Extent(); ++i) {
            Bnd_Box a, b;
            BRepBndLib::AddOptimal(ours(i), a, false, false);
            BRepBndLib::AddOptimal(theirs(i), b, false, false);
            moved += a.CornerMin().Distance(b.CornerMin()) > 1e-6 ||
                     a.CornerMax().Distance(b.CornerMax()) > 1e-6;
        }
        CHECK(moved == 0);
    }
}
}  // namespace

TEST_CASE("a body comes apart at a flat face with many holes and bosses") {
    const TopoDS_Shape plate = many_featured_plate(12, 5);
    const geom::BodyParts parts(plate);
    REQUIRE(parts.features().size() == 49);
    int flat = 0, rest = 0;
    for (std::size_t i = 0; i < parts.faces().size(); ++i) {
        flat += parts.is_flat(i);
        rest += parts.feature_of_face(i) == geom::BodyParts::kRest;
    }
    CHECK(flat == 1);
    CHECK(rest == 6);
    // What is left out is filled in: each piece is a closed solid of the size one can work out.
    const TopoDS_Shape bare = parts.with({}).solid;
    CHECK(BRepCheck_Analyzer(bare).IsValid());
    CHECK(solid_volume(bare) == doctest::Approx(110.0 * 110 * 12).epsilon(1e-12));
    double changed = 0;
    for (int i = 0; i < 49; ++i) {
        const TopoDS_Shape one = parts.with({i}).solid;
        CHECK(BRepCheck_Analyzer(one).IsValid());
        changed += solid_volume(one) - solid_volume(bare);
    }
    CHECK(solid_volume(plate) == doctest::Approx(solid_volume(bare) + changed).epsilon(1e-12));

    CHECK(geom::BodyParts(BRepPrimAPI_MakeBox(10, 10, 10).Shape()).features().empty());
}

TEST_CASE("chamfers on a plate with many holes are those OCCT makes on the whole plate") {
    const TopoDS_Shape plate = many_featured_plate(12, 5);
    std::vector<TopoDS_Edge> picked = many_rims(plate);
    REQUIRE(picked.size() > 30);
    TopTools_IndexedDataMapOfShapeListOfShape edge_faces;
    TopExp::MapShapesAndAncestors(plate, TopAbs_EDGE, TopAbs_FACE, edge_faces);
    double angle = 0, second = 0.4;
    SUBCASE("equal legs") {}
    SUBCASE("two legs") { second = 0.7; }
    SUBCASE("a leg and an angle") { angle = 0.6; }
    SUBCASE("with an outside edge of the plate") {
        for (const auto& [x, y] : {std::pair{55.0, 0.0}, std::pair{110.0, 55.0}}) {
            TopTools_IndexedMapOfShape edges;
            TopExp::MapShapes(plate, TopAbs_EDGE, edges);
            for (int i = 1; i <= edges.Extent(); ++i) {
                const BRepAdaptor_Curve curve(TopoDS::Edge(edges(i)));
                const gp_Pnt mid =
                    curve.Value((curve.FirstParameter() + curve.LastParameter()) / 2);
                if (mid.Distance(gp_Pnt(x, y, 0)) < 1e-6) picked.push_back(TopoDS::Edge(edges(i)));
            }
        }
        REQUIRE(picked.size() == many_rims(plate).size() + 2);
    }

    BRepFilletAPI_MakeChamfer mk(plate);
    for (const TopoDS_Edge& edge : picked) {
        const TopoDS_Face& face = TopoDS::Face(edge_faces.FindFromKey(edge).First());
        if (angle > 0) mk.AddDA(0.4, angle, edge, face);
        else if (second != 0.4) mk.Add(0.4, second, edge, face);
        else mk.Add(0.4, edge);
    }
    mk.Build();
    REQUIRE(mk.IsDone());
    const TopoDS_Shape whole = mk.Shape();

    int dropped = -1;
    geom::OpHistoryScope history(true);
    const TopoDS_Shape made =
        angle > 0 ? geom::chamfer_edges_distance_angle(plate, 0.4, angle, picked, std::nullopt,
                                                       &dropped)
        : second != 0.4 ? geom::chamfer_edges_two_distance(plate, 0.4, second, picked, &dropped)
                        : geom::chamfer_edges(plate, 0.4, picked, &dropped);
    REQUIRE_FALSE(made.IsNull());
    CHECK(dropped == 0);
    check_same_body(made, whole);
    CHECK(geom::op_provenance_encode(plate, made, history.histories()) ==
          geom::op_provenance_encode(plate, whole, mk));
}

TEST_CASE("blends on a plate with many pockets come in the order OCCT gives them") {
    TopoDS_Shape plate = BRepPrimAPI_MakeBox(gp_Pnt(0, 0, -12), 96, 82, 12).Shape();
    for (int i = 0; i < 30; ++i)
        plate = geom::cut(plate, BRepPrimAPI_MakeBox(gp_Pnt(10 + 14 * (i % 6), 10 + 14 * (i / 6), -3),
                                                     6, 4, 4).Shape());
    // The edge of pocket i whose middle is this far from the pocket's.
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(plate, TopAbs_EDGE, edges);
    const auto side = [&](int i, double x, double y, double z) {
        const gp_Pnt at(13 + 14 * (i % 6) + x, 12 + 14 * (i / 6) + y, z);
        for (int e = 1; e <= edges.Extent(); ++e) {
            const BRepAdaptor_Curve curve(TopoDS::Edge(edges(e)));
            if (curve.Value((curve.FirstParameter() + curve.LastParameter()) / 2).Distance(at) < 1e-6)
                return TopoDS::Edge(edges(e));
        }
        FAIL("no such edge");
        return TopoDS_Edge();
    };
    std::vector<TopoDS_Edge> picked;
    for (int i = 0; i < 30; ++i) picked.push_back(side(i, 3, 0, 0));
    SUBCASE("three edges of each") {}
    SUBCASE("all four") {
        for (int i = 30; i-- > 0;) picked.push_back(side(i, -3, 0, 0));
    }
    for (const double y : {2.0, -2.0})
        for (int i = 30; i-- > 0;) picked.push_back(side(i, 0, y, 0));
    SUBCASE("upright edges") {
        picked.clear();
        for (int i = 0; i < 30; ++i) picked.push_back(side(i * 7 % 30, 3, 2, -1.5));
        for (int i = 0; i < 30; ++i) picked.push_back(side(i * 11 % 30, -3, -2, -1.5));
    }

    BRepFilletAPI_MakeChamfer chamfer(plate);
    BRepFilletAPI_MakeFillet fillet(plate);
    for (const TopoDS_Edge& edge : picked) {
        chamfer.Add(0.4, edge);
        fillet.Add(0.4, edge);
    }
    check_same_body(geom::chamfer_edges(plate, 0.4, picked), chamfer.Shape());
    const geom::FilletResult made = geom::fillet_edges(plate, 0.4, picked);
    REQUIRE_MESSAGE(made.failure == geom::FilletFailure::none, made.reason);
    check_same_body(made.shape, fillet.Shape());
}

TEST_CASE("fillets on a plate with many holes are those OCCT makes on the whole plate") {
    const TopoDS_Shape plate = many_featured_plate(12, 5);
    const std::vector<TopoDS_Edge> picked = many_rims(plate);
    BRepFilletAPI_MakeFillet mk(plate);
    for (const TopoDS_Edge& edge : picked) mk.Add(0.4, edge);
    mk.Build();
    REQUIRE(mk.IsDone());

    geom::OpHistoryScope history(true);
    const geom::FilletResult made = geom::fillet_edges(plate, 0.4, picked);
    REQUIRE_MESSAGE(made.failure == geom::FilletFailure::none, made.reason);
    CHECK(made.effective_radius == 0.4);
    CHECK(made.probes == 1);
    check_same_body(made.shape, mk.Shape());
    CHECK(geom::op_provenance_encode(plate, made.shape, history.histories()) ==
          geom::op_provenance_encode(plate, mk.Shape(), mk));
}

TEST_CASE("a hole through the wall of a plate with many holes is still found") {
    // The top of a thick plate with its holes on a thinner one, which the deep holes come out of.
    const auto plate = [](double last) {
        const TopoDS_Shape thick = many_featured_plate(40, last);
        const TopoDS_Shape thin = BRepPrimAPI_MakeBox(gp_Pnt(0, 0, -12), 110, 110, 12).Shape();
        const geom::BodyParts holes(thick);
        BRep_Builder builder;
        TopoDS_Shell shell;
        builder.MakeShell(shell);
        const auto level = [](const TopoDS_Shape& face) {
            Bnd_Box box;
            BRepBndLib::Add(face, box);
            return box.CornerMax().Z() - box.CornerMin().Z() < 1e-3 && box.CornerMax().Z() > -1;
        };
        for (TopExp_Explorer ex(thin, TopAbs_FACE); ex.More(); ex.Next()) {
            if (!level(ex.Current())) {
                builder.Add(shell, ex.Current());
                continue;
            }
            const TopoDS_Shape top = ex.Current().Oriented(TopAbs_FORWARD);
            TopoDS_Shape pierced = top.EmptyCopied();
            for (TopoDS_Iterator it(top); it.More(); it.Next()) builder.Add(pierced, it.Value());
            for (std::size_t i = 0; i < holes.faces().size(); ++i) {
                if (!holes.is_flat(i)) continue;
                const TopoDS_Face face = TopoDS::Face(holes.faces()[i].Oriented(TopAbs_FORWARD));
                const TopoDS_Wire outer = BRepTools::OuterWire(face);
                for (TopoDS_Iterator it(face); it.More(); it.Next())
                    if (!it.Value().IsSame(outer)) builder.Add(pierced, it.Value());
            }
            builder.Add(shell, pierced.Oriented(ex.Current().Orientation()));
        }
        for (std::size_t i = 0; i < holes.faces().size(); ++i)
            if (holes.feature_of_face(i) != geom::BodyParts::kRest)
                builder.Add(shell, holes.faces()[i]);
        shell.Closed(Standard_True);
        TopoDS_Solid solid;
        builder.MakeSolid(solid);
        builder.Add(solid, shell);
        return solid;
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    const TopoDS_Shape good = plate(5), bad = plate(11);
    REQUIRE(geom::BodyParts(good).features().size() == 49);
    REQUIRE(geom::BodyParts(bad).features().size() == 49);
    CHECK(geom::check_self_intersection(good, deadline).status == geom::SelfCheckStatus::clear);

    const geom::SelfCheckResult found = geom::check_self_intersection(bad, deadline);
    const SelfCheckOutcome stock = self_check<BOPAlgo_CheckerSI>(bad, std::chrono::seconds(60));
    REQUIRE(stock.other > 0);
    CHECK(found.status == geom::SelfCheckStatus::interfering);
    CHECK(static_cast<int>(found.found.size()) == stock.other + stock.face_self);

    // Asked about a few faces, it answers for these.
    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(bad, TopAbs_FACE, faces);
    const auto about = [&](const std::function<bool(const Bnd_Box&)>& wanted) {
        geom::FaceFocus focus(static_cast<std::size_t>(faces.Extent()), 0);
        for (int i = 1; i <= faces.Extent(); ++i) {
            Bnd_Box box;
            BRepBndLib::Add(faces(i), box);
            focus[static_cast<std::size_t>(i - 1)] = wanted(box);
        }
        return geom::check_self_intersection(bad, deadline, focus).status;
    };
    CHECK(about([](const Bnd_Box& b) { return b.CornerMax().X() < 60; }) ==
          geom::SelfCheckStatus::clear);
    CHECK(about([](const Bnd_Box& b) { return b.CornerMin().X() > 90; }) ==
          geom::SelfCheckStatus::interfering);
    CHECK(about([](const Bnd_Box& b) { return b.CornerMax().Z() < -11.9; }) ==
          geom::SelfCheckStatus::interfering);
}

TEST_CASE("bores, chamfered holes and rounded rims are meshed with OCCT's nodes and triangles") {
    const auto rims = [](const TopoDS_Shape& body, const auto& wanted) {
        std::vector<TopoDS_Edge> out;
        TopTools_IndexedMapOfShape edges;
        TopExp::MapShapes(body, TopAbs_EDGE, edges);
        for (int i = 1; i <= edges.Extent(); ++i) {
            const BRepAdaptor_Curve curve(TopoDS::Edge(edges(i)));
            if (curve.GetType() == GeomAbs_Circle && curve.Circle().Location().Z() > 9 &&
                wanted(curve.Circle().Location().X()))
                out.push_back(TopoDS::Edge(edges(i)));
        }
        return out;
    };
    // Two holes with rounded rims, two with chamfered ones and a slot that opens to the side.
    TopoDS_Shape body = BRepPrimAPI_MakeBox(80, 30, 10).Shape();
    for (const double x : {10.0, 25.0, 45.0, 60.0})
        body = geom::cut(body, BRepPrimAPI_MakeCylinder(
            gp_Ax2(gp_Pnt(x, 15, -1), gp::DZ()), x < 20 ? 6 : 2.5, 12).Shape());
    body = geom::cut(body, BRepPrimAPI_MakeCylinder(
        gp_Ax2(gp_Pnt(76, -1, 5), gp::DY()), 6, 40).Shape());
    BRepFilletAPI_MakeFillet rounds(body);
    for (const TopoDS_Edge& e : rims(body, [](double x) { return x < 30; })) rounds.Add(0.8, e);
    body = rounds.Shape();
    BRepFilletAPI_MakeChamfer bevels(body);
    for (const TopoDS_Edge& e : rims(body, [](double x) { return x > 40 && x < 70; }))
        bevels.Add(0.8, e);
    body = TopExp_Explorer(bevels.Shape(), TopAbs_SOLID).Current();
    SUBCASE("as it is") {}
    SUBCASE("moved and turned inside out") {
        gp_Trsf turn;
        turn.SetRotation(gp_Ax1(gp_Pnt(3, 4, 5), gp_Dir(1, 2, 3)), 0.7);
        body = body.Moved(turn).Reversed();
    }
    REQUIRE(BRepCheck_Analyzer(body).IsValid());

    const TopoDS_Shape other = BRepBuilderAPI_Copy(body).Shape();
    const geom::DisplayDeflections used = geom::mesh_body(body);
    IMeshTools_Parameters params;
    params.Deflection = used.lin;
    params.Angle = used.ang;
    if (LDBL_MANT_DIG > DBL_MANT_DIG) params.MeshAlgo = IMeshTools_MeshAlgoType_Delabella;
    const BRepMesh_IncrementalMesh theirs(other, params);

    struct FaceMesh {
        std::vector<std::array<long long, 3>> nodes;
        int triangles = 0;
        double volume = 0.0;
    };
    const auto read = [](const TopoDS_Face& face) {
        FaceMesh out;
        TopLoc_Location at;
        const Handle(Poly_Triangulation) mesh = BRep_Tool::Triangulation(face, at);
        REQUIRE_FALSE(mesh.IsNull());
        const auto node = [&](int n) { return mesh->Node(n).Transformed(at.Transformation()); };
        for (int n = 1; n <= mesh->NbNodes(); ++n)
            out.nodes.push_back({std::llround(node(n).X() * 1e6), std::llround(node(n).Y() * 1e6),
                                 std::llround(node(n).Z() * 1e6)});
        std::sort(out.nodes.begin(), out.nodes.end());
        out.triangles = mesh->NbTriangles();
        for (int t = 1; t <= mesh->NbTriangles(); ++t) {
            int a = 0, b = 0, c = 0;
            mesh->Triangle(t).Get(a, b, c);
            out.volume += node(a).XYZ().DotCross(node(b).XYZ(), node(c).XYZ()) / 6;
        }
        return out;
    };
    std::array<int, 3> kinds{};  // bores, cones, tori
    TopExp_Explorer mine(body, TopAbs_FACE), stock(other, TopAbs_FACE);
    for (; mine.More(); mine.Next(), stock.Next()) {
        const auto type = BRepAdaptor_Surface(TopoDS::Face(mine.Current())).GetType();
        if (type == GeomAbs_Plane) continue;
        kinds[0] += type == GeomAbs_Cylinder;
        kinds[1] += type == GeomAbs_Cone;
        kinds[2] += type == GeomAbs_Torus;
        const FaceMesh a = read(TopoDS::Face(mine.Current()));
        const FaceMesh b = read(TopoDS::Face(stock.Current()));
        CHECK(a.nodes == b.nodes);
        CHECK(a.triangles == b.triangles);
        CHECK(a.volume == doctest::Approx(b.volume).epsilon(1e-9));
    }
    CHECK(kinds == std::array<int, 3>{5, 2, 2});
}
