'use strict';
/*
 * Builds the NX fixtures in this folder from the NIST MTC box assembly (public domain, see
 * README.md):
 *
 *   node corpora/nx_fixtures/build_fixtures.js <NIST-MTC-Assembly/NX folder>
 *
 * Each fixture is a minimal SPLMSSTR container holding only the streams the reader uses, copied
 * byte for byte from the NIST file: the Parasolid text header and one compressed transmit for a
 * part, the external-reference stream and the placement frames for the assembly.
 */
const fs = require('fs');
const path = require('path');
const zlib = require('zlib');
const nx = require('../../vendor/sldprt/chudware_nx');

function container(streams) {
  const names = Object.keys(streams);
  let dirLen = 0;
  for (const n of names) dirLen += 4 + Buffer.byteLength(n, 'latin1') + 16;
  let offset = 16 + dirLen;
  const dir = [], data = [];
  for (const n of names) {
    const name = Buffer.from(n, 'latin1'), e = Buffer.alloc(4 + name.length + 16);
    e.writeUInt32LE(name.length, 0);
    name.copy(e, 4);
    e.writeBigUInt64LE(BigInt(offset), 4 + name.length);
    e.writeBigUInt64LE(BigInt(streams[n].length), 12 + name.length);
    dir.push(e);
    data.push(streams[n]);
    offset += streams[n].length;
  }
  return Buffer.concat([Buffer.from('SPLMSSTR\0\0\0\0\0\0\0\0', 'latin1'), ...dir, ...data]);
}

// The text header plus the first compressed transmit whose title contains `kind`.
function partStream(file, kind) {
  const ug = nx.directory(fs.readFileSync(file))[nx.UG_PART];
  const hs = ug.indexOf('**ABCDEFGHIJ', 0, 'latin1');
  const he = ug.indexOf(0x0a, ug.indexOf('**END_OF_HEADER', hs, 'latin1')) + 1;
  for (let s = ug.indexOf(0x78, he); s >= 0; s = ug.indexOf(0x78, s + 1)) {
    if (![0x01, 0x5e, 0x9c, 0xda].includes(ug[s + 1])) continue;
    let r;
    try { r = zlib.inflateSync(ug.subarray(s), { info: true }); } catch (_) { continue; }
    const p = r.buffer, title = p.toString('latin1', 6, 6 + p[5]);
    if (p[0] !== 0x50 || p[1] !== 0x53 || !title.includes(kind)) continue;
    return Buffer.concat([ug.subarray(hs, he), ug.subarray(s, s + r.engine.bytesWritten)]);
  }
  throw Error('no ' + kind + ' transmit in ' + file);
}

const src = process.argv[2];
if (!src) throw Error('usage: build_fixtures.js <NIST-MTC-Assembly/NX folder>');
const out = __dirname;
fs.writeFileSync(path.join(out, 'NIST mtc crada polycarb.prt'),
  container({ [nx.UG_PART]: partStream(path.join(src, 'NIST mtc crada polycarb.prt'), '(partition)') }));
fs.writeFileSync(path.join(out, '90591A141 HEX NUT.prt'),
  container({ [nx.UG_PART]: partStream(path.join(src, '90591A141 HEX NUT.prt'), 'TRANSMIT FILE created') }));
const asm = nx.directory(fs.readFileSync(path.join(src, 'NIST mtc crada assembly.prt')));
const frames = nx.placements(asm[nx.UG_PART]).map(f => asm[nx.UG_PART].subarray(f.at, f.end));
fs.writeFileSync(path.join(out, 'NIST mtc crada assembly.prt'),
  container({ [nx.UG_PART]: Buffer.concat(frames), '/Root/UG_PART/ExternalReferences': asm['/Root/UG_PART/ExternalReferences'] }));
console.log('wrote 3 fixtures to', out);
