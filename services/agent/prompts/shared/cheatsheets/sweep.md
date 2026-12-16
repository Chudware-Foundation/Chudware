SWEEP a closed profile sketch along a path (pipe, rail, handle, gasket).

Op shape: one `add_feature` of type `sweep`. params: `mode` ("boss"). refs.profile = [a region
selector for the CLOSED cross-section sketch]. refs.path = one path from an earlier step.
Use a sketch (an open line/arc/spline trace is valid), a helix or spiral, a 3D sketch chain,
or one body edge. For an edge, pass the full edge selector from doc_query including owner_feature,
or a query matching exactly one edge. The nearer endpoint starts the sweep. An optional single
guide in refs.guides takes a different curve or edge.

Selectors: region = {"kind":"region","sketch":"<id>","centroid":[x,y],"hint_index":0}.
Use the same selector shape for a 2D path sketch. A 3D sketch with multiple chains needs a
zero-based wire index, e.g. {"kind":"datum","feature":"f2","wire":0}.

Keep the profile sketch on a plane whose normal points ALONG the start of the path (e.g. profile on
"plane.right", path on "plane.top") so the section sweeps perpendicular to the path.

Example - sweep a circle profile (f1, on plane.right) along an L-path (f2, on plane.top):
[
 {"op":"add_feature","feature":{"type":"sweep","name":"Pipe","params":{"mode":"boss"},"refs":{"profile":[{"kind":"region","sketch":"f1","centroid":[0,0],"hint_index":0}],"path":{"kind":"region","sketch":"f2","centroid":[20,0],"hint_index":0}}}}
]

3 common mistakes:
1. The PROFILE must be a closed loop; an intentional open PATH need not be closed. Closed
   3D sketch wires are also valid paths; use cad_guide("sketch3d") for their refs.
2. profile is an ARRAY of selectors; path is a SINGLE selector.
3. Orient the profile plane across the path's start direction, or the sweep self-intersects.
