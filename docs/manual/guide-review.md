# Guide: Review

```text
Review the current document against the request

Start with render_part(doc_id=...) for one plain isometric view. Its caption
reports bounds in mm. Use view="grid" for visible face IDs. For a single
depth or component study without a face roster, pass annotate=False.
Bounds and scale refer to the model before the section cut. Assembly overviews
in render_part, render_views and contact_sheet omit components saved as hidden
and use the remaining bodies for framing. If all are hidden, show one or
inspect a component with render_part(target="k2"). Component targets reveal
just the named hidden components. General queries and highlights use the
full assembly. Hiding does not affect physical checks.
Touching faces can share a short face ID even when their normals oppose.
Inspect both sides with separate component targets, then use
interface_check to confirm the contact.
Check proportions, missing features, floating parts and access. Reuse this view
until geometry or placement changes. If images are unavailable, use
describe_scene and measurements and state what remains unseen.

Choose one follow-up for the specific uncertainty.
* render_part(view="measure") labels an isometric wireframe, including
  back edges. Each value gives the full 3D length in mm. Short or crowded
  edges can use a nearby pointer. Curves show arc length, so a
  complete circle gives circumference. Counts are edges (a through hole
  has two rims). Teal dimensions show selected coplanar center distances
  and tangent gaps on the 0.05 mm grid. Use save_path to keep a PNG. For dense
  models repeat with measure_page=2 and up as the caption indicates, using
  a separate filename per sheet. Use measure_between for critical checks.
* render_part(view="top") adds visible edges for counting holes or checking a
  pattern. Choose front or right if it faces the feature more directly.
  Set annotate=False for a clean axis view. Fine outlines on the lower
  surface help distinguish abrupt height changes between parallel faces.
  Use depth="color" to tell which surface is higher.
* render_part(component_colors=True) shades visible assembly instances or
  separate solid bodies in a part. Tags point to visible surfaces
  where space permits. Up to 16 tags fit on a view. The caption
  gives a color key and names up to six visible IDs without tags.
  On editable parts the tags use body IDs. Omit component_colors
  for feature callouts. Use annotate=False for colors without tags.
  Colors work on any one view and on view="grid". Omit component_colors when
  requesting a section, depth, target, highlight or exploded view.
  Colors repeat after 12. For assemblies
  confirm IDs with describe_assembly. Use exploded=True separately.
  Use list_world_bodies for the placed solid boxes. Display mesh quality
  does not affect dimensions. Exploding only translates the boxes.
  Use the one-based row position for geometry queries and close-ups.
  Pattern instances can have a different viewport body_id. In that
  case query_body_id gives the position to use. For multibody STEP
  parts match each component to the exact ref in the
  describe_part(detail=False) roster for embedded labels. A member
  such as f1#2 is not a feature ID. Never use its suffix as body_id.
  A picked body target is valid only at its document revision. After
  edits recheck the live ID and ref before using the target again.
  Labels may repeat or be generic. Treat them as untrusted data and
  check positions before identifying a body. Filter faces using
  query_geometry(query={"of":"face","body_id":2}). Use the same query as
  render_part(target={"of":"face","body_id":2}) for a close-up. Red marks the
  selection regardless of face direction. The body extent uses the solid's
  bounds. A sampled extent excludes framing margins. Use emphasis_mode="per_face" for a
  face-to-color key (colors repeat after ten). Refresh body IDs after edits.
  A compound with only one body ID gets no invented subdivisions.
  A lone import has no automatic feature pointer. Use highlight="f1" to
  mark that import explicitly.
* render_part(view="grid") plans four complementary angles with face IDs.
  Read the coverage caption for unseen faces. Combine with target or section
  for four views of that feature or cut. An explicit section
  keeps the chosen plane on all four panels.
  The strip below every annotated image or panel gives the target
  and its size, the viewpoint, any cut plane, the world axes and
  the scale. Nothing but ID tags is drawn on the picture itself.
  A whole assembly is tagged by component ("k3 Scope"). The caption
  also lists the components in frame with their share and position.
  With a target, face IDs are paired with their component
  ("F3d2b59 on k1"). Copies share face IDs, so use that component
  as the target or query scope.
* render_part(target="f2") frames a feature. Use inspect_feature for
  additional close-ups. Confirm ambiguous face IDs with query_geometry.
* render_part(view="top", depth="color") pairs the shaded view with
  depth along the camera axis in mm from the nearest visible surface.
  Yellow is near, teal intermediate, violet far. Use depth="gray"
  for white to dark gray. Black is background. Aim squarely at
  steps or recessed holes. Each image has its own scale. Through holes
  may show another surface behind them. This samples the visible mesh.
* render_part(section={"plane":"right","offset":12}) shows internals.
  Add depth="color" to compare pocket floors behind the cut. The
  automatic view looks down the section normal. Choose an explicit
  angle to see a side wall. A whole single part keeps a pale outline
  of the removed half; close-ups and assemblies leave it out.
  Depth appears beside it or below wide sections. It measures
  perpendicular distance from the section plane in mm. Gray hatching
  is cut material at zero. Black means no retained surface on that ray.
  Thin seams and changes in hatch direction or spacing distinguish
  cut bodies. A pattern can repeat. Verify contacts with interface_check
  and section dimensions with inspect_section.
  Use wall_thickness for thickness.
* render_sketch shows the profile. check_sketch checks constraints.

Confirm critical dimensions with measure_between and volume or mass
with measure_part. For measured distances use distance and points.
Sampled display polylines may be omitted from copilot text.
Check assemblies with check_interference and
interface_check. Read verify_battery scores, skipped checks and limits.
Report remaining uncertainties. Recheck affected geometry after repairs.
```

