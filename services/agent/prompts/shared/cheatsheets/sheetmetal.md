SHEET METAL (sm_*) — model a constant-thickness folded-metal part the right way: a flat BASE
FLANGE, then walls bent up off its straight edges, folded hems, and Z-jogs, and finally the
developed FLAT BLANK. Every sm_* op yields a watertight solid. This is the RIGHT way to model a
bracket, enclosure, chassis panel, or tray — do NOT approximate bends with stacked boxes.

FEATURE TYPES (params shown with their defaults; required ref in []):
  sm_base_flange   params: thickness (REQUIRED), k_factor (0.45), default_bend_radius (=thickness)
                   refs.profile = [region] — a CLOSED sketch region. Extrudes it to `thickness`
                   AND marks the part as sheet metal (later bends inherit k_factor /
                   default_bend_radius). Do this first; everything else bends off it.
  sm_edge_flange   params: length (20), angle (90, deg), radius (=default_bend_radius),
                   position ("material_inside": the wall's outer face is on the
                   picked edge | "material_outside": its inner face is | "bend_outside": the bend
                   starts at the edge), k_factor, flip (false)
                   refs.edge = the bend line. Adds a real bent wall (bend + flat) of `length`.
  sm_hem           params: length (=5*t, clamped to >=1.5*t; teardrop <=1.7*radius), hem_type ("closed"|"open"|"teardrop"),
                   radius, k_factor, flip ; refs.edge. A 180° (235° teardrop) folded-back hem that
                   stiffens an edge / removes the sharp.
  sm_jog           params: length (20), offset (10), angle (<=90), radius, position, k_factor, flip
                   refs.edge. A Z-shaped two-bend step that offsets the wall by `offset`.
                   position places the riser as it places an edge flange.
  sm_flat_pattern  params/refs: none. REPLACES the running body with its developed flat blank.
                   Save the folded part BEFORE this op if you want both folded and flat versions.

INVOCATION (these features predate the cheatsheets — follow exactly):
  - One doc_apply_ops batch: refer to an earlier op as "$N" (its 0-based index). A SEPARATE batch
    refers to a created feature by its assigned id "fN". Never invent ids.
  - profile ref = [{"kind":"region","sketch":"$0","centroid":[x,y],"hint_index":0}] (a LIST).
  - THE BEND EDGE must be a STRAIGHT edge lying on a THICKNESS face (a face ~thickness wide) — i.e.
    an outline edge at the sheet's top rim (z ~= thickness). refs.edge takes ONE edge, as a query
    or a resolved selector. Give near + count:1 so the query matches exactly one:
      "refs":{"edge":{"of":"edge","surf":"line","near":[x,y,z],"count":1}}

WORKED EXAMPLE — an L-bracket: an 80x50x2 base flange + one 20mm wall bent up 90° on the +X edge,
in one batch. The top face sits at z=2, so the +X rim edge's midpoint is [40,0,2].
[
 {"op":"add_feature","feature":{"type":"sketch","name":"Base","params":{"entities":[],"constraints":[]},"refs":{"plane":"plane.top"}}},
 {"op":"sketch_add_entity","sketch":"$0","entity":{"type":"rectangle","center":[0,0],"width":80,"height":50}},
 {"op":"add_feature","feature":{"type":"sm_base_flange","name":"Flange","params":{"thickness":{"value":2,"expr":null}},"refs":{"profile":[{"kind":"region","sketch":"$0","centroid":[0,0],"hint_index":0}]}}},
 {"op":"add_feature","feature":{"type":"sm_edge_flange","name":"Wall","params":{"length":{"value":20,"expr":null},"angle":{"value":90,"expr":null}},"refs":{"edge":{"of":"edge","surf":"line","near":[40,0,2],"count":1}}}}
]
 (4 separate line entities for the same outline remain valid; rectangle is preferred.)

(Append an sm_flat_pattern op {"op":"add_feature","feature":{"type":"sm_flat_pattern","name":"Flat","params":{}}} to unfold the blank.)

RELIEF AND FLAT EXPORT
  A bend along a whole edge needs no relief. A bend that ends beside sheet it does not bend, or
  beside another bend, needs a notch there: at least one thickness wide, and from the outside
  of the flange at least bend radius + thickness deep. dfm_check(process="sheet_metal") finds
  missing ones and gives the place and size. It also checks bend radius, flange length, holes near
  bends and edges. Run it on the folded part, before sm_flat_pattern.
  There is no dedicated sm_relief feature. Model a dimensioned relief with an editable
  through-cut in the base or wall: create a closed relief sketch and extrude(mode:"cut",
  end:"through_all"), or use a box with mode:"cut" as an editable rectangular notch.
  Requery and inspect the cut and bends. Flat-pattern development refuses detected
  partial-depth planar pockets rather than turning them into through-cuts; do not assume
  every non-planar partial-depth cut across a bend is detected. Inspect the developed
  result before manufacture.
  Add sm_flat_pattern, then call export_flat_dxf(doc_id=..., path="blank.dxf", fmt="dxf")
  or fmt="dwg"; OUTLINE, BEND and CUTS are separate layers. PDF is also supported without
  layers. A missing flat pattern or a legacy display-only cache lacking flat metadata is
  refused rather than silently rebuilt. Then suppress the flat pattern
  ({"op":"set_suppressed","id":"f6","value":true}) so the part is left folded.

3 common mistakes:
1. sm_base_flange must come FIRST — every other sm_* op errors with "part is not sheet metal" until
   a base flange marks the body. profile must be ONE closed sketch region.
2. refs.edge must be exactly one straight edge on a thickness face (the top rim): give the query near
   + count:1, and don't catch the bottom rim.
3. thickness must be small vs the part, and `length`/`radius` must be > 0 — degenerate values error
   loudly (no silent-wrong geometry). render_part() after bends to confirm the walls landed right.

LIMIT (by design, not a bug): a 3rd/4th flange on ADJACENT edges of the same base can fail — once
the first walls land, the shared corner edge no longer spans the full side, and real sheet metal
needs corner relief the builder does not auto-generate. A 1-2-flange channel is the clean limit.
