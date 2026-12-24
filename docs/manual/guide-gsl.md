# Guide: Gsl

```text
GEOMETRY-SEMANTICS LAYER — read a part WITHOUT drowning in a flat face dump, and get a
usable read on geometry EVEN WITHOUT VISION (no image, just text).

On a complex/imported part, do NOT page through query_geometry's whole face list. Instead:
  describe_part()        a compact NAMED outline: bbox, the feature groups WITH a placement
                         narrative (which face each feature sits on / touches), repeated
                         face groups, bores/holes and flat faces by side, and revision-scoped
                         face/edge handles. Feature offsets locate the mean face centroid.
                         Use measure_between for a fit. A multibody import lists kept refs and
                         their combined face count. Match refs to list_world_bodies for the
                         individual placements. A pattern such as "6x rotational about +Z" describes
                         the angular spacing of one group's face centroids. The digest gives
                         counts and bbox. Its symmetry field stays null because whole-part
                         symmetry is untested. detail=True adds the
                         structured lists (feature_groups, instances with every sid, bores,
                         planar_caps) for code that walks them.
  describe_sketch(id)    a sketch's plane placement, entity roster (line/circle/arc + dims),
                         constraint roster with driving-dimension values, closed-region count/
                         area, and the DOF (fully/under/over-defined) verdict — the sketch
                         equivalent of describe_part, for reviewing layout before you extrude it.
  sketch_health(id)      the narrated constraint read: WHICH free variables remain (dof in plain
                         words), open chain endpoints, per-entity under/full/over, redundant/
                         conflicting rows with conflicts_with partner ids and removal hints, and
                         `hints` (suggestions, not a plan: relations first, then driving dims).
                         Author geometry + relations + critical dims in the
                         SAME add_features call as the sketch; auto-definition follows explicit
                         intent. Prefer symmetric about axes/centerlines, equal, midpoint and
                         point_on axis over coordinates. Dimension functional sizes/spacings,
                         not every edge; use eq_set expressions/globals across features.
                         A stored dimension literal next to an expression is not its evaluated
                         value; inspect the labelled evaluated value or its unavailability.
                         Open rib/sweep paths are intentional; revolve may close to its axis.
                         Do not delete a partially dependent relation wholesale.
                         suggest_dimension_scheme uses solver free variables and suggests
                         relations before dimensions. Editability findings (repeated values, mirrored
                         offsets, zero location dims) are advisory, not completion blockers.
                         Finish sketch_fully_define -> check_sketch: dof 0 and not pinned_only.
  sketch_probe(sketch, add_constraint=None, set_dim=None, delete_constraint=None)
                         dry-run ONE change on a copy (never mutates the sketch): returns
                         dof_before/dof_after/dof_delta, converged, conflicting, redundant,
                         skipped, conflicts_with, would_over_define. Probe before adding a
                         driving dimension.
  sketch_auto_constrain(id)  stitch near-touching endpoints coincident (apply=True, default) or
                         just propose them (apply=False); each add is rollback-safe (skips any that
                         would conflict) and it reports which chains closed. Runs automatically after
                         edits when doc meta sketch.auto_coincident is on (default).
  sketch_fully_define(id) infer residual editable relations/dimensions (never blanket fix).
                         relations=True, dimensions=True, anchor="origin"|"none", entities=[ids],
                         round=False keeps exact measured values (default snaps to clean increments).
                         add_features runs this with round=False in the same revision after NEW
                         sketches / sketch_add_entity batches; auto_define:false opts out.
                         In add_features ops, use sketch=<feature id>; id is also accepted.
                         Generated constraints are tagged auto:true: driving for solve/DOF,
                         but superseded by explicit relations/dimensions added later. Add your
                         intent dimensions without deleting auto ones first. Editing an auto
                         dimension's value/expression promotes it to explicit; moving its label
                         does not. Read authored_dimensions vs auto_dimensions.
  describe_scene(views)  the TEXT equivalent of render_part/contact_sheet for a model with no
                         vision: per requested view (default front/right/top/iso), which faces
                         face the camera (by sid/surf/side/dims) plus the part bbox — computed
                         from B-rep normals with NO occlusion modeling (says so inline). This is
                         the non-vision self-review step; do it instead of skipping the review.
  inspect_part(target)   CLOSE-UP of a face/edge/feature (plain-word query or feature id fN):
                         the ENGINE frames the target's own bbox, so a 5 mm hole in a 120 mm
                         plate is RENDERED at 5 mm scale, not cropped out of a whole-part shot.
                         view="auto" is the shot planner's single best MEASURED camera (every
                         candidate is measured in the engine); for an internal target that is
                         a SECTION or X-ray through it. The camera always stands outside the
                         part. A view you NAME is cut only when it cannot see the target and a
                         cut would show it; a target that faces away stays hidden and the
                         caption says so (use view="auto").
                         section= (render_part / inspect_part / contact_sheet) is YOUR cut
                         instead: "top"/"front"/"right" (XY/XZ/YZ), {"plane":name,"offset":mm}
                         or {"origin":[x,y,z],"normal":[nx,ny,nz]}, optional "flip":true. The
                         +normal half is removed, the cut face hatched; a datum
                         plane passes through the WORLD ORIGIN unless offset moves it, so for a
                         feature away from the origin give origin+normal through it. The
                         caption names the plane and its area ON THAT SAME PLANE; a bad plane,
                         or section with inspect_part's cutaway=, is an error. Any "Section
                         numbers" in a caption describe the plane the image shows.
  inspect_feature(target) planner close-ups (hero + complementary alternates, a section for
                         anything internal) + whole-part CONTEXT with the target highlighted,
                         plus describe_part excerpt + dims. Use when the grid is ambiguous.
  render_views(views?)   the planner's 7 complementary views (or a custom view list, e.g. the
                         6-ortho+iso drawing set). target= frames every tile on a feature,
                         sid/query, or world point [x,y,z] / {"point":[x,y,z],"radius":mm}.
                         A point only sets the framing (radius is what the image shows);
                         highlight= separately selects geometry. render_part(target=point)
                         picks a camera that sees the point, or cuts through it when it is
                         enclosed, and names the nearest surface.
  look_around(target)    N close-ups of one target tiled (n_views 1-8; more is an ERROR, not a
                         clamp): the planner's complementary set by default (ranked=False for an
                         even orbit), each labelled with how much of the target it shows. Tiles
                         that fail to render are reported in the caption ("N of M ... failed")
                         for every multi-tile render tool; the call errors only if all fail.
  Every emphasis render paints the target's EXACT visible faces (shading kept so curvature
                         still reads), desaturates the rest, and reports measured coverage —
                         a camera that cannot see the target SAYS so instead of showing a blank.
  hover(sid)             expand ONE face/edge by the sid describe_part / query_geometry gave —
                         its full card (surf, side, signed normal, concavity bore/boss, radius).
  query_adjacency()      the face-adjacency graph: which faces touch, and whether each shared
                         edge is a CONVEX outside-corner or a CONCAVE inside/pocket edge. This is
                         how you reason about "the edge between the top and front face".
                         Faces carry sid; edges carry between_sids. Pages use offset/page_size
                         and next_offset; the graph covers the last body. doc_face_edges(body_id,
                         topo_id) pages the body-local edge IDs bordering a queried face.

Every query_geometry/describe_part match now also carries: `side` (top/bottom/left/right/front/
back), `normal` (SIGNED outward dir — unlike the unsigned `axis`), `concavity` (bore vs boss),
`radius`, `axis_point` (cylinder/cone: a point ON the axis — `centroid` is off-axis on a fillet),
torus faces (sweep bends) `major_radius`/`minor_radius`/`torus_axis`/`torus_center` (bend
radius, tube radius, bend axis, bend centre — their `radius`/`axis` stay null), and a
revision-scoped `sid`. Requery after geometry changes; a stale SID is never retargeted.
add_features returns `changes` readback, but volume and its delta are approximate display
statistics, and no delta is reported without a revision-correct baseline. bore_faces_delta
counts cylindrical bore faces, not physical holes. body_count counts physical solids;
logical_member_count counts compiled entries. `changes.bbox_mm` is the whole part's size.
Separate newly introduced warnings from old ones. `overlap_warnings` lists only feature
pairs whose pre-boolean tools make one feature moot (concern: boss_removed, cut_filled,
boss_redundant, cut_redundant); ordinary boss/cut overlaps are expected and only
check_feature_overlap lists them. `attachment_warnings` flags floating, edge-touching and
overhanging features; a foot wider than its support on opposite sides (a cap on a shaft
end, a knuckle across a link end) is a head, not an overhang. `model_history` shows warning lines once each and counts info-level suggestions
(info_findings). complete describes the analysis. shown_findings and findings_truncated
describe the reply. check_model_history has them all. ops_file= reads the ops list from a JSON
file inside the fs_read project root instead of inline ops.
add_features(..., redundant="keep") (or "redundant":"keep" on one primitive) keeps a boss that
lies inside existing material as a warning, so a CSG-style recipe's overlapping segments do
not fail the batch or detach the rest of a chain. A cut that removes nothing but overlaps
another body names that body: give the cut body:"<id>".
inspect_native_files(paths, ops_file=...) compares each saved .step+ with that recipe
(recipe_match: matches, recipe_features, file_features, missing, extra) to find parts saved
from an older recipe without opening them. In an external MCP session, if workspace_status
shows the wrong project_dir, set_project(path="/abs/folder") sets this session's project
folder. It survives reload_server and leaves other sessions unchanged. The app uses its
workspace folder.
```

