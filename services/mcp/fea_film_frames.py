"""FEA film frames, rendered in a disposable child process.

render_animation(kind='fea') draws a solved .vtu with pyvista. Its offscreen VTK/EGL
context (Mesa llvmpipe in the hosted image) takes 160-440 MiB that the process never gives
back after the plotter closes: rendered in the services worker, every FEA film left the
worker about half a gigabyte larger for the rest of the session. This module runs as a
child (``python -m services.mcp.fea_film_frames <spec.json>``) so that memory goes back to
the system when the frames are written.

The child imports only numpy and pyvista, never the MCP tool modules or the engine.
"""
from __future__ import annotations

import json
import math
import os
import sys

_GENERIC_VON_MISES = ("von_mises", "vonmises", "von_mises_mpa")
_CELL_AVERAGED_NOTE = ("The file has this field only as cell data. The frames show, at each "
                       "node, the volume-weighted average of the retained incident cells.")


def cell_to_point_average(grid, values):
    """Volume-weighted nodal average of a cell scalar, the rule the topology engine uses
    for reanalysis.vtu point von Mises: only cells with retained == 1 count (all cells when
    the file has no `retained` array); a node with no counted cell gets 0."""
    import numpy as np  # noqa: PLC0415
    vol = np.abs(np.asarray(grid.compute_cell_sizes(length=False, area=False, volume=True)
                            .cell_data["Volume"], dtype=float))
    if "retained" in grid.cell_data:
        vol = vol * (np.asarray(grid.cell_data["retained"], dtype=float) > 0)
    offsets = np.asarray(grid.offset, dtype=np.int64)
    conn = np.asarray(grid.cell_connectivity, dtype=np.int64)
    owner = np.repeat(np.arange(grid.n_cells), np.diff(offsets))
    weight = np.zeros(grid.n_points)
    total = np.zeros(grid.n_points)
    np.add.at(weight, conn, vol[owner])
    np.add.at(total, conn, vol[owner] * np.asarray(values, dtype=float)[owner])
    out = np.zeros(grid.n_points)
    np.divide(total, weight, out=out, where=weight > 0)
    return out


def fea_field(grid, field: str) -> tuple:
    """Resolve (point field, displacement field or None, source) for an FEA film.

    source is "point" for a solved point field. If the requested von Mises exists only as
    cell data (a topology reanalysis.vtu written before point stress), it becomes a point
    field of the same name in `grid` and source is "cell_averaged". A per-case stress
    (von_mises@<case>) warps only by displacement@<case>; without it there is no warp."""
    names = list(grid.point_data.keys())
    cells = list(grid.cell_data.keys())
    generic = field.lower() in _GENERIC_VON_MISES
    fld = field if field in names else next(
        (n for n in names if generic and n.lower() in _GENERIC_VON_MISES), None)
    source = "point"
    if fld is None:
        cell = field if field in cells else next(
            (n for n in cells if generic and n.lower() in _GENERIC_VON_MISES), None)
        if cell is not None:
            grid.point_data[cell] = cell_to_point_average(grid, grid.cell_data[cell])
            fld, source = cell, "cell_averaged"
    if fld is None:
        per_case = sorted({n for n in names + cells if n.startswith("von_mises@")})
        hint = (f"Set field to one of {per_case}." if per_case else
                "Solve with run_fea_static(vtu_path=...) to get one.")
        raise ValueError(f"no von Mises field '{field}' (point fields: {names or 'none'}; "
                         f"cell fields: {cells or 'none'}). {hint}")
    case = fld.partition("@")[2]
    if case:
        disp = f"displacement@{case}" if f"displacement@{case}" in names else None
    else:
        disp = next((n for n in names if n.lower().startswith("disp")), None)
    return fld, disp, source


def render_frames(vtu_path: str, out_dir: str, frames: int, size, cam_dir,
                  warp_mm, field: str) -> dict:
    """Frames of a SOLVED field: von Mises on the warped mesh over the undeformed outline.

    The warp ramps 0 -> `warp_mm` of peak displacement so the deformation reads at all (a
    real 0.44 mm deflection on a 230 mm post is invisible at true scale); the grey wireframe
    of the UNDEFORMED grid stays behind it, which is what makes the exaggeration honest —
    the viewer sees both states. Returns the measured record (peak field value, peak
    displacement, node/cell counts, warp factor, field source)."""
    import numpy as np  # noqa: PLC0415
    import pyvista as pv  # noqa: PLC0415
    pv.OFF_SCREEN = True
    grid = pv.read(vtu_path)
    try:
        fld, disp, source = fea_field(grid, field)
    except ValueError as exc:
        raise ValueError(f"{vtu_path}: {exc}") from None
    vals = np.asarray(grid.point_data[fld], dtype=float)
    peak = float(np.nanmax(vals))
    peak_disp = 0.0
    if disp is not None:
        d = np.asarray(grid.point_data[disp], dtype=float)
        peak_disp = float(np.nanmax(np.linalg.norm(d, axis=1))) if d.ndim == 2 else \
            float(np.nanmax(np.abs(d)))
    span = float(np.linalg.norm(np.asarray(grid.bounds[1::2]) - np.asarray(grid.bounds[::2])))
    # Default exaggeration: peak deflection drawn at 6 % of the model diagonal — the same
    # rule ParaView's "auto" warp uses, stated in the caption as a factor so it is never
    # mistaken for true scale.
    target = float(warp_mm) if warp_mm else 0.06 * span
    factor = (target / peak_disp) if (peak_disp > 1e-12) else 0.0
    # Only the boundary is ever seen: warp and draw the surface, which carries the
    # point fields, and let the volume go. Warping the whole volume once per frame
    # copied every node and cell of a fine tet10 result each time. Every other array
    # would be copied by each warp and never drawn.
    surf = grid.extract_surface(algorithm="dataset_surface")
    keep = {fld, disp}
    for name in [n for n in surf.point_data.keys() if n not in keep]:
        del surf.point_data[name]
    surf.cell_data.clear()
    center, n_points, n_cells = tuple(grid.center), int(grid.n_points), int(grid.n_cells)
    cell_order = (("tet10" if grid.get_cell(0).n_points == 10 else "tet4")
                  if n_cells else "unknown")
    del grid
    written = []
    for i in range(frames):
        t = 0.5 - 0.5 * math.cos(math.pi * i / max(1, frames - 1))
        pl = pv.Plotter(off_screen=True, window_size=[int(size[0]), int(size[1])])
        # The frames are rendered at up to twice the film size and downsampled with
        # Lanczos, which already antialiases. pyvista's default 8x MSAA on top changed
        # under 0.1 % of the final pixels and cost 160 MiB of render buffers.
        pl.ren_win.SetMultiSamples(0)
        pl.set_background("#101114")
        pl.add_mesh(surf, style="wireframe", color="#4a4d55", line_width=1, opacity=0.55)
        warped = (surf.warp_by_vector(disp, factor=factor * t) if disp is not None else surf)
        pl.add_mesh(warped, scalars=fld, cmap="turbo", clim=[0.0, peak],
                    scalar_bar_args={"title": f"{fld} (MPa)", "color": "#e0e2e8",
                                     "n_labels": 5, "vertical": True, "position_x": 0.88,
                                     "position_y": 0.12, "height": 0.72, "width": 0.06},
                    smooth_shading=True)
        pl.camera_position = [
            tuple(c + d * span * 2.4 for c, d in zip(center, cam_dir)),
            center, (0.0, 0.0, 1.0)]
        pl.camera.zoom(1.25)
        png = os.path.join(out_dir, f"f{i:05d}.png")
        pl.screenshot(png)
        pl.close()
        del warped
        written.append(png)
    record = {"frames": written, "field": fld, "field_source": source,
              "displacement_field": disp, "peak_field": peak, "peak_disp_mm": peak_disp,
              "warp_factor": factor, "warp_target_mm": target,
              "n_points": n_points, "n_cells": n_cells,
              "model_diag_mm": span, "cell_order": cell_order}
    if source == "cell_averaged":
        record["field_note"] = _CELL_AVERAGED_NOTE
    return record


def main(argv=None) -> int:
    """Render the frames a spec file names; write {"record"} or {"error"} beside it.

    A refusal the caller should see verbatim (an unknown field) is a ValueError, written
    as {"error"} with exit status 0; anything else is a crash and exits non-zero."""
    argv = sys.argv if argv is None else argv
    if len(argv) != 2:
        print("usage: fea_film_frames <spec.json>", file=sys.stderr)
        return 2
    with open(argv[1], encoding="utf-8") as fh:
        spec = json.load(fh)
    try:
        outcome = {"record": render_frames(
            spec["vtu_path"], spec["out_dir"], int(spec["frames"]), spec["size"],
            spec["cam_dir"], spec.get("warp_mm"), spec["field"])}
    except ValueError as exc:
        outcome = {"error": str(exc)}
    with open(spec["result_path"], "w", encoding="utf-8") as fh:
        json.dump(outcome, fh)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
