// Kernel-aware pick resolution — the bridge between the OCCT-free selector algorithm
// (doc/selectors.{h,cpp}) and a LIVE B-rep body (a TopoDS_Shape). C++ port of the
// edge/face/vertex resolution core of engine/doc/features/dress.py
// (_resolve_with_hint_fallback + _resolve_edges + _nearest_by_centroid).
//
// WHY this layer exists (the two-stage resolution it implements):
//   describe_edges(shape) enumerates one descriptor PER INCIDENT FACE — a box yields
//   24 edge descriptors for its 12 unique edges, each unique edge appearing twice with
//   IDENTICAL geometry. A plain resolve() therefore DANGLES on any solid edge: the two
//   identical duplicates co-rank, so the margin rule (refuse to guess on symmetric
//   ambiguity) fires with margin == 0. dress.py works around this with a two-stage
//   resolution we port verbatim:
//     STAGE 1 — resolve_with_hint_fallback: when resolve() dangles with a "margin"
//       reason AND the best score < 0.35 (resolve()'s acceptance bound), the reference
//       is geometrically close (often just duplicate explorer occurrences of the same
//       edge), so re-score the same-kind (owner-filtered, fallback-to-all) candidates,
//       sort by (score, hint_index), and accept the best (preferring a hint_index match)
//       provided its score < 0.35.
//     STAGE 2 — map the resolved describe-space descriptor's centroid to the NEAREST
//       UNIQUE edge of the body (TopExp::MapShapes de-dup + BRepGProp linear centroid)
//       within tol = max(bbox_diag, 1.0) * 1e-3. The describe-space index lives in the
//       WIDER 24-occurrence space and must NOT index the de-duplicated edge list, so we
//       map by centroid distance (the unique edge is the SAME geometric entity, so it
//       coincides essentially exactly; anything beyond tol means the pick landed on
//       geometry no unique edge reproduces — reported as dangling).
//
// The nearest-unique-subshape helper is generic over a TopAbs_ShapeEnum so a later
// increment (A4/A5, faces) can reuse it for face picks.
#pragma once

#include <array>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>

#include "doc/selectors.h"

namespace chudware::doc {

// Bounding-box diagonal of `shape` (Bnd_Box + BRepBndLib::Add; sqrt(dx^2+dy^2+dz^2)),
// used to normalise selector centroid distances. Returns 1.0 for a degenerate box
// (diag <= 1e-12), matching dress.py::_bbox_diag.
double bbox_diag(const TopoDS_Shape& shape);

// Resolve a single selector against `infos` with the hint_index fallback (exact port
// of dress.py::_resolve_with_hint_fallback). Returns the accepted descriptor's
// TopoInfo.index, or nullopt when the selector still dangles.
std::optional<int> resolve_with_hint_fallback(const nlohmann::json& sel,
                                              const std::vector<TopoInfo>& infos,
                                              double diag);

// The result of resolving a list of edge selectors against a body: the unique edges
// that resolved, plus one human-readable reason string per dangling selector.
struct EdgePicks {
    std::vector<TopoDS_Edge> edges;
    std::vector<std::string> dangling;  // "edges[i]: <reason>" (mirrors dress.py)
};

// Resolve edge selectors against `shape`. `selectors` may be a single selector object
// or a json array of them. Per selector: describe_edges(shape) -> resolve_with_hint_
// fallback -> nearest-unique-edge mapping (see header note). Dangling reasons are
// accumulated under the slot name "edges".
EdgePicks resolve_edge_picks(const TopoDS_Shape& shape, const nlohmann::json& selectors);

// One element of a fillet/chamfer `edges` ref slot, resolved to the unique edges it names.
struct EdgeRefElement {
    std::vector<TopoDS_Edge> edges;  // empty when the element named no edge on `shape`
    std::string error;               // why it named none (empty on success)
};

// Resolve an `edges` ref slot — one selector/query object, or a list that may MIX geometry
// queries and pick selectors — against `shape` exactly as the feature compiler does (queries
// through resolve_geom_query; the plain pick selectors together through resolve_edge_picks'
// one-to-one assignment; identical selectors are one pick), but keep WHICH element named WHICH
// edges, so a caller can show and edit them one by one. A query may name many edges
// ({"of":"edge","parallel":"z"}); a pick selector names one. Result is index-aligned with the
// slot's elements (a single object is one element).
std::vector<EdgeRefElement> resolve_edge_ref_elements(const TopoDS_Shape& shape,
                                                      const nlohmann::json& edges_ref);

// World-space polyline of one edge for display: two points for a line, an angular/chord
// deflection sampling for any other curve. A closed edge drops its repeated last point and
// sets `closed`. Empty `points` when the edge has no curve (degenerate).
struct EdgePolyline {
    std::vector<std::array<double, 3>> points;
    bool closed = false;
};
EdgePolyline sample_edge_polyline(const TopoDS_Edge& edge, double chord_mm = 0.05);

// The result of resolving a list of face selectors against a body: the unique faces
// that resolved, plus one human-readable reason string per dangling selector.
struct FacePicks {
    std::vector<TopoDS_Face> faces;
    std::vector<std::string> dangling;  // "<slot>[i]: <reason>"
};

// Resolve face selectors against `shape` — the FACE counterpart of resolve_edge_picks
// (the mirror feature's plane comes from a picked planar face). Per selector:
// describe_faces(shape) -> resolve_with_hint_fallback -> nearest-unique-face mapping
// (reusing the generic centroid-mapping helper with TopAbs_FACE). Unlike edges, a
// solid's faces enumerate ONCE each (describe_faces is already de-duplicated), so the
// hint fallback is rarely needed, but the path is identical for robustness. Dangling
// reasons are accumulated under the given `slot` name (e.g. "plane[0]: <reason>").
FacePicks resolve_face_picks(const TopoDS_Shape& shape, const nlohmann::json& selectors,
                             const std::string& slot = "faces");

// --------------------------------------------------------------------------- geom query
// Semantic geometry query — how an AGENT (which cannot click a viewport) names geometry
// on an EXISTING body, so it can fillet/chamfer/shell/probe human-made parts the same
// way a human picks. Resolves a query object into concrete UNIQUE sub-shapes.
//
// The vocabulary is built for a model with little spatial sense: every predicate accepts
// the plain WORD a person would use as well as the precise form. Words are case-insensitive
// and desugar to the primitive below, so full capability is preserved.
//
// Schema (all predicates AND-combine; absent/empty => ALL sub-shapes of `of`):
//   of            "edge" | "face"                       (required)
//   surf          type filter. faces: "flat" (= plane) | "round"/"curved" (= ANY non-planar
//                 face: cylinder|cone|sphere|torus|bspline) | the everyday curved words
//                 cylindrical/conical/spherical/toroidal | the exact kernel name
//                 (plane|cylinder|cone|sphere|torus). edges: "straight" (= line) |
//                 "round"/"curved" (= ANY non-line edge: circle|ellipse|bspline) |
//                 line|circle|ellipse|bspline.
//   parallel      [x,y,z] OR axis word "x"|"y"|"z"|"vertical" — edge direction / face normal
//                 parallel to this axis (|dot|~1). parallel:"z" = the vertical edges. An
//                 edge's direction is the way it RUNS, so a circle is parallel to nothing.
//   perpendicular [x,y,z] OR axis word — |dot|~0; a circle is perpendicular to its own axis
//                 only (perpendicular:"z" = the level edges, rims of upright holes included)
//   normal        [x,y,z] OR side word — faces whose OUTWARD normal points that way (signed,
//                 so normal:[0,0,1] is every up-facing face, never a down-facing one)
//   axis          the same direction test on the surface/circle axis (circles included)
//   radius        number — round faces/edges of this radius (1e-3 mm)
//                 normal/axis/radius are ignored on a readback object (it carries sid/centroid).
//   side          direction WORD "top"|"bottom"|"left"|"right"|"front"|"back" (also up/down)
//                 OR signed axis "+x"|"-x"|"+y"|"-y"|"+z"|"-z" — keep only the sub-shapes at
//                 the EXTREME centroid along that direction. Word->axis matches the named
//                 views: top=+z, bottom=-z, right=+x, left=-x, front=-y, back=+y.
//   pick          "largest"|"smallest" (faces, by area) or "longest"|"shortest" (edges, by
//                 length) — keep the extreme-measure set. OR "inner"|"outer" (also bore/
//                 innermost/outermost) — keep the min/max-RADIUS round face(s)/edge(s), the
//                 plain way to tell coaxial geometry apart (tube inner vs outer wall, bore vs
//                 rim). Ties co-rank, so a symmetric body keeps the opposite pair; add
//                 count:1 or a side to force one. When the body has NO round faces/edges,
//                 inner/outer return an EMPTY result (0 matches) — not an error.
//   near          [x,y,z]   keep the nearest `count` (default 1). Distance = min(point -> the
//                 trimmed sub-shape geometry, point -> its centroid), so a point ON the entity
//                 or AT its reported centroid both score 0; ties (1e-4 mm / 1e-6 rel) go to the
//                 nearer centroid, then MapShapes order (contracts/selectors.md).
//   count         int       cap the result size
//   index         [i,...]   keep these ordinals of the filtered set
//
// Examples:  {"of":"edge"}                           -> every edge (fillet/chamfer all)
//            {"of":"edge","parallel":"z"}            -> the vertical edges (corner rounds)
//            {"of":"edge","side":"top"}              -> the top edges / top rim
//            {"of":"face","side":"top"}              -> the top face
//            {"of":"face","surf":"round"}            -> every non-planar face (cyl/cone/sphere/torus/bspline)
//            {"of":"face","surf":"round","pick":"outer"} -> the OUTER wall of a tube
//            {"of":"face","pick":"largest"}          -> the biggest face(s)
//            {"of":"edge","near":[20,0,5],"count":1} -> the edge nearest a point
//   within        [[body,topo],...]  restrict the candidates to those elements, where each pair
//                 is the (body ordinal, per-body 1-based TopExp index) join key every doc_query
//                 match carries. Only doc_query resolves it (it owns the body numbering);
//                 every other caller gets an error rather than a silently ignored key.
struct QueryGeometry;
struct QueryPicks {
    std::vector<TopoDS_Edge> edges;
    std::vector<TopoDS_Face> faces;
    nlohmann::json selectors = nlohmann::json::array();  // make_selector per match (introspection)
    // sid -> how many elements of the queried kind in the WHOLE shape carry it, for every
    // returned match whose sid is shared (>= 2). A sid is a 24-bit geometry hash, so identical
    // assembly instances and the occasional collision share one; the caller must not bind it.
    std::map<std::string, int> shared_sids;
    int passed_over = 0;  // faces level with the one that `side` took, left out because they are smaller
    std::string error;  // non-empty => malformed query; no geometry touched
    std::shared_ptr<const QueryGeometry> measured;  // every element of the queried kind
};
// Lazy per-body data for consecutive viewport picks. Face enumeration stays
// in explorer order. Edges and vertices use the tessellator's unique order.
struct PickCache {
    TopoDS_Shape root;
    std::optional<Eigen::Vector3d> center;
    std::vector<TopoDS_Shape> edges, vertices;
};

// Kept per document for doc_query and doc_face_wires, under the document lock. Filtering,
// sorting, ambiguity reporting and selector construction always run per request.
struct QueryCache {
    std::shared_ptr<const QueryGeometry> faces, edges;
};

// Measure several shapes at once, one cache per shape: a single body rarely has enough faces to
// share out. A shape the kernel cannot measure stays empty, so that its own query reports why.
std::vector<QueryCache> measure_query_shapes(const std::vector<TopoDS_Shape>& shapes, bool want_face);

// Whole-document queries may rebuild the wrapper around unchanged bodies.
bool same_query_shape(const TopoDS_Shape& a, const TopoDS_Shape& b);

// `admitted`, when non-null, is the set of 0-based unique-sub-shape indices (the `index` of
// the whole-shape TopExp::MapShapes map) the query may consider — doc_query derives it from
// `within`. A query that carries `within` without `admitted` is an error.
QueryPicks resolve_geom_query(const TopoDS_Shape& shape, const nlohmann::json& query,
                              const std::set<int>* admitted = nullptr,
                              bool collect_shared_sids = false, QueryCache* cache = nullptr);

// The centroid of the first face that doc_query names `sid`, or nullopt when none does.
std::optional<Eigen::Vector3d> face_sid_centroid(const TopoDS_Shape& shape, const std::string& sid,
                                                 QueryCache& cache);

// What closes or opens the two ends of each bore: (body geometry, 1-based face) -> low end, high
// end, empty until found. It does not depend on where the body is, so the placed copies of a
// part share it, and finding it takes most of the time.
using BoreEnds = std::map<std::pair<Handle(TopoDS_TShape), int>, std::array<std::string, 2>>;

// Add read-only, world-space finite cylinder and annular-seat evidence to selected
// face rows. Unsupported or ambiguous trim/topology is reported as unknown.
// `picks` come from resolve_geom_query on the same shape.
// `ends` carries the bore ends from one body or query to the next.
void add_fastener_geometry(const TopoDS_Shape& shape, QueryPicks& picks, BoreEnds* ends = nullptr);

// True if `v` is a geometry-query object (a json object carrying "of", or kind=="query").
// Feature compilers use this to branch a query payload vs an explicit pick selector.
bool is_geom_query(const nlohmann::json& v);

// Canonical geometry-query grammar tail, appended to EVERY error that rejects a value in a
// query / selector slot. A model that guessed one key wrong has no other way to discover the
// vocabulary, so the message must carry the whole shape rather than the one offending field.
// Single definition on purpose: doc/picks.cpp (query resolution) and doc/validate.cpp
// (document validation) both emit it, and two copies would silently drift apart.
constexpr const char* kQueryGrammar =
    " | query keys: of(face|edge, default face), side(top|bottom|left|right|front|back|"
    "+x|-x|+y|-y|+z|-z), surf, parallel, perpendicular, normal, axis, radius, pick, near, "
    "count, index, owner_feature (doc_query only). Example: "
    "{\"of\":\"face\",\"side\":\"top\"}. For a free-text description call describe_part / "
    "hover(sid) instead.";
// Return every key the engine does not understand, sorted for deterministic diagnostics.
// Non-object values have no query keys and return an empty vector.
std::vector<std::string> unknown_query_keys(const nlohmann::json& q);

// Format a teaching rejection for unknown query keys and append kQueryGrammar.
std::string unknown_query_keys_error(const std::string& where,
                                     const std::vector<std::string>& keys);

}  // namespace chudware::doc
