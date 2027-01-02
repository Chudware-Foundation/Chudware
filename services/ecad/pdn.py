"""PDN v1 — resistive DC IR-drop solve of power-net copper.

Meshes the copper of ONE power net (zone pours, track segments, pads, via barrels) into a
2.5D resistor network and solves the DC node voltages with conjugate gradients on a
hierarchy of coarser grids (numpy/scipy only — no external field solver).

Model
-----
* Each copper layer carrying the net is laid over a uniform square grid of pitch
  ``resolution_mm``.  Every cell holding copper is a node; neighbours are joined by
  ``G = open / R_sheet``, where ``open`` is the fraction of their shared face that is copper.
  Uniform current then balances in every cell cut by a copper edge, so a strip gives
  ``R = R_sheet * L/W`` at any angle, not only along the grid.  Sheet resistance comes
  from the stackup copper thickness: ``R_sheet = rho_Cu / t``, at 20 C.
* Plated holes (vias and through-hole pads) join every copper layer they pass with the classic annular-barrel
  resistance ``R = rho_Cu * L / (pi * (r_drill+plating)^2 - pi * r_drill^2)``, the span
  length taken from the dielectric thicknesses between the spanned copper layers. Their
  current is reported per barrel (``worst_via``, ``hot_vias``), not as in-plane density.
* Regulator output pads (auto-detected via ``power_out`` pin etype on the placed
  symbol def, or passed explicitly) are Dirichlet sources held at ``vsrc``.
* Component supply currents (aicad.boardphys/1 ``supply.rails`` metadata;
  overridable per ref) are constant-current sinks injected at the component's pads on
  the net.

Honesty rule (contracts/ecad/boardphys.md) applies: a component with no rail-current
metadata sinks ``None`` — it is REPORTED as unknown coverage, never silently modelled
as 0 A and forgotten.

Outputs
-------
:func:`solve_pdn` returns a report dict with per-component voltage drop vs. the rail's
``voltage_v_min`` tolerance, current-density hotspots (J in A/mm² vs a configurable
limit), and the per-element I²R dissipation map. :func:`i2r_map_block` shapes that map
into the ``pdn`` boardphys sidecar extension (schema ``aicad.pdn/1``) consumed by the
ECAD→thermal handoff; :func:`attach_pdn` merges one or more net results onto
an ``aicad.boardphys/1`` sidecar document.

Deliberate v1 scope: DC only (no plane inductance / AC impedance), single net per solve (the return path is a separate solve
of the GND net).
"""
from __future__ import annotations

import math
import time
from typing import Any

import numpy as np
import scipy.sparse as sp
import scipy.sparse.linalg as spla
from scipy.sparse.csgraph import connected_components

from . import metadata
from .schema import copper_layer_ids, pad_world, pad_world_angle, via_copper_layers
from .zonefill import _grid_in_polygon, fill_zone

# ── physical constants / defaults ────────────────────────────────────────────────

RHO_CU_OHM_M = 1.724e-8          # annealed copper resistivity at 20 °C
DEFAULT_PLATING_MM = 0.025       # via barrel plating (25 µm ≈ 1 oz hole wall, IPC class 2)
DEFAULT_COPPER_T_MM = 0.035      # 1 oz foil when the stackup carries no thickness
DEFAULT_J_LIMIT_A_MM2 = 30.0     # conservative external-layer current-density ceiling
DEFAULT_RESOLUTION_MM = 0.25
MAX_CELLS_PER_LAYER = 1_200_000  # auto-coarsen guard (keeps demo boards <10 s)
FACE_SAMPLES = 16                # points along a cell face when measuring its copper
COARSEST_NODES = 2_000           # networks up to this size are solved directly
SOLVE_TOL = 1e-12                # relative error of the voltage drops, in the energy norm
MAX_ITERATIONS = 500             # usually 20 to 50; the direct solver takes over after that
I2R_MAX_CELL_ROWS = 20_000       # sidecar cap; remainder reported as omitted_w

PDN_SCHEMA = "aicad.pdn/1"


def sheet_resistance(thickness_mm: float) -> float:
    """Copper sheet resistance (ohm/square) for a foil thickness in mm."""
    return RHO_CU_OHM_M / (float(thickness_mm) * 1e-3)


def via_resistance(drill_mm: float, length_mm: float,
                   plating_mm: float = DEFAULT_PLATING_MM) -> float:
    """DC resistance of a plated via barrel: rho*L / (annular plated cross-section)."""
    area = barrel_area_mm2(drill_mm, plating_mm) * 1e-6
    return RHO_CU_OHM_M * (float(length_mm) * 1e-3) / area


def barrel_area_mm2(drill_mm: float, plating_mm: float = DEFAULT_PLATING_MM) -> float:
    """Copper cross-section of a plated barrel."""
    return math.pi * float(plating_mm) * (float(drill_mm) + float(plating_mm))


def via_current_limit(drill_mm: float, plating_mm: float = DEFAULT_PLATING_MM) -> float:
    """Amps for a 10 C rise: the IPC-2221 outer-trace curve at the barrel's cross-section."""
    return 0.048 * 10.0 ** 0.44 * (barrel_area_mm2(drill_mm, plating_mm) / 0.0254 ** 2) ** 0.725


# ── stackup helpers ──────────────────────────────────────────────────────────────

def _copper_thicknesses(board: dict) -> dict[str, float]:
    """layer id -> copper thickness (mm), defaulting honest-but-stated 1 oz."""
    st = board.get("stackup", {})
    n_cu = int(st.get("copper_layers", 2))
    out = {lid: DEFAULT_COPPER_T_MM for lid in copper_layer_ids(n_cu)}
    for lyr in st.get("layers", []):
        if lyr.get("type") == "copper" and lyr.get("id") in out:
            t = lyr.get("thickness")
            if isinstance(t, (int, float)) and t > 0:
                out[lyr["id"]] = float(t)
    return out


def _dielectric_span_mm(board: dict, lyr_a: str, lyr_b: str) -> float:
    """Dielectric distance between two copper layers, from the ordered stackup layer list."""
    layers = board.get("stackup", {}).get("layers", [])
    ids = [l.get("id") for l in layers]
    if lyr_a in ids and lyr_b in ids:
        i, j = sorted((ids.index(lyr_a), ids.index(lyr_b)))
        span = sum(float(layers[k].get("thickness", 0.0) or 0.0) for k in range(i + 1, j))
        if span > 0:
            return span
    # fall back: board thickness split across copper gaps
    n_cu = int(board.get("stackup", {}).get("copper_layers", 2))
    total = float(board.get("stackup", {}).get("thickness", 1.6))
    return total / max(1, n_cu - 1)


# ── net copper collection ────────────────────────────────────────────────────────

def _pad_copper_layers(pad: dict, cu_ids: list[str]) -> list[str]:
    listed = pad.get("layers", [])
    if pad.get("type") == "tht" and "F&B.Cu" not in listed:
        return list(cu_ids)  # plated through: the barrel meets every layer
    layers = [l for l in listed if l in cu_ids]
    if pad.get("type") == "connector" and not layers:
        return list(cu_ids)
    return layers


def _barrels(items: dict) -> list[dict]:
    """Plated holes of the net, vias and through-hole pads: the links between its layers."""
    out = []
    for v in items["vias"]:
        at = v.get("at", [0, 0])
        out.append({"id": v.get("id"), "name": f"via {v.get('id')}",
                    "at": [float(at[0]), float(at[1])], "drill": float(v.get("drill", 0.3)),
                    "pad_r": float(v.get("diameter", 0.6)) / 2.0,
                    "layers": via_copper_layers(v, items["cu_ids"])})
    for fp, pad, (wx, wy), layers in items["pads"]:
        drill = pad.get("drill")
        if isinstance(drill, dict):
            drill = drill.get("diameter")
        if pad.get("type") == "tht" and isinstance(drill, (int, float)) and drill > 0:
            name = f"{fp.get('ref')}.{pad.get('number') or pad.get('id')}"
            out.append({"id": name, "name": f"pad {name}", "at": [wx, wy], "drill": float(drill),
                        "pad_r": 0.0, "layers": layers})
    return out


def _segments(track: dict) -> list[dict]:
    """A straight track as itself, an arc as chords that stay within 1 um of it."""
    if track.get("kind", "segment") == "segment":
        return [track]
    if track.get("kind") != "arc":
        return []
    cx, cy = (float(v) for v in track["center"])
    p1 = track.get("p1")
    r = float(track.get("radius") or math.hypot(float(p1[0]) - cx, float(p1[1]) - cy))
    a0, a1 = math.radians(float(track["a0"])), math.radians(float(track["a1"]))
    step = 2.0 * math.acos(max(0.0, 1.0 - 1e-3 / r)) if r > 0 else math.pi
    n = max(1, math.ceil(abs(a1 - a0) / step))
    pts = [[cx + r * math.cos(a0 + (a1 - a0) * k / n), cy + r * math.sin(a0 + (a1 - a0) * k / n)]
           for k in range(n + 1)]
    return [{**track, "kind": "segment", "p1": a, "p2": b} for a, b in zip(pts, pts[1:])]


def _net_items(board: dict, net: str) -> dict:
    """Collect the net's copper primitives: tracks, vias, zones, pads (with world pose)."""
    cu_ids = copper_layer_ids(int(board.get("stackup", {}).get("copper_layers", 2)))
    tracks = [s for t in board.get("tracks", []) if t.get("net") == net for s in _segments(t)]
    vias = [v for v in board.get("vias", []) if v.get("net") == net]
    zones = [z for z in board.get("zones", []) if z.get("net") == net]
    pads = []  # (fp, pad, world_xy, [copper layers])
    for fp in board.get("footprints", []):
        for pad in fp.get("pads", []):
            if pad.get("net") != net:
                continue
            layers = _pad_copper_layers(pad, cu_ids)
            if layers:
                pads.append((fp, pad, pad_world(fp, pad), layers))
    return {"cu_ids": cu_ids, "tracks": tracks, "vias": vias, "zones": zones, "pads": pads}


# ── rasterisation ────────────────────────────────────────────────────────────────

class _Grid:
    """Copper of each layer on a shared uniform square grid.

    ``masks`` marks the cells that hold copper. ``faces`` holds how much of every face between
    two neighbours is copper (0..1), as (across x, across y), once :meth:`close` has run."""

    def __init__(self, x0: float, y0: float, nx: int, ny: int, res: float,
                 layers: list[str]):
        self.x0, self.y0, self.nx, self.ny, self.res = x0, y0, nx, ny, res
        self.masks = {lid: np.zeros((ny, nx), dtype=bool) for lid in layers}
        # cell-centre coordinate vectors
        self.xs = x0 + (np.arange(nx) + 0.5) * res
        self.ys = y0 + (np.arange(ny) + 0.5) * res
        k = FACE_SAMPLES
        fine_x = x0 + (np.arange(nx * k) + 0.5) * res / k
        fine_y = y0 + (np.arange(ny * k) + 0.5) * res / k
        # sample lines on the faces: (x of each column, y of each row, samples per layer)
        self._across_x = (x0 + np.arange(1, nx) * res, fine_y,
                          {lid: np.zeros((ny * k, nx - 1), dtype=bool) for lid in layers})
        self._across_y = (fine_x, y0 + np.arange(1, ny) * res,
                          {lid: np.zeros((ny - 1, nx * k), dtype=bool) for lid in layers})
        self._faces: dict[str, tuple[np.ndarray, np.ndarray]] = {}

    def faces(self, layer: str) -> tuple[np.ndarray, np.ndarray]:
        if layer not in self._faces:
            k = FACE_SAMPLES                 # the samples are not needed again
            fx = self._across_x[2].pop(layer).reshape(self.ny, k, self.nx - 1)
            fy = self._across_y[2].pop(layer).reshape(self.ny - 1, self.nx, k)
            # sixteenths, which 32 bits hold exactly
            fx, fy = fx.mean(axis=1, dtype=np.float32), fy.mean(axis=2, dtype=np.float32)
            self._faces[layer] = (fx, fy)
        return self._faces[layer]

    def close(self) -> None:
        """Every cell beside an open face holds copper, even if its centre does not."""
        for lid, mask in self.masks.items():
            fx, fy = self.faces(lid)
            mask[:, :-1] |= fx > 0
            mask[:, 1:] |= fx > 0
            mask[:-1] |= fy > 0
            mask[1:] |= fy > 0

    def cell_of(self, x: float, y: float) -> tuple[int, int] | None:
        ix = int((x - self.x0) // self.res)
        iy = int((y - self.y0) // self.res)
        if 0 <= ix < self.nx and 0 <= iy < self.ny:
            return iy, ix
        return None

    def _sub(self, bx0, by0, bx1, by1):
        ix0 = max(0, int((bx0 - self.x0) // self.res))
        iy0 = max(0, int((by0 - self.y0) // self.res))
        ix1 = min(self.nx, int(math.ceil((bx1 - self.x0) / self.res)) + 1)
        iy1 = min(self.ny, int(math.ceil((by1 - self.y0) / self.res)) + 1)
        return ix0, iy0, ix1, iy1

    def _stamp(self, layer: str, box: tuple, inside) -> None:
        """Mark where ``inside(X, Y)`` holds within ``box``, at cell centres and on faces."""
        for xs, ys, target in ((self.xs, self.ys, self.masks), self._across_x, self._across_y):
            ix0, ix1 = np.searchsorted(xs, (box[0] - 1e-9, box[2] + 1e-9))
            iy0, iy1 = np.searchsorted(ys, (box[1] - 1e-9, box[3] + 1e-9))
            if ix0 < ix1 and iy0 < iy1:
                X, Y = np.meshgrid(xs[ix0:ix1], ys[iy0:iy1], copy=False)
                target[layer][iy0:iy1, ix0:ix1] |= inside(X, Y)

    def _claim(self, layer: str, x: float, y: float) -> None:
        """Attachment and via nodes must exist however small the pad is."""
        c = self.cell_of(x, y)
        if c:
            self.masks[layer][c] = True

    def stamp_segment(self, layer: str, p1, p2, width: float) -> None:
        r = width / 2.0
        (ax, ay), dx, dy = p1, p2[0] - p1[0], p2[1] - p1[1]
        len2 = max(dx * dx + dy * dy, 1e-18)

        def inside(X, Y):
            t = np.clip(((X - ax) * dx + (Y - ay) * dy) / len2, 0.0, 1.0)
            return (X - (ax + t * dx)) ** 2 + (Y - (ay + t * dy)) ** 2 <= r * r
        self._stamp(layer, (min(ax, p2[0]) - r, min(ay, p2[1]) - r,
                            max(ax, p2[0]) + r, max(ay, p2[1]) + r), inside)

    def stamp_disk(self, layer: str, cx: float, cy: float, r: float) -> None:
        self._stamp(layer, (cx - r, cy - r, cx + r, cy + r),
                    lambda X, Y: (X - cx) ** 2 + (Y - cy) ** 2 <= r * r)
        self._claim(layer, cx, cy)

    def stamp_rect(self, layer: str, cx: float, cy: float, w: float, h: float,
                   angle_deg: float) -> None:
        ext = math.hypot(w, h) / 2.0
        self._stamp(layer, (cx - ext, cy - ext, cx + ext, cy + ext),
                    lambda X, Y: _in_rect(X, Y, cx, cy, w, h, angle_deg))
        self._claim(layer, cx, cy)

    def stamp_polygons(self, layer: str, polys: list) -> None:
        for poly in polys:
            if not poly or len(poly) < 3:
                continue
            xs = [p[0] for p in poly]
            ys = [p[1] for p in poly]
            self._stamp(layer, (min(xs), min(ys), max(xs), max(ys)),
                        lambda X, Y, poly=poly: _grid_in_polygon(X[0], Y[:, 0], poly))


def _in_rect(X, Y, cx: float, cy: float, w: float, h: float, angle_deg: float) -> np.ndarray:
    """Points inside a w x h rectangle turned by ``angle_deg`` about its centre."""
    c, s = math.cos(math.radians(angle_deg)), math.sin(math.radians(angle_deg))
    lx = (X - cx) * c + (Y - cy) * s
    ly = -(X - cx) * s + (Y - cy) * c
    return (np.abs(lx) <= w / 2.0 + 1e-9) & (np.abs(ly) <= h / 2.0 + 1e-9)


def _build_grid(board: dict, items: dict, resolution_mm: float | None) -> _Grid | None:
    boxes: list[tuple[float, float, float]] = []  # x, y and how far copper reaches from there
    widths: list[float] = []
    for t in items["tracks"]:
        w = float(t.get("width", 0.25))
        boxes += [(float(p[0]), float(p[1]), w / 2.0)
                  for p in (t.get("p1", [0, 0]), t.get("p2", [0, 0]))]
        widths.append(w)
    for v in items["vias"]:
        x, y = v.get("at", [0, 0])[:2]
        boxes.append((float(x), float(y), float(v.get("diameter") or 0.0) / 2.0))
    for z in items["zones"]:
        for poly in (z.get("filled_polys") or [z.get("polygon") or []]):
            boxes += [(float(p[0]), float(p[1]), 0.0) for p in poly]
    for _fp, pad, (wx, wy), _layers in items["pads"]:
        w, h = (float(v) for v in pad.get("size", [1.0, 1.0])[:2])
        boxes.append((wx, wy, math.hypot(w, h) / 2.0))
        widths.append(min(w, h))
    if not boxes:
        return None
    res = float(resolution_mm) if resolution_mm else 0.0
    if res <= 0:
        res = min([DEFAULT_RESOLUTION_MM] + [w / 2.0 for w in widths if w > 0])
        res = max(0.05, min(1.0, res))
    margin = 2.0 * res + 1.0
    # snap the origin to a multiple of res so cell centres are deterministic
    # (res*(k+0.5)) regardless of the board's bounding box
    x0 = res * math.floor((min(x - r for x, _, r in boxes) - margin) / res)
    y0 = res * math.floor((min(y - r for _, y, r in boxes) - margin) / res)
    x1 = max(x + r for x, _, r in boxes) + margin
    y1 = max(y + r for _, y, r in boxes) + margin
    # coarsen rather than explode on huge boards
    while ((x1 - x0) / res) * ((y1 - y0) / res) > MAX_CELLS_PER_LAYER:
        res *= 1.5
    nx = max(2, int(math.ceil((x1 - x0) / res)))
    ny = max(2, int(math.ceil((y1 - y0) / res)))
    return _Grid(x0, y0, nx, ny, res, items["cu_ids"])


def _rasterise(board: dict, items: dict, grid: _Grid) -> None:
    """Lay the copper on the grid, layer by layer: the samples of a layer take 32 bytes a cell."""
    for layer in grid.masks:
        for z in items["zones"]:
            if z.get("layer") != layer:
                continue
            polys = z.get("filled_polys")
            if not polys:
                try:
                    polys = fill_zone(board, z)
                except Exception:  # noqa: BLE001 — fall back to the raw outline
                    polys = [z.get("polygon") or []]
            grid.stamp_polygons(layer, polys or [])
        for t in items["tracks"]:
            if t.get("layer") == layer:
                grid.stamp_segment(layer, t.get("p1", [0, 0]), t.get("p2", [0, 0]),
                                   float(t.get("width", 0.25)))
        for fp, pad, (wx, wy), layers in items["pads"]:
            if layer not in layers:
                continue
            size = pad.get("size", [1.0, 1.0])
            if pad.get("shape") == "circle":
                grid.stamp_disk(layer, wx, wy, float(size[0]) / 2.0)
            else:
                grid.stamp_rect(layer, wx, wy, float(size[0]), float(size[1]),
                                pad_world_angle(fp, pad))
        for v in items["vias"]:
            if layer in via_copper_layers(v, items["cu_ids"]):
                at = v.get("at", [0, 0])
                grid.stamp_disk(layer, float(at[0]), float(at[1]),
                                float(v.get("diameter", 0.6)) / 2.0)
        grid.faces(layer)


# ── network assembly + solve ─────────────────────────────────────────────────────

class _Network:
    """Sparse resistor network over the copper grid: node ids, Laplacian, edge list."""

    def __init__(self, board: dict, items: dict, grid: _Grid,
                 plating_mm: float = DEFAULT_PLATING_MM):
        self.grid = grid
        grid.close()
        self.thick = _copper_thicknesses(board)
        self.node_of: dict[str, np.ndarray] = {}   # layer -> int array (ny,nx), -1 = no copper
        node_layer = [np.zeros(0, dtype=np.int8)]
        node_iy, node_ix = [np.zeros(0, dtype=np.int32)], [np.zeros(0, dtype=np.int32)]
        n = 0
        for k, lid in enumerate(items["cu_ids"]):
            mask = grid.masks[lid]
            idx = np.full(mask.shape, -1, dtype=np.int32)
            cnt = int(mask.sum())
            idx[mask] = np.arange(n, n + cnt)
            self.node_of[lid] = idx
            iy, ix = np.nonzero(mask)
            node_layer.append(np.full(cnt, k, dtype=np.int8))
            node_iy.append(iy.astype(np.int32))
            node_ix.append(ix.astype(np.int32))
            n += cnt
        self.n = n
        self.node_layer = np.concatenate(node_layer)   # position in ``cu_ids``
        self.node_iy, self.node_ix = np.concatenate(node_iy), np.concatenate(node_ix)
        rows: list[np.ndarray] = []
        cols: list[np.ndarray] = []
        gs: list[np.ndarray] = []
        opens: list[np.ndarray] = []
        # in-plane edges: square cells -> conductance = open face fraction / R_sheet
        for lid in items["cu_ids"]:
            g = 1.0 / sheet_resistance(self.thick[lid])
            idx = self.node_of[lid]
            across_x, across_y = grid._faces.pop(lid)     # not needed again
            for (sa, sb, face, along) in (
                    ((slice(None), slice(0, -1)), (slice(None), slice(1, None)), across_x, 0),
                    ((slice(0, -1), slice(None)), (slice(1, None), slice(None)), across_y, 1)):
                both = face > 0
                a = idx[sa][both]
                b = idx[sb][both]
                if a.size:
                    rows.append(a); cols.append(b)
                    opens.append(np.c_[face[both], np.full(a.size, along, dtype=np.float32)])
                    gs.append(g * opens[-1][:, 0].astype(float))
        # barrel edges: every grid cell a plated hole covers links one layer to the next
        self.n_plane = sum(a.size for a in rows)  # edges from here on run between layers
        #: (open face fraction, 0 = across x / 1 = across y) of every in-plane edge
        self.plane_face = np.concatenate(opens) if opens else np.zeros((0, 2))
        self.via_edges: list[dict] = []
        for hole in _barrels(items):
            iy, ix = _disk_cells(grid, *hole["at"], hole["drill"] / 2.0 + plating_mm)
            for la, lb in zip(hole["layers"][:-1], hole["layers"][1:]):
                na, nb = self.node_of[la][iy, ix], self.node_of[lb][iy, ix]
                both = (na >= 0) & (nb >= 0)
                na, nb = na[both], nb[both]
                if not na.size:
                    continue
                r_via = via_resistance(hole["drill"], _dielectric_span_mm(board, la, lb),
                                       plating_mm)
                rows.append(na); cols.append(nb)
                gs.append(np.full(na.size, 1.0 / (r_via * na.size)))
                self.via_edges.append({"hole": hole, "a": na, "b": nb, "r": r_via})
        if rows:
            self.er = np.concatenate(rows)
            self.ec = np.concatenate(cols)
            self.eg = np.concatenate(gs)
        else:
            self.er = np.zeros(0, dtype=np.int32)
            self.ec = np.zeros(0, dtype=np.int32)
            self.eg = np.zeros(0)

    def laplacian(self, nodes: np.ndarray | None = None) -> sp.csr_matrix:
        """Its Laplacian, or the rows and columns of it that belong to ``nodes``."""
        diag = np.bincount(self.er, self.eg, self.n) + np.bincount(self.ec, self.eg, self.n)
        a, b, g, n = self.er, self.ec, self.eg, self.n
        if nodes is not None:
            diag, n = diag[nodes], nodes.size
            place = np.full(self.n, -1, dtype=np.int32)
            place[nodes] = np.arange(n, dtype=np.int32)
            a, b = place[a], place[b]
            both = (a >= 0) & (b >= 0)
            a, b, g = a[both], b[both], g[both]
            del place, both
        i = np.arange(n, dtype=np.int32)
        return sp.coo_matrix((np.concatenate([-g, -g, diag]),
                              (np.concatenate([a, b, i]), np.concatenate([b, a, i]))),
                             shape=(n, n)).tocsr()

    def attach(self, layer: str, x: float, y: float, search_mm: float = 1.5) -> int:
        """Nearest copper node on ``layer`` to (x, y); -1 when none within reach."""
        idx = self.node_of.get(layer)
        if idx is None:
            return -1
        c = self.grid.cell_of(x, y)
        if c and idx[c] >= 0:
            return int(idx[c])
        rad = max(1, int(math.ceil(search_mm / self.grid.res)))
        if c is None:
            return -1
        iy, ix = c
        best, best_d = -1, float("inf")
        for dy in range(-rad, rad + 1):
            for dx in range(-rad, rad + 1):
                jy, jx = iy + dy, ix + dx
                if 0 <= jy < self.grid.ny and 0 <= jx < self.grid.nx and idx[jy, jx] >= 0:
                    d = dx * dx + dy * dy
                    if d < best_d:
                        best, best_d = int(idx[jy, jx]), d
        return best


def _coarser(A: sp.csr_matrix, w: np.ndarray, block: np.ndarray) -> tuple[sp.csr_matrix, np.ndarray]:
    """(interpolation from the next coarser level, its node for each node): the nodes that are
    joined within one block become one, smoothed by a Jacobi step."""
    n = A.shape[0]
    row = np.repeat(np.arange(n, dtype=np.int32), np.diff(A.indptr))
    inside = (row < A.indices) & (block[row] == block[A.indices])
    joined = sp.coo_matrix((np.ones(int(inside.sum()), dtype=np.int8),
                            (row[inside], A.indices[inside])), shape=(n, n))
    del row, inside
    nc, group = connected_components(joined, directed=False)
    del joined
    T = sp.csr_matrix((np.ones(n), group, np.arange(n + 1, dtype=np.int32)), shape=(n, nc))
    S = A @ T
    S.data *= np.repeat(-w, np.diff(S.indptr))
    return (T + S).tocsr(), group


def _cycle(levels: list, coarsest: Any, r: np.ndarray) -> np.ndarray:
    """About A⁻¹·r: a Jacobi step on each level on the way down to the coarsest, and one back."""
    if not levels:
        return coarsest.solve(r)
    A, w, P = levels[0]
    x = w * r
    x += P @ _cycle(levels[1:], coarsest, P.T @ (r - A @ x))
    x += w * (r - A @ x)
    return x


def _solve_spd(A: sp.csr_matrix, b: np.ndarray, layer: np.ndarray, iy: np.ndarray,
               ix: np.ndarray) -> np.ndarray:
    """Solve A·x = b for a resistor network on the cells ``iy``, ``ix`` of ``layer``. Changes ``b``.

    Conjugate gradients, preconditioned by one cycle over coarser networks that join 3 x 3 cells
    each (smoothed aggregation). That takes a few hundred bytes per node; the factors of a direct
    solver take 1.5 kB and more, and grow faster than the network."""
    levels = []
    C = A
    while C.shape[0] > COARSEST_NODES and (layer.any() or iy.any() or ix.any()):
        w = 2.0 / 3.0 / C.diagonal()
        iy, ix = iy // 3, ix // 3
        ny, nx = int(iy.max()) + 1, int(ix.max()) + 1
        P, group = _coarser(C, w, (layer.astype(np.int64) * ny + iy) * nx + ix)
        levels.append((C, w, P))
        nc = P.shape[1]
        if nc > C.shape[0] // 2:
            layer = np.zeros_like(layer)     # islands are left, which only barrels join
        down = np.empty((3, nc), dtype=np.int32)
        down[:, group] = layer, iy, ix
        layer, iy, ix = down
        C = (P.T.tocsr() @ (C @ P)).tocsr()
    coarsest = spla.splu(C.tocsc())
    del C

    x, r = np.zeros_like(b), b
    d = _cycle(levels, coarsest, r)
    # einsum, because BLAS would wake a thread per core for this
    rz = first = float(np.einsum("i,i", r, d))     # about the square of the error, in watts
    for _ in range(MAX_ITERATIONS):
        if rz <= SOLVE_TOL ** 2 * first:
            return x
        q = A @ d
        step = rz / float(np.einsum("i,i", d, q))
        x += step * d
        r -= step * q
        z = _cycle(levels, coarsest, r)
        rz, before = float(np.einsum("i,i", r, z)), rz
        d *= rz / before
        d += z
    del levels, coarsest
    return x + spla.spsolve(A.tocsc(), r)


def _disk_cells(grid: _Grid, x: float, y: float, r: float) -> tuple[np.ndarray, np.ndarray]:
    """(iy, ix) of the cells centred within ``r`` of a point, or else the cell holding it."""
    ix0, iy0, ix1, iy1 = grid._sub(x - r, y - r, x + r, y + r)
    if ix0 < ix1 and iy0 < iy1:
        X, Y = np.meshgrid(grid.xs[ix0:ix1], grid.ys[iy0:iy1])
        iy, ix = np.nonzero((X - x) ** 2 + (Y - y) ** 2 <= r * r)
        if iy.size:
            return iy + iy0, ix + ix0
    c = grid.cell_of(x, y)
    return (np.array([c[0]]), np.array([c[1]])) if c else (np.zeros(0, int), np.zeros(0, int))


def _pad_nodes(netw: _Network, grid: _Grid, fp: dict, pad: dict,
               layers: list[str]) -> list[int]:
    """All copper nodes under a pad's extent (the pad is the contact patch — treating
    it as a distributed contact avoids fictitious point-injection spreading R)."""
    wx, wy = pad_world(fp, pad)
    # A pad thinner than a cell still touches the copper along its whole length.
    w, h = (max(float(v), grid.res) for v in pad.get("size", [1.0, 1.0])[:2])
    round_pad = pad.get("shape") == "circle"
    angle = pad_world_angle(fp, pad)
    r = w / 2.0 if round_pad else math.hypot(w, h) / 2.0
    nodes: list[int] = []
    for layer in layers:
        idx = netw.node_of.get(layer)
        if idx is None:
            continue
        ix0, iy0, ix1, iy1 = grid._sub(wx - r, wy - r, wx + r, wy + r)
        if ix0 < ix1 and iy0 < iy1:
            sub = idx[iy0:iy1, ix0:ix1]
            X, Y = np.meshgrid(grid.xs[ix0:ix1], grid.ys[iy0:iy1])
            under = ((X - wx) ** 2 + (Y - wy) ** 2 <= r * r if round_pad else
                     _in_rect(X, Y, wx, wy, w, h, angle))
            sel = sub[(sub >= 0) & under]
            nodes.extend(int(n) for n in sel)
        if not nodes:
            nd = netw.attach(layer, wx, wy)
            if nd >= 0:
                nodes.append(nd)
    return sorted(set(nodes))


# ── metadata: sinks + sources ────────────────────────────────────────────────────

def _match_rail(eng: dict, net: str) -> dict | None:
    """Pick the supply rail whose current applies on ``net`` (name match, else the
    only rail). Returns None when the metadata gives no usable rail."""
    rails = ((eng.get("supply") or {}).get("rails")) or []
    rails = [r for r in rails if isinstance(r, dict)]
    if not rails:
        return None
    net_l = str(net).lower().lstrip("+")
    for r in rails:
        name = str(r.get("name") or "").lower().lstrip("+")
        if name and (name == net_l or name == str(net).lower()):
            return r
    if len(rails) == 1:
        return rails[0]
    return None


def _auto_sources(board: dict, net: str, library: Any = None) -> list[tuple[dict, dict]]:
    """(footprint, pad) pairs whose placed symbol drives this net with a power_out pin."""
    lib = metadata._lib(library)
    out = []
    for fp in board.get("footprints", []):
        sdef = lib.resolve(str(fp.get("libid") or "")) if fp.get("libid") else None
        if not sdef:
            continue
        etypes = {str(p.get("number")): p.get("etype") for p in sdef.get("pins", [])}
        for pad in fp.get("pads", []):
            if pad.get("net") != net:
                continue
            pin = str(pad.get("pin") or pad.get("number") or "")
            if etypes.get(pin) == "power_out":
                out.append((fp, pad))
    return out


def guess_net_voltage(board: dict, net: str, library: Any = None) -> float | None:
    """Nominal rail voltage for a net: metadata voltage_v_nom, else parse '+3V3'/'+5V'."""
    for fp in board.get("footprints", []):
        if not any(p.get("net") == net for p in fp.get("pads", [])):
            continue
        rail = _match_rail(metadata.eng_for_footprint(fp, library), net)
        if rail and rail.get("voltage_v_nom") is not None:
            return float(rail["voltage_v_nom"])
    import re
    m = re.fullmatch(r"[+-]?(\d+)V(\d*)", str(net).strip(), flags=re.IGNORECASE)
    if m:
        return float(f"{m.group(1)}.{m.group(2) or 0}")
    return None


# ── the solve ────────────────────────────────────────────────────────────────────

def solve_pdn(board: dict, net: str, *,
              vsrc: float | None = None,
              source_refs: list[str] | None = None,
              sink_overrides: dict[str, float] | None = None,
              resolution_mm: float | None = None,
              j_limit_a_mm2: float = DEFAULT_J_LIMIT_A_MM2,
              plating_mm: float = DEFAULT_PLATING_MM,
              library: Any = None) -> dict:
    """DC IR-drop solve of one power net. Returns a report dict (never raises for
    modelling gaps — ``ok: False`` + ``error`` for unusable inputs).

    * ``vsrc`` — regulator output voltage; default from rail metadata / net name.
    * ``source_refs`` — refs to treat as sources (their pads on the net are held at
      vsrc). Default: auto-detect via ``power_out`` symbol pins.
    * ``sink_overrides`` — {ref: amps} replacing/providing the metadata current.
    """
    t0 = time.time()
    sink_overrides = dict(sink_overrides or {})
    items = _net_items(board, net)
    if not (items["tracks"] or items["zones"] or items["pads"]):
        return {"ok": False, "net": net, "error": f"net {net!r} has no copper on the board"}

    grid = _build_grid(board, items, resolution_mm)
    if grid is None:
        return {"ok": False, "net": net, "error": f"net {net!r} has no geometry to mesh"}
    _rasterise(board, items, grid)
    netw = _Network(board, items, grid, plating_mm=plating_mm)
    if netw.n == 0:
        return {"ok": False, "net": net, "error": f"net {net!r} rasterised to no copper cells"}

    # ---- sources
    src_pairs: list[tuple[dict, dict]] = []
    if source_refs:
        wanted = {str(r) for r in source_refs}
        for fp in board.get("footprints", []):
            if str(fp.get("ref")) in wanted:
                for pad in fp.get("pads", []):
                    if pad.get("net") == net:
                        src_pairs.append((fp, pad))
    else:
        src_pairs = _auto_sources(board, net, library)
    if not src_pairs:
        return {"ok": False, "net": net,
                "error": f"no source found for net {net!r}: no placed symbol drives it with a "
                         "power_out pin — pass source_refs explicitly (regulator/connector ref)"}
    src_refs_used = sorted({str(fp.get("ref")) for fp, _ in src_pairs})

    if vsrc is None:
        vsrc = guess_net_voltage(board, net, library)
    if vsrc is None:
        return {"ok": False, "net": net,
                "error": f"cannot infer the nominal voltage of {net!r} — pass vsrc"}
    vsrc = float(vsrc)

    src_nodes: list[int] = []
    for fp, pad in src_pairs:
        src_nodes.extend(_pad_nodes(netw, grid, fp, pad,
                                    _pad_copper_layers(pad, items["cu_ids"])))
    src_nodes = sorted(set(src_nodes))
    if not src_nodes:
        return {"ok": False, "net": net,
                "error": "source pads did not land on meshed copper (check the routing)"}

    # ---- sinks (per component on the net, minus the sources)
    _ncomp, labels = connected_components(
        sp.coo_matrix((np.ones(netw.er.size, dtype=np.int8), (netw.er, netw.ec)),
                      shape=(netw.n, netw.n)), directed=False)
    src_comp = {labels[nd] for nd in src_nodes}

    inj = np.zeros(netw.n)
    sinks: list[dict] = []
    unknown_sinks: list[str] = []
    by_ref: dict[str, list[tuple[dict, dict]]] = {}
    for fp, pad, _w, _l in items["pads"]:
        ref = str(fp.get("ref"))
        if ref in src_refs_used:
            continue
        by_ref.setdefault(ref, []).append((fp, pad))
    for ref in sorted(by_ref):
        fp = by_ref[ref][0][0]
        eng = metadata.eng_for_footprint(fp, library)
        rail = _match_rail(eng, net)
        i_a = sink_overrides.get(ref)
        if i_a is None and rail is not None:
            i_a = rail.get("current_a_active")
        v_min = rail.get("voltage_v_min") if rail else None
        nodes: list[int] = []
        for f, pad in by_ref[ref]:
            nodes.extend(_pad_nodes(netw, grid, f, pad,
                                    _pad_copper_layers(pad, items["cu_ids"])))
        nodes = sorted(set(nodes))
        entry = {"ref": ref, "i_a": (float(i_a) if i_a is not None else None),
                 "v_min": (float(v_min) if v_min is not None else None),
                 "nodes": nodes, "connected": bool(nodes) and
                 all(labels[nd] in src_comp for nd in nodes)}
        if i_a is None:
            unknown_sinks.append(ref)
        elif entry["connected"] and nodes:
            share = float(i_a) / len(nodes)
            for nd in nodes:
                inj[nd] -= share
        sinks.append(entry)

    # keep only the source-connected component(s) in the solve — dangling copper
    # islands (other pours stubbed to the net) make the Laplacian singular.
    # The unknowns are the drops below vsrc, which are zero at the source.
    solved = np.isin(labels, list(src_comp))
    solved[src_nodes] = False
    free = np.nonzero(solved)[0]
    load, load_a = -inj[free], float(-inj.sum())
    del labels, solved, inj
    V = np.full(netw.n, vsrc)
    if free.size:
        V[free] -= _solve_spd(netw.laplacian(free), load, netw.node_layer[free],
                              netw.node_iy[free], netw.node_ix[free])

    # ---- in-plane edge currents, density, I2R (plated holes are reported on their own)
    er, ec, eg = (e[:netw.n_plane] for e in (netw.er, netw.ec, netw.eg))
    dv = V[er] - V[ec]
    ie = eg * dv                            # A, signed a->b
    pe = eg * dv * dv                       # W per edge
    cell_p = np.zeros(netw.n)
    np.add.at(cell_p, er, pe / 2.0)
    np.add.at(cell_p, ec, pe / 2.0)
    # current density vector of a cell: its through-current along x and y, each over the copper
    # width of the two faces it crosses  [A/mm^2]
    t_of_node = np.array([netw.thick[l] for l in items["cu_ids"]])[netw.node_layer]
    open_mm, along = netw.plane_face[:, 0].astype(float) * grid.res, netw.plane_face[:, 1].astype(int)
    flow, width = np.zeros((2, netw.n)), np.zeros((2, netw.n))
    for ends in (er, ec):
        np.add.at(flow, (along, ends), ie)
        np.add.at(width, (along, ends), open_mm)
    j_cell = np.hypot(*np.divide(flow, width, out=np.zeros_like(flow), where=width > 0)) / t_of_node
    # exclude Dirichlet cells from hotspot stats (point injection is a mesh artefact)
    stat = np.ones(netw.n, dtype=bool)
    stat[src_nodes] = False
    for s in sinks:
        for nd in s["nodes"]:
            stat[nd] = False
    # inside a via's pad the current turns into the barrel, so there is no in-plane density
    for hole in _barrels(items):
        iy, ix = _disk_cells(grid, *hole["at"], max(hole["pad_r"], hole["drill"] / 2 + plating_mm))
        for layer in hole["layers"]:
            nodes = netw.node_of[layer][iy, ix]
            stat[nodes[nodes >= 0]] = False
    j_stat = np.where(stat, j_cell, 0.0)
    max_j = float(j_stat.max()) if netw.n else 0.0
    hot_idx = np.argsort(j_stat)[::-1][:50]
    hotspots = []
    for nd in hot_idx:
        if j_stat[nd] < j_limit_a_mm2:
            break
        hotspots.append({
            "layer": items["cu_ids"][netw.node_layer[nd]],
            "x_mm": round(float(grid.xs[netw.node_ix[nd]]), 3),
            "y_mm": round(float(grid.ys[netw.node_iy[nd]]), 3),
            "j_a_mm2": round(float(j_stat[nd]), 2),
        })

    # ---- per-component drops
    drops = []
    violations: list[str] = []
    worst = None
    for s in sinks:
        if not s["nodes"]:
            v_pad = None
        else:
            v_pad = float(min(V[nd] for nd in s["nodes"]))
        drop = (vsrc - v_pad) if v_pad is not None else None
        delivered_ok = None
        if v_pad is not None and s["v_min"] is not None:
            delivered_ok = v_pad >= s["v_min"]
            if not delivered_ok and s["i_a"] is not None:
                violations.append(
                    f"{s['ref']}: delivered {v_pad:.3f} V < rail min {s['v_min']:.3f} V "
                    f"(drop {drop*1000:.1f} mV at {s['i_a']:.3f} A)")
        if not s["connected"] and s["i_a"] is not None:
            violations.append(f"{s['ref']}: pads not connected to the source copper "
                              f"({net}) — open PDN path")
        d = {"ref": s["ref"], "i_a": s["i_a"], "v_pad": (round(v_pad, 4) if v_pad is not None else None),
             "drop_v": (round(drop, 5) if drop is not None else None),
             "v_min": s["v_min"], "within_tolerance": delivered_ok,
             "connected": s["connected"]}
        drops.append(d)
        if drop is not None and (worst is None or drop > worst["drop_v"]):
            worst = d
    if hotspots:
        h0 = hotspots[0]
        violations.append(
            f"current density exceeds {j_limit_a_mm2:.1f} A/mm² in {len(hotspots)}+ "
            f"cell(s) — worst {h0['j_a_mm2']:.1f} A/mm² on {h0['layer']} at "
            f"({h0['x_mm']}, {h0['y_mm']}) mm")

    # ---- current through plated holes, against each barrel's own limit
    via_p = []
    barrels: dict[str, dict] = {}
    for ve in netw.via_edges:
        hole = ve["hole"]
        dvv = V[ve["a"]] - V[ve["b"]]
        amps = float(abs(dvv.sum()) / (ve["r"] * dvv.size))
        via_p.append({"id": hole["id"], "at": [round(hole["at"][0], 3), round(hole["at"][1], 3)],
                      "i_a": round(amps, 4), "r_ohm": round(ve["r"], 6),
                      "p_w": float((dvv * dvv).sum() / (ve["r"] * dvv.size))})
        if amps >= barrels.get(hole["name"], {"i_a": 0.0})["i_a"]:
            barrels[hole["name"]] = {
                "id": hole["id"], "name": hole["name"], "at": via_p[-1]["at"], "i_a": amps,
                "limit_a": via_current_limit(hole["drill"], plating_mm),
                "j_a_mm2": amps / barrel_area_mm2(hole["drill"], plating_mm)}
    by_load = sorted(barrels.values(), key=lambda h: h["i_a"] / h["limit_a"], reverse=True)
    by_load = [{**h, "i_a": round(h["i_a"], 4), "limit_a": round(h["limit_a"], 3),
                "j_a_mm2": round(h["j_a_mm2"], 2)} for h in by_load]
    hot_vias = [h for h in by_load if h["i_a"] > h["limit_a"]]
    if hot_vias:
        h0 = hot_vias[0]
        violations.append(
            f"{len(hot_vias)} plated hole(s) carry more than their barrel takes for a 10 C rise "
            f"(IPC-2221) — worst {h0['name']} at ({h0['at'][0]}, {h0['at'][1]}) mm: "
            f"{h0['i_a']:.2f} A, limit {h0['limit_a']:.2f} A; add vias in parallel")

    # ---- I2R map (thermal handoff seam — see contracts/ecad/boardphys.md `pdn`)
    total_w = float(cell_p.sum() + sum(v["p_w"] for v in via_p))
    order = np.argsort(cell_p)[::-1]
    rows = []
    kept_w = 0.0
    for nd in order[:I2R_MAX_CELL_ROWS]:
        p = float(cell_p[nd])
        if p <= 1e-12:
            break
        rows.append([items["cu_ids"][netw.node_layer[nd]],
                     round(float(grid.xs[netw.node_ix[nd]]), 3),
                     round(float(grid.ys[netw.node_iy[nd]]), 3),
                     round(p, 9)])
        kept_w += p
    i2r_map = {
        "cell_size_mm": round(grid.res, 4),
        "copper_thickness_mm": {l: netw.thick[l] for l in items["cu_ids"]},
        "columns": ["layer", "x_mm", "y_mm", "p_w"],
        "cells": rows,
        "vias": [{**v, "p_w": round(v["p_w"], 9)} for v in via_p],
        "total_w": round(total_w, 9),
        "omitted_w": round(max(0.0, total_w - kept_w - sum(v["p_w"] for v in via_p)), 9),
    }

    return {
        "ok": True, "net": net, "vsrc": vsrc,
        "sources": src_refs_used,
        "resolution_mm": round(grid.res, 4),
        "n_nodes": int(netw.n),
        "drops": drops,
        "worst_drop": worst,
        "max_j_a_mm2": round(max_j, 2),
        "j_limit_a_mm2": float(j_limit_a_mm2),
        "hotspots": hotspots,
        "worst_via": by_load[0] if by_load else None,
        "hot_vias": hot_vias[:50],
        "violations": violations,
        "unknown_sinks": unknown_sinks,   # refs with no current metadata (honest gap)
        "load_a": load_a,      # 0 = nothing draws current, so nothing was tested
        # Tracks under two cells wide: the grid cannot hold their width, so neither the drop
        # nor the current density there is right.
        "unresolved_tracks": sorted(str(t.get("id")) for t in items["tracks"]
                                    if float(t.get("width", 0.25)) < 2 * grid.res - 1e-6),
        "i2r_map": i2r_map,
        "elapsed_s": round(time.time() - t0, 3),
    }


# ── boardphys sidecar extension (consumed by the thermal handoff) ────────────────

def pdn_block(results: list[dict]) -> dict:
    """Shape solved nets into the boardphys `pdn` extension block (aicad.pdn/1)."""
    nets = []
    for r in results:
        if not r.get("ok"):
            continue
        nets.append({
            "net": r["net"], "vsrc": r["vsrc"], "sources": r["sources"],
            "worst_drop": r["worst_drop"], "drops": r["drops"],
            "max_j_a_mm2": r["max_j_a_mm2"], "j_limit_a_mm2": r["j_limit_a_mm2"],
            "hotspots": r["hotspots"], "hot_vias": r["hot_vias"], "violations": r["violations"],
            "unknown_sinks": r["unknown_sinks"],
            "i2r_map": r["i2r_map"],
        })
    return {"schema": PDN_SCHEMA, "generated_by": "services.ecad.pdn.solve_pdn", "nets": nets}


def attach_pdn(boardphys: dict, results: list[dict]) -> dict:
    """Merge PDN results onto an aicad.boardphys/1 sidecar dict (in place; returned).

    Adds/replaces the optional top-level ``pdn`` key — an ADDITIVE extension per the
    contract's append-only rule (contracts/ecad/boardphys.md)."""
    boardphys["pdn"] = pdn_block(results)
    return boardphys
