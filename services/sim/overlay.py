"""C19 sim-result overlay packaging.

The native static/modal solvers produce results on a volume mesh. The viewport renders the AICM surface tessellation
(``contracts/mesh_format.md``). This module bridges the two:

* :func:`static_overlay` — tessellate the analysed STEP surface, map each volume-node scalar
  (von Mises, |u|, FoS) + displacement vector to the nearest surface vertex, and write an AICM
  with SCLR + DISP chunks.
* :func:`streamlines_chunk` — pack flow streamlines as a LINS chunk coloured by speed.

Packaging is separate from the worker dispatcher.
"""

from __future__ import annotations

import tempfile
from pathlib import Path
from typing import Optional

import numpy as np


# --------------------------------------------------------------------------- STEP surface tess


def tessellate_step_surface(step_path: str):
    """Load a STEP file and tessellate its surface to an AICM BodyTess (body_id 1)."""
    from build123d import import_step
    from services.sim import tessellate as tess

    shape = import_step(step_path)
    raw = shape.wrapped if hasattr(shape, "wrapped") else shape
    bt = tess.tessellate_body(raw, body_id=1, name="Body1", color=(0.71, 0.76, 0.82))
    return bt


def _surface_verts(bt) -> np.ndarray:
    """(n_verts, 3) surface vertex positions from a BodyTess."""
    return np.asarray(bt.pos, dtype=np.float64).reshape(-1, 3)


def _map_to_surface(surf_xyz: np.ndarray, vol_xyz: np.ndarray,
                    vol_values: np.ndarray) -> np.ndarray:
    """For each surface vertex, take the value of the nearest volume node (brute-force kNN=1).

    surf_xyz: (m, 3); vol_xyz: (n, 3); vol_values: (n,) or (n, k).
    Returns (m,) or (m, k).
    """
    m = surf_xyz.shape[0]
    out_shape = (m,) if vol_values.ndim == 1 else (m, vol_values.shape[1])
    out = np.zeros(out_shape, dtype=np.float64)
    chunk = 2048
    for i in range(0, m, chunk):
        s = surf_xyz[i:i + chunk]                       # (c, 3)
        d = np.linalg.norm(s[:, None, :] - vol_xyz[None, :, :], axis=-1)  # (c, n)
        nn = np.argmin(d, axis=1)                        # (c,)
        out[i:i + chunk] = vol_values[nn]
    return out


# --------------------------------------------------------------------------- static / modal


def static_overlay(step_path: str, vol_points: np.ndarray, von_mises: np.ndarray,
                   disp_mag: np.ndarray, displacement: np.ndarray,
                   yield_mpa: float, summary: dict) -> str:
    """Write an AICM overlay for a static result. Returns the temp .aicm path.

    SCLR chunks: ``von_mises`` (MPa), ``displacement_mag`` (mm), ``fos`` (clamped 0..15).
    DISP chunk: per-surface-vertex displacement vectors with a scale_hint chosen so peak
    deformation reads as ~10% of the part bbox diagonal at scale 1.
    """
    from services.sim import tessellate as tess

    bt = tessellate_step_surface(step_path)
    surf = _surface_verts(bt)
    vol = np.asarray(vol_points, dtype=np.float64)

    vm_s = _map_to_surface(surf, vol, np.asarray(von_mises, dtype=np.float64))
    dm_s = _map_to_surface(surf, vol, np.asarray(disp_mag, dtype=np.float64))
    dvec_s = _map_to_surface(surf, vol, np.asarray(displacement, dtype=np.float64))

    with np.errstate(divide="ignore", invalid="ignore"):
        fos_s = np.where(vm_s > 1e-9, yield_mpa / vm_s, 15.0)
    fos_s = np.clip(fos_s, 0.0, 15.0)

    # scale_hint: make peak displacement read as ~10% of the bbox diagonal at scale 1.
    bb_diag = float(np.linalg.norm(surf.max(axis=0) - surf.min(axis=0))) if len(surf) else 1.0
    peak = float(np.max(dm_s)) if len(dm_s) and np.max(dm_s) > 1e-12 else 1.0
    scale_hint = (0.1 * bb_diag / peak) if peak > 1e-12 else 1.0

    chunks = [
        tess.scalar_chunk(1, "von_mises", vm_s,
                          vmin=0.0, vmax=float(summary.get("max_von_mises_mpa", np.max(vm_s)))),
        tess.scalar_chunk(1, "displacement_mag", dm_s,
                          vmin=0.0, vmax=float(summary.get("max_disp_mm", np.max(dm_s)))),
        tess.scalar_chunk(1, "fos", fos_s, vmin=0.0, vmax=5.0),
        tess.disp_chunk(1, float(scale_hint), dvec_s),
    ]
    return _write_temp(bt, chunks)


def modal_overlay(step_path: str, vol_points: np.ndarray,
                  mode_shape: np.ndarray, freq_hz: float) -> str:
    """Write an AICM overlay for one modal mode: DISP of the mode shape + SCLR of its magnitude."""
    from services.sim import tessellate as tess

    bt = tessellate_step_surface(step_path)
    surf = _surface_verts(bt)
    vol = np.asarray(vol_points, dtype=np.float64)

    shp = np.asarray(mode_shape, dtype=np.float64).reshape(-1, 3)
    dvec_s = _map_to_surface(surf, vol, shp)
    mag = np.linalg.norm(dvec_s, axis=1)
    norm = float(np.max(mag)) if len(mag) and np.max(mag) > 1e-12 else 1.0

    bb_diag = float(np.linalg.norm(surf.max(axis=0) - surf.min(axis=0))) if len(surf) else 1.0
    scale_hint = (0.15 * bb_diag / norm) if norm > 1e-12 else 1.0

    chunks = [
        tess.scalar_chunk(1, "mode_amplitude", mag, vmin=0.0, vmax=norm),
        tess.disp_chunk(1, float(scale_hint), dvec_s),
    ]
    return _write_temp(bt, chunks)


def _write_temp(bt, chunks) -> str:
    from services.sim import tessellate as tess
    with tempfile.NamedTemporaryFile(suffix=".aicm", delete=False) as tf:
        tmp = tf.name
    tess.write_aicm_file(tmp, [bt], extra_chunks=chunks)
    return tmp


# --------------------------------------------------------------------------- flow


def streamlines_chunk(streamline_points: list, streamline_speeds: list) -> Optional[bytes]:
    """Pack LBM streamlines as a LINS chunk coloured by speed (m/s). None if empty."""
    from services.sim import tessellate as tess
    polys = [np.asarray(p, dtype=np.float32).reshape(-1, 3) for p in streamline_points
             if len(p) >= 2]
    if not polys:
        return None
    speeds = []
    for p, s in zip(streamline_points, streamline_speeds):
        if len(p) >= 2:
            speeds.append(np.asarray(s, dtype=np.float32).reshape(-1))
    return tess.lines_chunk("streamlines", polys, scalars=speeds)
