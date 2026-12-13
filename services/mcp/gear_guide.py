"""cad_guide('spur_gear'): a worked involute spur gear the agent runs as is.

Left to derive the flank themselves, agents shipped slanted slots and called them teeth.
"""

SPUR_GEAR_CODE = '''
def spur_gear_ops(module, teeth, width, bore=0, key_width=0, key_depth=0,
                  hub_diameter=0, hub_length=0, pressure_angle=20, backlash=0):
    """add_features ops: gear axis = Z, faces at z=0 and z=width, one tooth GAP centred on +X.
    A hub stands on the z=width face; bore and keyway run through it.
    key_depth is measured from the bore wall; backlash is the gap widening at the pitch circle."""
    from math import acos, cos, degrees, pi, radians, sin, tan
    if teeth < 6:
        raise ValueError("needs at least 6 teeth")
    pa = radians(pressure_angle)
    pitch = module * teeth / 2
    tip, root, base = pitch + module, pitch - 1.25 * module, pitch * cos(pa)
    inv = lambda a: tan(a) - a
    def half_gap(r):  # angle from the gap's centre line to the flank at radius r
        at = acos(min(1.0, base / r))
        return pi / (2 * teeth) - inv(pa) + inv(at) + backlash / (2 * pitch)
    at = lambda r, a: [r * cos(a), r * sin(a)]
    start = max(base, root)
    # points crowd towards the base circle, where the involute bends most
    flank = [at(r, half_gap(r)) for r in (start + (tip - start) * (i / 8) ** 2 for i in range(9))]
    foot = at(root, half_gap(start))  # below the base circle the flank runs straight to the root
    over = at(tip + module, half_gap(tip))  # cut past the blank's rim
    flip = lambda p: [p[0], -p[1]]
    line = lambda a, b: {"type": "line", "p1": a, "p2": b}
    below = root < base
    sweep = degrees(half_gap(start))
    # once around the gap: in along the lower flank, across the root, out along the upper one
    entities = [line(flip(over), flip(flank[-1])),
                {"type": "spline", "points": [flip(p) for p in flank[::-1]]},
                *([line(flip(flank[0]), flip(foot))] if below else []),
                {"type": "arc", "center": [0, 0], "radius": root,
                 "start": -sweep, "end": sweep, "ccw": True},
                *([line(foot, flank[0])] if below else []),
                {"type": "spline", "points": flank},
                line(flank[-1], over), line(over, flip(over))]
    for i, entity in enumerate(entities, 1):
        entity["id"] = f"e{i}"
    ends = lambda e: ("p1", "p2") if e["type"] == "line" else ("start", "end")
    joints = [{"id": f"c{i + 1}", "type": "coincident",
               "refs": [f"{a['id']}.{ends(a)[1]}", f"{b['id']}.{ends(b)[0]}"]}
              for i, (a, b) in enumerate(zip(entities, entities[1:] + entities[:1]))]
    feature = lambda **f: {"op": "add_feature", "feature": f}
    ops = [
        feature(type="cylinder", name="Gear blank", mode="new", at=[0, 0, 0], centered=False,
                params={"radius": tip, "height": width}),
        feature(type="sketch", name="Tooth gap", refs={"plane": "plane.top"},
                params={"entities": entities, "constraints": joints}),
        feature(type="extrude", name="Cut one gap",
                params={"mode": "cut", "end": "blind", "depth": width},
                refs={"profile": [{"kind": "region", "sketch": "$1",
                                   "centroid": [(root + tip) / 2, 0]}]}),
        feature(type="circular_pattern", name="Teeth", params={"count": teeth, "angle": 360},
                refs={"features": ["$2"], "axis": {"kind": "datum", "feature": "axis.z"}}),
    ]
    through = width + (hub_length if hub_diameter else 0)
    if hub_diameter:
        ops.append(feature(type="cylinder", name="Hub", mode="boss", at=[0, 0, width],
                           centered=False,
                           params={"radius": hub_diameter / 2, "height": hub_length}))
    if bore:
        ops.append(feature(type="cylinder", name="Bore", mode="cut", at=[0, 0, 0], centered=False,
                           params={"radius": bore / 2, "height": through}))
    if key_width:
        reach = bore / 2 + key_depth
        ops.append(feature(type="box", name="Keyway", mode="cut", at=[0, -key_width / 2, 0],
                           centered=False,
                           params={"length": reach, "width": key_width, "height": through}))
    return ops
'''

SPUR_GEAR_GUIDE = f"""
SPUR GEAR - a correct involute gear from one add_features batch

There is no gear feature. Run this code as is (Eval, or any Python) and pass its ops to
add_features; do not re-derive the tooth shape. Tip diameter = module*(teeth+2).

```python
{SPUR_GEAR_CODE.strip()}

ops = spur_gear_ops(module=2, teeth=20, width=10, bore=8, key_width=3, key_depth=1.4)
```

Then new_part, add_features(doc_id, ops), and LOOK at render_part from the top: teeth stand
radially, are symmetric and taper towards the tip. A wrong profile still passes validity checks.

Keyway depth for common DIN 6885 bores (hub side, from the bore wall): 6-8 mm bore 2 wide/1.0
deep, 8-10 mm 3/1.4, 10-12 mm 4/1.8, 12-17 mm 5/2.3, 17-22 mm 6/2.8, 22-30 mm 8/3.3.
Hub: pass hub_diameter and hub_length, also when adding one later (insert it with reorder_feature before Bore, and lengthen both cuts): it must come
before Bore and Keyway in the history or they will not cut through it. A hub wider than the root
diameter module*(teeth-2.5) runs into the teeth.
A meshing pair has the same module and pressure angle and centres module*(z1+z2)/2 apart along X.
This gear has a gap on +X; its partner there needs a tooth on -X, so turn the partner by 180/z2
degrees when z2 is even, and not at all when it is odd. Give printed pairs backlash of 0.1-0.2 mm.
Fewer than 17 teeth at 20 degrees would be undercut by a real hob; this profile is not, so check
such a pair for interference. Strength: cad_guide('gear_check').
"""
