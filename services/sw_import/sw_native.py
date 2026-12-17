"""Read a SolidWorks part's FEATURE TREE from the file itself, without SolidWorks.

Produces the same intermediate representation (:class:`SWPart`) that the COM extractor
(``sw_feature_import``) builds from a running SolidWorks, so ``sw_translate`` rebuilds either one
into an editable Chudware tree, and the import keeps its volume check against the exact body.

Sources, all inside the .sldprt:

* ``swXmlContents/KeyWords`` (UTF-8 XML): the FeatureManager nodes with id, name and type.
* ``Contents/Config-<n>-ResolvedFeatures``: the feature tree as an MFC archive. A feature
  record is found by its name (a CString, ``ff fe ff <len> <utf-16>``) followed 7 flag bytes
  later by ``0x40`` (``0xc0`` in some files) and the u32 FeatureManager id. Inside a record:

  - a driving dimension is a parameter object, laid out like a feature header with id -1:
    CString ``D<n>``, seven zero bytes, ``0x40``, ``ff ff ff ff``, four zero bytes, an empty
    CString (absent in older files), two zero bytes, then the value: a u32
    for a count (followed by five zero bytes and a serial byte) or an f64 in SI units (metres,
    radians; followed by three zero bytes and a serial byte);
  - a sketch (``sgSketch``) holds its points, then its segments, each an entity record that
    starts with a u32 id and the header ``ff ff 1f 00 03 ff*8 00 00 80 bf`` (see
    :func:`decode_sketch`), its relations, and at its end the sketch placement: a row-major
    3x3 rotation and a translation (metres) in model space, omitted for the identity.

* The feature provenance of the part's Parasolid body (``extern/sldprt/chudware_provenance.js``):
  every face names the feature that made it (``FACE_ID_2001``), with its surface, area and an
  interior point. Feature parameters that the archive does not give directly (an extrusion's
  direction, a pattern's direction, a fillet's edges) are read from the faces each feature made.

Coordinates in the IR follow the COM extractor: sketch entities in sketch-local millimetres,
model points in SolidWorks model millimetres (Y up).

Strict fidelity, as for COM: anything not reconstructed faithfully is an ``unsupported`` entry
naming the feature, and the importer's volume check against the exact body still decides
whether the rebuilt tree replaces it.
"""
from __future__ import annotations

import json
import math
import re
import struct
from dataclasses import dataclass, field
from pathlib import Path
from typing import Optional

from services.sw_import import sw_container as C
from services.sw_import.sw_feature_import import (
    SW_CONSTRAINT, SWConstraint, SWDim, SWEntity, SWFeature, SWPart, SWUnsupported,
    _classify_principal,
)

MM = 1000.0
_RF_RE = re.compile(r"Contents/Config-(\d+)-ResolvedFeatures")
_ENT_HDR = re.compile(rb"\xff\xff[\x01-\x3f]\x00[\x01-\x0f].{8}\x00\x00\x80\xbf", re.S)
_PARAM_HEAD = b"\x00" * 7 + b"\x40\xff\xff\xff\xff\x00\x00\x00\x00"
# then an empty CString and two zero bytes, or (older files) just the two zero bytes
_PARAM_TAILS = (b"\xff\xfe\xff\x00\x00\x00", b"\x00\x00")


# ---------------------------------------------------------------------------
# Archive primitives
# ---------------------------------------------------------------------------
def cstring(name: str) -> bytes:
    """An MFC Unicode CString as SolidWorks archives it."""
    n = len(name)
    head = bytes([n]) if n < 0xFF else b"\xff" + struct.pack("<H", n)
    return b"\xff\xfe\xff" + head + name.encode("utf-16le")


def resolved_features(streams: dict[str, bytes]) -> bytes:
    """The ResolvedFeatures archive of the lowest-numbered configuration (Config-0 when present)."""
    found = sorted((int(m.group(1)), k) for k in streams if (m := _RF_RE.fullmatch(k)))
    return streams[found[0][1]] if found else b""


@dataclass
class FeatureRecord:
    kw: C.KwNode
    start: int          # offset of the name CString in ResolvedFeatures
    end: int = 0        # start of the next located record (exclusive)

    @property
    def name(self) -> str:
        return self.kw.name


def locate_features(rf: bytes, kw: list[C.KwNode]) -> list[FeatureRecord]:
    """Every KeyWords node found in ResolvedFeatures, in archive (= FeatureManager) order."""
    out = []
    for k in kw:
        if not k.name:
            continue
        pat = cstring(k.name)
        idb = struct.pack("<I", k.id & 0xFFFFFFFF)
        p = rf.find(pat)
        while p >= 0:
            q = p + len(pat)
            # seven flag bytes, a marker byte (0x40; 0xc0 in some files), then the u32 id
            if rf[q + 7] in (0x40, 0xC0) and rf[q + 8:q + 12] == idb:
                out.append(FeatureRecord(k, p))
                break
            p = rf.find(pat, p + 1)
    out.sort(key=lambda r: r.start)
    for a, b in zip(out, out[1:]):
        a.end = b.start
    if out:
        out[-1].end = len(rf)
    # A sketch picture is archived inside its sketch, before the sketch's own geometry
    for i, a in enumerate(out):
        j = i + 1
        while j < len(out) and out[j].kw.type == "Sketch Picture":
            a.end = out[j].end
            j += 1
    return out


def parameters(region: bytes) -> dict[str, float | int]:
    """The driving dimensions of one feature record: {"D1": value, ...} in SI units / counts."""
    out: dict[str, float | int] = {}
    for m in re.finditer(rb"\xff\xfe\xff(.)((?:[A-Za-z0-9_]\x00){1,40})", region, re.S):
        if m.group(1)[0] * 2 != len(m.group(2)):
            continue
        p = m.end()
        if region[p:p + len(_PARAM_HEAD)] != _PARAM_HEAD:
            continue
        p += len(_PARAM_HEAD)
        tail = next((t for t in _PARAM_TAILS if region[p:p + len(t)] == t), None)
        if tail is None:
            continue
        v = p + len(tail)
        if v + 12 > len(region):
            continue
        name = m.group(2).decode("utf-16le")
        if name in out:
            continue
        d = struct.unpack_from("<d", region, v)[0]
        i = struct.unpack_from("<i", region, v)[0]
        # A count is a u32; read as an f64 it is a denormal-sized number (or zero), or, when
        # the bytes after it are not zero, one no SI dimension comes near (older files).
        # A value is followed by a flag u32 (00 00 00 xx): after a count's 4 bytes, so xx lands
        # where a double's top byte would be and the u32 after it ends in zero.
        if (region[v + 4:v + 9] == b"\x00" * 5 and region[v + 9] != 0) or \
                ((abs(d) < 1e-30 or not abs(d) < 1e12) and 0 <= i < 1_000_000) or \
                (0 < i < 1_000_000 and region[v + 4:v + 7] == b"\x00" * 3
                 and region[v + 7] != 0 and region[v + 11] == 0):
            out[name] = i
        else:
            out[name] = d
    return out


# ---------------------------------------------------------------------------
# Sketches
# ---------------------------------------------------------------------------
# An sgSketch lists its points, then its segments (lines, then arcs, ...), then its relations.
# Every entity record is a u32 id followed by ``_ENT_HDR`` (``ff ff <1f|07> 00 <1|3>``, 8 bytes,
# mostly ``ff``, then ``00 00 80 bf``); relative to that header:
#   +31  ``00 00 80 bf`` again
#   +35  u16  ``00 00``, or a class tag: the entity is tied to an outside one (``sgExtEnt_c``)
#   +37  u8   flags: 0x08 = construction geometry
#   base = +64 (SolidWorks 2016+) or +56 (older records, without one 8-byte field), then
#   point: u16 flags (0x10 set: 0x12, 0x1a, 0x1e, ...), f64 x, f64 y (metres, sketch-local)
#   line:  u16 start point, u16 end point, u16, u16 0, f64 +-1.0, ...
#   arc:   as a line, then u32 direction (1 ccw, -1 cw), u16 centre point, 4 x ``fe ff ff ff``
# Point and segment references are indices into the sketch's point / per-type segment lists.
_ARC_MARK = b"\xfe\xff\xff\xff" * 4


@dataclass
class _Ent:
    sw_id: int
    off: int            # offset of the entity header in the sketch region
    kind: str           # point | line | arc | other
    construction: bool
    xy: Optional[tuple] = None          # point, metres
    ends: tuple = ()                    # segment: (start, end[, centre]) point indices
    ccw: bool = True
    ext_ref: Optional[str] = None       # point: the external entity it is tied to
    hidden: bool = False                # an internal helper SolidWorks does not list


def _layout_base(region: bytes, offs: list[int]) -> int:
    for base in (64, 56):
        if any(_is_point(region, p, base) and (base == 56 or region[p + 56:p + 58] == b"\0\0")
               for p in offs):
            return base
    return 64


def _is_point(region: bytes, p: int, base: int) -> bool:
    if p + base + 18 > len(region) or not region[p + base] & 0x10 or region[p + base + 1] \
            or _is_segment(region, p, base):
        return False
    x, y = struct.unpack_from("<dd", region, p + base + 2)
    return math.isfinite(x) and math.isfinite(y) and abs(x) < 1e4 and abs(y) < 1e4


def _is_segment(region: bytes, p: int, base: int) -> bool:
    if p + base + 16 > len(region):
        return False
    flag, zero = struct.unpack_from("<HH", region, p + base + 4)
    return flag in (0, 1) and zero == 0 and \
        abs(struct.unpack_from("<d", region, p + base + 8)[0]) == 1.0


def _entities(region: bytes) -> list[_Ent]:
    offs = [m.start() for m in _ENT_HDR.finditer(region)
            if m.start() >= 4 and m.start() + 80 <= len(region)
            and region[m.start() + 31:m.start() + 35] == b"\x00\x00\x80\xbf"]
    base = _layout_base(region, offs)
    out = []
    for i, p in enumerate(offs):
        sw_id = struct.unpack_from("<I", region, p - 4)[0]
        nxt = offs[i + 1] if i + 1 < len(offs) else len(region)
        if region[p + 36] & 0x80:
            # tied to an outside entity, named in a CString such as ``Point1@Origin``
            m = re.search(rb"\xff\xfe\xff(.)((?:[\x20-\x7e]\x00){1,80})", region[p + 35:nxt])
            ext = m.group(2).decode("utf-16le") if m and m.group(1)[0] * 2 == len(m.group(2)) \
                else "?"
            if _is_point(region, p, base):
                out.append(_Ent(sw_id, p, "point", False,
                                xy=struct.unpack_from("<dd", region, p + base + 2), ext_ref=ext))
            else:
                kind = "point" if struct.unpack_from("<H", region, p + 29)[0] == 0 else "other"
                out.append(_Ent(sw_id, p, kind, False, ext_ref=ext))
            continue
        cons, hidden = bool(region[p + 37] & 0x08), bool(region[p + 37] & 0x01)
        if _is_point(region, p, base):
            out.append(_Ent(sw_id, p, "point", cons, hidden=hidden,
                            xy=struct.unpack_from("<dd", region, p + base + 2)))
        elif _is_segment(region, p, base):
            s, t = struct.unpack_from("<HH", region, p + base)
            if s == t and region[p + base + 22:p + base + 38] != _ARC_MARK:
                out.append(_Ent(sw_id, p, "skip", cons))       # sketch text and the like
            elif region[p + base + 22:p + base + 38] == _ARC_MARK:
                d, c = struct.unpack_from("<iH", region, p + base + 16)
                out.append(_Ent(sw_id, p, "arc", cons, ends=(s, t, c), ccw=d > 0,
                                hidden=hidden))
            else:
                out.append(_Ent(sw_id, p, "line", cons, ends=(s, t), hidden=hidden))
        else:
            seg = struct.unpack_from("<H", region, p + 29)[0] == 1
            out.append(_Ent(sw_id, p, "other" if seg else "skip", cons, hidden=hidden))
    # the point list comes first: a record before the first segment is a point even when its
    # coordinates are not where they usually are (indices into the list must stay aligned)
    first_seg = next((i for i, e in enumerate(out) if e.kind in ("line", "arc")), len(out))
    for e in out[:first_seg]:
        e.kind = "point"
        if e.xy is None and e.ext_ref is None:
            x, y = struct.unpack_from("<dd", region, e.off + base + 2)
            if math.isfinite(x) and math.isfinite(y) and abs(x) < 1e4 and abs(y) < 1e4:
                e.xy = (x, y)
    for e in out[first_seg:]:       # after the segments: relation and dimension helpers
        if e.kind == "point":
            e.kind = "skip"
    # Which segments SolidWorks lists: those in the profile (u16 +29 == 1) and construction
    # geometry (flag 0x08, with 0x04: without it, a construction copy SolidWorks does not
    # list, as behind a trimmed arc). Flag 0x01, no id (-1), or end points outside the sketch's
    # point list mark internal helpers: hidden copies of outside edges that relations use.
    for e in out[first_seg:]:
        if e.kind not in ("line", "arc"):
            continue
        e.hidden = e.hidden or e.sw_id == 0xFFFFFFFF or any(i >= first_seg for i in e.ends) \
            or not (struct.unpack_from("<H", region, e.off + 29)[0] == 1 or e.construction) \
            or (e.construction and not region[e.off + 37] & 0x04)
    return out


_ONE = struct.pack("<d", 1.0)
_PLANE_BOX = struct.pack("<4d", -1.0, 1.0, 1.0, -1.0)


def _orthonormal(R) -> bool:
    rows = [R[0:3], R[3:6], R[6:9]]
    return all(math.isfinite(x) for x in R) and \
        all(abs(sum(a * a for a in r) - 1) < 1e-9 for r in rows) and \
        all(abs(sum(a * b for a, b in zip(rows[i], rows[j]))) < 1e-9
            for i, j in ((0, 1), (0, 2), (1, 2)))


def _sketch_transform(region: bytes):
    """(rot 3x3 row-major, trans m) of the sketch placement, or None for the identity.

    Both describe the model-to-sketch transform as SolidWorks' MathTransform does (row vectors:
    sketch = model . rot + trans; column j of rot is sketch axis j in model space). SolidWorks
    2016+ stores it near the end of the sketch: a ``01`` byte, the 12 doubles, a scale of 1.0.
    Older sketches on a face or an offset plane keep only the plane: after the box
    ``-1 1 1 -1``, a point on it and its normal; the sketch origin is then the model origin's
    projection, the x axis Y x n (X when n is along Y) and the y axis n x x, as in SolidWorks'
    default planes."""
    lo = max(1, len(region) - 400)
    for p in range(len(region) - 104, lo - 1, -1):
        if region[p - 1] != 1 or region[p + 96:p + 104] != _ONE:
            continue
        v = struct.unpack_from("<12d", region, p)
        if _orthonormal(v[:9]) and all(math.isfinite(t) and abs(t) < 100 for t in v[9:]):
            return list(v[:9]), list(v[9:])
    p = region.rfind(_PLANE_BOX)
    if p < 0 or p + 80 > len(region):
        return None
    o = struct.unpack_from("<3d", region, p + 32)
    n = struct.unpack_from("<3d", region, p + 56)
    if not all(math.isfinite(c) for c in o + n) or abs(sum(c * c for c in n) - 1) > 1e-9:
        return None
    if abs(n[1]) > 1 - 1e-12:
        x = (1.0, 0.0, 0.0)
    else:
        x = (n[2], 0.0, -n[0])                       # Y x n
        s = math.hypot(x[0], x[2])
        x = (x[0] / s, 0.0, x[2] / s)
    y = (n[1] * x[2] - n[2] * x[1], n[2] * x[0] - n[0] * x[2], n[0] * x[1] - n[1] * x[0])
    rot = [x[0], y[0], n[0], x[1], y[1], n[1], x[2], y[2], n[2]]
    return rot, [0.0, 0.0, -sum(a * b for a, b in zip(o, n))]


def _r6(v: float) -> float:
    return round(v, 6)


def decode_sketch(rec: FeatureRecord, region: bytes,
                  tags: Optional[dict] = None) -> tuple[SWFeature, list[str]]:
    """A sketch feature's plane, entities and relations, in the COM extractor's IR shape.

    Segments are listed as SolidWorks' ``GetSketchSegments`` lists them (arcs, then lines,
    then the rest); a point shared by several segments is named after the last of them."""
    f = SWFeature(rec.name, "ProfileFeature", "sketch")
    problems: list[str] = []
    tr = _sketch_transform(region)
    rot, trans = (tr if tr else ([1.0, 0, 0, 0, 1.0, 0, 0, 0, 1.0], [0.0, 0.0, 0.0]))
    rot = [0.0 if abs(x) < 1e-15 else float(x) for x in rot]
    trans = [0.0 if abs(t) < 1e-15 else float(t) for t in trans]
    f.plane = {"sel_type": None, "principal": _classify_principal(rot),
               "rot": rot, "trans_mm": [t * MM for t in trans]}
    pts, lists = _sketch_lists(region)
    pxy = [(e.xy[0] * MM, e.xy[1] * MM) if e.xy else None for e in pts]
    order = [e for e in lists["arc"] + lists["line"] + lists["other"] if not e.hidden]
    seg_name: dict[tuple[str, int], str] = {}
    handle_of_point: dict[int, str] = {}

    def pt(i):
        return [_r6(pxy[i][0]), _r6(pxy[i][1])]

    for n, e in enumerate(order):
        eid = f"e{n}"
        seg_name[(e.kind, lists[e.kind].index(e))] = eid
        if e.kind == "other" or any(i >= len(pts) or pxy[i] is None for i in e.ends):
            problems.append(f"segment {eid}: geometry not decoded")
            continue
        if e.kind == "line":
            a, b = e.ends
            f.entities.append(SWEntity(eid, "line", e.construction, {"p1": pt(a), "p2": pt(b)}))
            handles = [(a, "p1"), (b, "p2")]
        else:
            s, t, c = e.ends
            (cx, cy), (sx, sy), (tx, ty) = pxy[c], pxy[s], pxy[t]
            r = _r6(math.hypot(sx - cx, sy - cy))
            if s == t:
                f.entities.append(SWEntity(eid, "circle", e.construction,
                                           {"center": pt(c), "radius": r}))
                handles = [(c, "center")]
            else:
                f.entities.append(SWEntity(eid, "arc", e.construction, {
                    "center": pt(c), "radius": r,
                    "start": round(math.degrees(math.atan2(sy - cy, sx - cx)), 4) % 360.0,
                    "end": round(math.degrees(math.atan2(ty - cy, tx - cx)), 4) % 360.0,
                    "ccw": e.ccw}))
                handles = [(c, "center"), (s, "start"), (t, "end")]
        for i, sub in handles:
            handle_of_point[i] = f"{eid}.{sub}"
    # A handle's index is offset from the list position per sketch: the sketch's own evidence
    # wins, the file's (class kind, usual offset) covers classes this sketch gives none for.
    tag_kind = {**(tags or {}), **handle_table([region])}
    f.constraints = _relations(region, tag_kind, seg_name, handle_of_point)
    if b"utCharFormat_c" in region:     # a sketch text's character format
        f.params["text"] = True
    f.params["native"] = {"points": len(pts), "segments": len(order),
                          "external_refs": sorted({e.ext_ref for e in pts if e.ext_ref})}
    return f, problems


# A handle: a class tag (new-class definition ``ff ff <schema u16> <len u16> <name>`` or the
# back-reference ``0x8000|index``), u16 list index, ``ff ff ff ff``, ``00 00 00 00``.
_HANDLE_CLASS = {"sgPointHandle": "point", "sgLineHandle": "line", "sgArcHandle": "arc"}


def _read_handle(region: bytes, q: int):
    """(class name or tag, list index, next offset) or None."""
    if region[q:q + 2] == b"\xff\xff":
        n = struct.unpack_from("<H", region, q + 4)[0]
        cls = region[q + 6:q + 6 + n].decode("latin-1", "replace")
        q += 6 + n
    elif q + 2 <= len(region) and region[q + 1] & 0x80:
        cls = struct.unpack_from("<H", region, q)[0]
        q += 2
    else:
        return None
    if region[q + 2:q + 10] != b"\xff\xff\xff\xff\x00\x00\x00\x00":
        return None
    return cls, struct.unpack_from("<H", region, q)[0], q + 10


def _sketch_lists(region: bytes):
    ents = _entities(region)
    return ([e for e in ents if e.kind == "point"],
            {k: [e for e in ents if e.kind == k] for k in ("line", "arc", "other")})


def handle_table(sketch_regions) -> dict:
    """How each handle class (tag or name) of a file resolves: {cls: (kind, k)}.

    Class tags are file-wide archive indices, so they are learnt from the data: a point record
    lists handles to the segments that use the point. For each such handle, the segment of the
    line (or arc) list that has the point as an end fixes the class's kind and the offset k
    between the handle's index and the segment's list position (often 1 for lines and 0 for
    arcs, but it varies from sketch to sketch). Classes not seen there (point handles) resolve
    as points, k = 0.

    A point that ends both a line and an arc votes each of its handles for both, which can tie.
    A class written by name says its own kind, and in one archive no two tags share a kind, so
    tags are settled most-voted first, each kind going to one tag."""
    votes: dict = {}
    for region in sketch_regions:
        _tag_votes(region, *_sketch_lists(region), votes)
    out, taken = {}, set()
    for cls, v in sorted(votes.items(), key=lambda cv: -max(cv[1].values())):
        allowed = ({_HANDLE_CLASS.get(cls)} if isinstance(cls, str)
                   else {"line", "arc"} - taken)
        fit = {key: n for key, n in v.items() if key[0] in allowed}
        out[cls] = max(fit or v, key=(fit or v).get)
        if not isinstance(cls, str):
            taken.add(out[cls][0])
    return out


def _tag_votes(region: bytes, pts: list[_Ent], lists: dict, votes: dict) -> None:
    seg_off = min((e.off for k in lists for e in lists[k]), default=len(region))
    bounds = [e.off for e in pts] + [seg_off]
    for i, e in enumerate(pts):
        q = e.off
        while True:
            q = region.find(b"\xff\xff\xff\xff\x00\x00\x00\x00", q + 1, bounds[i + 1])
            if q < 0:
                break
            for back in range(4, 64):
                h = _read_handle(region, q - back)
                if h and h[2] == q + 8:
                    cls, idx, _ = h
                    for kind in ("line", "arc"):
                        for j, s in enumerate(lists[kind]):
                            if i in s.ends[:2]:
                                key = (kind, idx - j)
                                votes.setdefault(cls, {}).setdefault(key, 0)
                                votes[cls][key] += 1
                    break


def _resolve_class(cls, tag_kind: dict) -> tuple[str, int]:
    if cls in tag_kind:
        return tag_kind[cls]
    # a class named here but not read (an ellipse, a spline) is no point: it resolves to nothing
    kind = _HANDLE_CLASS.get(cls, "other") if isinstance(cls, str) else "point"
    same = [k for kd, k in tag_kind.values() if kd == kind]
    return kind, (same[0] if same else {"line": 1}.get(kind, 0))


# u32 relation type, then ``02 00 00 00 00 00`` and a tail: ``fe ff 00 00`` (a geometric
# relation; older files put two more zero bytes first) or ``00 00 00 00`` (a dimension's)
_REL_HEAD = b"\x02\x00\x00\x00\x00\x00"
_REL_TAILS = (b"\x00\x00\xfe\xff\x00\x00", b"\xfe\xff\x00\x00", b"\x00\x00\x00\x00")


def _relations(region: bytes, tag_kind: dict, seg_name: dict,
               handle_of_point: dict[int, str]) -> list[SWConstraint]:
    """Geometric relations: u32 swConstraintType_e, an anchor, then the operand handles.

    Operands resolve as the COM extractor resolves them: a segment to ``e<n>``, a point to the
    last segment end it is (``e<n>.p1``); a point no segment uses (the origin, a sketch point) is
    dropped, and a relation left without operands is dropped."""
    out = []
    p = region.find(_REL_HEAD, 4)
    while p >= 0:
        here, p = p, region.find(_REL_HEAD, p + 1)
        q = next((here + 6 + len(t) for t in _REL_TAILS
                  if region.startswith(t, here + 6) and _read_handle(region, here + 6 + len(t))),
                 None)
        if q is None:
            continue
        code = struct.unpack_from("<I", region, here - 4)[0]
        ctype = SW_CONSTRAINT.get(code)
        refs: list[str] = []
        n_ops = 0
        while n_ops < 8:
            h = _read_handle(region, q)
            if h is None:
                break
            cls, idx, q = h
            n_ops += 1
            kind, k = _resolve_class(cls, tag_kind)
            ref = handle_of_point.get(idx) if kind == "point" else seg_name.get((kind, idx - k))
            if ref:
                refs.append(ref)
        if ctype and refs:
            out.append(SWConstraint(ctype, refs, None, code))
    return out


# ---------------------------------------------------------------------------
# Provenance
# ---------------------------------------------------------------------------
def load_provenance(path_or_dict) -> Optional[dict]:
    if path_or_dict is None:
        return None
    if isinstance(path_or_dict, dict):
        return path_or_dict
    try:
        return json.loads(Path(path_or_dict).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None


def faces_of(prov: Optional[dict], feature_id: int, outermost_only: bool = True) -> list[dict]:
    if not prov:
        return []
    out = []
    for f in prov.get("faces", []):
        recs = f.get("records") or []
        if not recs:
            continue
        if (recs[0]["feature"] == feature_id) if outermost_only else \
                any(r["feature"] == feature_id for r in recs):
            out.append(f)
    return out


# ---------------------------------------------------------------------------
# Features
# ---------------------------------------------------------------------------
# KeyWords (tag, Type) -> (COM type name, IR kind)
_KW_KIND = {
    ("Sketch", ""): ("ProfileFeature", "sketch"),
    ("Sketch", "Sketch"): ("ProfileFeature", "sketch"),
    ("Feature", "Plane"): ("RefPlane", "plane"),
    ("Feature", "Axis"): ("RefAxis", "axis"),
    ("Extrusion", "Boss-Extrude"): ("Extrusion", "extrude"),
    ("Extrusion", "Cut-Extrude"): ("ICE", "cut"),
    ("Cut", "Cut-Extrude"): ("ICE", "cut"),
    ("Feature", "Revolve"): ("Revolution", "revolve"),
    ("Feature", "Cut-Revolve"): ("RevCut", "revolve"),
    ("Feature", "Fillet"): ("Fillet", "fillet"),
    ("Feature", "Chamfer"): ("Chamfer", "chamfer"),
    ("Feature", "Shell"): ("Shell", "shell"),
    ("Feature", "LPattern"): ("LPattern", "linear_pattern"),
    ("Feature", "CirPattern"): ("CirPattern", "circular_pattern"),
    ("Feature", "Mirror"): ("MirrorPattern", "mirror"),
    ("Feature", "Loft"): ("Blend", "loft"),
    ("HoleWizard", ""): ("HoleWzd", "hole"),
    ("Feature", "Draft"): ("Draft", "draft"),
    ("Feature", "Sweep"): ("Sweep", "sweep"),
    ("Feature", "Cut-Sweep"): ("SweepCut", "sweep"),
    ("Feature", "Helix/Spiral"): ("Helix", "helix"),
}


# FeatureManager folders (user folders, a template's Planes/Axes/... groups, attribute definitions)
_FOLDER_TYPES = {"Folder", "Planes", "Axes", "Sketches", "Curves", "Attribute-Definition",
                 "Cut list", "Cut-List-Item"}
# Features that change only how the part looks
_COSMETIC_TYPES = {"Hole Thread", "Cosmetic Thread", "Sketch Picture", "Decal"}
# Reference geometry no solid feature is built from here (a sketch on one fails on its own)
_REFERENCE_TYPES = {"Point", "Coordinate System"}


# Features whose result shows as faces of the body (their FACE_ID records).
_FACE_MAKING_KINDS = {"extrude", "cut", "revolve", "fillet", "chamfer", "hole",
                      "linear_pattern", "circular_pattern", "mirror", "sweep"}


def _kind_of(k: C.KwNode) -> tuple[str, Optional[str]]:
    t = (k.tag, k.type)
    if t in _KW_KIND:
        return _KW_KIND[t]
    if k.tag == "Extrusion" and not k.type:
        # A cut-extrude a sketch was dissected from (KeyWords omits its Type).
        return ("ICE", "cut") if k.attrs.get("DissectableRoot") == "true" else ("Extrusion", "extrude")
    if k.tag == "Cut" and not k.type:
        return ("ICE", "cut")
    if k.tag == "HoleWizard":
        return ("HoleWzd", "hole")
    if (k.type or k.tag) == "Imported":
        return ("Imported", "imported")
    return (k.type or k.tag, None)


def extract_part_native(path: str, provenance=None) -> SWPart:
    """The feature tree of a SolidWorks part, read from the file (no SolidWorks needed)."""
    streams = C.read_streams(path)
    kw = C.keywords(streams)
    rf = resolved_features(streams)
    prov = load_provenance(provenance)
    part = SWPart(name=Path(path).stem, path=str(path), is_assembly=False)
    if not kw or not rf:
        part.unsupported.append(SWUnsupported(
            part.name, "Part", "no feature tree in this file (pre-2015 part or not a SolidWorks "
                               "part); import its exact body instead"))
        return part
    recs = locate_features(rf, kw)
    geo = Geometry(prov, {k.id: k.name for k in kw}) if prov else None
    tags = handle_table(rf[r.start:r.end] for r in recs if _kind_of(r.kw)[1] == "sketch")
    for rec in recs:
        k = rec.kw
        if k.type in C.HOUSEKEEPING_TYPES or k.type in _FOLDER_TYPES or k.type == "Origin"                 or k.tag in ("Keywords", "Configuration"):
            continue
        if k.type in _COSMETIC_TYPES:
            # Display-only: the solid is exact without it, but the intent is not carried over.
            part.unsupported.append(SWUnsupported(
                k.name, k.type, f"{k.type} is cosmetic and is not carried over",
                severity="degraded"))
            continue
        if k.type in _REFERENCE_TYPES:
            part.unsupported.append(SWUnsupported(
                k.name, k.type, f"reference {k.type.lower()} is not carried over",
                severity="degraded"))
            continue
        sw_type, kind = _kind_of(k)
        cls = re.search(rb"mo([A-Za-z0-9]+)_c..$", rf[max(0, rec.start - 64):rec.start], re.S)
        if cls and cls.group(1).decode() in _DERIVED_CLASSES:
            # A mirror/inserted part's body: kept only in the finished body, like an Imported one.
            sw_type, kind = cls.group(1).decode(), "imported"
        region = rf[rec.start:rec.end]
        if kind is None:
            part.unsupported.append(SWUnsupported(
                k.name, sw_type, f"SolidWorks feature type {sw_type!r} is not read natively yet"))
            continue
        no_faces = geo is not None and kind in _FACE_MAKING_KINDS and not geo._made_by(k.id)
        gone = SWUnsupported(k.name, sw_type, "it left no face in the part (suppressed, or "
                             "removed by later features), so it is not rebuilt",
                             severity="degraded")
        if no_faces and kind not in ("extrude", "cut", "sweep"):
            # Suppressed, or every face it made was removed later: nothing of it to rebuild.
            part.unsupported.append(gone)
            continue
        seen = len(part.unsupported)
        try:
            f = _extract(kind, sw_type, rec, region, part, geo, tags)
        except Exception as exc:  # noqa: BLE001 — one unreadable record must not hide the rest
            part.unsupported.append(SWUnsupported(k.name, sw_type, f"native read error: {exc}"))
            f = None
        if no_faces and any(u.sw_name == k.name and u.severity != "degraded"
                            for u in part.unsupported[seen:]):
            # A feature read from faces it no longer has: left out, as when suppressed
            del part.unsupported[seen:]
            part.unsupported.append(gone)
            continue
        if f is not None:
            f.kw_id = k.id
            if no_faces:     # suppressed, or its faces were all replaced by later ones
                f.params["no_faces"] = True
            part.features.append(f)
            part.by_name[f.sw_name] = f
    _orient_helices(part, geo)
    _check_imported(part)
    return part


# FACE_ID tags of an extrusion's caps: an Extrusion's, and an ICE (dissected cut-extrude) one's
_CAP_TAGS = (40, 81)

# ResolvedFeatures record classes of a body taken from another part (Mirror Part, Insert Part)
_DERIVED_CLASSES = {"MirrorStock", "Stock", "XformStock"}


def _check_imported(part: SWPart) -> None:
    """An Imported body still whole in the finished part is taken from the exact body, which
    holds only it when no other feature makes geometry."""
    whole = [f for f in part.features if f.kind == "imported" and f.params.get("in_part")]
    others = [f for f in part.features if f.kind not in ("imported", "sketch", "plane", "axis")]
    if whole and (others or len(whole) > 1):
        for f in whole:
            part.unsupported.append(SWUnsupported(
                f.sw_name, f.sw_type, "an imported body alongside other features is not "
                                      "rebuilt yet (its own body is not stored apart)"))


def _dims(params: dict) -> list[SWDim]:
    return [SWDim(n, round(v * MM, 6) if isinstance(v, float) else v)
            for n, v in params.items()]


def _extract(kind, sw_type, rec, region, part, prov: Optional["Geometry"],
             tags=None) -> Optional[SWFeature]:
    name, fid = rec.name, rec.kw.id
    params = parameters(region)
    if kind in ("plane", "axis"):
        # Datums: a sketch's placement and a pattern's axis are read from what uses them.
        return SWFeature(name, sw_type, kind)
    if kind == "sketch":
        f, problems = decode_sketch(rec, region, tags)
        for msg in problems:
            part.unsupported.append(SWUnsupported(name, sw_type, msg))
        return f
    if kind == "sweep":
        f = SWFeature(name, sw_type, kind, dims=_dims(params))
        problem = _sweep(f, region, part)
        if problem:
            part.unsupported.append(SWUnsupported(name, sw_type, problem))
        return f
    if kind == "draft":
        f = SWFeature(name, sw_type, kind, dims=_dims(params))
        problem = _draft(f, params, prov, part)
        if problem:
            part.unsupported.append(SWUnsupported(name, sw_type, problem))
        return f
    reader = _FEATURE_READERS.get(kind)
    if reader is None:
        part.unsupported.append(SWUnsupported(
            name, sw_type, f"native {kind} reconstruction not implemented yet"))
        return SWFeature(name, sw_type, kind, dims=_dims(params))
    f = SWFeature(name, sw_type, kind, dims=_dims(params))
    sketch = next((x for x in reversed(part.features) if x.kind == "sketch"), None)
    problem = reader(f, rec, params, prov, sketch)
    if problem:
        part.unsupported.append(SWUnsupported(name, sw_type, problem))
    return f


def _imported(f, rec, params, geo, sketch) -> Optional[str]:
    """An Imported (dumb) body: the file keeps it in LocalBodies, in feature order. The rebuild
    takes it from there (one a later feature used up) or from the exact body (one still whole)."""
    if f.sw_type in _DERIVED_CLASSES:
        f.params.update(local_body=None, in_part=True)
        return None
    if geo is None:
        return "an imported body needs the part's body provenance"
    k = geo.imported_seen
    geo.imported_seen += 1
    if k >= len(geo.local_bodies):
        return "the imported body was not found in the file's LocalBodies"
    f.params.update(local_body=k, in_part=bool(geo.local_bodies[k].get("in_part")))
    return None


def _extrude(f, rec, params, geo, sketch) -> Optional[str]:
    """Depth from D1; direction and mid-plane from where the extrusion's faces lie relative to
    its sketch plane (its start and end caps, else its side faces)."""
    d1 = params.get("D1")
    depth = round(d1 * MM, 6) if isinstance(d1, float) and d1 > 0 else None
    f.params.update({"end": "blind", "depth": depth} if depth else {"end": "through_all"})
    f.params["reversed"] = False
    problem = None
    draft = params.get("D3")
    if isinstance(draft, float) and 1e-9 < abs(draft) < math.pi / 2:
        f.params["draft_deg"] = round(math.degrees(draft), 6)
        problem = "extrude draft direction needs the part's body provenance"
    if geo is None or sketch is None or not sketch.plane:
        return problem
    rot, trans = sketch.plane["rot"], sketch.plane["trans_mm"]
    origin = [-sum(trans[j] * rot[3 * i + j] for j in range(3)) for i in range(3)]
    # Boss or cut from the body itself (FeatureManager types and names are not reliable).
    removes = geo.removes_material(rec.kw.id, origin, [rot[2], rot[5], rot[8]])
    if removes is not None:
        f.kind = "cut" if removes else "extrude"
    # A boss grows along the sketch normal by default, a cut goes against it (into the part).
    sense = -1.0 if f.kind == "cut" else 1.0
    n = [sense * rot[2], sense * rot[5], sense * rot[8]]
    problem = None
    if f.kind == "cut" and _open_chain(sketch):
        if not _close_open_cut(sketch, geo, rec.kw.id):
            return "open-profile cut: could not tell which side of the profile it removes"
        f.params["closed_open_profile"] = True
    caps = geo.cap_offsets(rec.kw.id, origin, n)
    tol = 1e-3
    if depth and 0 in caps and 1 in caps and abs(abs(caps[0]) - depth / 2) < tol             and abs(abs(caps[1]) - depth / 2) < tol and caps[0] * caps[1] < 0:
        f.params["end"] = "mid_plane"
        return problem
    if 1 in caps:
        t0 = caps.get(0)
        if t0 is not None and abs(caps[1] - t0) > tol:
            way = 1.0 if caps[1] > t0 else -1.0
            start = t0 * way
        else:
            way = 1.0 if caps[1] >= 0 else -1.0
            start = abs(caps[1]) - depth if depth else 0.0
        f.params["reversed"] = way < 0
        # SolidWorks' "From: Offset": the extrusion starts off its sketch plane.
        if abs(start) > tol:
            f.params["start_offset"] = round(start, 6)
        # No depth (Up To Next / Vertex / Surface / Body) but a flat end cap parallel to the
        # sketch: the extrusion ends there, which is a blind depth.
        if not depth and caps[1] * way - start > tol:
            f.params.update(end="blind", depth=round(caps[1] * way - start, 6))
    else:
        side = geo.side_offset(rec.kw.id, origin, n)
        if side is not None:
            f.params["reversed"] = side < 0
        # A boss has no Through All: without a depth it runs up to a face, found by its walls.
        if not depth and f.kind == "extrude":
            e = [-c for c in n] if f.params["reversed"] else n
            t = geo.end_plane_offset(rec.kw.id, origin, e)
            if t is not None:
                f.params.update(end="blind", depth=round(t, 6))
        # Through All both ways: the feature's faces reach past both sides of its sketch plane
        if not depth and geo.both_sides(rec.kw.id, origin, n):
            f.params["both_ways"] = True
    if "draft_deg" in f.params:
        e = n if not f.params["reversed"] else [-c for c in n]
        narrows = geo.side_tilt(rec.kw.id, e)
        if narrows is None:
            return "could not tell the extrude draft's direction from its side faces"
        # The tool narrows along the extrusion (SolidWorks' default draft) when a boss's side
        # faces turn toward the extrusion direction, or a cut's (seen from the part) away.
        f.params["draft_outward"] = narrows == (f.kind == "cut")
    return problem


def _referenced(region: bytes, part: SWPart) -> list:
    """The features a record selects, in its order: each reference is eight zero bytes, a
    version word (a0 41 00 00 in older releases, 38 4a 00 00 from SolidWorks 2026) and then the
    FeatureManager id, matched against the features read so far. Still older files write the
    word as zeros, which zero padding can mimic, so that form is read only when the marked ones
    find fewer than two."""
    by_id = {getattr(x, "kw_id", None): x for x in part.features}
    for word in (rb"(?:\xa0\x41|\x38\x4a)", rb"\x00\x00"):
        out = []
        for m in re.finditer(rb"(?=\x00{8}" + word + rb"\x00\x00(....))", region, re.S):
            x = by_id.get(struct.unpack("<I", m.group(1))[0])
            if x is not None and x not in out:
                out.append(x)
        if len(out) >= 2:
            break
    return out


def _sweep(f, region, part) -> Optional[str]:
    """A sweep of a profile sketch along a path sketch, which its record selects in that order."""
    f.params["mode"] = "cut" if f.sw_type == "SweepCut" else "boss"
    refs = [x for x in _referenced(region, part) if x.kind in ("sketch", "helix")]
    if len(refs) < 2 or refs[0].kind != "sketch":
        return ("sweep profile or path is not a sketch or helix read here (a circular profile, "
                "or a path curve, is not rebuilt yet)")
    f.params.update(profile=refs[0].sw_name, path=refs[1].sw_name)
    return None


def _helix(f, rec, params, geo, sketch) -> Optional[str]:
    """A constant-pitch helix about its sketch's circle: D4 pitch, D5 revolutions. Which way
    it climbs and turns is read afterwards from a sweep along it (_orient_helices)."""
    pitch, turns, taper = _length(params, "D4"), params.get("D5"), params.get("D6")
    if pitch is None or not isinstance(turns, (int, float)) or turns <= 0:
        return "could not read the helix pitch and revolutions"
    if isinstance(taper, float) and abs(taper) > 1e-9:
        return "a tapered helix is not rebuilt yet"
    circles = [e for e in (sketch.entities if sketch else []) if e.type == "circle"
               and not e.construction]
    if len(circles) != 1 or not sketch.plane:
        return "the helix's sketch is not a single circle"
    f.params.update(sketch=sketch.sw_name, pitch=pitch, turns=float(turns),
                    radius=circles[0].data["radius"], center_uv=circles[0].data["center"])
    return None


def _sketch_frame(sk):
    """(origin, x axis, y axis, normal) of a sketch in model space (rot's columns are the
    sketch axes; its origin is -trans . rot^T)."""
    rot, tr = sk.plane["rot"], sk.plane["trans_mm"]
    o = [-sum(tr[j] * rot[3 * i + j] for j in range(3)) for i in range(3)]
    return o, [rot[0], rot[3], rot[6]], [rot[1], rot[4], rot[7]], [rot[2], rot[5], rot[8]]


def _orient_helices(part: SWPart, geo) -> None:
    """A sweep along a helix has its profile on one end of it, normal to it. The profile's
    centre (or sketch origin) on the helix's cylinder is that end: at the sketch plane it is
    the start and the helix climbs to the side the sweep's faces lie on; a helix height away
    it is the far end, and the sweep runs back toward the sketch plane. Failing both, the
    start is where the profile plane crosses the circle. The profile normal (the tangent there)
    tells whether the helix turns counter-clockwise about the way the sweep runs."""
    for h in part.features:
        if h.kind != "helix" or "radius" not in h.params:
            continue
        sweep = next((x for x in part.features if x.kind == "sweep"
                      and x.params.get("path") == h.sw_name), None)
        prof = part.by_name.get(sweep.params.get("profile")) if sweep else None
        if prof is None or not prof.plane:
            part.unsupported.append(SWUnsupported(
                h.sw_name, h.sw_type, "no sweep along this helix shows which way it turns",
                severity="degraded"))
            continue
        o, sx, sy, n = _sketch_frame(part.by_name[h.params["sketch"]])
        cu, cv = h.params["center_uv"]
        c = [o[i] + cu * sx[i] + cv * sy[i] for i in range(3)]
        r, height = h.params["radius"], h.params["pitch"] * h.params["turns"]
        q, px, py, m = _sketch_frame(prof)
        pts = [p for p in (e.data.get("center") or e.data.get("p1") for e in prof.entities
                           if not e.construction) if p]
        near = (_mean([[q[i] + u * px[i] + v * py[i] for i in range(3)] for u, v in pts])
                if pts else q)

        def on_cylinder(x):
            w = _sub(x, c)
            ax = _dot(w, n)
            return abs(math.dist(w, [ax * k for k in n]) - r) < 1e-3

        start = next((x for x in (near, q) if on_cylinder(x)), None)
        tol = 1e-3 * max(1.0, height)
        if start is not None:
            hq = _dot(_sub(start, c), n)
            if abs(hq) > tol and abs(abs(hq) - height) > tol:
                start = None
        if start is None:
            a, b, d = _dot(sx, m), _dot(sy, m), _dot(_sub(q, c), m)
            rr = math.hypot(a, b)
            if rr < 1e-9 or abs(d) > r * rr + 1e-6:
                part.unsupported.append(SWUnsupported(
                    h.sw_name, h.sw_type, "the sweep's profile is not on either end of the helix"))
                continue
            phi, delta = math.atan2(b, a), math.acos(max(-1.0, min(1.0, d / (r * rr))))
            start = min(([c[i] + r * (math.cos(t) * sx[i] + math.sin(t) * sy[i])
                          for i in range(3)] for t in (phi + delta, phi - delta)),
                        key=lambda x: _dot(_sub(x, near), _sub(x, near)))
        hq = _dot(_sub(start, c), n)
        if abs(hq) > tol:
            up = -1.0 if hq > 0 else 1.0     # from the far end back to the sketch plane
        else:
            up = 1.0
            if geo is not None:
                ts = [_dot(_sub(p, c), n) for p in (geo.face_point(x)
                                                    for x in geo._made_by(sweep.kw_id)) if p]
                if ts and sum(ts) < 0:
                    up = -1.0
        axis = [up * x for x in n]
        base = [c[i] + hq * n[i] for i in range(3)]
        radial = _unit(_sub(start, base))
        t_c, t_a = _dot(m, _cross(axis, radial)), _dot(m, axis)
        h.params.update(center_model=base, axis_model=axis, start_model=start,
                        ccw=t_c * t_a > 0)


def _draft(f, params, geo, part) -> Optional[str]:
    """A neutral-plane draft of extruded walls. The record names its faces by reference, so
    they are found in the body instead: plane faces of an earlier undrafted extrude that lean
    from its direction by the draft angle. Each one pivots where it meets the wall its sketch
    line swept (the hinge); the neutral plane is the body's cap face at that height."""
    a = params.get("D1")
    if not isinstance(a, float) or not 1e-9 < abs(a) < math.pi / 2:
        return "could not read the draft angle"
    f.params["angle_deg"] = round(math.degrees(a), 6)
    if geo is None:
        return "draft faces need the part's body provenance"
    walls, heights, pulls = [], set(), set()
    seeds: dict = {}    # (feature, tag, index[:1]) of a drafted wall -> its wall point
    copies = []         # pattern copies of walls, placed from their seed's afterwards
    for face in geo.faces.values():
        sf, recs = face["surface"], face.get("records") or []
        if sf.get("type") != "plane" or not recs or not face.get("normal"):
            continue
        e = part.by_name.get(geo.names.get(recs[0]["feature"]))
        if e is not None and e.kind in ("circular_pattern", "linear_pattern") and len(recs) > 1:
            copies.append((face, e))
            continue
        if e is None or e.kind not in ("extrude", "cut") or "draft_deg" in e.params:
            continue
        sk = next((x for x in reversed(part.features[:part.features.index(e)])
                   if x.kind == "sketch"), None)
        if sk is None or not sk.plane:
            continue
        rot, tr = sk.plane["rot"], sk.plane["trans_mm"]
        o = [-sum(tr[j] * rot[3 * i + j] for j in range(3)) for i in range(3)]
        sx, sy, n = ([rot[j], rot[3 + j], rot[6 + j]] for j in range(3))
        m = _unit(face["normal"])
        if abs(abs(_dot(m, n)) - math.sin(abs(a))) > 1e-6:
            continue
        # The sketch line this wall was swept from: parallel to the face's hinge
        hinge = None
        for ent in sk.entities:
            if ent.type != "line" or ent.construction:
                continue
            p1, p2 = ([o[i] + q[0] * sx[i] + q[1] * sy[i] for i in range(3)]
                      for q in (ent.data["p1"], ent.data["p2"]))
            t1, t2 = (_dot(m, _sub(sf["origin"], p)) / _dot(m, n) for p in (p1, p2))
            if abs(t1 - t2) < 1e-6 and (hinge is None or abs(t1) < abs(hinge[0])):
                mid = [(x + y) / 2 for x, y in zip(p1, p2)]
                hinge = (t1, [mid[i] + t1 * n[i] for i in range(3)])
        if hinge is None:
            continue
        # Picked on the undrafted wall at the face's own height, clear of the neutral cap
        up = _dot(_sub(face["sample_mm"], hinge[1]), n)
        walls.append({"point": [hinge[1][i] + up * n[i] for i in range(3)], "normal": m})
        seeds[(recs[0]["feature"], recs[0]["tag"], tuple(recs[0]["index"][:1]))] = (
            walls[-1]["point"], n)
        heights.add(round(_dot(hinge[1], n), 6))
        pulls.add(tuple(round(c, 9) for c in n))
    # A wall of a pattern copy (the draft comes after the pattern) is its seed wall moved by
    # the pattern, as long as the move keeps the pull direction and the neutral height.
    for face, pat in copies:
        recs = face["records"]
        seed = seeds.get((recs[1]["feature"], recs[1]["tag"], tuple(recs[1]["index"][:1])))
        k = recs[0]["index"][0] if recs[0]["index"] else None
        if seed is None or not k:
            continue
        (q, n), m = seed, _unit(face["normal"])
        pp = pat.params
        if pat.kind == "circular_pattern" and pp.get("axis_model"):
            ax = pp["axis_model"]
            if abs(abs(_dot(ax, n)) - 1) > 1e-6:
                continue
            q = _rotate_about(q, pp["axis_origin_model"], ax,
                              math.radians(pp["angle_deg"] / pp["count"] * k))
        elif pat.kind == "linear_pattern" and pp.get("dir1_model") and k < pp["count1"]:
            d = pp["dir1_model"]
            if abs(_dot(d, n)) > 1e-6:
                continue
            q = [q[i] + d[i] * pp["spacing1"] * k for i in range(3)]
        else:
            continue
        walls.append({"point": q, "normal": m})
    if not walls:
        return "found no drafted wall of an extrude in the body"
    if len(pulls) != 1:
        return "the drafted walls come from extrusions in different directions"
    pull = list(pulls.pop())
    if len(heights) != 1:
        return f"the drafted walls pivot at {len(heights)} different heights"
    h = heights.pop()
    neutral = next((x for x in geo.faces.values() if x["surface"].get("type") == "plane"
                    and x.get("normal") and x.get("sample_mm")
                    and abs(abs(_dot(_unit(x["normal"]), pull)) - 1) < 1e-9
                    and abs(_dot(x["sample_mm"], pull) - h) < 1e-6), None)
    if neutral is None:
        return "the draft's neutral plane is not a face of the body (a datum neutral plane)"
    # Turning a wall's outward normal toward the pull direction narrows the body along it.
    f.params.update(pull=pull, neutral_point=neutral["sample_mm"], walls=[
        {"point": [round(c, 6) for c in w["point"]],
         "toward_pull": _dot(w["normal"], pull) > 0} for w in walls])
    return None


def _rotate_about(p, origin, axis, angle):
    """p turned by angle (radians, right-handed) about the line through origin along axis."""
    k, v = _unit(axis), _sub(p, origin)
    c, s, kv = math.cos(angle), math.sin(angle), _dot(k, v)
    r = [v[i] * c + _cross(k, v)[i] * s + k[i] * kv * (1 - c) for i in range(3)]
    return [origin[i] + r[i] for i in range(3)]


def _open_chain(sketch) -> Optional[list]:
    """The points of a sketch whose profile is one open chain of lines, in order; else None."""
    ents = [e for e in sketch.entities if not e.construction]
    if not ents or any(e.type != "line" for e in ents):
        return None
    key = lambda p: (round(p[0], 6), round(p[1], 6))  # noqa: E731
    links: dict = {}
    for e in ents:
        a, b = key(e.data["p1"]), key(e.data["p2"])
        links.setdefault(a, []).append(b)
        links.setdefault(b, []).append(a)
    ends = [p for p, nb in links.items() if len(nb) == 1]
    if len(ends) != 2 or any(len(nb) > 2 for nb in links.values()):
        return None
    chain, prev = [ends[0]], None
    while len(chain) <= len(ents):
        nxt = [p for p in links[chain[-1]] if p != prev]
        if not nxt:
            break
        prev = chain[-1]
        chain.append(nxt[0])
    return chain if len(chain) == len(ents) + 1 else None


def _close_open_cut(sketch, geo, feature_id) -> bool:
    """Close an open-profile cut's chain around the side it removes: its ends run on far past
    the body and a far line joins them on that side. The side is where the cut's walls face
    (their outward normals point into the removed material)."""
    chain = _open_chain(sketch)
    rot = sketch.plane["rot"]
    sx, sy, n = ([rot[j], rot[3 + j], rot[6 + j]] for j in range(3))
    c = [chain[-1][0] - chain[0][0], chain[-1][1] - chain[0][1]]
    perp = [-c[1], c[0]]
    vote = 0.0
    for face in geo.faces.values():
        recs = face.get("records") or []
        if (face["surface"].get("type") == "plane" and recs and recs[0]["feature"] == feature_id
                and abs(_dot(face["normal"], n)) < 1e-6):
            vote += _dot(face["normal"], sx) * perp[0] + _dot(face["normal"], sy) * perp[1]
    if abs(vote) < 1e-9:
        return False
    pts = [x["sample_mm"] for x in geo.faces.values() if x.get("sample_mm")]
    size = max(max(p[i] for p in pts) - min(p[i] for p in pts) for i in range(3))
    far = 20.0 * (size + max(abs(v) for p in chain for v in p)) + 100.0

    def away(p, q, d):  # p moved d along the unit direction q -> p
        u = [p[0] - q[0], p[1] - q[1]]
        k = d / math.hypot(*u)
        return [p[0] + u[0] * k, p[1] + u[1] * k]
    a, b = away(chain[0], chain[1], far), away(chain[-1], chain[-2], far)
    k = (1.0 if vote > 0 else -1.0) * far / math.hypot(*perp)
    a2, b2 = [a[0] + perp[0] * k, a[1] + perp[1] * k], [b[0] + perp[0] * k, b[1] + perp[1] * k]
    for i, (p, q) in enumerate([(list(chain[0]), a), (list(chain[-1]), b), (b, b2), (b2, a2),
                                (a2, a)]):
        sketch.entities.append(SWEntity(f"close{i}", "line", False, {"p1": p, "p2": q}))
    return True


def _revolve(f, rec, params, geo, sketch) -> Optional[str]:
    f.params["mode"] = "cut" if rec.kw.type == "Cut-Revolve" else "boss"
    ang = params.get("D1")
    if not isinstance(ang, float) or ang <= 0:
        return "could not read revolve angle"
    f.params["angle_deg"] = round(math.degrees(ang), 6)
    lines = [e for e in (sketch.entities if sketch else []) if e.construction and e.type == "line"]
    if len(lines) > 1 and geo is not None and sketch.plane:
        axis = geo.revolve_axis(rec.kw.id, sketch, lines)
        if axis:
            f.params["axis_entity"] = axis
    return None


def _length(params, key="D1") -> Optional[float]:
    v = params.get(key)
    return round(v * MM, 6) if isinstance(v, float) and v > 0 else None


def _fillet(f, rec, params, geo, sketch) -> Optional[str]:
    r = _length(params)
    if r is None:
        return "could not read fillet radius"
    f.params["radius"] = r
    if geo is None:
        return "fillet edges need the part's body provenance"
    f.params["edge_points"] = geo.blended_edge_points(rec.kw.id)
    if not f.params["edge_points"]:
        return "fillet references no edges we could resolve (face/feature fillet not supported)"
    return None


def _chamfer(f, rec, params, geo, sketch) -> Optional[str]:
    d = _length(params)
    if d is None:
        return "could not read chamfer distance"
    # a second distance (D3) or an angle other than 45 degrees (D2): an unequal chamfer
    ang, d2 = params.get("D2"), _length(params, "D3")
    if d2 is None and isinstance(ang, float) and abs(ang - math.pi / 4) > 1e-6:
        d2 = d * math.tan(ang)
    f.params["length"] = d
    if geo is None:
        return "chamfer edges need the part's body provenance"
    f.params["edge_points"] = geo.blended_edge_points(rec.kw.id)
    if not f.params["edge_points"]:
        return "chamfer references no edges we could resolve"
    if d2 is not None and abs(d2 - d) > 1e-9:
        sb = geo.chamfer_setbacks(rec.kw.id, d, d2)
        if sb is None:
            return "unequal chamfer: could not tell which face each distance is on"
        f.params["length"], f.params["angle_deg"], f.params["reference_point"] = sb
    return None


def _shell(f, rec, params, geo, sketch) -> Optional[str]:
    t = _length(params)
    if t is None:
        return "could not read shell thickness"
    f.params["thickness"] = t
    if geo is None:
        return "shell faces need the part's body provenance"
    f.params["face_points"] = geo.removed_face_points(rec.kw.id)
    return None


def _linear_pattern(f, rec, params, geo, sketch) -> Optional[str]:
    n1, n2 = params.get("D1"), params.get("D2")
    s1, s2 = _length(params, "D3"), _length(params, "D4")
    if not isinstance(n1, int) or s1 is None:
        return "could not read linear-pattern count/spacing"
    f.params.update({"count1": n1, "spacing1": s1})
    if geo is None:
        return "linear-pattern direction needs the part's body provenance"
    inst = geo.instances(rec.kw.id)
    f.params["seed_names"] = geo.seed_names(rec.kw.id)
    d1 = _unit(_sub(inst.get(1), inst.get(0)))
    if d1 is None:
        return "could not locate the linear-pattern instances"
    f.params["dir1_model"] = [round(c, 9) for c in d1]
    if isinstance(n2, int) and n2 > 1 and s2 is not None:
        d2 = _unit(_sub(inst.get(n1), inst.get(0)))
        if d2 is None:
            return "could not locate the linear-pattern's second direction"
        f.params.update({"count2": n2, "spacing2": s2, "dir2_model": [round(c, 9) for c in d2]})
    if not f.params["seed_names"]:
        return "linear-pattern seeds unreadable (body/face patterns not supported yet)"
    return None


def _circular_pattern(f, rec, params, geo, sketch) -> Optional[str]:
    n = params.get("D1")
    if not isinstance(n, int) or n < 1:
        return "could not read circular-pattern count"
    f.params["count"] = n
    if geo is None:
        return "circular-pattern axis needs the part's body provenance"
    f.params["seed_names"] = geo.seed_names(rec.kw.id)
    inst = geo.instances(rec.kw.id)
    pts = [inst.get(k) for k in range(3)]
    if any(p is None for p in pts):
        return "could not locate the circular-pattern axis (fewer than three instances)"
    axis = _unit(_cross(_sub(pts[1], pts[0]), _sub(pts[2], pts[1])))
    centre = _circumcentre(*pts)
    if axis is None or centre is None:
        return "could not locate the circular-pattern axis"
    # The instance-1 angle measured about the axis is the step (SolidWorks keeps either the step
    # or, with equal spacing, the total sweep). The engine's angle is the step times the count.
    a1 = _angle_about(_sub(pts[0], centre), _sub(pts[1], centre), axis)
    total = math.degrees(a1) * n
    # Equal spacing about a full turn, measured from rounded instance points
    f.params["angle_deg"] = 360.0 if abs(total - 360.0) < 1e-3 else round(total, 6)
    f.params["axis_model"] = [round(c, 9) for c in axis]
    f.params["axis_origin_model"] = [round(c, 6) for c in centre]
    if not f.params["seed_names"]:
        return "circular-pattern seeds unreadable"
    return None


def _mirror(f, rec, params, geo, sketch) -> Optional[str]:
    if geo is None:
        return "mirror plane needs the part's body provenance"
    f.params["seed_names"] = geo.seed_names(rec.kw.id)
    plane = geo.mirror_plane(rec.kw.id)
    if not f.params["seed_names"] or plane is None:
        return "mirror seeds unreadable (body mirror not supported yet)"
    principal = _principal_from_model_normal(plane[0])
    if not principal:
        return "mirror plane is not a principal plane (tilted/face mirror unsupported yet)"
    f.params["plane_principal"] = principal
    # n . x = offset, along the principal normal's positive axis.
    f.params["plane_offset_model"] = round(plane[1] * max(plane[0], key=abs), 6)
    return None


def _hole_wizard(f, rec, params, geo, sketch) -> Optional[str]:
    """A Hole Wizard feature's holes, measured from the faces it cut (see Geometry.holes)."""
    if geo is None:
        return "hole wizard holes need the part's body provenance"
    f.params["holes"] = geo.holes(rec.kw.id)
    if not f.params["holes"]:
        return "could not measure the hole wizard's holes (non-drilled hole type)"
    return None


_FEATURE_READERS = {
    "extrude": _extrude, "cut": _extrude, "revolve": _revolve, "fillet": _fillet,
    "chamfer": _chamfer, "shell": _shell, "linear_pattern": _linear_pattern,
    "circular_pattern": _circular_pattern, "mirror": _mirror, "hole": _hole_wizard,
    "imported": _imported, "helix": _helix,
}


# ---------------------------------------------------------------------------
# Geometry from the body's feature provenance
# ---------------------------------------------------------------------------
def _sub(a, b):
    return None if a is None or b is None else [x - y for x, y in zip(a, b)]


def _dot(a, b):
    return sum(x * y for x, y in zip(a, b))


def _cross(a, b):
    return [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]]


def _unit(v):
    if v is None:
        return None
    n = math.sqrt(_dot(v, v))
    return [x / n for x in v] if n > 1e-9 else None


def _mean(pts):
    return [sum(p[i] for p in pts) / len(pts) for i in range(3)] if pts else None


def _normal_at(s: dict, p):
    """The (unsigned) unit normal of an analytic surface at a point on it, or None."""
    t = s.get("type")
    if t == "plane":
        return _unit(s["normal"])
    if t == "sphere":
        return _unit(_sub(p, s["origin"]))
    if t in ("cylinder", "torus") and s.get("axis"):
        a = _unit(s["axis"])
        w = _sub(p, s["origin"])
        r = _unit([w[i] - _dot(w, a) * a[i] for i in range(3)])
        if r is None:
            return None
        if t == "cylinder":
            return r
        c = [s["origin"][i] + s["major"] * r[i] for i in range(3)]
        return _unit(_sub(p, c))
    return None


def _line_dist(o, a, p) -> float:
    """Distance from p to the line through o along unit a."""
    w = _sub(p, o)
    h = _dot(w, a)
    return math.sqrt(max(0.0, _dot(w, w) - h * h))


def _circumcentre(a, b, c):
    ab, ac = _sub(b, a), _sub(c, a)
    n = _cross(ab, ac)
    nn = _dot(n, n)
    if nn < 1e-12:
        return None
    t = _cross(n, ab)
    u = _cross(ac, n)
    k = [(_dot(ac, ac) * t[i] + _dot(ab, ab) * u[i]) / (2 * nn) for i in range(3)]
    return [a[i] + k[i] for i in range(3)]


def _angle_about(u, v, axis):
    return math.atan2(_dot(_cross(u, v), axis), _dot(u, v))


def _principal_from_model_normal(nrm) -> Optional[str]:
    u = _unit(nrm)
    if u is None:
        return None
    a = [abs(c) for c in u]
    if max(a) < 0.99:
        return None
    return {0: "right", 1: "top", 2: "front"}[a.index(max(a))]


def _project(surface: dict, p):
    """The point of a support surface nearest p (planes, cylinders, cones, spheres)."""
    t = surface.get("type")
    o = surface.get("origin")
    if t == "plane":
        n = surface["normal"]
        d = _dot(_sub(p, o), n)
        return [p[i] - d * n[i] for i in range(3)]
    if t in ("cylinder", "cone"):
        a = surface["axis"]
        w = _sub(p, o)
        h = _dot(w, a)
        foot = [o[i] + h * a[i] for i in range(3)]
        radial = _unit(_sub(p, foot))
        if radial is None:
            return None
        r = surface["radius"]
        if t == "cone":
            r += h * math.tan(surface.get("half_angle") or 0.0)
        return [foot[i] + r * radial[i] for i in range(3)]
    if t == "sphere":
        radial = _unit(_sub(p, o))
        return None if radial is None else [o[i] + surface["radius"] * radial[i] for i in range(3)]
    return None


class Geometry:
    """Feature-level geometry read from a part's body provenance (see chudware_provenance.js)."""

    def __init__(self, prov: dict, names: dict[int, str]):
        self.names = names
        self.local_bodies = prov.get("local_bodies") or []
        self.imported_seen = 0
        self.faces = {f["id"]: f for f in prov.get("faces", [])}
        self.edges_of: dict[int, list[dict]] = {}
        for e in prov.get("edges", []):
            for fid in e.get("faces") or []:
                self.edges_of.setdefault(fid, []).append(e)

    def face_point(self, face: dict, on_axis: bool = True):
        """A point of a face from exact geometry, so a pattern copy's point is the seed's point
        moved rigidly: the mean of its edge points (as the COM extractor measures a face); for a
        face around an axis, the axis point at their mean height (a closed edge's point depends
        on where its curve starts, which a copy need not keep)."""
        pts = [e["midpoint_chord_mm"] for e in self.edges_of.get(face["id"], [])
               if e.get("midpoint_chord_mm")]
        if not pts:
            return face.get("sample_mm")
        m = _mean(pts)
        s = face["surface"]
        if not on_axis:
            return m
        if s.get("type") == "sphere":
            return s["origin"]
        if s.get("type") in ("cylinder", "cone", "torus") and s.get("axis"):
            a, o = s["axis"], s["origin"]
            h = _dot(_sub(m, o), a)
            return [o[i] + h * a[i] for i in range(3)]
        return m

    def revolve_axis(self, feature_id: int, sketch, lines) -> Optional[str]:
        """Which of a sketch's centerlines a revolve turned about: the one on the axis of the
        most of the feature's own faces of revolution (None when none or a tie)."""
        rot, trans = sketch.plane["rot"], sketch.plane["trans_mm"]
        origin = [-sum(trans[j] * rot[3 * i + j] for j in range(3)) for i in range(3)]

        def world(uv):
            return [origin[i] + uv[0] * rot[3 * i] + uv[1] * rot[3 * i + 1] for i in range(3)]

        axes = [(s["origin"], s["axis"]) for s in (x["surface"] for x in self._made_by(feature_id))
                if s.get("type") in ("cylinder", "cone", "torus") and s.get("axis")]
        votes = {}
        for e in lines:
            p, q = world(e.data["p1"]), world(e.data["p2"])
            d = _unit(_sub(q, p))
            if d is None:
                continue
            votes[e.id] = sum(1 for o, a in axes if abs(abs(_dot(d, a)) - 1) < 1e-6
                              and math.sqrt(_dot(*[_cross(_sub(p, o), a)] * 2)) < 1e-3)
        best = sorted(votes.items(), key=lambda kv: -kv[1])
        if not best or best[0][1] == 0 or (len(best) > 1 and best[1][1] == best[0][1]):
            return None
        return best[0][0]

    def _made_by(self, feature_id: int) -> list[dict]:
        return [f for f in self.faces.values()
                if f.get("records") and f["records"][0]["feature"] == feature_id]

    def _feature_of(self, face: dict) -> Optional[int]:
        recs = face.get("records") or []
        return recs[0]["feature"] if recs else None

    def blended_edge_points(self, feature_id: int) -> list[list[float]]:
        """One point per edge a fillet or chamfer replaced: the middle of where the two faces it
        joins meet, found from each edge face (FACE_ID tag 72) of the feature."""
        return [[round(c, 6) for c in p] for _, _, p in self._blended(feature_id)]

    def chamfer_setbacks(self, feature_id: int, d1: float, d2: float):
        """An unequal chamfer as (distance, angle deg, reference face point): which of the two
        faces each chamfered edge joins is cut back by d1 (the other by d2), told by stepping
        that far along each face from the edge and landing on the chamfer face. None unless
        every edge's d1 face is the same face."""
        ref = None
        for f, supports, p in self._blended(feature_id):
            n = [_normal_at(g["surface"], p) for g in supports]
            if None in n:
                return None
            # along each face, square to the edge (either way: the chamfer face tells)
            side = []
            for i in (0, 1):
                a, b = n[i], n[1 - i]
                t = _unit([b[k] - _dot(b, a) * a[k] for k in range(3)])
                if t is None:
                    return None
                side.append(t)

            def on_chamfer(q):
                o = _project(f["surface"], q)
                return o is not None and math.dist(o, q) < 1e-4

            fits = {}
            for i in (0, 1):
                for s1 in (1, -1):
                    for s2 in (1, -1):
                        q1 = [p[k] + s1 * d1 * side[i][k] for k in range(3)]
                        q2 = [p[k] + s2 * d2 * side[1 - i][k] for k in range(3)]
                        if on_chamfer(q1) and on_chamfer(q2):
                            fits[i] = [p[k] + 0.5 * s1 * d1 * side[i][k] for k in range(3)]
            if len(fits) != 1:
                return None
            (i, q), = fits.items()
            if ref is not None and ref[0] != supports[i]["id"]:
                return None
            ref = (supports[i]["id"], q)
        if ref is None:
            return None
        return d1, math.degrees(math.atan2(d2, d1)), [round(c, 6) for c in ref[1]]

    def _blended(self, feature_id: int):
        """(edge face, its two supports, point on the replaced edge) per edge a blend replaced."""
        out, seen = [], set()
        made = self._made_by(feature_id)
        # Faces the blend ends on (crossed, not touched tangentially) wherever that can be told:
        # an end of one of its faces is an end of all of them (a chain ends on the same face).
        ends = {n for f in made if f["records"][0]["tag"] == 72
                for n in f.get("neighbours", []) if n in self.faces
                and self._feature_of(self.faces[n]) != feature_id
                and self._tangent_along(f, self.faces[n], unknown=None) is False}
        for f in made:
            rec = f["records"][0]
            if rec["tag"] != 72 or not rec["index"]:
                continue
            key = rec["index"][0]
            if key in seen:
                continue
            supports = [self.faces[n] for n in f.get("neighbours", [])
                        if n in self.faces and self._feature_of(self.faces[n]) != feature_id]
            if len(supports) > 2:
                # Faces of features made later (higher ids) only trim this blend.
                supports = [g for g in supports
                            if (self._feature_of(g) or 0) < feature_id] or supports
            if len(supports) > 2:
                # A blend is tangent to the faces it rounds and crosses the ones it ends on.
                supports = [g for g in supports
                            if g["id"] not in ends and self._tangent_along(f, g)] or supports
            if len(supports) > 2:
                supports = [g for g in supports if not self._ends_on(f, g)]
            start = self.face_point(f, on_axis=False)
            if len(supports) != 2 or start is None:
                continue
            p = self._meet(supports[0]["surface"], supports[1]["surface"], start)
            if p is None:
                continue
            p = self._edge_middle(f, supports, p)
            if len(f.get("neighbours", [])) == 2:
                p = self._off_seam(p, supports)
            seen.add(key)
            out.append((f, supports, p))
        return out

    def _tangent_along(self, face: dict, other: dict, unknown=True):
        """Whether two faces meet tangentially along their shared edge; `unknown` when either
        surface's normal cannot be evaluated there."""
        shared = [e for e in self.edges_of.get(face["id"], [])
                  if other["id"] in (e.get("faces") or []) and e.get("midpoint_chord_mm")]
        if not shared:
            return unknown
        m = shared[0]["midpoint_chord_mm"]
        a, b = _normal_at(face["surface"], m), _normal_at(other["surface"], m)
        if a is None or b is None:
            return unknown
        return abs(_dot(a, b)) > 0.99

    @staticmethod
    def _off_seam(p, supports: list[dict]):
        """A blend round a closed ring edge (its face meets only its two supports) about an
        axis both supports share: the point turned 0.3 rad about that axis, off the quadrant
        points where a rebuilt revolved face's seam edge tends to lie."""
        axis = next(((g["surface"]["axis"], g["surface"]["origin"]) for g in supports
                     if g["surface"].get("type") in ("cylinder", "cone", "torus")
                     and g["surface"].get("axis")), None)
        if axis is None:
            return p
        a, o = _unit(axis[0]), axis[1]
        for g in supports:
            s = g["surface"]
            if s.get("type") == "plane":
                if abs(abs(_dot(s["normal"], a)) - 1) > 1e-6:
                    return p
            elif s.get("type") in ("cylinder", "cone", "torus") and s.get("axis"):
                if abs(abs(_dot(_unit(s["axis"]), a)) - 1) > 1e-6 or                         _line_dist(o, a, s["origin"]) > 1e-6:
                    return p
            else:
                return p
        w = _sub(p, o)
        h = _dot(w, a)
        r = [w[i] - h * a[i] for i in range(3)]
        c, sn = math.cos(0.3), math.sin(0.3)
        t = _cross(a, r)
        return [o[i] + h * a[i] + c * r[i] + sn * t[i] for i in range(3)]

    @staticmethod
    def _ends_on(face: dict, other: dict) -> bool:
        """A planar face the blend face ends on rather than replaces an edge of: square to a
        fillet's axis, or to a chamfer's face."""
        s, o = face["surface"], other["surface"]
        if o.get("type") != "plane":
            return False
        if s.get("type") in ("cylinder", "cone", "torus") and s.get("axis"):
            return abs(abs(_dot(o["normal"], s["axis"])) - 1) < 1e-6
        if s.get("type") == "plane":
            return abs(_dot(o["normal"], s["normal"])) < 1e-6
        return False

    @staticmethod
    def _meet(s1: dict, s2: dict, p):
        """Alternating projections from p onto two surfaces: a point on their intersection."""
        for _ in range(200):
            q = _project(s1, p)
            q = q and _project(s2, q)
            if q is None:
                return None
            if math.dist(p, q) < 1e-9:
                return q
            p = q
        return p

    def _edge_middle(self, face: dict, supports: list[dict], p):
        """For two planes the edge is a line: the middle of the edge face's extent along it."""
        s1, s2 = supports[0]["surface"], supports[1]["surface"]
        if p is None or s1.get("type") != "plane" or s2.get("type") != "plane":
            return p
        d = _unit(_cross(s1["normal"], s2["normal"]))
        if d is None:   # parallel planes: no line between them
            return p
        ts = [_dot(_sub(e["midpoint_chord_mm"], p), d) for e in self.edges_of.get(face["id"], [])
              if e.get("midpoint_chord_mm")]
        if not ts:
            return p
        m = (min(ts) + max(ts)) / 2
        return [p[i] + m * d[i] for i in range(3)]

    def cap_offsets(self, feature_id: int, origin, n) -> dict[int, float]:
        """{0: start cap, 1: end cap: signed offset along n from the sketch plane} of an
        extrusion's planar caps (FACE_ID tag 40, or 81 for a cut-extrude a sketch was dissected
        from; index 0 / 1), wherever they survive."""
        out: dict[int, float] = {}
        for f in self.faces.values():
            s = f["surface"]
            if s.get("type") != "plane" or abs(abs(_dot(s["normal"], n)) - 1) > 1e-6:
                continue
            for r in (f.get("records") or [])[:1]:  # its own face, not a pattern/mirror copy
                if r["feature"] == feature_id and r["tag"] in _CAP_TAGS and r["index"]                         and r["index"][0] in (0, 1):
                    out.setdefault(r["index"][0], _dot(_sub(s["origin"], origin), n))
        return out

    def removes_material(self, feature_id: int, origin, axis) -> Optional[bool]:
        """Whether an extrusion cut (True) or added (False) material, from a cap away from its
        sketch plane: a boss's cap faces away from the plane, a cut's floor faces back at it.
        None when no such cap survives."""
        for f in self.faces.values():
            s = f["surface"]
            if s.get("type") != "plane" or abs(abs(_dot(s["normal"], axis)) - 1) > 1e-6:
                continue
            if not any(r["feature"] == feature_id and r["tag"] in _CAP_TAGS
                       for r in (f.get("records") or [])[:1]):
                continue
            t = _dot(_sub(s["origin"], origin), axis)
            if abs(t) < 1e-6:
                continue
            out = _dot(s["normal"], axis) * (1 if f.get("sameSense", True) else -1)
            return out * t < 0
        # No cap: its side faces face away from the extrusion's inside for a boss, into it for
        # a cut (seen from the part).
        sides = [f for f in self._made_by(feature_id) if f["records"][0]["tag"] not in _CAP_TAGS]
        # Each profile's walls are seen from their own middle (one profile's walls touch)
        group = {f["id"]: f["id"] for f in sides}

        def root(i):
            while group[i] != i:
                i = group[i]
            return i
        for f in sides:
            for n in f.get("neighbours", []):
                if n in group:
                    group[root(n)] = root(f["id"])
        mid = {}
        for f in sides:
            p = self.face_point(f, on_axis=False)
            if p:
                mid.setdefault(root(f["id"]), []).append(p)
        mid = {k: _mean(v) for k, v in mid.items()}
        votes = 0
        for f in sides:
            c = mid.get(root(f["id"]))
            s, p = f["surface"], self.face_point(f, on_axis=False)
            sign = 1 if f.get("sameSense", True) else -1
            if s.get("type") in ("cylinder", "cone"):
                # The surface normal points away from the axis; the face's along it or not.
                votes += sign
            elif s.get("type") == "plane" and p:
                d = _dot(s["normal"], _sub(p, c)) * sign
                if abs(d) > 1e-6:
                    votes += 1 if d > 0 else -1
        return None if votes == 0 else votes < 0

    def side_tilt(self, feature_id: int, e) -> Optional[bool]:
        """Whether a drafted extrusion's side faces (seen from the part, outward) turn toward
        its direction e (True) or away (False); None without a tilted side face."""
        votes = 0
        for f in self._made_by(feature_id):
            if f["records"][0]["tag"] in _CAP_TAGS:
                continue
            s = f["surface"]
            if s.get("type") == "plane":
                nrm = [c * (1 if f.get("sameSense", True) else -1) for c in s["normal"]]
            elif f.get("normal"):
                nrm = f["normal"]
            else:
                continue
            d = _dot(nrm, e)
            if abs(d) > 1e-6 and abs(d) < 1 - 1e-6:
                votes += 1 if d > 0 else -1
        return None if votes == 0 else votes > 0

    def both_sides(self, feature_id: int, origin, n, tol: float = 1e-3) -> bool:
        ts = [_dot(_sub(e["midpoint_chord_mm"], origin), n)
              for f in self._made_by(feature_id) for e in self.edges_of.get(f["id"], [])
              if e.get("midpoint_chord_mm")]
        return bool(ts) and min(ts) < -tol and max(ts) > tol

    def end_plane_offset(self, feature_id: int, origin, e, tol: float = 1e-3) -> Optional[float]:
        """Where an extrusion without a depth or an end cap stops (Up To Next / Surface): the
        farthest plane parallel to its sketch that borders its own side faces, as an offset
        along its direction e. None when no such plane lies ahead of the sketch."""
        own = self._made_by(feature_id)
        ids = {f["id"] for f in own}
        ts = []
        for f in own:
            for nb in f.get("neighbours") or []:
                g = self.faces.get(nb)
                s = g["surface"] if g and nb not in ids else {}
                if s.get("type") == "plane" and abs(abs(_dot(s["normal"], e)) - 1) < 1e-6:
                    ts.append(_dot(_sub(s["origin"], origin), e))
        return max(ts) if ts and max(ts) > tol else None

    def side_offset(self, feature_id: int, origin, n) -> Optional[float]:
        pts = [p for p in (self.face_point(f) for f in self._made_by(feature_id)) if p]
        if not pts:
            return None
        return _dot(_sub(_mean(pts), origin), n)

    def removed_face_points(self, feature_id: int) -> list[list[float]]:
        """Faces a shell opened: faces of the body it hollowed that got no offset (inner) copy;
        each one's point is the mean of its edges' midpoints, as the COM extractor measures it."""
        def key(rec):
            return (rec["tag"], rec["feature"], rec["index"][0] if rec["index"] else None)
        offset = {key(f["records"][1]) for f in self._made_by(feature_id) if len(f["records"]) > 1}
        out = []
        for f in self.faces.values():
            recs = f.get("records") or []
            if not recs or recs[0]["feature"] == feature_id or key(recs[0]) in offset:
                continue
            if not self._touches_shell(f, feature_id):
                continue
            p = self.face_point(f)
            if p is not None:
                out.append([round(c, 6) for c in p])
        return out

    def _touches_shell(self, face: dict, feature_id: int) -> bool:
        return any(n in self.faces and self._feature_of(self.faces[n]) == feature_id
                   for n in face.get("neighbours", []))

    def holes(self, feature_id: int) -> list[dict]:
        """The drilled holes a Hole Wizard feature made, measured from its faces: per axis, the
        entry centre, drill direction (into the material), style, diameter, end condition,
        depth, counterbore/countersink and drill-point angle (model mm / degrees).

        The faces of one hole share an axis; their circle edges give where along it each face
        starts and ends and its radius there. An edge to a face of another feature is an opening:
        a hole open at both ends goes through (entered from its wider end), else it is blind,
        entered from its opening."""
        groups: list[dict] = []
        for f in self._made_by(feature_id):
            s = f["surface"]
            if s.get("type") in ("cylinder", "cone"):
                a, o = _unit(s["axis"]), s["origin"]
            elif s.get("type") == "plane":
                cs = [e["centre_mm"] for e in self.edges_of.get(f["id"], []) if e.get("centre_mm")]
                if not cs:
                    continue
                a, o = _unit(s["normal"]), cs[0]
            else:
                return []
            g = next((g for g in groups if abs(abs(_dot(g["a"], a)) - 1) < 1e-6
                      and _line_dist(g["o"], g["a"], o) < 1e-4), None)
            if g is None:
                g = {"a": a, "o": o, "faces": []}
                groups.append(g)
            g["faces"].append(f)
        return [h for h in (self._hole(g, feature_id) for g in groups) if h]

    def _hole(self, g: dict, feature_id: int) -> Optional[dict]:
        a, o = g["a"], g["o"]
        ids = {f["id"] for f in g["faces"]}
        spans, openings = [], []           # (type, t0, r0, t1, r1); (t, r) of opening circles
        for f in g["faces"]:
            circ = []
            for e in self.edges_of.get(f["id"], []):
                if not e.get("centre_mm") or not e.get("midpoint_chord_mm"):
                    continue
                t = _dot(_sub(e["centre_mm"], o), a)
                r = _line_dist(o, a, e["midpoint_chord_mm"])
                circ.append((t, r))
                others = [x for x in e.get("faces") or [] if x not in ids]
                if any(self._feature_of(self.faces[x]) != feature_id
                       for x in others if x in self.faces):
                    openings.append((t, r))
            if not circ:
                return None
            circ.sort()
            typ = f["surface"]["type"]
            if typ == "cone" and len({round(t, 6) for t, _ in circ}) == 1:
                # A drill point: one circle, the apex on the axis beyond it.
                t0 = circ[0][0]
                half = abs(f["surface"].get("half_angle") or 0.0)
                if half <= 0:
                    return None
                # A Parasolid cone widens along its axis from radius at its origin, which is
                # the base circle: the apex lies against the axis.
                sf = f["surface"]
                apex = [sf["origin"][i] - sf["radius"] / math.tan(half) * _unit(sf["axis"])[i]
                        for i in range(3)]
                spans.append(("tip", t0, sf["radius"], _dot(_sub(apex, o), a), 0.0))
            else:
                (t0, r0), (t1, r1) = circ[0], circ[-1]
                spans.append((typ, t0, r0, t1, r1))
        if not openings:
            return None
        ts = [t for sp in spans for t in (sp[1], sp[3])]
        lo, hi = min(ts), max(ts)
        open_lo = [r for t, r in openings if abs(t - lo) < 1e-4]
        open_hi = [r for t, r in openings if abs(t - hi) < 1e-4]
        through = bool(open_lo and open_hi)
        if not open_lo and not open_hi:
            return None
        entry_hi = (max(open_hi) > max(open_lo) + 1e-6) if through else bool(open_hi)
        sign, t_entry = (-1.0, hi) if entry_hi else (1.0, lo)
        d = [sign * x for x in a]
        prof = sorted(((typ, sign * (t0 - t_entry), r0, sign * (t1 - t_entry), r1)
                       for typ, t0, r0, t1, r1 in spans), key=lambda p: min(p[1], p[3]))
        prof = [(typ, *((u0, r0, u1, r1) if u0 <= u1 else (u1, r1, u0, r0)))
                for typ, u0, r0, u1, r1 in prof]
        cyls = [p for p in prof if p[0] == "cylinder"]
        if not cyls:
            return None
        bore = max(cyls, key=lambda p: p[3])
        hole = {"entry": [round(o[i] + t_entry * a[i], 6) for i in range(3)],
                "direction": [round(x, 9) for x in d], "style": "simple",
                "diameter": round(2 * bore[2], 6)}
        mouth = [p for p in prof if p is not bore and abs(p[1]) < 1e-4]
        cb = next((p for p in mouth if p[0] == "cylinder" and p[2] > bore[2] + 1e-6), None)
        cs = next((p for p in mouth if p[0] == "cone" and p[2] > p[4] + 1e-6), None)
        if cb:
            hole.update(style="cbore", cbore_d=round(2 * cb[2], 6), cbore_depth=round(cb[3], 6))
        elif cs:
            hole.update(style="csink", csink_d=round(2 * cs[2], 6),
                        csink_angle=round(2 * math.degrees(math.atan2(cs[2] - cs[4],
                                                                      cs[3] - cs[1])), 6))
        if through:
            hole["end"] = "through_all"
        else:
            hole.update(end="blind", depth=round(bore[3], 6))
            # A drill point narrows away from the entry to its apex below the bore.
            tip = next((p for p in prof if p[0] == "tip" and p[4] == 0.0 and p[3] > p[1]), None)
            if tip and abs(tip[1] - bore[3]) < 1e-4:
                hole["tip_angle"] = round(2 * math.degrees(math.atan2(tip[2], tip[3] - tip[1])), 6)
        return hole

    def seed_names_ids(self, feature_id: int) -> list[int]:
        ids: list[int] = []
        for f in self._made_by(feature_id):
            for r in f["records"][1:2]:
                if r["feature"] not in ids:
                    ids.append(r["feature"])
        return ids

    def seed_names(self, feature_id: int) -> list[str]:
        return [self.names.get(i, str(i)) for i in self.seed_names_ids(feature_id)]

    def mirror_plane(self, feature_id: int):
        """(unit normal, offset) of a mirror's plane (n . x = offset), voted over each copy face
        and the seed face it copies: their points differ along the normal, the midpoint lies on
        the plane. Pairs a later feature trimmed differently are outvoted."""
        votes: dict = {}
        for f in self._made_by(feature_id):
            if len(f["records"]) < 2:
                continue
            seed_rec = f["records"][1]
            p = self.face_point(f)
            for g in self.faces.values():
                r = (g.get("records") or [None])[0]
                if (not r or r["feature"] != seed_rec["feature"]
                        or r["index"][:1] != seed_rec["index"][:1]
                        or g["surface"].get("type") != f["surface"].get("type")):
                    continue
                fs, gs = f["surface"], g["surface"]
                if fs.get("type") == "plane":
                    # Reflection turns the seed's normal into the copy's: their difference is
                    # the mirror normal; the seed origin's image lies on the copy plane.
                    d = _unit(_sub(gs["normal"], fs["normal"]))
                    if d is None:
                        continue
                    if max(d, key=abs) < 0:
                        d = [-c for c in d]
                    x = gs["origin"]
                    nd = _dot(fs["normal"], d)
                    if abs(nd) < 1e-9:
                        continue
                    off = _dot(d, x) - (_dot(fs["normal"], x) - _dot(fs["normal"], fs["origin"]))                         / (2 * nd)
                else:
                    q = self.face_point(g)
                    d = _unit(_sub(p, q)) if p and q else None
                    if d is None:
                        continue
                    # One sign per normal: its largest component positive.
                    if max(d, key=abs) < 0:
                        d = [-c for c in d]
                    off = _dot(d, _mean([p, q]))
                key = (tuple(round(c, 4) for c in d), round(off, 3))
                votes[key] = votes.get(key, 0) + 1
        if not votes:
            return None
        (d, off), _ = max(votes.items(), key=lambda kv: kv[1])
        return list(d), off

    def instances(self, feature_id: int) -> dict[int, list[float]]:
        """{instance: centroid of its faces' sample points}; 0 is the seed. A pattern's copy
        faces carry the pattern's record (index = instance) over the seed face's record. Later
        features can consume a different face of each copy, so every centroid is taken over
        the seed faces all of the instances still have (else over each one's own faces)."""
        groups: dict[int, dict] = {}    # instance -> {(seed feature, face): [points]}
        full = set()                    # the seed faces' (feature, index[:2]) as copied
        for f in self._made_by(feature_id):
            p = self.face_point(f)
            if len(f["records"]) < 2 or p is None:
                continue
            idx, seed = f["records"][0]["index"], f["records"][1]
            groups.setdefault(idx[0] if idx else 1, {}).setdefault(
                (seed["feature"], tuple(seed["index"][:1])), []).append(p)
            full.add((seed["feature"], tuple(seed["index"][:2])))
        def seed_faces(n):
            out: dict = {}
            for f in self.faces.values():
                rec = f.get("records")
                if not rec or (rec[0]["feature"], tuple(rec[0]["index"][:n])) not in keys:
                    continue
                p = self.face_point(f)
                if p is not None:
                    out.setdefault((rec[0]["feature"], tuple(rec[0]["index"][:1])), []).append(p)
            return out
        keys = full
        seeds = seed_faces(2)
        if not seeds:
            # Older files number each face copy apart (index[1]): match the seed's first index.
            keys = {(fid, idx[:1]) for fid, idx in full}
            seeds = seed_faces(1)
        if seeds:
            groups[0] = seeds
        common = set.intersection(*(set(g) for g in groups.values())) if groups else set()
        return {k: _mean([p for key in (common or g) for p in g[key]])
                for k, g in groups.items()}
