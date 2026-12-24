"""Modelling notes every agent lane is given, whatever transport it calls tools through.

The MCP server sends them in its instructions and the in-app agent's main chat
appends them to its role prompt, so both describe the same engine conventions.
Anything that names a lane's own transport, limits or recovery tools stays with
that lane.
"""
from __future__ import annotations

GEOMETRY_PITFALLS = (
    'GEOMETRY PITFALLS: box/cylinder primitives are CENTRED on `at` (a cylinder spans '
    "+-height/2 along `axis`); centered:false puts the base at `at`. mode:'cut' "
    'subtracts from the CURRENT (last-built) body unless params.body names the target '
    "feature (on a boss, params.body names the one body to join); read each cut's warning (cut_warnings: removed nothing / split a body / "
    'bore open along its side). Sketch offsets run along the plane normal: plane.front '
    "is -Y, plane.top +Z, plane.right +X (cad_guide('planes')). transform targets "
    "params.body = the owning feature id (f3) or '$N', never b<N>. asm_add_component "
    'at/rotate is a pose (world = R*part + at, degrees), not a fit: '
    'check_interference(members=[...]) the parts you placed; touching pairs are listed '
    "as contacts. Check set_material's density_known before trusting mass. "
)

# Shared by CONVENTIONS (lite MCP instructions, in-app main chat) and the full MCP
# instructions, which spell out their own conventions.
MATERIALS = (
    'MATERIALS: give every part you build a real material for its function as soon as it '
    'has a solid: set_material("6061-T6"|"PETG-CF"|"TPU"|"carbon fiber plate"|"FR-4"|...) '
    'stores the engineering identity and its matching look, so assemblies render true '
    'colours and measure_part/FEA use real properties. A new part only carries a '
    'placeholder 6061 (add_features/save_part/measure_part report material_unset until you '
    'choose). Inside add_features, {"op":"set_material","key":"alu_6061"} takes a registry '
    'key string or null to clear. For custom materials, build the solid first, then call '
    'standalone set_material(material={"name":..., "mass_g":<catalog g>, "color":[r,g,b]}, '
    'doc_id=...). Trust measure_part mass only when mass.mass_known is true. Run FEA without material= '
    "so the solve uses the part's own material; pass one only to compare an alternative.\n"
)

CONVENTIONS = (
    'CONVENTIONS THAT MATTER: prefer STRUCTURED geometry queries such as '
    '{"of":"face","side":"top"} or {"of":"edge","parallel":"z"}; use '
    'query_geometry/describe_part to inspect matches before editing (describe_part on '
    'huge parts returns truncated:true with a partial digest; use get_part). Simple side '
    'words are supported, but prose is not a precise selector. '
    'query_geometry(owner=feature_id) filters raw engine owner_map before geometric '
    'predicates; page with offset/page_size and heed ambiguous_sids. query_adjacency '
    'pages the last body\'s graph with face SIDs; query_geometry({"of_face":"<face '
    'sid>"}) lists the edges of one face; doc_face_edges(body_id, topo_id) returns its '
    'bordering edge IDs. measure_part density is positive g/cm³ up to 25; heed '
    'default-density warnings; body_id selects a body and inertia is about its centre of '
    'mass. measure_between requires one match per target; axis_distance is axis-to-axis, '
    'not clearance; parallel_distance is plane-to-plane for parallel planes and delta is '
    'the X/Y/Z split of the minimum distance. check_symmetry supports custom planes and '
    'body selection. inspect_section rejects target_center; draft_analysis reports '
    'threshold-only results. Build with the feature a person would use (sketch+revolve '
    'for round bodies, loft for blended shapes). Touching sketch endpoints auto-coincide '
    'on every edit, so profiles close on their own. Use measure_between for dimensions '
    'and measure_part for mass and volume. Call render_part() for plain iso. '
    'Use view="grid" for four angles, view="top" with depth="color" for steps, '
    'component_colors=True for assembly or solid body IDs, target= for details or section= for interiors. Use '
    'render_sketch(sketch) for the profile and sketch_health for constraints. If images '
    'are unavailable use describe_part(), describe_sketch() or describe_scene().\n'
    'MODEL INTENT: edit original features, define critical dimensions and relations, and '
    'place structure before dress-ups; prefer meaningful features over minimizing count. '
    'check_model_history(doc_id) reports native history findings; simplify_part(doc_id, '
    'apply=False, refine=False) previews conservative cleanup, and explicit apply=True '
    'commits it. Refine is opt-in, editable and never flattens history '
    "(cad_guide('model_history')).\n"
    + MATERIALS
)
