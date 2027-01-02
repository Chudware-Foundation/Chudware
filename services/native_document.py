"""Bounded reads of the members of a native file that hold documents (contracts/stepplus.md §50).

Such a member has the 64 MiB of every other member, and beside them the geometry text of imports
(``embedded_brep``), which the engine writes for bodies read from other formats and for meshes.
The limits are those of core/doc/geometry_text.h.
"""
from __future__ import annotations

import re
import zipfile

MEMBERS = frozenset({"document.json", "source/document.json"})
MAX_ENTRY_BYTES = 64 << 20
MAX_GEOMETRY_TEXT_BYTES = 960 << 20
MAX_LARGE_RATIO = 20  # above MAX_ENTRY_BYTES; geometry text deflates to about a third

# A string can contain the key with its quotes, or end in it: the first quote is escaped there, and before
# one that begins a string JSON has no backslash. Text with an escape does not count, as in the engine.
_GEOMETRY_TEXT = re.compile(rb'(?<!\\)"embedded_brep"[ \t\r\n]*:[ \t\r\n]*"([ !#-\[\]-~]*)"')


def admitted(info: zipfile.ZipInfo) -> bool:
    """Whether the size an archive states for a document is one the engine would read."""
    return info.file_size <= MAX_ENTRY_BYTES or (
        info.file_size <= MAX_ENTRY_BYTES + MAX_GEOMETRY_TEXT_BYTES
        and info.file_size // max(1, info.compress_size) <= MAX_LARGE_RATIO)


def read(archive: zipfile.ZipFile, info: zipfile.ZipInfo, chunk_bytes: int = 1 << 20) -> bytes:
    """A document member. Raises ValueError above the limits, before it inflates past them."""
    chunks, size = [], 0
    if admitted(info):
        with archive.open(info) as member:
            while chunk := member.read(min(chunk_bytes, info.file_size - size + 1)):
                chunks.append(chunk)
                size += len(chunk)
                if size > info.file_size:
                    break
        data = b"".join(chunks)
        del chunks
        text = sum(found.end(1) - found.start(1) for found in _GEOMETRY_TEXT.finditer(data)) \
            if size > MAX_ENTRY_BYTES else 0
        if size == info.file_size and size - text <= MAX_ENTRY_BYTES:
            return data
    raise ValueError(f"{info.filename} is larger than {MAX_ENTRY_BYTES >> 20} MB")
