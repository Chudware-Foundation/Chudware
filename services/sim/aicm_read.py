"""services/sim/aicm_read.py — the AICM parser, without OpenCASCADE.

Reading an engine mesh needs only struct and numpy. It lives apart from
``tessellate.py`` (the writer, which imports OCP at module level) because importing
OCP costs a process ~100 MB of anonymous memory and ~150 MB of mapped code: every
render, measurement and thumbnail in the services worker parses AICM, and none of
them needs the OCP kernel.
"""
from __future__ import annotations

import struct
from typing import Optional

import numpy as np


# ---------------------------------------------------------------------------
# AICM parser — tolerant of unknown fourccs
# ---------------------------------------------------------------------------
# Bytes the placed copies of prototype meshes may take together: an instance record is far
# smaller than the mesh it repeats, so the file's own size bounds nothing.
MAX_INSTANCED_BYTES = 4 << 30


def read_aicm(data: bytes, copy: bool = True, normals: bool = True) -> dict:
    """Parse AICM binary, returning a structured dict.

    With ``copy=False`` the arrays are read-only views of ``data`` and keep all of it alive:
    for a caller that copies what it needs and drops the rest. ``normals=False`` leaves each
    ``nrm`` None, which saves rotating them for every placed copy of a mesh.

    Returns::

        {
          "version": 1,
          "bodies": [
            {
              "body_id": int,
              "name": str,
              "color": (f,f,f),
              "n_verts": int,
              "n_tris": int,
              "pos": np.ndarray (n_verts, 3),
              "nrm": np.ndarray (n_verts, 3),
              "idx": np.ndarray (n_tris, 3),
              "faces": [{"face_id","first_tri","tri_count","surf_type"}, ...],
              "edges": [{"edge_id","first_pt","pt_count","curve_type"}, ...],
              "edge_pts": np.ndarray (total_pts, 3),
              "verts": [{"vertex_id","xyz"}, ...],
            }, ...
          ],
          "scalars": [{"body_id","name","vmin","vmax","values"}, ...],
          "displacements": [{"body_id","scale_hint","vectors"}, ...],
          "lines": [{"name","polylines":[np.ndarray],"scalars":[np.ndarray]|None}, ...],
        }
    """
    offset = 0

    def _read(n: int) -> bytes:
        nonlocal offset
        chunk_bytes = data[offset : offset + n]
        offset += n
        return chunk_bytes

    def _u32() -> int:
        return struct.unpack_from("<I", _read(4))[0]

    def _u64() -> int:
        return struct.unpack_from("<Q", _read(8))[0]

    def _f32() -> float:
        return struct.unpack_from("<f", _read(4))[0]

    def _read_str() -> str:
        blen = struct.unpack_from("<H", _read(2))[0]
        return _read(blen).decode("utf-8")

    def _floats(n: int) -> np.ndarray:
        # Keep the result writable and independent of the packet. Slicing bytes
        # here used to allocate another complete array before the copy.
        nonlocal offset
        values = np.frombuffer(data, dtype="<f4", count=n, offset=offset)
        offset += n * 4
        return values.astype(np.float32) if copy else values

    def _uints(n: int) -> np.ndarray:
        nonlocal offset
        values = np.frombuffer(data, dtype="<u4", count=n, offset=offset)
        offset += n * 4
        return values.astype(np.uint32) if copy else values

    # File header
    magic = _read(4)
    assert magic == b"AICM", f"Bad magic: {magic!r}"
    version = _u32()
    chunk_count = _u32()

    result: dict = {
        "version": version,
        "bodies": [],
        "scalars": [],
        "displacements": [],
        "lines": [],
    }

    # Current body index for chunks that bind to the preceding BODY
    current_body: Optional[dict] = None
    # PROT meshes by prototype id (contracts/mesh_format.md §6). A PROT payload nests its
    # mesh's BODY/FACE/EDGE/VERT chunks, read by this same loop; each INST places a copy.
    prototypes: dict[int, dict] = {}
    prototype_id: Optional[int] = None
    prototype_chunks = 0
    instanced_bytes = 0
    chunks_left = chunk_count

    while chunks_left > 0:
        chunks_left -= 1
        fourcc = _read(4)
        payload_len = _u64()
        payload_start = offset

        if fourcc == b"PROT":
            prototype_id = _u32()
            prototype_chunks = 4
            chunks_left += 4
            current_body = None
            continue

        if fourcc == b"INST":
            body_id = _u32()
            name = _read_str()
            color = struct.unpack_from("<3f", _read(12))
            metallic = _f32()
            roughness = _f32()
            source = prototypes[_u32()]
            instanced_bytes += (2 * source["pos"].nbytes  # and as much for the normals
                                + source["edge_pts"].nbytes + 64 * len(source["verts"]))
            if instanced_bytes > MAX_INSTANCED_BYTES:
                raise ValueError("AICM instances exceed the mesh size limit")
            m = np.frombuffer(_read(96), dtype="<f8").reshape(3, 4)
            rot, shift = m[:, :3], m[:, 3]

            def _place(points: np.ndarray) -> np.ndarray:
                return (points.astype(np.float64) @ rot.T + shift).astype(np.float32)

            current_body = None
            result["bodies"].append(
                {
                    **source,
                    "body_id": body_id,
                    "name": name,
                    "color": color,
                    "metallic": metallic,
                    "roughness": roughness,
                    "pos": _place(source["pos"]),
                    "nrm": ((source["nrm"].astype(np.float64) @ rot.T).astype(np.float32)
                            if normals else None),
                    "edge_pts": _place(source["edge_pts"]),
                    "verts": [
                        {
                            "vertex_id": v["vertex_id"],
                            "xyz": tuple(_place(np.asarray([v["xyz"]], dtype=np.float32))[0].tolist()),
                        }
                        for v in source["verts"]
                    ],
                }
            )

        elif fourcc == b"BODY":
            body_id = _u32()
            name = _read_str()
            color = struct.unpack_from("<3f", _read(12))
            n_verts = _u32()
            n_tris = _u32()
            pos = _floats(3 * n_verts).reshape(n_verts, 3)
            nrm = _floats(3 * n_verts).reshape(n_verts, 3)
            idx = _uints(3 * n_tris).reshape(n_tris, 3)
            # C32-A material trailer: present iff the chunk has >=8 bytes left after idx (old files
            # without it fall back to the dielectric default and are skipped by the boundary re-sync).
            metallic, roughness = 0.0, 0.5
            if offset - payload_start + 8 <= payload_len:
                metallic = _f32()
                roughness = _f32()
            current_body = {
                "body_id": body_id,
                "name": name,
                "color": color,
                "metallic": metallic,
                "roughness": roughness,
                "n_verts": n_verts,
                "n_tris": n_tris,
                "pos": pos,
                "nrm": nrm if normals else None,
                "idx": idx,
                "faces": [],
                "edges": [],
                "edge_pts": np.zeros((0, 3), dtype=np.float32),
                "verts": [],
            }
            if prototype_chunks:
                prototypes[prototype_id] = current_body
            else:
                result["bodies"].append(current_body)

        elif fourcc == b"FACE":
            n_faces = _u32()
            faces = []
            for _ in range(n_faces):
                face_id = _u32()
                first_tri = _u32()
                tri_count = _u32()
                surf_type = struct.unpack_from("<B", _read(1))[0]
                faces.append(
                    {
                        "face_id": face_id,
                        "first_tri": first_tri,
                        "tri_count": tri_count,
                        "surf_type": surf_type,
                    }
                )
            if current_body is not None:
                current_body["faces"] = faces

        elif fourcc == b"EDGE":
            n_edges = _u32()
            edges = []
            for _ in range(n_edges):
                edge_id = _u32()
                first_pt = _u32()
                pt_count = _u32()
                curve_type = struct.unpack_from("<B", _read(1))[0]
                edges.append(
                    {
                        "edge_id": edge_id,
                        "first_pt": first_pt,
                        "pt_count": pt_count,
                        "curve_type": curve_type,
                    }
                )
            total_pts = _u32()
            edge_pts = _floats(3 * total_pts).reshape(total_pts, 3) if total_pts > 0 else np.zeros((0, 3), dtype=np.float32)
            if current_body is not None:
                current_body["edges"] = edges
                current_body["edge_pts"] = edge_pts

        elif fourcc == b"VERT":
            n = _u32()
            verts = []
            for _ in range(n):
                vid = _u32()
                xyz = struct.unpack_from("<3f", _read(12))
                verts.append({"vertex_id": vid, "xyz": xyz})
            if current_body is not None:
                current_body["verts"] = verts

        elif fourcc == b"SCLR":
            body_id = _u32()
            name = _read_str()
            vmin = _f32()
            vmax = _f32()
            n = _u32()
            values = _floats(n)
            result["scalars"].append(
                {"body_id": body_id, "name": name, "vmin": vmin, "vmax": vmax, "values": values}
            )

        elif fourcc == b"DISP":
            body_id = _u32()
            scale_hint = _f32()
            n = _u32()
            vectors = _floats(3 * n).reshape(n, 3)
            result["displacements"].append(
                {"body_id": body_id, "scale_hint": scale_hint, "vectors": vectors}
            )

        elif fourcc == b"LINS":
            name = _read_str()
            n_lines = _u32()
            pts_per_line = list(_uints(n_lines))
            total_pts = _u32()
            all_pts = _floats(3 * total_pts).reshape(total_pts, 3) if total_pts > 0 else np.zeros((0, 3), dtype=np.float32)
            has_scalar = struct.unpack_from("<B", _read(1))[0]
            polylines = []
            cursor = 0
            for count in pts_per_line:
                polylines.append(all_pts[cursor : cursor + count])
                cursor += count
            scalars_out: Optional[list] = None
            if has_scalar:
                all_s = _floats(total_pts)
                scalars_out = []
                cursor = 0
                for count in pts_per_line:
                    scalars_out.append(all_s[cursor : cursor + count])
                    cursor += count
            result["lines"].append(
                {"name": name, "polylines": polylines, "scalars": scalars_out}
            )

        # Skip unknown chunks and any versioned trailers without copying them.
        offset = payload_start + payload_len
        if prototype_chunks:
            prototype_chunks -= 1
            if not prototype_chunks:
                current_body = None

    return result
