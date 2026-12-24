REVOLVE a sketch region about an axis into a solid of revolution.

Op shape: one `add_feature` of type `revolve`. params: `mode` ("boss"|"cut"), `angle` (dim, default 360). refs.profile = [region selector], refs.axis = the line to turn about. The axis must NOT cross the profile interior.

refs.axis takes any one of:
- "axis.x" / "axis.y" / "axis.z" - through the world origin.
- {"axis":[1,0,0],"point":[0,0,63]} - any line: a direction and a world point on it.
- {"kind":"sketch_entity","sketch":"$0","entity":"e5"} - a straight line of a sketch (construction or not, the profile sketch or another). It follows that sketch when you edit it. A bare sketch id works when the sketch has one line, or one construction line.
- "f3" - an `axis` datum feature, or {"of":"edge",...} - one straight edge of the current body.

A region selector: {"kind":"region","sketch":"<sketch id>","centroid":[x,y],"hint_index":0}.

Example A - revolve sketch f1's region a full 360 about world Z:
[
 {"op":"add_feature","feature":{"type":"revolve","name":"Revolve1","params":{"mode":"boss","angle":{"value":360,"expr":null}},"refs":{"profile":[{"kind":"region","sketch":"f1","centroid":[10,0],"hint_index":0}],"axis":"axis.z"}}}
]

Example B - revolve 180 degrees (half) about line e5 of the same sketch:
[
 {"op":"add_feature","feature":{"type":"revolve","name":"Half","params":{"mode":"boss","angle":{"value":180,"expr":null}},"refs":{"profile":[{"kind":"region","sketch":"f1","centroid":[10,0],"hint_index":0}],"axis":{"kind":"sketch_entity","sketch":"f1","entity":"e5"}}}}
]

3 common mistakes:
1. The axis may touch the edge of the profile region but must not pass through its inside, or the revolve fails. It must also lie IN the sketch's plane: revolving about a plane's own NORMAL sweeps nothing and is rejected as zero-volume. Sketch on `plane.top` for `axis.x`, `plane.right` for `axis.y`, `plane.front` for `axis.z`.
2. `angle` is a dim object; 360 makes a full body, smaller angles make a wedge.
3. profile is an ARRAY of selectors; axis is ONE value, not an array.

SOLID vs HOLLOW (vase / nozzle / tube / bottle):
- A profile that TOUCHES THE AXIS at both ends (points at radius 0) revolves into a CLOSED,
  SOLID body that comes to a pole at each end (like a sphere or a spinning top) - one continuous
  freeform face, NO flat end caps and NO internal cavity. That is why shell then "finds no flat
  faces" - there are none. Use this only when you actually want a solid blob.
- For a HOLLOW revolved body, sketch the WALL cross-section as a closed loop that stays OFF the
  axis: an inner-wall curve + an outer-wall curve (a few mm apart) closed by a short line at each
  end, with the whole loop offset from the axis (min radius > 0). Revolve that 360 deg and you get
  a true tube/nozzle open at both ends - no shell needed. (Reserve `shell` for prismatic solids;
  it does NOT work on revolved/lofted bodies - build the wall into the profile instead.)
