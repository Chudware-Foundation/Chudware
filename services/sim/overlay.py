"""C19 sim-result overlay packaging.

OpenFOAM results sit on a volume mesh; the viewport renders the AICM surface tessellation
(``contracts/mesh_format.md``). :func:`streamlines_chunk` packs flow streamlines as a LINS chunk
coloured by speed.

Packaging is separate from the worker dispatcher.
"""

from __future__ import annotations

from typing import Optional

import numpy as np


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
