'use strict';
/* Chudware driver for the vendored sldprt converter (MIT, Chudware; not part of upstream).
 *
 *   <js runtime> chudware_driver.js <input> <out.step> [--provenance <out.json>]
 *
 * Writes the exact native Parasolid body of a SolidWorks part (.sldprt, SolidWorks 2011 OLE2 and
 * 2015+ containers) or a Parasolid transmit file (.x_t text, .x_b neutral binary) as AP214 STEP in
 * millimetres, then prints one JSON line on stdout:
 *
 *   {"ok":true, "step":..., "format":"sldprt"|"x_t"|"x_b", "report":{...}, "saved":{...}}
 *   {"ok":false, "error":"..."}
 *
 * With --provenance, a SolidWorks part also gets <out.json>: the feature provenance of every face
 * of its body (chudware_provenance.js) and the swXmlContents/KeyWords feature list, and the result
 * line names it as "provenance". Provenance is informative: when it cannot be read the STEP is
 * still written and "provenance_error" says why. Its "local_bodies" lists the bodies of the
 * part's Imported features (Config-N-FeatureBodies/LocalBodies) in file order: "in_part" says the
 * finished body still holds it; one a later feature used up (cut, filleted) carries its own exact
 * body as "step", since the finished body no longer shows it.
 *
 * "saved" also lists, as "mass", the mass properties SolidWorks cached for each configuration
 * ({volume_mm3, area_mm2, com_mm}); a configuration it never measured is left out.
 *
 * A Siemens NX part (.prt, SPLMSSTR container) is read by chudware_nx.js: "format":"nx_prt" for a
 * part, "nx_assembly" for an assembly (see nxConvert below).
 *
 * The exit code is 0 only when the STEP was written. Upstream code under src/ carries the small
 * changes SLDPRT_ARTIFACT.lock lists; runs under Node 18+ or Bun (omp with BUN_BE_BUN=1).
 */
const fs = require('fs');
const path = require('path');
const os = require('os');

function emit(obj, code) {
  process.stdout.write(JSON.stringify(obj) + '\n');
  process.exitCode = code;
}

function main(argv) {
  const [input, output] = argv;
  const pi = argv.indexOf('--provenance');
  const provOut = pi > 1 ? argv[pi + 1] : null;
  if (!input || !output || (pi > 1 && !provOut))
    return emit({ ok: false, error: 'usage: chudware_driver.js <input> <out.step> [--provenance <out.json>]' }, 2);
  let provenance = null, provenanceError = null;
  const ext = path.extname(input).toLowerCase();
  const bytes = fs.readFileSync(input);
  let text, report, saved = null, format;
  if (ext === '.x_t' || ext === '.x_b') {
    format = ext.slice(1);
    const xt = require('./src/parasolid/xt');
    const stepExport = require('./src/step/export');
    const parsed = xt.parse(bytes, ext === '.x_b');
    if (parsed.error) throw Error('Parasolid ' + format + ' not fully read: ' + parsed.error);
    ({ text, report } = exactSTEP(o => stepExport.toSTEP(parsed, o)));
  } else if (ext === '.sldprt') {
    format = 'sldprt';
    const sldprt = require('./src/index');
    ({ text, report } = exactSTEP(o => sldprt.toSTEP(bytes, { mode: 'exact', ...o })));
    if (provOut) {
      try {
        const prov = require('./chudware_provenance');
        const p = prov.provenance(sldprt.readBrep(bytes).parsed);
        p.keywords = keywords(sldprt, bytes);
        p.local_bodies = localBodies(bytes);
        fs.writeFileSync(provOut, JSON.stringify(p));
        provenance = provOut;
      } catch (e) { provenanceError = String(e && e.message || e); }
    }
    try {
      const info = sldprt.info(bytes);
      const h = (info.saved && info.saved.history) || [];
      const created = h.find(e => e.created) || null;
      saved = {
        version: info.saved ? info.saved.version : null,
        release: info.saved ? info.saved.release : null,
        created: created ? created.release : null,
        container: info.container,
        mass: savedMass(sldprt, bytes),
      };
    } catch (_) { /* provenance is informative only */ }
  } else if (ext === '.prt') {
    return nxConvert(input, output, provOut).then(r => emit(r, 0), e => emit({ ok: false, error: String(e && e.message || e) }, 1));
  } else {
    return emit({ ok: false, error: 'unsupported extension ' + ext + ' (expected .sldprt, .prt, .x_t or .x_b)' }, 2);
  }
  fs.writeFileSync(output, text);
  const res = { ok: true, step: output, format, report, saved };
  if (provenance) res.provenance = provenance;
  if (provenanceError) res.provenance_error = provenanceError;
  emit(res, 0);
}

// Contents/CMgr keeps each configuration's last computed mass properties after the record
// marker FF FE FF 00 FF FF FF FF 80 01 <flags u16> FF FE FF 00 and 12 bytes: centre of mass
// (3 doubles), volume, area, mass, inertia, in SI units. A volume of 0 was never computed.
function savedMass(sldprt, bytes) {
  const modern = sldprt.container.modern;
  if (modern.isOLE2(bytes)) return [];
  const c = modern.decompressOpenSX(bytes, sldprt.inflateRaw, sldprt.inflateZlib)['Contents/CMgr'];
  if (!c) return [];
  const buf = Buffer.from(c.buffer, c.byteOffset, c.length), out = [];
  const sig = Buffer.from('fffeff00ffffffff8001', 'hex'), tail = Buffer.from('fffeff00', 'hex');
  for (let i = buf.indexOf(sig); i >= 0; i = buf.indexOf(sig, i + 1)) {
    const at = i + sig.length + 2 + tail.length + 12;
    if (at + 40 > buf.length || !buf.subarray(i + 12, i + 16).equals(tail)) continue;
    const d = k => buf.readDoubleLE(at + 8 * k);
    const vol = d(3), area = d(4);
    if (!(vol > 0 && area > 0 && isFinite(vol) && isFinite(area))) continue;
    out.push({ volume_mm3: vol * 1e9, area_mm2: area * 1e6, com_mm: [d(0) * 1e3, d(1) * 1e3, d(2) * 1e3] });
  }
  return out;
}

// The swXmlContents/KeyWords stream (UTF-8 XML, SolidWorks 2015+): every FeatureManager node
// with its id, name, type and driving dimensions. Raw text; the reader parses it.
function keywords(sldprt, bytes) {
  const modern = sldprt.container.modern;
  if (modern.isOLE2(bytes)) return null;
  const st = modern.decompressOpenSX(bytes, sldprt.inflateRaw, sldprt.inflateZlib);
  const k = st['swXmlContents/KeyWords'];
  return k ? Buffer.from(k).toString('utf8') : null;
}

// Each section of the active configuration's LocalBodies stream that is a solid body:
// {in_part, step}. in_part is false when its BODY_IN_LIGHTWEIGHT_PERM attribute is 0.
function localBodies(bytes) {
  const partition = require('./src/parasolid/partition');
  const xt = require('./src/parasolid/xt');
  const stepExport = require('./src/step/export');
  const all = partition.streams(bytes);
  if (!Object.keys(all).some(k => /(?:^|\/)Config-\d+-Partition$/.test(k))) return [];
  const primary = partition.extractPrimary(bytes, all);
  const b = all[primary.name.replace(/^(?:Contents\/)?(Config-\d+)-Partition$/, '$1-FeatureBodies/LocalBodies')];
  if (!b) return [];
  const buf = Buffer.from(b.buffer, b.byteOffset, b.length), guid = Buffer.from(partition.GUID);
  const out = [];
  for (let g = buf.indexOf(guid); g >= 4; g = buf.indexOf(guid, g + 1)) {
    const end = g + buf.readUInt32LE(g - 4);
    if (end > b.length) continue;
    const w = partition.sections(b.subarray(0, end), g - 4);
    if (w.error || w.out.length !== 1) continue;
    const q = xt.parse(w.out[0].body, true);
    if (q.error || !q.nodes.some(n => n.type === 14)) continue;
    const inPart = !inPartFlags(q).includes(0);
    out.push({ in_part: inPart, step: inPart ? null : stepExport.toSTEP(q, {}).text });
  }
  return out;
}

// BODY_IN_LIGHTWEIGHT_PERM attribute values of a parsed section's bodies.
function inPartFlags(q) {
  const by = new Map(q.nodes.map(n => [n.index, n])), out = [];
  const name = d => {
    const n = by.get(d) && by.get(by.get(d).values.identifier);
    if (!n) return '';
    const v = n.values.string;
    return Array.isArray(v) ? v.join('') : v;
  };
  for (const a of q.nodes) {
    if (a.type !== 81 || (by.get(a.values.owner) || {}).type !== 12
        || name(a.values.definition) !== 'BODY_IN_LIGHTWEIGHT_PERM') continue;
    const v = (a.values.fields || []).map(i => by.get(i)).find(n => n && n.type === 82);
    if (v) out.push(v.values.values[0]);
  }
  return out;
}

// Exact STEP, held to the reader's 0.001 mm fit limit. A part whose fitted curves or surfaces
// (intersections, blends) the reader cannot bring that close is written at 0.01 mm instead, the
// order of the modelling tolerance CAD systems default to (NX 0.0254 mm), rather than refused;
// report.fitLimitMM says which limit held and report.uncertaintyMM the achieved fit.
function exactSTEP(run) {
  try { return withLimit(run({ maxError: 1e-6 }), 1e-3); }
  catch (e) {
    if (!/fitted geometry is/.test(String(e && e.message))) throw e;
    return withLimit(run({ maxError: 1e-5 }), 1e-2);
  }
}
function withLimit(r, mm) { r.report = { ...r.report, fitLimitMM: mm }; return r; }

// Siemens NX part (.prt, chudware_nx.js). A part's bodies are written as exact STEP to `output`.
// An assembly writes each distinct component part to <output dir>/<k>.step and returns the placed
// occurrences, nested assemblies flattened with their composed placements:
//   {"ok":true, "format":"nx_assembly", "components":[{part, path, label, step, rotation,
//    translation, scale}], "missing":[...], "failed":[{part, error}]}
// Assembly translations are in the assembly part's length unit, taken as millimetres
// ("units_assumed"): the unit record of an NX part is not decoded. The assembly tree is read
// first; then every distinct component part is converted in its own driver process, several at a
// time (a fastener can take half a minute on its own).
async function nxConvert(input, output, provOut) {
  const nx = require('./chudware_nx');
  const xt = require('./src/parasolid/xt');
  const stepExport = require('./src/step/export');
  const files = nx.directory(fs.readFileSync(input));
  const asm = nx.assembly(files);
  if (!asm) return Object.assign({ ok: true, step: output, format: 'nx_prt' }, nxPart(files, output, nx, xt, stepExport, provOut));

  const outDir = path.dirname(output), converted = new Map(), missing = new Set(), failed = [];
  const components = [];
  const compose = (P, c) => {  // placement P (outer) after c (inner): x -> P(c(x))
    const R = P.rotation.map(row => [0, 1, 2].map(j => row[0] * c.rotation[0][j] + row[1] * c.rotation[1][j] + row[2] * c.rotation[2][j]));
    const t = [0, 1, 2].map(i => P.rotation[i][0] * c.translation[0] * P.scale + P.rotation[i][1] * c.translation[1] * P.scale +
      P.rotation[i][2] * c.translation[2] * P.scale + P.translation[i]);
    return { rotation: R, translation: t, scale: P.scale * c.scale };
  };
  // Looking at a network path signs in to the server it names: a folder stored in the file is
  // only searched when it is local or on the share the assembly itself was opened from.
  const share = (p) => {
    const m = /^[\\/]{2,}([^\\/]*)[\\/]*([^\\/]*)/.exec(p) || /^[\\/](\?\?)[\\/]()/.exec(p);
    return m ? (m[1] + '/' + m[2]).toLowerCase() : '';
  };
  const locate = (dir, occ) => {
    for (const d of [dir, occ.folder]) {
      if (!d || (share(d) && (/^[?.]/.test(share(d)) || share(d) !== share(input)))) continue;
      const p = path.join(d, occ.part);
      if (fs.existsSync(p)) return p;
    }
    return null;
  };
  const walk = (file, occs, outer, prefix, depth) => {
    for (const occ of occs) {
      const place = outer ? compose(outer, occ) : occ;
      // occ.label is the reference-set tag (" inherited", "MODEL"), not a name
      const label = prefix + occ.part.replace(/\.prt$/i, '');
      const child = locate(path.dirname(file), occ);
      if (!child) { missing.add(occ.part); continue; }
      let entry = converted.get(child);
      if (!entry) {
        try {
          const sub = nx.assembly(nx.directory(fs.readFileSync(child)));
          entry = sub ? { assembly: sub } : { step: path.join(outDir, converted.size + '.step') };
        } catch (e) {
          entry = { error: String(e && e.message || e) };
        }
        entry.part = occ.part;
        converted.set(child, entry);
      }
      if (entry.error) continue;
      if (entry.assembly) {
        if (depth > 32) throw Error('NX assembly nesting deeper than 32 levels at ' + child);
        walk(child, entry.assembly, place, label + '/', depth + 1);
        continue;
      }
      components.push({ part: occ.part, path: child, label, step: entry.step, rotation: place.rotation,
        translation: place.translation, scale: place.scale, entry });
    }
  };
  walk(input, asm, null, '', 0);
  const leaves = [...converted].filter(([, e]) => e.step);
  const workers = Math.max(1, Math.min(6, (os.availableParallelism ? os.availableParallelism() : os.cpus().length) - 1));
  let next = 0;
  await Promise.all(Array.from({ length: Math.min(workers, leaves.length) }, async () => {
    while (next < leaves.length) {
      const [child, entry] = leaves[next++];
      const r = await convertPart(child, entry.step);
      if (r.ok) entry.report = r.report;
      else entry.error = r.error || 'conversion failed';
    }
  }));
  for (const [child, e] of converted) if (e.error) failed.push({ part: e.part, path: child, error: e.error });
  for (let i = components.length - 1; i >= 0; --i) {
    if (components[i].entry.error) components.splice(i, 1);
    else delete components[i].entry;
  }
  if (!components.length) {
    const why = [...[...missing].map(m => m + ': file not found'), ...failed.map(f => f.part + ': ' + f.error)].join('; ');
    // An assembly copied without its component files still carries the solids NX cached in it
    // (linked and displayed bodies, in place): those, rather than nothing, with what was missing.
    let own = null;
    try { own = nxPart(files, output, nx, xt, stepExport); } catch (_) { /* no solids of its own */ }
    if (!own) throw Error('NX assembly: no component part could be read (' + why + ')');
    own.nx.assembly_fallback = 'no component part could be read (' + why + '); these are the bodies the assembly file itself holds';
    return Object.assign({ ok: true, step: output, format: 'nx_prt', missing: [...missing], failed }, own);
  }
  return { ok: true, format: 'nx_assembly', units_assumed: 'mm', components, missing: [...missing], failed };
}

// Runs this driver on one NX part in a child process (same runtime and environment).
function convertPart(input, output) {
  return new Promise(resolve => {
    const child = require('child_process').spawn(process.execPath, [__filename, input, output],
      { stdio: ['ignore', 'pipe', 'pipe'], windowsHide: true });
    let out = '', err = '';
    child.stdout.on('data', d => { out += d; });
    child.stderr.on('data', d => { err += d; });
    child.on('error', e => resolve({ ok: false, error: String(e.message || e) }));
    child.on('close', code => {
      const line = out.trim().split('\n').pop();
      try { return resolve(JSON.parse(line)); } catch (_) { /* fall through */ }
      resolve({ ok: false, error: 'converter exited ' + code + (err ? ': ' + err.trim().slice(-400) : '') });
    });
  });
}

// One NX part's kept bodies as exact STEP at `output`. A fit the reader cannot hold to 0.001 mm
// is retried at 0.01 mm, the order of NX's default distance tolerance, and reported as such.
function nxPart(files, output, nx, xt, stepExport, provOut) {
  const ug = files[nx.UG_PART];
  if (!ug) throw Error('NX part file has no UG_PART model stream');
  const sel = nx.selectBodies(nx.transmits(ug), xt);
  const r = exactSTEP(o => stepExport.toSTEP(sel.parsed, o));
  fs.writeFileSync(output, r.text);
  const count = t => sel.census.filter(b => b.type === t && b.faces > 0).length;
  const res = {
    report: r.report,
    nx: {
      transmit: sel.transmit.kind,
      title: sel.transmit.title,
      bodies_kept: sel.keep.length,
      body_type: sel.solid ? 'solid' : 'sheet',
      bodies_skipped: sel.census.length - sel.keep.length,
      sheets_skipped: sel.solid ? count(3) : 0,
      display_areas_mm2: nx.displayAreas(files[nx.FASTLOAD_JT]),
    },
  };
  // NX's own feature records and face provenance, for feature recognition. Informative: when
  // they cannot be read the STEP is still written and provenance_error says why.
  if (provOut) {
    try {
      const hints = { format: 'chudware.nx_hints/1', feature_types: nx.featureTypes(ug),
        ...nx.faceHints(sel.parsed, sel.keep.map(b => b.index)) };
      fs.writeFileSync(provOut, JSON.stringify(hints));
      res.provenance = provOut;
      res.nx.feature_types = {};  // type -> count, the full list stays in the hints file
      for (const t of hints.feature_types) res.nx.feature_types[t] = (res.nx.feature_types[t] || 0) + 1;
    } catch (e) { res.provenance_error = String(e && e.message || e); }
  }
  return res;
}

try {
  main(process.argv.slice(2));
} catch (e) {
  emit({ ok: false, error: String(e && e.message || e) }, 1);
}
