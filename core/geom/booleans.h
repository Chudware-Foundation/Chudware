// OCCT multi-body boolean operators (C++ port of engine/doc/features/boolean.py's
// op->class core). These are the modeling ops that turn two solids into one: union
// (fuse), difference (cut), and intersection (common). They are what lets a base
// extrude become a real multi-feature part — a block with a bored hole, two welded
// bosses, the shared volume of two stock blanks.
//
// WHY a separate translation unit (not part of features.cpp):
//   features.cpp builds PRIMITIVES (box / prism / revol) from a single profile;
//   booleans.cpp COMBINES finished solids. Keeping them apart mirrors the Python
//   split (extrude.py / revolve.py make solids, boolean.py composes them) and keeps
//   each builder a clean shape->shape (or shape*shape->shape) function that is
//   independently testable.
//
// OP -> OCCT-CLASS MAPPING (must match boolean.py exactly):
//   "combine"   -> BRepAlgoAPI_Fuse   (a ∪ b)
//   "subtract"  -> BRepAlgoAPI_Cut    (a − b, material of a minus b)
//   "intersect" -> BRepAlgoAPI_Common (a ∩ b, shared volume)
//
// ERROR CONTAINMENT: every op checks IsDone() and returns an empty TopoDS_Shape on
// failure rather than throwing — the same discipline as boolean.py (which wraps the
// kernel call so a failure becomes a contained error, never a crash). The caller /
// tessellator handles an empty shape gracefully.
#pragma once

#include <functional>
#include <vector>

#include <Bnd_Box.hxx>
#include <Message_ProgressRange.hxx>
#include <TopTools_MapOfShape.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Face.hxx>

class ShapeUpgrade_UnifySameDomain;

namespace geom {

// Union: a ∪ b (BRepAlgoAPI_Fuse). Welds two solids into one; overlapping volume is
// counted once. Empty shape on kernel failure.
TopoDS_Shape fuse(const TopoDS_Shape& a, const TopoDS_Shape& b);

// Difference: a − b (BRepAlgoAPI_Cut). Removes b's material from a — the bore/pocket
// op (a block minus a cylinder = a drilled hole). Empty shape on kernel failure.
// `outward`: see fuse_unify.
TopoDS_Shape cut(const TopoDS_Shape& a, const TopoDS_Shape& b, bool outward = false);

// Multi-tool union: base ∪ tools[0] ∪ tools[1] ∪ … computed in ONE BOPDS pass
// (BRepAlgoAPI_Fuse with SetArguments/SetTools). MUCH faster than folding the pairwise
// fuse() over a growing accumulator — that re-traverses the whole running result on every
// step (~O(N²) for N tools, the pattern-replication hot path); the multi-argument boolean
// intersects all arguments once. Null tools are skipped; returns `base` if no live tools
// remain, empty shape on kernel failure.
TopoDS_Shape fuse_many(const TopoDS_Shape& base, const std::vector<TopoDS_Shape>& tools);

// One cutting tool from several. Solids that lie apart are only collected in a compound, which
// is what the kernel's fuse makes of them; otherwise this is fuse_many. For tools and records of
// tools only: a fuse may order the faces inside a solid differently.
TopoDS_Shape combine_tools(const std::vector<TopoDS_Shape>& tools);

// Multi-tool difference: base − (tools[0] ∪ tools[1] ∪ …) in ONE pass (BRepAlgoAPI_Cut
// with all tools as Tools). Same O(N²)→O(N)-pass win as fuse_many for a patterned cut.
// Null tools are skipped; returns `base` if no live tools remain, empty on failure.
TopoDS_Shape cut_many(const TopoDS_Shape& base, const std::vector<TopoDS_Shape>& tools);

// Intersection: a ∩ b (BRepAlgoAPI_Common). The volume shared by both solids. Empty
// shape on kernel failure OR when the two solids do not overlap.
TopoDS_Shape common(const TopoDS_Shape& a, const TopoDS_Shape& b);

// a ∩ b, a − b and (optionally) b − a of ONE operand pair from a single shared
// intersection pass (one BOPAlgo_PaveFiller feeding every op). Separate
// BRepAlgoAPI_Common/Cut calls each re-intersect the pair from scratch, and the
// intersection is nearly all of a boolean's cost. `fuzzy` > 0 sets the fuzzy value.
// Each result is null when its op failed (or the intersection did); the inputs are
// never modified. Kernel exceptions propagate to the caller. `progress` can stop the work
// early. The kernel reports no error then, so a caller whose indicator broke must discard
// the result.
struct PairSplit {
    TopoDS_Shape common, a_minus_b, b_minus_a;
};
PairSplit split_pair(const TopoDS_Shape& a, const TopoDS_Shape& b, double fuzzy,
                     bool want_b_minus_a,
                     const Message_ProgressRange& progress = Message_ProgressRange());

// A box that certainly holds `shape`, so a pair whose boxes miss cannot interfere.
// BRepBndLib samples revolved, swept and other free-form surfaces, and its box can end
// inside the real surface. This one bounds each face from its control points or analytic
// extent, and planar, cylindrical, conical and extruded faces from their edges (a
// straight line through any point of such a face meets its boundary on both sides), then
// adds the largest tolerance. Returns false when some geometry cannot be bounded this
// way; the caller must then treat the shape as touching everything.
bool enclosing_box(const TopoDS_Shape& shape, Bnd_Box& box);

// The faces of `shape` that may reach into `box`, as a compound; null when none can.
TopoDS_Shape faces_near(const TopoDS_Shape& shape, const Bnd_Box& box);

// Whether no solid of `tool` reaches into `body`, though they may touch. False when that takes
// more than their boxes to tell.
bool surely_apart(const TopoDS_Shape& body, const TopoDS_Shape& tool);

// Merge co-planar/co-cylindrical adjacent faces sharing a domain into single faces
// (ShapeUpgrade_UnifySameDomain). build123d runs this in its `.clean()` after every
// boolean, so a combine/mirror that welds two flush blocks reports ONE merged face
// instead of two with a seam edge. Returns `s` unchanged on failure (best-effort).
TopoDS_Shape unify_same_domain(const TopoDS_Shape& s);

// The same for `s` = a boolean's result on `target`. `valid` holds bodies already known to pass
// BRepCheck: with it only the faces a step made or may have touched are checked, not the whole
// body before and after every feature. A merged result that passes is added to it.
TopoDS_Shape unify_same_domain(const TopoDS_Shape& s, const TopoDS_Shape& target,
                               TopTools_MapOfShape& valid);

// True when UnifySameDomain certainly has nothing to merge in `s`; false means it may.
bool nothing_to_unify(const TopoDS_Shape& s);

// What BRepCheck_Analyzer(s).IsValid() says, but quick for flat faces with very many holes.
bool brep_valid(const TopoDS_Shape& s);

// Whether BRepCheck finds nothing wrong with any of `faces`. Many are checked side by side.
bool faces_valid(const std::vector<TopoDS_Face>& faces);

// BRepCheck for a boolean's result, skipping the faces it shares with its target: true when
// the solids, the shells and every face not in `target` pass. A face is checked on its own
// boundary only, so if this is true and `target` is valid, `result` is valid. Of a flat face
// with holes, those that `target` has in the same outline are not checked again. False when a
// check fails or the shape is not made of plain solids; run the full check then. A
// cavity whose faces are all in `target` is not checked for its place either, unless another
// solid of the result reaches it.
bool valid_except_shared_faces(const TopoDS_Shape& result, const TopoDS_Shape& target);

// Every UnifySameDomain call must pass its input through keep_unsafe_merges before
// Build(). It keeps two kinds of face out of any merge, both of which break the OCCT 7.9.1
// sources Fedora ships as 7.9.3: faces with degenerated edges (fillet corner patches, see
// is_degenerate_patch), whose merge dereferences a null pcurve and crashes the process,
// and pairs of coaxial periodic faces whose axes run in opposite directions, whose merge
// never returns. KeepShape cannot isolate a face when internal edges are allowed; such a
// caller must skip unification when has_unsafe_merge(input) is true.
bool is_degenerate_patch(const TopoDS_Face& face);
void keep_unsafe_merges(ShapeUpgrade_UnifySameDomain& unify, const TopoDS_Shape& input);
bool has_unsafe_merge(const TopoDS_Shape& input);

// Fuse then UnifySameDomain, skipping the unify pass when the BOP reports no
// section edges. Disjoint / non-touching operands produce an empty
// section-edge list — UnifySameDomain is pure overhead there. Intersecting or
// flush-touching fuses keep the clean() face-merge. Empty on kernel failure.
TopoDS_Shape fuse_unify(const TopoDS_Shape& a, const TopoDS_Shape& b);
// The same, but unify only a raw boolean result that `accept` passes; a refused result comes
// back as it is, not unified. UnifySameDomain on a garbage result that BRepCheck still calls
// valid (a cut into a palm with enclosed voids came back as 3 solids of ~0 volume) can run
// until the process is out of memory, so a caller that can judge the result (its volume)
// checks it first. `warned` is true when the boolean reported warnings: a crossing cut into a
// finger part came back as one solid of 76 of 5841 mm^3 with only a warning to show for it.
// `outward`: both operands are single solids known to have a positive volume, so the kernel
// need not classify them against infinity (a large share of a small cut's time).
using BooleanAccept = std::function<bool(const TopoDS_Shape&, bool warned)>;
// `valid`: see unify_same_domain.
TopoDS_Shape fuse_unify(const TopoDS_Shape& a, const TopoDS_Shape& b, const BooleanAccept& accept,
                       bool outward = false, TopTools_MapOfShape* valid = nullptr);

// Exactly what folding fuse_unify over `parts` in order gives, solids in the same order, but a
// part whose enclosing box misses all the earlier ones joins them without a boolean: a plate's
// hundred hole tools never meet, and each step intersected all the earlier ones again.
// Empty on kernel failure or when a part is null.
TopoDS_Shape fuse_all(const std::vector<TopoDS_Shape>& parts);

// Fuse solids that only touch, sharing a face but no volume (a sweep started from another
// body's end cap). There the exact fuse can misclassify a coincident boundary on curved faces
// and quietly drop part of a solid, so it also tries a fuzzy and a glued fuse. `va` and `vb`
// are the operands' volumes; empty unless a result is valid and holds exactly both, i.e.
// unless they did only touch. Not unified: the faces meeting at the cap differ anyway.
TopoDS_Shape fuse_touching(const TopoDS_Shape& a, const TopoDS_Shape& b, double va, double vb);

// Cut then UnifySameDomain: the feature-level material-removal counterpart of
// fuse_unify, so a flush cut leaves no coplanar seam faces. Empty on kernel failure.
TopoDS_Shape cut_unify(const TopoDS_Shape& a, const TopoDS_Shape& b);
TopoDS_Shape cut_unify(const TopoDS_Shape& a, const TopoDS_Shape& b, const BooleanAccept& accept,
                      bool outward = false, TopTools_MapOfShape* valid = nullptr);

// Keeps a hardware fault in the kernel from ending the process (util/hardware_fault.h).
// Linux: also let OCCT turn one inside its own algorithms into a Standard_Failure.
// OCCT 7.9.3 reads through a null approximation in ProjLib_ComputeApprox on some near-
// tangent face pairs, and with no handler that SIGSEGV killed hostd and every open document
// (on Windows, SEH in chudware_call already recovers). The boolean runs each face-face
// intersection under OCC_CATCH_SIGNALS, and the system OCCT is built with
// OCC_CONVERT_SIGNALS, so with OCCT's handler installed the fault becomes one failed
// intersection and the feature fails with an error. OCCT's handler is installed only on
// signals that still have their default action, and the process's own termination signals
// (SIGINT, SIGTERM, SIGHUP, ...) stay as they were. Idempotent.
void install_kernel_signal_handlers();

}  // namespace geom
