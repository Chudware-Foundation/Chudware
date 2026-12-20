'use strict';
/*
 * Builds the NX fixtures in this folder from the NIST MTC box assembly (public domain, see
 * README.md):
 *
 *   node corpora/nx_fixtures/build_fixtures.js <NIST-MTC-Assembly/NX folder>
 *
 * Each fixture is a minimal SPLMSSTR container holding only the streams the reader uses, copied
 * byte for byte from the NIST file: the Parasolid text header and one compressed transmit for a
 * part, the external-reference stream and the placement frames for the assembly. The polycarb
 * part also keeps NX's feature records (each one's type name, as NX wrote it), which feature
 * recognition names the rebuilt features from.
 *
 * "legacy two bodies.prt" lays NIST transmits out the way Unigraphics and NX 1-7 parts do: an OLE2
 * compound file whose UG_PART stream holds the text header and then the part transmits of two
 * bodies (the hex nut and the flat-head screw) stored uncompressed, with no partition.
 */
const fs = require('fs');
const path = require('path');
const zlib = require('zlib');
const nx = require('../../extern/sldprt/chudware_nx');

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

// A minimal OLE2 compound file (version 3, 512-byte sectors) with one stream, `name`, of at least
// 4096 bytes (so it lives in the FAT, not the mini stream): header, data, FAT, directory.
function ole2(name, data) {
  const SS = 512, END = 0xfffffffe, FREE = 0xffffffff, FATSECT = 0xfffffffd;
  if (data.length < 4096) data = Buffer.concat([data, Buffer.alloc(4096 - data.length)]);
  const nData = Math.ceil(data.length / SS);
  let nFat = 1;
  while ((nData + nFat + 1) > nFat * (SS / 4)) nFat++;
  const fatStart = nData, dirStart = nData + nFat, total = nData + nFat + 1;
  const fat = Buffer.alloc(nFat * SS, 0xff);
  for (let i = 0; i < nData; i++) fat.writeUInt32LE(i === nData - 1 ? END : i + 1, 4 * i);
  for (let i = 0; i < nFat; i++) fat.writeUInt32LE(FATSECT, 4 * (fatStart + i));
  fat.writeUInt32LE(END, 4 * dirStart);
  const dir = Buffer.alloc(SS);
  const entry = (k, label, type, child, start, size) => {
    const o = 128 * k, n = Buffer.from(label + '\0', 'utf16le');
    n.copy(dir, o);
    dir.writeUInt16LE(n.length, o + 64);
    dir[o + 66] = type; dir[o + 67] = 1;  // black
    dir.writeUInt32LE(FREE, o + 68); dir.writeUInt32LE(FREE, o + 72); dir.writeUInt32LE(child, o + 76);
    dir.writeUInt32LE(start, o + 116); dir.writeUInt32LE(size, o + 120);
  };
  entry(0, 'Root Entry', 5, 1, END, 0);
  entry(1, name, 2, FREE, 0, data.length);
  const h = Buffer.alloc(SS);
  Buffer.from('d0cf11e0a1b11ae1', 'hex').copy(h, 0);
  h.writeUInt16LE(0x3e, 24); h.writeUInt16LE(3, 26); h.writeUInt16LE(0xfffe, 28);
  h.writeUInt16LE(9, 30); h.writeUInt16LE(6, 32);
  h.writeUInt32LE(nFat, 44); h.writeUInt32LE(dirStart, 48); h.writeUInt32LE(4096, 56);
  h.writeUInt32LE(END, 60); h.writeUInt32LE(0, 64); h.writeUInt32LE(END, 68); h.writeUInt32LE(0, 72);
  for (let i = 0; i < 109; i++) h.writeUInt32LE(i < nFat ? fatStart + i : FREE, 76 + 4 * i);
  const body = Buffer.alloc(nData * SS);
  data.copy(body);
  if (total !== nData + nFat + 1) throw Error('sector count');
  return Buffer.concat([h, body, fat, dir]);
}

// The text header and the inflated part transmit of an NIST part, for the legacy layout.
function storedPart(file) {
  const ug = nx.directory(fs.readFileSync(file))[nx.UG_PART];
  const t = nx.transmits(ug).find(x => x.kind === 'part');
  if (!t) throw Error('no part transmit in ' + file);
  const ps = t.data.indexOf('PS\0\0\0', 0, 'latin1');
  return { header: t.data.subarray(0, ps), transmit: t.data.subarray(ps) };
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

// NX's feature records in a UG_PART stream, each cut from its lead bytes to the end of its type
// name: the bytes chudware_nx.featureTypes reads, and nothing else of the record.
function featureRecords(file) {
  const ug = nx.directory(fs.readFileSync(file))[nx.UG_PART];
  const out = [];
  const rec = Buffer.from('2fa47ae147ae147b', 'hex');
  for (let at = ug.indexOf(rec); at >= 0; at = ug.indexOf(rec, at + 1)) {
    if (at < 4 || !['cd010401', '040180cd'].includes(ug.toString('hex', at - 4, at))) continue;
    for (let p = at + rec.length; p < at + rec.length + 10 && p + 2 < ug.length; p++) {
      if (ug[p] !== 0x03 || ug[p + ug[p + 1]] !== 0x00) continue;
      out.push(ug.subarray(at - 4, p + ug[p + 1] + 1));
      break;
    }
  }
  const got = nx.featureTypes(Buffer.concat(out));
  if (got.join() !== nx.featureTypes(ug).join()) throw Error('feature records do not round-trip');
  return Buffer.concat(out);
}

const src = process.argv[2];
if (!src) throw Error('usage: build_fixtures.js <NIST-MTC-Assembly/NX folder>');
const out = __dirname;
fs.writeFileSync(path.join(out, 'NIST mtc crada polycarb.prt'),
  container({ [nx.UG_PART]: Buffer.concat([
    partStream(path.join(src, 'NIST mtc crada polycarb.prt'), '(partition)'),
    featureRecords(path.join(src, 'NIST mtc crada polycarb.prt'))]) }));
fs.writeFileSync(path.join(out, '90591A141 HEX NUT.prt'),
  container({ [nx.UG_PART]: partStream(path.join(src, '90591A141 HEX NUT.prt'), 'TRANSMIT FILE created') }));
const asm = nx.directory(fs.readFileSync(path.join(src, 'NIST mtc crada assembly.prt')));
const frames = nx.placements(asm[nx.UG_PART]).map(f => asm[nx.UG_PART].subarray(f.at, f.end));
fs.writeFileSync(path.join(out, 'NIST mtc crada assembly.prt'),
  container({ [nx.UG_PART]: Buffer.concat(frames), '/Root/UG_PART/ExternalReferences': asm['/Root/UG_PART/ExternalReferences'] }));
const nut = storedPart(path.join(src, '90591A141 HEX NUT.prt'));
const screw = storedPart(path.join(src, '91304A112 FHSCS.prt'));
fs.writeFileSync(path.join(out, 'legacy two bodies.prt'),
  ole2('UG_PART', Buffer.concat([nut.header, nut.transmit, Buffer.alloc(16), screw.transmit, Buffer.alloc(16)])));
console.log('wrote 4 fixtures to', out);
