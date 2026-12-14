MIRROR a feature across a plane (make one side, then reflect it).

Op shape: one `add_feature` of type `mirror`. refs.plane = a datum plane
{"kind":"datum","feature":"plane.front"|"plane.top"|"plane.right"} (or a planar model face).
refs.features = the feature ids to reflect (e.g. ["f3"]).

The mirrored feature(s) MUST be earlier features that add or remove a solid — an extrude, hole,
revolve, sweep, loft or primitive, boss or cut. List every one to copy: ["f3","f4"] copies a boss
and the hole through it. Fillets, chamfers and shells cannot be copied; apply them after.

To reflect whole bodies, give refs.bodies instead of refs.features: [{"kind":"body",
"owner_feature":"f2"}], one or several. Each is joined to its reflection; merge:false keeps the
reflections as separate bodies. With neither, the current body is reflected.

Example - mirror an extruded boss f3 across the right datum plane:
[
 {"op":"add_feature","feature":{"type":"mirror","name":"Mirror1","params":{},"refs":{"plane":{"kind":"datum","feature":"plane.right"},"features":["f3"]}}}
]

3 common mistakes:
1. `features` lists EARLIER extrude/cut/hole feature ids, not a sketch and not new geometry.
2. The plane is a datum {"kind":"datum","feature":"plane.right"} (NOT "ref"), or a planar face selector.
3. A mirrored CUT reflects the cut; a mirrored BOSS reflects the boss — mirror the feature, not the body.
