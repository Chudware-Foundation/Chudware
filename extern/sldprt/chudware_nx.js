'use strict';
/*
 * Chudware-local reader for Siemens NX part files (.prt), next to chudware_driver.js.
 *
 * An NX .prt (NX 8 and later) is an SPLMSSTR stream archive; older parts (Unigraphics, NX 1-7) are
 * OLE2 compound files whose UG_PART, JT and ExternalReferences streams play the same roles. The
 * model stream holds the part's geometry as Parasolid neutral-binary transmits, the same transmit
 * format src/parasolid/xt.js reads for SolidWorks, zlib-compressed since NX 3 or so and stored
 * as is before that:
 *
 *   ": TRANSMIT FILE (partition) ..."  the whole partition: every body NX keeps for the part
 *   ": TRANSMIT FILE (deltas) ..."     undo history (not read)
 *   ": TRANSMIT FILE created by ..."   plain part transmits (cached sheet/solid copies)
 *
 * The first transmit is preceded by Parasolid's plain-text header; text header + inflated
 * transmit is an ordinary .x_b. Parts saved before NX kept a partition store keep each body as
 * a part transmit of its own, so with no partition every distinct solid part transmit is read. An assembly .prt holds no Parasolid data: its components are
 * other .prt files named in /Root/UG_PART/ExternalReferences (an EXTREFSTREAM), placed by
 * 4x4 frames inside UG_PART. NX's lightweight display data (/Root/FastLoad/JT) gives each
 * shown body's surface area, which is used here as an independent check on what was read.
 *
 * Layouts follow the public notes of nx2parasolid (MIT, docs/FORMAT.md) and cadmpeg (CC BY 4.0,
 * docs/formats/siemens_nx.md §2, §9.1 and "Assembly placement frames"); no code is copied.
 */
const fs = require('fs');
const zlib = require('zlib');
const ole = require('./src/container/ole');

const MAX_INFLATE = 512 * 1024 * 1024;
const MAGIC = Buffer.from('SPLMSSTR', 'latin1');
const UG_PART = '/Root/UG_PART/UG_PART';
const EXTREFS = '/Root/UG_PART/ExternalReferences';
const FASTLOAD_JT = '/Root/FastLoad/JT';
const PS_HEADER = Buffer.from('**ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz', 'latin1');
// A part transmit NX stores without a text header of its own gets a minimal one naming its
// schema (xt.js reads the schema from the binary body; the header only has to be well formed).
const GENERIC_HEADER = (sch) => Buffer.from(
  '**ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz**************************\n' +
  '**PARASOLID !"#$%&\'()*+,-./:;<=>?@[\\]^_`{|}~0123456789**************************\n' +
  '**PART1;\nMC=^_;\nMC_MODEL=^_;\nMC_ID=^_;\nOS=^_;\nOS_RELEASE=^_;\nFRU=^_;\nAPPL=chudware;\n' +
  'SITE=^_;\nUSER=^_;\nFORMAT=binary;\nGUISE=transmit;\nKEY=part_file;\nFILE=^_;\nDATE=^_;\n' +
  '**PART2;\nSCH=' + sch + ';\nUSFLD_SIZE=0;\n**PART3;\n' +
  '**END_OF_HEADER*****************************************************************\n', 'latin1');

// Parasolid BODY.body_type: 1 solid, 2 wire, 3 sheet, 4 acorn (points), 6 general.
const SOLID = 1, SHEET = 3;

const OLE_MAGIC = Buffer.from('d0cf11e0a1b11ae1', 'hex');
// Older parts' OLE2 stream names, mapped onto the SPLMSSTR names the rest of this file uses.
const OLE_NAMES = { UG_PART, JT: FASTLOAD_JT, ExternalReferences: EXTREFS };

function isNX(bytes) {
  return bytes.length >= 8 && bytes.subarray(0, 8).equals(MAGIC);
}

// The streams of an OLE2 part (UG NX 1-7), under their SPLMSSTR names.
function oleDirectory(bytes) {
  const c = ole.read(bytes), out = {};
  for (const e of c.entries) {
    if (e.type !== 2 || !OLE_NAMES[e.name] || out[OLE_NAMES[e.name]]) continue;
    out[OLE_NAMES[e.name]] = Buffer.from(c.stream(e));
  }
  if (!out[UG_PART])
    throw Error('not an NX part file: an OLE2 file without a UG_PART stream (a Creo/Pro/ENGINEER or ' +
      'other .prt is not read here)');
  return out;
}

// The stream directory: u32le name length, "/Root/..." name, u64le offset, u64le length.
function directory(bytes) {
  if (bytes.length >= 8 && bytes.subarray(0, 8).equals(OLE_MAGIC)) return oleDirectory(bytes);
  if (!isNX(bytes)) throw Error('not an NX part file (no SPLMSSTR or OLE2 signature)');
  let pos = bytes.indexOf('/Root/', 0, 'latin1') - 4;
  if (pos < 8) throw Error('NX part file has no stream directory');
  const out = {};
  while (pos + 4 <= bytes.length) {
    const n = bytes.readUInt32LE(pos);
    if (n === 0 || n > 512 || pos + 4 + n + 16 > bytes.length) break;
    const name = bytes.toString('latin1', pos + 4, pos + 4 + n);
    if (!name.startsWith('/Root/')) break;
    const off = Number(bytes.readBigUInt64LE(pos + 4 + n));
    const len = Number(bytes.readBigUInt64LE(pos + 12 + n));
    pos += 4 + n + 16;
    if (off + len > bytes.length) continue;  // directory-only entries carry no data
    out[name] = bytes.subarray(off, off + len);
  }
  if (!Object.keys(out).length) throw Error('NX part file has an empty stream directory');
  return out;
}

// Every complete zlib stream in `blob` (header 78 01/5E/9C/DA), in order, without overlaps.
function* zlibStreams(blob) {
  let pos = 0;
  for (let s = blob.indexOf(0x78, 0); s >= 0 && s + 2 <= blob.length; s = blob.indexOf(0x78, s + 1)) {
    if (s < pos) continue;
    const f = blob[s + 1];
    if (f !== 0x01 && f !== 0x5e && f !== 0x9c && f !== 0xda) continue;
    let res;
    try { res = zlib.inflateSync(blob.subarray(s), { maxOutputLength: MAX_INFLATE, info: true }); }
    catch (_) { continue; }
    const used = res.engine.bytesWritten;
    pos = s + used;
    yield { offset: s, used, payload: res.buffer };
    s = pos - 1;
  }
}

const isTransmit = p => p.length >= 7 && p[0] === 0x50 && p[1] === 0x53 && p[2] === 0 && p[3] === 0 && p[4] === 0;

// A transmit stored uncompressed has no length of its own: it ends two bytes after its terminator
// node, so it is parsed once to find that end (xt reports the content past it as trailing).
function storedTransmit(ug, at, xt) {
  const p = ug.subarray(at);
  const r = xt.parse(p, true);
  const m = /^trailing content at (\d+)$/.exec(r.error || '');
  if (!r.terminated || !m) return r.error ? null : p;
  for (const end of [Number(m[1]) + 2, Number(m[1])])
    if (end <= p.length && !xt.parse(p.subarray(0, end), true).error) return p.subarray(0, end);
  return null;
}

// The Parasolid transmits in UG_PART: {kind, title, schema, data} with data a complete .x_b.
function transmits(ug) {
  let own = null, stored = false;
  const hs = ug.indexOf(PS_HEADER);
  if (hs >= 0) {
    const end = ug.indexOf('**END_OF_HEADER', hs, 'latin1');
    const nl = end >= 0 ? ug.indexOf(0x0a, end) : -1;
    if (nl < 0) throw Error('NX part: Parasolid text header is not terminated');
    own = ug.subarray(hs, nl + 1);
    // Unigraphics and early NX store transmits as is ("PS\0\0"), later ones zlib-compressed.
    stored = isTransmit(ug.subarray(nl + 1, nl + 8));
    if (!stored && !ug.subarray(nl + 1, nl + 6).includes(0x78))
      throw Error('NX part: the data after the Parasolid header is neither a transmit nor zlib (the model data may be encrypted)');
  }
  const payloads = [];
  if (stored) {
    const xt = require('./src/parasolid/xt');
    for (let at = ug.indexOf('PS\0\0\0', 0, 'latin1'); at >= 0; at = ug.indexOf('PS\0\0\0', at + 1, 'latin1')) {
      const p = storedTransmit(ug, at, xt);
      if (p) { payloads.push(p); at += p.length - 1; }
    }
  } else {
    for (const z of zlibStreams(ug)) payloads.push(z.payload);
  }
  const out = [];
  for (const p of payloads) {
    if (!isTransmit(p)) continue;
    const tl = p[5], title = p.toString('latin1', 6, 6 + tl);
    const kl = p.length >= 10 + tl ? p.readUInt32BE(6 + tl) : 0;
    const schema = kl > 0 && kl < 128 ? p.toString('latin1', 10 + tl, 10 + tl + kl) : '';
    const short = schema.split('_').slice(0, 3).join('_');
    const header = own && short && own.includes(short, 0, 'latin1') ? own : GENERIC_HEADER(short || 'SCH_0_0');
    const kind = title.includes('(partition)') ? 'partition' : title.includes('(deltas)') ? 'deltas' : 'part';
    out.push({ kind, title: title.replace(/^:\s*/, ''), schema, data: Buffer.concat([header, p]) });
  }
  return out;
}

// Surface areas (mm^2) of the shapes NX displays: JT Tri-Strip Set Shape nodes, GUID
// 10dd1077-2ac8-11d1-9b6b-0080c7bb5997 (bytes_le 7710dd10...), area f32 m^2 at payload 64.
function displayAreas(jt) {
  const out = [];
  if (!jt || !jt.length) return out;
  const guid = Buffer.from('7710dd10c82ad1119b6b0080c7bb5997', 'hex');
  for (const z of zlibStreams(jt)) {
    const x = z.payload;
    for (let p = 0; p + 21 <= x.length;) {
      const len = x.readInt32LE(p);
      if (len <= 0 || p + 4 + len > x.length) break;
      if (x.subarray(p + 4, p + 20).equals(guid) && len - 17 >= 68) {
        const area = x.readFloatLE(p + 21 + 64) * 1e6;
        if (area > 0 && Number.isFinite(area)) out.push(area);
      }
      p += 4 + len;
    }
  }
  return out;
}

function bodyCensus(parsed) {
  const owner = new Map();  // face index -> body index
  const shells = new Map(parsed.nodes.filter(n => n.type === 13).map(n => [n.index, n.values.body]));
  for (const f of parsed.nodes.filter(n => n.type === 14))
    owner.set(f.index, shells.get(f.values.shell) ?? shells.get(f.values.front_shell));
  return parsed.nodes.filter(n => n.type === 12).map(b => ({
    index: b.index,
    type: b.values.body_type,
    faces: [...owner.values()].filter(v => v === b.index).length,
  }));
}

// The vertex box of each body (to 0.1 um) with its type and face count: two part transmits with
// the same signature hold the same body.
function signatures(parsed) {
  const by = new Map(parsed.nodes.map(n => [n.index, n]));
  const shellBody = new Map(parsed.nodes.filter(n => n.type === 13).map(n => [n.index, n.values.body]));
  const faceBody = new Map(parsed.nodes.filter(n => n.type === 14).map(f =>
    [f.index, shellBody.get(f.values.shell) ?? shellBody.get(f.values.front_shell)]));
  const loopBody = new Map(parsed.nodes.filter(n => n.type === 15).map(l => [l.index, faceBody.get(l.values.face)]));
  const box = new Map();
  for (const fin of parsed.nodes.filter(n => n.type === 17)) {
    const b = loopBody.get(fin.values.loop), v = by.get(fin.values.vertex), pt = v && by.get(v.values.point);
    if (b === undefined || !pt || !pt.values.pvec) continue;
    if (!box.has(b)) box.set(b, [Infinity, Infinity, Infinity, -Infinity, -Infinity, -Infinity]);
    const q = box.get(b);
    for (let k = 0; k < 3; k++) { q[k] = Math.min(q[k], pt.values.pvec[k]); q[k + 3] = Math.max(q[k + 3], pt.values.pvec[k]); }
  }
  return new Map(bodyCensus(parsed).map(b => [b.index,
    [b.type, b.faces, (box.get(b.index) || []).map(x => Math.round(x * 1e7)).join(',')].join('|')]));
}

// Several parse results as one, as src/parasolid/partition.js merges SolidWorks LocalBodies:
// each later one's node indices, pointers and node_ids move past the previous maximum.
function merge(parts) {
  const out = { ...parts[0], nodes: [...parts[0].nodes], unresolved: [...parts[0].unresolved] };
  for (const q of parts.slice(1)) {
    const off = out.nodes.reduce((m, n) => Math.max(m, n.index), 0), sh = i => (i ? i + off : i);
    const idOff = out.nodes.reduce((m, n) => Math.max(m,
      typeof n.values.node_id === 'number' ? n.values.node_id : 0,
      typeof n.values.highest_node_id === 'number' ? n.values.highest_node_id : 0), 0);
    for (const n of q.nodes) {
      const values = { ...n.values };
      if (typeof values.node_id === 'number') values.node_id += idOff;
      if (typeof values.highest_node_id === 'number') values.highest_node_id += idOff;
      for (const f of new Set(n.pointers.map(p => p.field)))
        values[f] = Array.isArray(values[f]) ? values[f].map(sh) : sh(values[f]);
      out.nodes.push({ ...n, index: n.index + off, values, pointers: n.pointers.map(p => ({ ...p, target: p.target + off })) });
    }
    out.unresolved.push(...q.unresolved.map(u => ({ ...u, from: u.from + off, target: u.target + off })));
  }
  return out;
}

// A part with no partition transmit (Unigraphics and early NX) keeps each body as a part transmit
// of its own: every distinct solid of them, as one parse result. null when there are none.
function partTransmitSolids(list, xt, tried) {
  const parts = [], kept = [], seen = new Set();
  for (const t of list.filter(t => t.kind === 'part')) {
    const parsed = xt.parse(t.data, true);
    if (parsed.error) { tried.push('part: ' + parsed.error); continue; }
    const sig = signatures(parsed);
    const keep = bodyCensus(parsed).filter(b => b.type === SOLID && b.faces > 0 && !seen.has(sig.get(b.index)));
    if (!keep.length) continue;
    keep.forEach(b => seen.add(sig.get(b.index)));
    const ids = new Set(keep.map(b => b.index));
    parts.push({ ...parsed, nodes: parsed.nodes.filter(n => n.type !== 12 || ids.has(n.index)) });
    kept.push(...keep);
  }
  if (parts.length < 2) return null;
  const parsed = merge(parts);
  const census = bodyCensus(parsed);
  return { transmit: { kind: 'part', title: parts.length + ' part transmits' }, parsed, census, keep: census, solid: true };
}

// Pick the transmit to convert and the bodies to keep. NX keeps every body of the part in its
// partition, the finished solids among them; part transmits are cached copies (often sheets).
// Without a partition, the part transmits are the bodies (partTransmitSolids). Solids are
// preferred; a part that holds only sheets (a surface model) keeps its sheets.
function selectBodies(list, xt, opts = {}) {
  const tried = [];
  if (!list.some(t => t.kind === 'partition')) {
    const all = partTransmitSolids(list, xt, tried);
    if (all) return all;
  }
  const order = [...list.filter(t => t.kind === 'partition'), ...list.filter(t => t.kind === 'part')];
  let best = null;
  for (const t of order) {
    const parsed = xt.parse(t.data, true);
    if (parsed.error) { tried.push(t.kind + ': ' + parsed.error); continue; }
    const census = bodyCensus(parsed);
    const solids = census.filter(b => b.type === SOLID && b.faces > 0);
    const sheets = census.filter(b => b.type === SHEET && b.faces > 0);
    const keep = solids.length ? solids : (opts.sheets !== false ? sheets : []);
    if (!keep.length) continue;
    const cand = { transmit: t, parsed, census, keep, solid: solids.length > 0 };
    if (!best || (cand.solid && !best.solid)) best = cand;
    if (best.solid && t.kind === 'partition') break;
  }
  if (!best) {
    const why = tried.length ? ' (' + tried.join('; ') + ')' : '';
    throw Error('NX part holds no Parasolid body with faces' + why);
  }
  const keep = new Set(best.keep.map(b => b.index));
  best.parsed.hidden = best.census.filter(b => !keep.has(b.index)).map(b => b.index);
  return best;
}

// /Root/UG_PART/ExternalReferences: "EXTREFSTREAM", version u32le, payload size u32le, ...,
// then a trailing string table 01 + count u32le + count x (u16le length + UTF-8). Ordinal 0 names
// the owning part; the child .prt names follow, each with its code ("O" = component) and folder.
function externalReferences(stream) {
  if (!stream || stream.length < 24 || stream.toString('latin1', 0, 12) !== 'EXTREFSTREAM') return null;
  // The string table is the last structure in the stream; find it by walking back from candidate
  // starts until one parses exactly to the end.
  for (let at = stream.length - 5; at >= 24; at--) {
    if (stream[at] !== 0x01) continue;
    const count = stream.readUInt32LE(at + 1);
    if (count < 1 || count > 100000) continue;
    const strings = [];
    let p = at + 5, ok = true;
    for (let i = 0; i < count; i++) {
      if (p + 2 > stream.length) { ok = false; break; }
      const n = stream.readUInt16LE(p);
      if (p + 2 + n > stream.length) { ok = false; break; }
      const s = stream.toString('utf8', p + 2, p + 2 + n);
      if (/[\x00-\x1f]/.test(s)) { ok = false; break; }
      strings.push(s);
      p += 2 + n;
    }
    if (ok && p === stream.length) return { strings, tableAt: at };
  }
  return null;
}

// Component children. Each handle-set record (01 00 00 00, n u16be) holds n entries, and every
// entry starts 01 + four u32le string-table slots: [child .prt, reference code, folder, load
// mode] followed by 01 + a counted handle list. Code "O" marks a component the assembly places.
// The entries are found by their slot signature, in serialized order, first occurrence only.
function components(stream) {
  const ext = externalReferences(stream);
  if (!ext) return [];
  const S = ext.strings, out = [], seen = new Set();
  for (let p = 25; p + 18 <= ext.tableAt; p++) {
    if (stream[p] !== 0x01 || stream[p + 17] !== 0x01) continue;
    const slots = [0, 1, 2, 3].map(k => stream.readUInt32LE(p + 1 + 4 * k));
    if (slots.some(s => s === 0 || s >= S.length)) continue;
    const [name, code, dir, mode] = slots.map(s => S[s]);
    if (!/\.prt$/i.test(name) || !/^[A-Z]{1,3}$/.test(code) || !/^[A-Z]{1,3}$/.test(mode)) continue;
    p += 17;
    if (code !== 'O' || seen.has(name)) continue;
    seen.add(name);
    out.push({ name, dir });
  }
  return out;
}

// Assembly placement frames: 45 01 04 01, sixteen scalar atoms (row-major 4x4), then a lead
// byte and the child part reference (f0 u8 | f1 u16be), two more bytes, a label and an identity
// frame (03 len text 00).
function atom(b, p) {
  const c = b[p];
  if (c === 0x00) return [0, 1];
  if (c === 0x01) return [1, 1];
  if (c === 0x80) return [-0, 1];
  if (c === 0x81) return [-1, 1];
  if ((c >= 0x20 && c <= 0x3f) || (c >= 0xa0 && c <= 0xbf)) {
    if (p + 8 > b.length) return null;
    const t = Buffer.from(b.subarray(p, p + 8)); t[0] = c + 0x10;
    return [t.readDoubleBE(0) / 4, 8];
  }
  if ((c >= 0x40 && c <= 0x5f) || (c >= 0xc0 && c <= 0xdf)) {
    if (p + 4 > b.length) return null;
    const t = Buffer.alloc(8); b.copy(t, 0, p, p + 4); t[0] = c - 0x10;
    return [t.readDoubleBE(0) / 4, 4];
  }
  return null;
}

function textFrame(b, p) {
  if (b[p] !== 0x03 || p + 2 > b.length) return null;
  const n = b[p + 1];
  if (n < 2 || p + n + 1 > b.length || b[p + n] !== 0x00) return null;
  const s = b.toString('latin1', p + 2, p + n);
  return s.includes('\0') ? null : [s, n + 1];
}

function placements(ug) {
  const out = [];
  const sig = Buffer.from([0x45, 0x01, 0x04, 0x01]);
  for (let at = ug.indexOf(sig); at >= 0; at = ug.indexOf(sig, at + 1)) {
    let p = at + 4;
    const m = [];
    for (let k = 0; k < 16; k++) {
      const a = atom(ug, p);
      if (!a) break;
      m.push(a[0]); p += a[1];
    }
    if (m.length !== 16 || !m.every(Number.isFinite)) continue;
    const w = m[15];
    if (!(w > 0) || m[12] !== 0 || m[13] !== 0 || m[14] !== 0) continue;
    const R = [[m[0], m[1], m[2]], [m[4], m[5], m[6]], [m[8], m[9], m[10]]];
    let orth = true;
    for (let i = 0; i < 3 && orth; i++) for (let j = 0; j < 3; j++) {
      const d = R[i][0] * R[j][0] + R[i][1] * R[j][1] + R[i][2] * R[j][2];
      if (Math.abs(d - (i === j ? 1 : 0)) >= 1e-4) { orth = false; break; }
    }
    const det = R[0][0] * (R[1][1] * R[2][2] - R[1][2] * R[2][1]) - R[0][1] * (R[1][0] * R[2][2] - R[1][2] * R[2][0]) +
      R[0][2] * (R[1][0] * R[2][1] - R[1][1] * R[2][0]);
    if (!orth || Math.abs(det - 1) >= 1e-4) continue;
    p += 1;  // lead byte
    let ref;
    if (ug[p] === 0xf0) { ref = ug[p + 1]; p += 2; }
    else if (ug[p] === 0xf1) { ref = ug.readUInt16BE(p + 1); p += 3; }
    else continue;
    p += 2;
    const label = textFrame(ug, p);
    if (!label) continue;
    p += label[1];
    const ident = textFrame(ug, p);
    if (!ident || !ident[0]) continue;
    out.push({ at, end: p + ident[1], ref, label: label[0], identity: ident[0], rotation: R, translation: [m[3], m[7], m[11]], weight: w });
    at = p + ident[1] - 1;
  }
  return out;
}

// The assembly's components with their placements: distinct part references, in ascending
// order, map onto the "O" children in serialized order (cadmpeg siemens_nx.md, placement frames).
function assembly(files) {
  const ug = files[UG_PART];
  const children = components(files[EXTREFS]);
  if (!ug || !children.length) return null;
  const frames = placements(ug);
  const refs = [...new Set(frames.map(f => f.ref))].sort((a, b) => a - b);
  if (refs.length !== children.length)
    throw Error('NX assembly: ' + frames.length + ' placements name ' + refs.length +
      ' distinct parts but the assembly references ' + children.length + ' component part files');
  const byRef = new Map(refs.map((r, k) => [r, children[k]]));
  return frames.map(f => ({
    part: byRef.get(f.ref).name,
    folder: byRef.get(f.ref).dir,
    label: f.label,
    rotation: f.rotation,
    // translation in the assembly part's length unit
    translation: f.translation.map(v => v / f.weight),
    scale: 1 / f.weight,
  }));
}

module.exports = { isNX, directory, transmits, displayAreas, selectBodies, components, placements, assembly, UG_PART, FASTLOAD_JT };
