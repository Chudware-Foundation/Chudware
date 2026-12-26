# Contract: AICM v1 — tessellation + overlay binary format

> One format for everything the viewport draws: B-rep tessellation with picking metadata,
> Evaluate scalar overlays, FEA results, CFD streamlines. Unknown chunks are skipped (forward
> compatible). Golden fixture: `fixtures/box.aicm` (+ generator `fixtures/make_box_aicm.py`,
> byte-stable). Python writer: `services/sim/tessellate.py`. C++ reader: `host/src/render/aicm_loader`.

## 1. Encoding rules

- **Little-endian, packed** (no alignment padding). `f32` = IEEE 754 single. `u8/u16/u32/u64`
  unsigned. Strings: `u16 byte_len` + UTF-8 bytes (no terminator).
- File header: `4 bytes magic "AICM"` · `u32 version = 1` · `u32 chunk_count`.
- Chunk header: `4 bytes fourcc` · `u64 payload_len` · payload.
- `FACE`/`EDGE`/`VERT` chunks bind to the **most recent preceding `BODY`** chunk.
- Readers MUST skip unknown fourccs using `payload_len`.

## 2. Chunks

### `BODY` — one renderable body
```
u32 body_id          // stable within one rebuild only
str name             // "Body1", "sketch:f3" for sketch-region pseudo-bodies
f32 color[3]         // 0..1 sRGB
u32 n_verts
u32 n_tris
f32 pos[3*n_verts]
f32 nrm[3*n_verts]   // per-vertex, face-orientation corrected
u32 idx[3*n_tris]    // CCW outward winding
```

### `FACE` — picking ranges over the body's triangles
```
u32 n_faces
repeat n_faces:
  u32 face_id        // OCP TopExp face-map index (stable within rebuild)
  u32 first_tri      // triangles are written grouped per face → contiguous ranges
  u32 tri_count
  u8  surf_type      // 0 plane, 1 cylinder, 2 cone, 3 sphere, 4 torus, 5 bspline, 6 other
```

### `EDGE` — feature/boundary edge polylines
```
u32 n_edges
repeat n_edges:
  u32 edge_id        // OCP TopExp edge-map index
  u32 first_pt       // index into the pts array below
  u32 pt_count
  u8  curve_type     // 0 line, 1 circle, 2 ellipse, 3 bspline, 4 other
u32 total_pts
f32 pts[3*total_pts]
```

### `VERT` — B-rep vertices (endpoint picking)
```
u32 n
repeat n: { u32 vertex_id; f32 xyz[3] }
```

### `SCLR` — per-vertex scalar field (overlays: draft, thickness, curvature, von Mises, FoS, |v|)
```
u32 body_id          // must match a BODY in this file
str name             // "von_mises", "thickness", …
f32 vmin, f32 vmax   // legend range (may differ from data extremes for clamped maps)
u32 n                // == that BODY's n_verts
f32 v[n]             // NaN = no data (render neutral)
```

### `DISP` — per-vertex displacement (FEA deformed shape)
```
u32 body_id
f32 scale_hint       // suggested display multiplier for unit visual deformation
u32 n
f32 vec[3*n]
```

### `LINS` — polyline set (streamlines, section curves)
```
str name
u32 n_lines
u32 pts_per_line[n_lines]
u32 total_pts        // == sum(pts_per_line)
f32 pts[3*total_pts]
u8  has_scalar       // 0|1
f32 s[total_pts]     // present iff has_scalar (e.g. speed for streamline coloring)
```

## 3. Producer requirements

- Triangles MUST be grouped per face so `FACE` ranges are contiguous (the per-face OCP
  triangulations make this natural).
- Normals via `BRepLib_ToolTriangulatedShape.ComputeNormals_s`, flipped (with winding) for
  `TopAbs_REVERSED` faces.
- Edge polylines via `BRep_Tool.PolygonOnTriangulation_s` against an adjacent face's
  triangulation (`TopExp.MapShapesAndAncestors_s`); fallback `GCPnts_TangentialDeflection`.
- Sketch profile regions are exported as a pseudo-body named `"sketch:<feature-id>"` whose FACE
  entries use `face_id = region hint_index` (pickable as extrude/revolve profiles).

## 4. Golden fixture

`fixtures/box.aicm`: 20×10×6 box centered at origin. 24 verts (4/face × 6 faces, axis-aligned
normals), 12 tris, 12 edges (2-pt polylines), 8 B-rep vertices, face order −X,+X,−Y,+Y,−Z,+Z,
ids 1…; body_id 1, name "Body1", color (0.71, 0.76, 0.82). The generator is deterministic;
tests regenerate and byte-compare against the committed file. The C++ loader test parses the same
file and asserts counts/ranges.

## 5. Optional appearance regions (`APRG`)

Assembly components retain one `BODY` and unchanged picking topology while inheriting
different appearances from their source solids. An optional `APRG` chunk binds to an
already emitted body by ID:

```
u32 body_id
u32 region_count
repeat region_count:
  u32 first_face     // inclusive stable 1-based FACE.face_id
  u32 face_count     // positive count of consecutive face IDs
  f32 color[3]       // finite 0..1 sRGB
  f32 metallic       // finite 0..1
  f32 roughness      // finite 0..1
```

Each record is 28 bytes. Regions MUST be non-overlapping, refer only to existing
face IDs, and contain finite appearance values in the stated ranges. Readers MUST
reject truncated or invalid region records. Uncovered faces use the BODY appearance.
Files without APRG retain the existing whole-body appearance; older readers skip
APRG using its payload length. Producers MUST NOT change body IDs, face IDs, or
triangle topology to convey appearance. Explicit assembly appearance overrides
take precedence over inherited source appearance. Diagnostic tint and scalar-field
overlays remain distinct display modes, not authored material colors.

## 6. Instanced bodies (`PROT`, `INST`) — additive

An assembly that places one part many times stores that part's mesh once. The mesh is a
*prototype* in the part's own frame; each placement is an *instance* that names a prototype
and carries the rigid transform to world coordinates. A reader presents every instance as
an ordinary body, exactly as if a `BODY`/`FACE`/`EDGE`/`VERT` group had been written for it
with the transform already applied.

### `PROT` — one prototype mesh
```
u32 prototype_id     // unique among the file's PROT chunks; a separate space from body ids
chunk BODY           // complete chunks (fourcc · u64 payload_len · payload), in this order
chunk FACE
chunk EDGE
chunk VERT
```
The four nested chunks use the encodings of §2 and bind to each other as there. They are
counted by the `PROT` payload length only, not by the header `chunk_count`. The nested
`BODY`'s `body_id`, `name`, `color` and material trailer are unused. A prototype is not
drawn by itself.

### `INST` — one placed body
```
u32 body_id
str name
f32 color[3]         // 0..1 sRGB
f32 metallic
f32 roughness
u32 prototype_id     // a PROT earlier in the file
f64 m[12]            // row-major 3x4: world = R * local + t, rows (R | t)
```
`m` MUST be finite and rigid (a rotation and a translation: no scale, no mirror). Positions,
edge points and B-rep vertices are transformed by `m`; normals by its rotation. Face, edge
and vertex ids, triangle ranges and winding are the prototype's. An `APRG` chunk binds to an
instance through its `body_id` as it does to a `BODY`.

Rules:

- A producer MUST write a body that is scaled or mirrored as an ordinary `BODY` group.
  Instanced and ordinary bodies may be mixed in one file; body order is chunk order.
- Readers MUST reject a `PROT` whose payload is not exactly those four chunks, a duplicate
  `prototype_id`, an `INST` naming a prototype that has not appeared, a non-finite
  transform, and `FACE`/`EDGE`/`VERT` chunks that follow an `INST` without a `BODY`.
- A file's expanded size is no longer bounded by its byte length. A reader that cannot
  hold the expanded mesh MUST fail the load, not show part of it.
- A reader that predates this section skips both chunks and so shows none of the
  instanced bodies. A producer therefore writes them only where the reader is known to
  understand them: the live handoff inside one build, and a `.step+` `cache.aicm` gated by
  `cache.json` `assembly_appearance: 2` ([stepplus.md](stepplus.md) §42). Part documents,
  overlays and the golden fixture are unchanged.

## 7. Result surfaces: `SEGS` lines and several shapes per body — additive (2026-12-22)

A simulation result is drawn on the solver's own boundary mesh, which has no B-rep edges.

### `SEGS` — line segments on a body's vertices
```
u32 body_id          // a BODY earlier in this file
str name             // "outline": sharp and open edges; "elements": edges of the solver's elements
u32 n                // number of segments
u32 v[2*n]           // vertex indices of that BODY
```
Segments index vertices, not points, so they move with a `DISP` shape. Readers MUST reject a
truncated chunk and an index outside the body, and skip names they do not know.

A vertex on a sharp edge is written once per side of the edge, with equal position, scalar and
displacement and its own normal.

**Several shapes.** A body may carry several `DISP` chunks. When it has as many `DISP` as `SCLR`
chunks, the k-th `DISP` belongs to the k-th `SCLR` (a modal study writes `mode_amplitude`,
`mode_amplitude_2`, ... and one shape for each; buckling writes `buckling_mode`, ...; 1 is the
point that moves most). In every
other case the first `DISP` belongs to all scalars. A reader that predates this section shows the
first shape for every field.

**Points that run in ellipses** (2026-12-26). `DSPQ` has the payload of `DISP`: the same shape a quarter of a swing later, for a
part that turns while it vibrates. There is one for each `DISP`, in their order, or none. At the angle `a` of the swing a vertex
stands at `vec_DISP * cos a + vec_DSPQ * sin a` from its place, and the scalar is the longest such distance. A reader that does
not know `DSPQ` skips it and shows the `DISP`.

**States over time.** A scalar named `<field>@<seconds>` is `<field>` at that time of a transient
run (`temperature@2.5`), in the same units. States are written in time order; a reader plays them
and does not offer them as fields of their own.
