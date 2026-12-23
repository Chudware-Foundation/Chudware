"""SolidWorks file container and plain-text streams, read without SolidWorks.

A SolidWorks 2015+ document is a sequence of deflate-compressed streams. Each stream's header
sits four bytes before the signature ``14 00 06 00 08 00``: CRC-32 of the inflated bytes at +14,
compressed size at +18, inflated size at +22, name length at +26, and the name (each byte rotated
left by the file's byte 7) at +30, followed by the raw-deflate data. This mirrors
``extern/sldprt/src/container/modern.js`` (Apache-2.0), which the native B-rep reader uses.

Pre-2015 documents are OLE2 compound files; their streams are read with the OLE2 reader in the
same module family (``olefile`` is not a dependency: :func:`read_ole2` is a small reader for
the subset SolidWorks writes).

The ``swXmlContents/KeyWords`` stream (2015+) is UTF-8 XML listing every FeatureManager node
with its FeatureManager id, name, type and driving dimension values; :func:`keywords` parses it.
"""
from __future__ import annotations

import re
import struct
import xml.etree.ElementTree as ET
import zlib
from dataclasses import dataclass, field
from pathlib import Path

# Inflated bytes one document may expand to.
_MAX_INFLATED = 512 * 1024 * 1024
_SIG = b"\x14\x00\x06\x00\x08\x00"


def _rol(b: int, s: int) -> int:
    s &= 7
    return b if not s else ((b << s) | (b >> (8 - s))) & 0xFF


def is_ole2(data: bytes) -> bool:
    return data[:4] == b"\xD0\xCF\x11\xE0"


def _inflate(raw: bytes, wbits: int, limit: int) -> bytes | None:
    """``raw`` inflated, or None when it is damaged or longer than ``limit``."""
    decoder = zlib.decompressobj(wbits)
    try:
        body = decoder.decompress(raw, limit + 1)
    except zlib.error:
        return None
    return body if decoder.eof and len(body) <= limit else None


def read_modern(data: bytes) -> dict[str, bytes]:
    """Every named stream of a SolidWorks 2015+ document: {name: inflated bytes}."""
    key = data[7] if len(data) > 7 else 0
    out: dict[str, bytes] = {}
    total = 0
    pos = data.find(_SIG)
    while pos >= 0:
        h = pos - 4
        if h >= 0 and h + 30 <= len(data):
            csize, usize, nsize = struct.unpack_from("<III", data, h + 18)
            if nsize <= 1024 and csize <= 50_000_000:
                ns = h + 30
                ds = ns + nsize
                de = ds + csize
                if 0 < csize and de <= len(data):
                    name = bytes(_rol(b, key) for b in data[ns:ds]).decode("latin-1")
                    if name and name not in out and re.fullmatch(r"[\x20-\x7e]+", name):
                        raw = data[ds:de]
                        limit = min(usize, _MAX_INFLATED - total)
                        body = _inflate(raw, -15, limit)
                        if body is None:
                            body = _inflate(raw, 15, limit)
                        crc = struct.unpack_from("<I", data, h + 14)[0]
                        if body is not None and len(body) == usize and zlib.crc32(body) == crc:
                            out[name] = body
                            total += usize
        pos = data.find(_SIG, pos + 1)
    return out


def read_ole2(data: bytes) -> dict[str, bytes]:
    """Every stream of an OLE2 compound document (pre-2015 SolidWorks): {path: bytes}."""
    if not is_ole2(data):
        raise ValueError("not an OLE2 compound document")
    sec_shift, mini_shift = struct.unpack_from("<HH", data, 30)
    ssz, msz = 1 << sec_shift, 1 << mini_shift
    n_fat, dir_start, _, mini_cutoff, mini_fat_start, n_mini_fat, difat_start, n_difat = \
        struct.unpack_from("<IIIIIIII", data, 44)
    sector = lambda i: data[(i + 1) * ssz:(i + 2) * ssz]  # noqa: E731
    difat = list(struct.unpack_from("<109I", data, 76))
    nxt = difat_start
    seen_difat: set[int] = set()
    for _ in range(n_difat):
        if nxt in seen_difat:
            raise ValueError("the OLE2 sector table loops")
        seen_difat.add(nxt)
        s = sector(nxt)
        vals = struct.unpack_from(f"<{ssz // 4}I", s)
        difat.extend(vals[:-1])
        nxt = vals[-1]
    fat: list[int] = []
    for i in dict.fromkeys(difat[:n_fat]):  # a sector lists once in a sound file
        if i < 0xFFFFFFFA:
            fat.extend(struct.unpack_from(f"<{ssz // 4}I", sector(i)))

    def chain(start: int, table: list[int]) -> list[int]:
        out, seen = [], set()
        while start < 0xFFFFFFFA and start not in seen and start < len(table):
            seen.add(start)
            out.append(start)
            start = table[start]
        return out

    def read_chain(start: int) -> bytes:
        return b"".join(sector(i) for i in chain(start, fat))

    dirs = read_chain(dir_start)
    entries = []
    for off in range(0, len(dirs) - 127, 128):
        nlen = struct.unpack_from("<H", dirs, off + 64)[0]
        name = dirs[off:off + max(0, nlen - 2)].decode("utf-16le", "replace")
        typ = dirs[off + 66]
        left, right, child = struct.unpack_from("<iii", dirs, off + 68)
        start, size = struct.unpack_from("<II", dirs, off + 116)
        entries.append(dict(name=name, type=typ, left=left, right=right, child=child,
                            start=start, size=size))
    mini_fat: list[int] = []
    if n_mini_fat:
        mf = read_chain(mini_fat_start)
        mini_fat = list(struct.unpack_from(f"<{len(mf) // 4}I", mf))
    root = entries[0] if entries else None
    mini_stream = read_chain(root["start"]) if root else b""
    out: dict[str, bytes] = {}
    total = 0
    walked: set[int] = set()

    def walk(idx: int, prefix: str) -> None:
        nonlocal total
        if idx < 0 or idx >= len(entries) or idx in walked:
            return
        walked.add(idx)
        e = entries[idx]
        walk(e["left"], prefix)
        walk(e["right"], prefix)
        path = prefix + e["name"]
        if e["type"] == 2:
            if e["size"] < mini_cutoff:
                body = b"".join(mini_stream[i * msz:(i + 1) * msz]
                                for i in chain(e["start"], mini_fat))
            else:
                body = read_chain(e["start"])
            out[path] = body[:e["size"]]
            total += len(out[path])
            if total > _MAX_INFLATED:
                raise ValueError("the OLE2 streams exceed the size limit")
        elif e["type"] == 1:
            walk(e["child"], path + "/")

    if root is not None:
        walk(root["child"], "")
    return out


def read_streams(path_or_bytes) -> dict[str, bytes]:
    data = path_or_bytes if isinstance(path_or_bytes, (bytes, bytearray)) \
        else Path(path_or_bytes).read_bytes()
    return read_ole2(data) if is_ole2(data) else read_modern(bytes(data))


def saved_version(streams: dict[str, bytes]) -> int | None:
    """The _MO_VERSION_<n> SolidWorks release code that last saved the document."""
    best = None
    for name in streams:
        m = re.search(r"(?:^|/)_MO_VERSION_(\d+)(?:/|$)", name)
        if m:
            best = max(best or 0, int(m.group(1)))
    return best


# ---------------------------------------------------------------------------
# swXmlContents/KeyWords
# ---------------------------------------------------------------------------
@dataclass
class KwNode:
    id: int
    tag: str                      # Extrusion | Feature | Sketch | Cut | HoleWizard | ...
    name: str
    type: str                     # the Type attribute ("Boss-Extrude", "Fillet", "" for sketches)
    dims: list[tuple[str, str]] = field(default_factory=list)   # (name, display text)
    attrs: dict = field(default_factory=dict)


# FeatureManager housekeeping nodes: never geometry, never translated.
HOUSEKEEPING_TYPES = {
    "Annotations", "Surface Bodies", "Solid Bodies", "SOLIDWORKS Materials", "Ambient",
    "Directional", "Equations", "Notes", "Exploded Views", "Markups", "Sensors", "Favorites",
    "History", "Selection Sets", "Lights and Cameras", "Design Binder", "Comments",
    "ConfigurationManager", "Tables", "Configuration Table", "Live Section Planes",
    "Lights, Cameras and Scene", "Detail Folder", "Workflow Sensitive", "Configuration Comments",
    "Graphics Bodies", "MateReferences", "Attribute", "Default", "Spot", "Point Light",
}


def keywords(streams: dict[str, bytes]) -> list[KwNode]:
    raw = streams.get("swXmlContents/KeyWords")
    if not raw:
        return []
    text = raw.decode("utf-8", "replace")
    text = text[text.find("<"):]
    try:
        root = ET.fromstring(text)
    except ET.ParseError:
        return []
    out = []
    for el in root:
        if "id" not in el.attrib:
            continue
        try:
            nid = int(el.attrib["id"])
        except ValueError:
            continue
        dims = [(d.attrib.get("Name", ""), (d.text or "").strip())
                for d in el if d.tag == "Dimension"]
        out.append(KwNode(nid, el.tag, el.attrib.get("Name", ""), el.attrib.get("Type", ""),
                          dims, {k: v for k, v in el.attrib.items()
                                 if k not in ("id", "Name", "Type")}))
    return out
