'use strict';
/* Chudware: feature provenance of a SolidWorks part's native Parasolid body (MIT, Chudware;
 * not part of upstream, which is used unmodified).
 *
 *   provenance(parsed) -> {faces:[...], edges:[...]}
 *
 * SolidWorks tags every face of the body it stores with a FACE_ID_2001 attribute whose integer
 * list names the feature that made the face: [tag, featureId, stamp, 0, index, ...]. A face a
 * pattern or mirror copied carries the pattern's record followed by the seed face's record, e.g.
 * [57, 47, stamp, 0, instance, 0, 83, 40, stamp, 0, 5, -1, 0] for instance `instance` of
 * LPattern id 47 over Cut-Extrude id 40. Feature ids are the FeatureManager ids, the same ones
 * swXmlContents/KeyWords lists. `records` splits the list into those [tag, featureId, stamp, 0,
 * index...] groups, outermost (the feature that last made the face) first.
 *
 * Per face: Parasolid node id, surface (type and defining parameters, millimetres), sameSense
 * (true when the outward normal is the surface normal), area (mm^2), a point inside the face and
 * its outward normal, the neighbouring faces (by node id, through shared edges) and the raw
 * FACE_ID_2001 / DOWNSTREAM_FACE_ID integers. Per edge: node id, its two faces, curve type, a
 * point on it (mm: its chord midpoint, or a closed edge's start point) and, for a circle
 * or ellipse, its centre and normal. Coordinates are SolidWorks model space in millimetres.
 */
const Procedural = require('./src/brep/procedural');
const nativeModel = require('./src/brep/native');
const Split = require('./src/brep/split');
const tess = require('./src/brep/tessellate');
const Ev = require('./src/geom/eval');

const MM = 1000;

function attributeLists(parsed) {
  const by = new Map(parsed.nodes.map(n => [n.index, n]));
  const name = def => { const d = by.get(def); const id = d && by.get(d.values.identifier); return id ? id.values.string : null; };
  const out = new Map();  // owner node index -> {FACE_ID_2001:[ints], ...}
  for (const a of parsed.nodes) {
    if (a.type !== 81) continue;  // ATTRIBUTE
    const nm = name(a.values.definition);
    if (nm !== 'FACE_ID_2001' && nm !== 'DOWNSTREAM_FACE_ID' && nm !== 'ATOM_ID_2001') continue;
    const ints = [];
    for (const f of a.values.fields || []) {
      const v = f && by.get(f);
      if (v && v.type === 82 && Array.isArray(v.values.values)) ints.push(...v.values.values);  // INT_VALUES
    }
    if (!out.has(a.values.owner)) out.set(a.values.owner, {});
    out.get(a.values.owner)[nm] = ints;
  }
  return out;
}

// [tag, featureId, stamp, 0, index, ...] groups. The stamp is a Unix time (when the feature was
// made, so groups of one face can carry different stamps); a group starts at positive tag and
// feature values followed by a stamp and a zero.
// (Seconds since 1970: files from 2000 carry ~9.5e8; SolidWorks dates from 1995.)
const isStamp = v => v >= 7.5e8 && v < 2 ** 31;
function records(ints) {
  if (!ints || ints.length < 4) return [];
  const starts = [];
  for (let i = 0; i + 3 < ints.length; i++)
    if (ints[i] > 0 && ints[i + 1] > 0 && isStamp(ints[i + 2]) && ints[i + 3] === 0) { starts.push(i); i += 3; }
  return starts.map((s, k) => {
    const e = k + 1 < starts.length ? starts[k + 1] : ints.length;
    return { tag: ints[s], feature: ints[s + 1], index: ints.slice(s + 4, e) };
  });
}

function surfaceInfo(s) {
  const r = x => +(+x).toFixed(12);
  const mm = v => v && Array.from(v, x => +(x * MM).toFixed(9));
  const dir = v => v && Array.from(v, r);
  switch (s.type) {
    case 'plane': return { type: 'plane', origin: mm(s.p), normal: dir(s.n) };
    case 'cylinder': return { type: 'cylinder', origin: mm(s.p), axis: dir(s.a), radius: r(s.r * MM) };
    case 'cone': return { type: 'cone', origin: mm(s.p), axis: dir(s.a), radius: r(s.r * MM), half_angle: r(s.angle) };
    case 'sphere': return { type: 'sphere', origin: mm(s.c), radius: r(s.r * MM) };
    case 'torus': return { type: 'torus', origin: mm(s.c), axis: dir(s.a), major: r(s.R * MM), minor: r(s.r * MM) };
    case 'blend': return { type: 'blend', range_mm: s.range ? Array.from(s.range, x => r(x * MM)) : null,
      supports: (s.surfaces || []).map(x => x && x.node) };
    default: return { type: s.type };
  }
}

// The model's id of every face -> its node index, so attributes (owned by node index) reach the
// model's faces. node_ids are unique within a body only: as src/brep/native.js does, a repeated
// node_id gets a fresh id above the highest, faces of visible bodies first.
function faceIds(parsed) {
  const byIndex = new Map(parsed.nodes.map(n => [n.index, n]));
  const hidden = new Set(parsed.hidden || []);
  const shellBody = s => s && byIndex.get(s).values.body;
  const bodyOf = n => shellBody(n.values.shell) || shellBody(n.values.front_shell);
  let next = 1;
  for (const n of parsed.nodes) if (n.values && n.values.node_id >= next) next = n.values.node_id + 1;
  const seen = new Set(), out = new Map();
  const faces = parsed.nodes.filter(n => n.type === 14)
    .sort((a, b) => hidden.has(bodyOf(a)) - hidden.has(bodyOf(b)) || a.index - b.index);
  for (const n of faces) {
    const id = seen.has(n.values.node_id) ? next++ : n.values.node_id;
    seen.add(n.values.node_id);
    out.set(id, n.index);
  }
  return out;
}

function provenance(parsed, opts) {
  opts = opts || {};
  const attrs = attributeLists(parsed);
  const M = Procedural.resolve(nativeModel.build(parsed));
  const idToNode = faceIds(parsed);
  let T = null;
  try { T = tess.tessellate(Split.split(M), { tolerance: opts.tolerance || 1e-4 }); } catch (_) { T = null; }
  const triOf = new Map();
  // split.js cuts periodic faces into pieces; a piece names the face it came from in `source`
  if (T) for (const f of T.faces) {
    const key = f.source != null ? f.source : f.id;
    if (!triOf.has(key)) triOf.set(key, []);
    triOf.get(key).push(...f.triangles);
  }
  const edgeFaces = new Map();
  for (const f of M.faces) for (const l of f.loops) for (const co of l.coedges) {
    if (!edgeFaces.has(co.edge)) edgeFaces.set(co.edge, []);
    const list = edgeFaces.get(co.edge);
    if (!list.includes(f.id)) list.push(f.id);
  }
  const faces = M.faces.map(f => {
    const a = attrs.get(idToNode.get(f.id)) || {};
    const out = { id: f.id, surface: surfaceInfo(f.surface), sameSense: f.sameSense,
      records: records(a.FACE_ID_2001), face_id: a.FACE_ID_2001 || null,
      downstream: a.DOWNSTREAM_FACE_ID || null, neighbours: [] };
    const nb = new Set();
    for (const l of f.loops) for (const co of l.coedges) for (const g of edgeFaces.get(co.edge) || []) if (g !== f.id) nb.add(g);
    out.neighbours = [...nb];
    const tris = triOf.get(f.id);
    if (tris && tris.length && T) {
      let area = 0, best = -1, sample = null, normal = null;
      for (const t of tris) {
        const [A, B, C] = t.map(j => T.vertices[j]);
        const u = [B[0] - A[0], B[1] - A[1], B[2] - A[2]], v = [C[0] - A[0], C[1] - A[1], C[2] - A[2]];
        const n = [u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]];
        const ar = Math.hypot(n[0], n[1], n[2]) / 2;
        area += ar;
        if (ar > best) { best = ar; sample = [0, 1, 2].map(k => (A[k] + B[k] + C[k]) / 3 * MM); normal = n.map(x => x / (2 * ar)); }
      }
      out.area_mm2 = +(area * MM * MM).toFixed(9);
      out.sample_mm = sample.map(x => +x.toFixed(9));
      out.normal = normal.map(x => +x.toFixed(12));
    }
    return out;
  });
  const edges = [];
  for (const [id, fs] of edgeFaces) {
    const e = M.edges.get(id);
    let p = null;
    if (e && e.v && e.v[0] != null) { const v0 = M.vertices.get(e.v[0]), v1 = e.v[1] != null ? M.vertices.get(e.v[1]) : null;
      if (v0 && v1) p = v0.p.map((x, k) => (x + v1.p[k]) / 2 * MM); else if (v0) p = v0.p.map(x => x * MM); }
    const c = e && e.curve;
    // A closed edge has no vertex: its curve's start point stands in (a circle's point on its x
    // axis), as SolidWorks reports a closed edge's start (and end) point.
    if (!p && c) {
      try {
        const r = Ev.curveRange(c);
        if (r && isFinite(r[0])) p = Ev.curvePoint(c, r[0]).map(x => x * MM);
      } catch (_) { p = null; }
    }
    const out = { id, faces: fs, curve: c ? c.type : null, midpoint_chord_mm: p && p.map(x => +x.toFixed(9)) };
    if (c && (c.type === 'circle' || c.type === 'ellipse')) {
      out.centre_mm = c.c.map(x => +(x * MM).toFixed(9));
      out.normal = c.n.map(x => +x.toFixed(12));
    }
    edges.push(out);
  }
  return { faces, edges, tessellated: !!T };
}

module.exports = { provenance, records, attributeLists };
