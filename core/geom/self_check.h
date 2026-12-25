// Whether a body's own faces, edges and vertices run into each other.
//
// OCCT's check (BOPAlgo_CheckerSI) intersects every pair of nearby faces. Where a B-spline
// patch made by a fillet runs smoothly into a curved face, the two surfaces touch along the
// whole shared edge, and OCCT's walk along that contact can stall for minutes or never end: a
// 0.75 mm floor fillet of an enclosure against the 1 mm root fillet of a standoff ran over five
// minutes. The stall depends on which way the patch's parameters run. Reversing one or both of
// them leaves the point set unchanged and clears the pair in 0.1 s, but no fixed choice works:
// in that same enclosure one patch stalls only as built, and five others only with both
// reversed. The call cannot be interrupted either. So for a body with such patches the check
// runs in the shape-build worker, a process that can be thrown away, and when it has not
// finished after a moment the worker times each pair of faces, turns the patches of those that
// stall, and checks the whole body again with the patches turned that way.
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <BOPAlgo_CheckerSI.hxx>
#include <TopAbs_ShapeEnum.hxx>
#include <TopTools_DataMapOfShapeShape.hxx>
#include <TopTools_MapOfShape.hxx>
#include <TopoDS_Shape.hxx>

namespace geom {

// Whether a BOPAlgo_CheckerSI self-intersection check of `shape` should run in parallel.
// Parallel mode gives every thread its own intersection context, so on small analytic bodies
// it is slower than serial. Much larger bodies still gain, and so does any body with two or
// more freeform (B-spline, Bezier, offset, swept) faces: their edge/face intersections dominate
// the check, and in parallel it took 35-65% less time on blended parts of 20-60 faces.
bool self_check_parallel(const TopoDS_Shape& shape);

// Which parameter directions of a B-spline patch are reversed: bit 0 is U, bit 1 is V.
using PatchTurn = std::uint8_t;

// The faces a check is about: one entry per face of the body, in TopExp::MapShapes order. A
// focused check intersects only the pairs of sub-shapes in which one is a focused face or an
// edge or vertex of one, and checks only focused faces against themselves; empty means the
// whole body.
using FaceFocus = std::vector<char>;

// The faces of `result` that `source` does not share: the ones an operation on `source` made or
// changed. Every other face of `result` is a face of `source`, so any interference between two
// of them was there before the operation.
FaceFocus changed_faces(const TopoDS_Shape& result, const TopoDS_Shape& source);

// BOPAlgo_CheckerSI with three changes, none of which changes what it looks for.
//
// The per-face pass: OCCT checks a B-spline face against itself by meshing it and walking
// from every pair of touching mesh triangles. Where a boundary row of poles collapses to one
// point (the corner patch of a fillet that meets two others), the mesh triangles along that
// row coincide, and OCCT walks from each coincident pair along the singular edge: one 1.3 mm²
// corner patch of a part took 40-180 s to clear here, while the whole body checked in 2 s.
// Such a face is checked with the same OCCT intersector on the same surface, with its U
// direction reversed and then with its V direction reversed. Over the face's parameter box,
// which is the domain that pass uses, that is the same point set and self-intersection locus
// without the coincident triangles, and the face is rejected if either one finds a curve or
// point. If either one fails to finish, the face gets OCCT's own check.
//
// The face-against-face pass: the check runs on a copy of the argument in which patches sit on
// reversed surfaces (the same point set; pcurves turned with them, and every edge keeps its
// use in the shell). By default that is each patch with a collapsed row, reversed in U: a
// 1.5 mm corner patch against the fillet it runs into took 62 s on OCCT 7.9.3 and 0.2 s so.
//
// The pairs: OCCT intersects every two sub-shapes whose boxes overlap. Those whose convex hulls
// are further apart than their tolerances reach are left out.
class SelfIntersectionChecker : public BOPAlgo_CheckerSI {
public:
    // Replaces the default choice. One entry per face of the argument, in
    // TopExp::MapShapes order; entries of faces that cannot be turned are ignored.
    void SetPatchTurns(std::vector<PatchTurn> turns) { turns_ = std::move(turns); }
    // Restricts the check to `focus` (see FaceFocus); one ignored unless it has an entry per face.
    void SetFocus(FaceFocus focus) { focus_faces_ = std::move(focus); }
    void Perform(const Message_ProgressRange& range = Message_ProgressRange()) override;

protected:
    void Init(const Message_ProgressRange& range) override;

private:
    std::vector<PatchTurn> turns_;
    FaceFocus focus_faces_;
    bool focused_ = false;
    TopTools_MapOfShape focus_;  // focused faces of the checked copy, their edges and vertices
    // `originals` maps each substituted face to the argument's face.
    void check_face_self_intersection(const Message_ProgressRange& range,
                                      const TopTools_DataMapOfShapeShape& originals);
};

enum class SelfCheckStatus {
    clear,
    interfering,
    incomplete,  // the deadline passed first
    failed       // OCCT could not finish; `error` says why
};

// Two sub-shapes of the body that interfere, by kind and bounding-box centre.
struct SelfInterference {
    TopAbs_ShapeEnum first = TopAbs_SHAPE, second = TopAbs_SHAPE;
    std::array<double, 3> first_at{}, second_at{};
};

struct SelfCheckResult {
    SelfCheckStatus status = SelfCheckStatus::failed;
    std::vector<SelfInterference> found;
    std::string error;
};

// The complete check (level 9, non-destructive) of one body, or with `focus` only of the
// focused faces against the whole body. Bodies with B-spline patches are checked in the
// shape-build worker where it is available, so `deadline` holds even when OCCT stalls; other
// bodies, and those checked without a worker, are checked here, where the deadline takes effect
// between pairs of sub-shapes.
SelfCheckResult check_self_intersection(const TopoDS_Shape& shape,
                                        std::chrono::steady_clock::time_point deadline,
                                        const FaceFocus& focus = {});

// For the shape-build worker, whose process ends with its one answer: check_self_intersection
// may leave stalled threads behind, so the process must end without waiting for them.
void allow_abandoned_self_checks();

// A result as the worker sends it to its parent. decode returns false for anything that
// encode did not write.
std::string encode_self_check(const SelfCheckResult& result);
bool decode_self_check(const std::string& text, SelfCheckResult& result);

}  // namespace geom
