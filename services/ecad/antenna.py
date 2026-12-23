"""Parametric PCB antenna design: rectangular patch, quarter-wave monopole, inverted-F.

From target frequency and substrate to real board copper (tracks / zones / pads) placeable on an
``aicad.pcb/1`` document. Feed widths come from :mod:`services.ecad.impedance`.

  * Patch: size from Balanis *Antenna Theory* 14.2 (cavity model with Hammerstad's length
    extension); feed inset from the radiation and loss of the same cavity.
  * Monopole and inverted-F: no closed form covers a trace beside a board's ground, so their length
    is ``velocity_factor`` quarter waves, with the factor fitted to three-dimensional wave
    simulations in openEMS.

``benchmarks/electromagnetics/openems_designs.py`` simulates the copper this module returns, and
``antennas.py`` does so with a second solver; ``docs/simulation/SOLVER_VERIFICATION.md`` lists the results. Every design
here is a starting point: a real board, its enclosure and nearby parts detune an antenna, so leave
room for a matching network and trim against a measurement.
"""
from __future__ import annotations

import math
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple

from services.ecad import impedance as _z0

# Vacuum speed of light (mm/s) — board geometry is millimetres throughout.
C0_MM_S = 299_792_458_000.0
C0 = 299_792_458.0  # m/s

SUPPORTED_KINDS = ("patch", "monopole", "ifa", "pifa")
FEED_KINDS = ("microstrip", "cpw", "cpwg")


# --------------------------------------------------------------------------- helpers


def _round(v: float, nd: int = 4) -> float:
    return round(float(v), nd)


def _seg(tid: str, net: str, layer: str, width: float,
         p1: Sequence[float], p2: Sequence[float]) -> dict:
    a = [_round(p1[0]), _round(p1[1])]
    b = [_round(p2[0]), _round(p2[1])]
    return {
        "id": tid,
        "net": net,
        "layer": layer,
        "width": _round(width, 4),
        "kind": "segment",
        "p1": a,
        "p2": b,
        "points": [a, b],
    }


def _zone(zid: str, net: str, layer: str, polygon: Sequence[Sequence[float]],
          *, fill: str = "solid", clearance: float = 0.3) -> dict:
    poly = [[_round(p[0]), _round(p[1])] for p in polygon]
    return {
        "id": zid,
        "net": net,
        "layer": layer,
        "polygon": poly,
        "clearance": float(clearance),
        "fill": fill,
        "min_width": 0.25,
        "filled_polys": [],
    }


def _pad(pid: str, net: str, pos: Sequence[float], size: Sequence[float],
         *, layer: str = "F.Cu", shape: str = "rect", ptype: str = "smd") -> dict:
    return {
        "id": pid,
        "type": ptype,
        "shape": shape,
        "pos": [_round(pos[0]), _round(pos[1])],
        "size": [_round(size[0]), _round(size[1])],
        "layers": [layer],
        "net": net,
    }


def _id_gen(prefix: str, start: int = 1) -> Callable[[], str]:
    n = start - 1

    def _next() -> str:
        nonlocal n
        n += 1
        return f"{prefix}{n}"

    return _next


# --------------------------------------------------------------------------- feed


def synthesize_feed_width(
    target_z0: float = 50.0,
    *,
    substrate_er: float = 4.4,
    substrate_h_mm: float = 1.6,
    copper_t_mm: float = 0.035,
    kind: str = "microstrip",
    gap_mm: Optional[float] = None,
    tol_ohm: float = 0.25,
    w_lo: float = 0.05,
    w_hi: float = 20.0,
    max_iter: int = 48,
) -> dict:
    """Binary-search a feed width that hits ``target_z0`` via impedance.py.

    For ``kind='microstrip'`` uses :func:`services.ecad.impedance.microstrip_z0`.
    For ``kind in {'cpw','cpwg'}`` uses :func:`services.ecad.impedance.coplanar_z0`
    with gap ``gap_mm`` (defaults to ``substrate_h_mm`` when omitted).

    Returns ``{width_mm, z0, eeff, model, kind, gap_mm?, iterations}``.
    """
    kind = (kind or "microstrip").lower()
    if kind not in FEED_KINDS:
        raise ValueError(f"feed kind must be one of {FEED_KINDS}, got {kind!r}")
    if target_z0 <= 0:
        raise ValueError("target_z0 must be > 0")
    h = float(substrate_h_mm)
    er = float(substrate_er)
    t = float(copper_t_mm)
    gap = float(gap_mm) if gap_mm is not None else h

    def _eval(w: float) -> dict:
        if kind == "microstrip":
            return _z0.microstrip_z0(w, h, t, er)
        return _z0.coplanar_z0(w, gap, h, t, er)

    # Impedance decreases with width for both models — search accordingly.
    lo, hi = float(w_lo), float(w_hi)
    z_lo = _eval(lo)["z0"]
    z_hi = _eval(hi)["z0"]
    if not (z_hi < target_z0 < z_lo or z_lo < target_z0 < z_hi or
            abs(z_lo - target_z0) < tol_ohm or abs(z_hi - target_z0) < tol_ohm):
        # Still attempt the search; clamp to bounds if target is out of range.
        pass

    best_w, best = lo, _eval(lo)
    for i in range(max_iter):
        mid = 0.5 * (lo + hi)
        r = _eval(mid)
        z = r["z0"]
        if abs(z - target_z0) < abs(best["z0"] - target_z0):
            best_w, best = mid, r
        if abs(z - target_z0) <= tol_ohm:
            best_w, best = mid, r
            break
        # wider → lower Z0 for microstrip/CPWG
        if z > target_z0:
            lo = mid
        else:
            hi = mid
    else:
        i = max_iter - 1

    out = {
        "width_mm": _round(best_w, 4),
        "z0": _round(best["z0"], 4),
        "eeff": _round(best["eeff"], 6),
        "model": best["model"],
        "kind": kind,
        "target_z0": float(target_z0),
        "substrate_er": er,
        "substrate_h_mm": h,
        "copper_t_mm": t,
        "iterations": i + 1,
    }
    if kind in ("cpw", "cpwg"):
        out["gap_mm"] = _round(gap, 4)
    return out


# --------------------------------------------------------------------------- patch


def _patch_edge(f: float, w: float, l: float, h: float, eeff: float,
                loss_tangent: float) -> Tuple[float, float]:
    """(resistance at the radiating edge in ohm, loaded Q) of a patch, sizes in mm.

    Two radiating slots a patch length apart (Balanis 14-12 and 14-18a), the dielectric's loss and
    the copper's, all across the edge voltage."""
    import numpy as np
    from scipy.special import j0
    k = 2.0 * math.pi * f / C0_MM_S
    angle = np.linspace(0.0, math.pi, 2001)[1:-1]
    beam = (w / 2.0 * k * np.sinc(k * w / (2.0 * math.pi) * np.cos(angle))) ** 2 * np.sin(angle) ** 3
    slots = 2.0 * float((beam * (1.0 + j0(k * l * np.sin(angle)))).sum()) * float(angle[1] - angle[0])
    radiation = slots / (120.0 * math.pi ** 2)
    skin_mm = 1e3 * math.sqrt(1.72e-8 / (math.pi * f * 4e-7 * math.pi))
    # Half the parallel-plate capacitance: the voltage falls as a cosine along the patch.
    susceptance = 2.0 * math.pi * f * 8.8541878128e-15 * eeff * w * l / h / 2.0
    total = radiation + susceptance * (loss_tangent + skin_mm / h)
    return 1.0 / total, susceptance / total


def patch_fringe(w_mm: float, h_mm: float, er: float) -> Tuple[float, float]:
    """(effective permittivity, length added by the fringing field at each edge in mm) of a patch
    ``w_mm`` wide: Hammerstad, in Balanis 14-1 and 14-2."""
    u = w_mm / h_mm
    eeff = (er + 1.0) / 2.0 + (er - 1.0) / 2.0 * (1.0 + 12.0 / u) ** -0.5
    return eeff, 0.412 * h_mm * (eeff + 0.3) * (u + 0.264) / ((eeff - 0.258) * (u + 0.8))


def patch_resonance_hz(w_mm: float, l_mm: float, h_mm: float, er: float) -> float:
    """Resonance the design equations give a rectangular patch of any size (Balanis 14-7)."""
    eeff, extra = patch_fringe(w_mm, h_mm, er)
    return C0_MM_S / (2.0 * (l_mm + 2.0 * extra) * math.sqrt(eeff))


def design_patch(
    freq_hz: float,
    *,
    substrate_er: float = 4.4,
    substrate_h_mm: float = 1.6,
    copper_t_mm: float = 0.035,
    feed_kind: str = "microstrip",
    feed_z0: float = 50.0,
    inset_frac: Optional[float] = None,
    loss_tangent: float = 0.02,
    velocity_factor: Optional[float] = None,
) -> dict:
    """Rectangular microstrip patch (Balanis §14.2 / Pozar §14.2).

    Closed forms (c in m/s, dimensions returned in mm)::

        W   = c / (2 f √((εr + 1)/2))
        εeff = (εr+1)/2 + (εr-1)/2 · (1 + 12 h/W)^(-1/2)
        ΔL  = 0.412 h · (εeff+0.3)(W/h+0.264) / ((εeff-0.258)(W/h+0.8))
        L   = c / (2 f √εeff) − 2 ΔL

    Feed is a 50 Ω microstrip/CPW synthesised via :func:`synthesize_feed_width`, let into the patch
    by ``inset_frac · L``. Left out, that is the depth where the resistance, which falls from the
    edge as ``cos⁴(π y/L)`` for a notched feed (Basilio et al., IEEE Trans. AP 49, 2001), equals
    ``feed_z0``. ``velocity_factor`` replaces 1/√εeff in the length, to retune a patch whose simulated or
    measured match is off.
    """
    f = float(freq_hz)
    if f <= 0:
        raise ValueError("freq_hz must be > 0")
    er = float(substrate_er)
    h_m = float(substrate_h_mm) * 1e-3
    if er < 1.0 or h_m <= 0:
        raise ValueError("substrate_er >= 1 and substrate_h_mm > 0 required")

    # Width for efficient radiation (Balanis 14-6 / Pozar 14.2).
    w_m = C0 / (2.0 * f * math.sqrt((er + 1.0) / 2.0))
    eeff, dl_mm = patch_fringe(w_m * 1e3, float(substrate_h_mm), er)
    dl_m = dl_mm * 1e-3
    # Resonant length (Balanis 14-7).
    vf = _path_factor(velocity_factor, 1.0 / math.sqrt(eeff))
    l_m = vf * C0 / (2.0 * f) - 2.0 * dl_m
    if l_m <= 0:
        raise ValueError("patch length non-positive — check freq/substrate")

    w_mm = w_m * 1e3
    l_mm = l_m * 1e3
    h_mm = float(substrate_h_mm)
    feed = synthesize_feed_width(
        feed_z0, substrate_er=er, substrate_h_mm=h_mm,
        copper_t_mm=copper_t_mm, kind=feed_kind,
    )
    edge_ohm, q = _patch_edge(f, w_mm, l_mm, h_mm, eeff, float(loss_tangent))
    if inset_frac is None:
        inset_frac = math.acos(min(1.0, (feed_z0 / edge_ohm) ** 0.25)) / math.pi
    inset_mm = max(0.0, float(inset_frac) * l_mm)
    # A matched resonator reflects a tenth of the power 1/(3 Q) either side of its centre.
    bw_frac = 2.0 / (3.0 * q)

    dims = {
        "kind": "patch",
        "freq_hz": f,
        "freq_ghz": _round(f / 1e9, 6),
        "substrate_er": er,
        "substrate_h_mm": h_mm,
        "copper_t_mm": float(copper_t_mm),
        "width_mm": _round(w_mm, 4),
        "length_mm": _round(l_mm, 4),
        "delta_l_mm": _round(dl_mm, 4),
        "velocity_factor": _round(vf, 6),
        "eeff": _round(eeff, 6),
        "inset_mm": _round(inset_mm, 4),
        "edge_resistance_ohm": _round(edge_ohm, 1),
        "loss_tangent": float(loss_tangent),
        "feed": feed,
        "bandwidth_frac": _round(bw_frac, 6),
        "bandwidth_hz": _round(bw_frac * f, 1),
        "formula": "Balanis §14.2 / Pozar §14.2 rectangular patch",
    }

    def geometry(origin: Sequence[float] = (0.0, 0.0),
                 *, layer: str = "F.Cu", ground_layer: str = "B.Cu",
                 net: str = "ANT", gnd_net: str = "GND",
                 id_prefix: str = "") -> dict:
        return _geometry_patch(dims, origin, layer=layer, ground_layer=ground_layer,
                               net=net, gnd_net=gnd_net, id_prefix=id_prefix)

    return {"dimensions": dims, "geometry": geometry, "kind": "patch"}


def _geometry_patch(dims: dict, origin: Sequence[float], *, layer: str,
                    ground_layer: str, net: str, gnd_net: str,
                    id_prefix: str) -> dict:
    ox, oy = float(origin[0]), float(origin[1])
    w = float(dims["width_mm"])
    l = float(dims["length_mm"])
    inset = float(dims["inset_mm"])
    fw = float(dims["feed"]["width_mm"])
    # Patch centred on origin; length along +y (radiating edges // x).
    x0, x1 = ox - w / 2.0, ox + w / 2.0
    y0, y1 = oy, oy + l
    # Inset feed: microstrip comes from y0-feed_len up into the patch by `inset`.
    feed_len = max(l * 0.35, 5.0)
    feed_y0 = y0 - feed_len
    feed_y1 = y0 + inset
    # Slot width around the inset feed (clearance from patch body).
    slot = max(fw * 0.6, 0.3)

    next_z = _id_gen(f"{id_prefix}z")
    next_t = _id_gen(f"{id_prefix}t")
    next_p = _id_gen(f"{id_prefix}p")

    # Patch as a solid zone (rectangle).
    patch_zone = _zone(next_z(), net, layer,
                       [[x0, y0], [x1, y0], [x1, y1], [x0, y1]])
    # Ground plane under the patch (slightly larger).
    margin = max(w, l) * 0.15
    gnd_zone = _zone(next_z(), gnd_net, ground_layer,
                     [[x0 - margin, feed_y0 - margin],
                      [x1 + margin, feed_y0 - margin],
                      [x1 + margin, y1 + margin],
                      [x0 - margin, y1 + margin]])
    # 50 Ω feed track into the inset.
    feed_track = _seg(next_t(), net, layer, fw,
                      [ox, feed_y0], [ox, feed_y1])
    # Optional side clearance tracks (visual inset slots) — thin keepouts via
    # gap: two short tracks not needed; represent inset as a pad at feed end.
    feed_pad = _pad(next_p(), net, [ox, feed_y0], [fw, fw], layer=layer)

    tracks = [feed_track]
    # If inset > 0, cut two side slots in the patch by adding a notch polygon
    # alternative: leave solid patch + feed overlap (fab will short — better to
    # emit a notched polygon for the patch).
    if inset > 0.05:
        # Notched patch: U-shape around the inset feed.
        notch_half = fw / 2.0 + slot
        if notch_half >= w / 2 or inset >= l:
            raise ValueError("inset feed does not fit the patch; reduce feed width or inset")
        poly = [
            [x0, y0],
            [ox - notch_half, y0],
            [ox - notch_half, y0 + inset],
            [ox + notch_half, y0 + inset],
            [ox + notch_half, y0],
            [x1, y0],
            [x1, y1],
            [x0, y1],
        ]
        patch_zone = _zone(patch_zone["id"], net, layer, poly)

    return {
        "kind": "patch",
        "origin": [_round(ox), _round(oy)],
        "layer": layer,
        "ground_layer": ground_layer,
        "net": net,
        "gnd_net": gnd_net,
        "tracks": tracks,
        "zones": [patch_zone, gnd_zone],
        "pads": [feed_pad],
        "footprints": [],
        "vias": [],
        "bbox_mm": [
            _round(x0 - margin), _round(feed_y0 - margin),
            _round(x1 + margin), _round(y1 + margin),
        ],
    }


# --------------------------------------------------------------------------- monopole

# Fitted to benchmarks/electromagnetics: length over a free-space quarter wave, and the smallest
# fraction of the target frequency matched to -10 dB.
_MONOPOLE_BAND = 0.10
_IFA_BAND = 0.09
_IFA_FOLDS = (1.0, 1.21, 1.36, 1.47)  # by meander turns; more were not simulated
# Laminate thickness in free-space wavelengths up to which the designs keep their closer tolerance.
THIN_LAMINATE = 0.02
# How far simulated designs resonated from the target, worst case: (on thin laminate, on thicker
# laminate, thickest laminate simulated in free-space wavelengths).
_RESONANCE_ERROR = {"patch": (2.5, 9.0, 0.046), "monopole": (17.0, 25.0, 0.032), "ifa": (13.0, 31.0, 0.032)}


def resonance_tolerance_pct(dims: dict) -> Optional[float]:
    """Largest distance from the target seen in simulations of such a design; None if none was as thick."""
    kind = str(dims.get("kind") or "").lower()
    f, h_mm = float(dims.get("freq_hz") or 0.0), float(dims.get("substrate_h_mm") or 0.0)
    if f <= 0 or h_mm <= 0 or (kind != "pifa" and kind not in _RESONANCE_ERROR):
        return None
    thin, thick, limit = _RESONANCE_ERROR["ifa" if kind == "pifa" else kind]
    waves = h_mm * f / C0_MM_S
    return thin if waves <= THIN_LAMINATE else thick if waves <= limit else None


def _loading(f: float, er: float, h_mm: float) -> float:
    """How much the laminate slows a wave along a trace with no ground under it."""
    return (er - 1.0) * h_mm * f / C0_MM_S


def _monopole_factor(f: float, er: float, h_mm: float) -> float:
    """A compromise between boards a third of a wavelength on a side, where it resonates high (17 % at worst
    on thin laminate, on permittivity 2.2), and boards of a quarter, where it resonated 9 % low."""
    return 0.83 - 2.4 * min(_loading(f, er, h_mm), 0.1)


def _ifa_factor(f: float, er: float, h_mm: float, turns: int) -> float:
    return (0.944 - 3.9 * min(_loading(f, er, h_mm), 0.06)) * _IFA_FOLDS[min(turns, len(_IFA_FOLDS) - 1)]


def _path_factor(given: Optional[float], fitted: float) -> float:
    factor = fitted if given is None else float(given)
    if not 0.1 <= factor <= 2.0:
        raise ValueError("velocity_factor must be in [0.1, 2.0]")
    return factor


def design_monopole(
    freq_hz: float,
    *,
    substrate_er: float = 4.4,
    substrate_h_mm: float = 1.6,
    copper_t_mm: float = 0.035,
    velocity_factor: Optional[float] = None,
    feed_kind: str = "microstrip",
    feed_z0: float = 50.0,
    trace_width_mm: Optional[float] = None,
) -> dict:
    """Quarter-wave monopole: a straight trace running out from the edge of the ground::

        L = velocity_factor · c / (4 f)

    There is no ground under the trace, so a microstrip's effective permittivity does not apply. The
    default factor falls with the laminate's thickness and permittivity and suits a board whose ground is
    a fifth to a half of a wavelength on a side. The size of that ground moves the resonance as much as the substrate does.
    """
    f = float(freq_hz)
    if f <= 0:
        raise ValueError("freq_hz must be > 0")
    er = float(substrate_er)
    h_mm = float(substrate_h_mm)
    feed = synthesize_feed_width(
        feed_z0, substrate_er=er, substrate_h_mm=h_mm,
        copper_t_mm=copper_t_mm, kind=feed_kind,
    )
    w_mm = float(trace_width_mm) if trace_width_mm is not None else float(feed["width_mm"])
    vf = _path_factor(velocity_factor, _monopole_factor(f, er, h_mm))
    l_mm = vf * C0_MM_S / (4.0 * f)
    dims = {
        "kind": "monopole",
        "freq_hz": f,
        "freq_ghz": _round(f / 1e9, 6),
        "substrate_er": er,
        "substrate_h_mm": h_mm,
        "copper_t_mm": float(copper_t_mm),
        "length_mm": _round(l_mm, 4),
        "width_mm": _round(w_mm, 4),
        "velocity_factor": _round(vf, 6),
        "feed": feed,
        "bandwidth_frac": _MONOPOLE_BAND,
        "bandwidth_hz": _round(_MONOPOLE_BAND * f, 1),
        "formula": "L = vf·c/(4f) quarter-wave monopole",
    }

    def geometry(origin: Sequence[float] = (0.0, 0.0),
                 *, layer: str = "F.Cu", ground_layer: str = "B.Cu",
                 net: str = "ANT", gnd_net: str = "GND",
                 id_prefix: str = "") -> dict:
        return _geometry_monopole(dims, origin, layer=layer,
                                  ground_layer=ground_layer, net=net,
                                  gnd_net=gnd_net, id_prefix=id_prefix)

    return {"dimensions": dims, "geometry": geometry, "kind": "monopole"}


def _geometry_monopole(dims: dict, origin: Sequence[float], *, layer: str,
                       ground_layer: str, net: str, gnd_net: str,
                       id_prefix: str) -> dict:
    ox, oy = float(origin[0]), float(origin[1])
    l = float(dims["length_mm"])
    w = float(dims["width_mm"])
    fw = float(dims["feed"]["width_mm"])
    feed_len = max(l * 0.25, 4.0)
    gnd_w = max(l * 0.9, 10.0)
    gnd_h = max(l * 0.5, 8.0)

    next_t = _id_gen(f"{id_prefix}t")
    next_z = _id_gen(f"{id_prefix}z")
    next_p = _id_gen(f"{id_prefix}p")

    # Radiator: vertical track from feed point upward.
    rad = _seg(next_t(), net, layer, w, [ox, oy], [ox, oy + l])
    # Feed stub below the ground edge.
    feed = _seg(next_t(), net, layer, fw, [ox, oy - feed_len], [ox, oy])
    feed_pad = _pad(next_p(), net, [ox, oy - feed_len], [fw, fw], layer=layer)
    # Partial ground (B.Cu) under the feed, not under the radiator.
    gnd = _zone(next_z(), gnd_net, ground_layer,
                [[ox - gnd_w / 2.0, oy - feed_len - 1.0],
                 [ox + gnd_w / 2.0, oy - feed_len - 1.0],
                 [ox + gnd_w / 2.0, oy],
                 [ox - gnd_w / 2.0, oy]])

    return {
        "kind": "monopole",
        "origin": [_round(ox), _round(oy)],
        "layer": layer,
        "ground_layer": ground_layer,
        "net": net,
        "gnd_net": gnd_net,
        "tracks": [rad, feed],
        "zones": [gnd],
        "pads": [feed_pad],
        "footprints": [],
        "vias": [],
        "bbox_mm": [
            _round(ox - gnd_w / 2.0), _round(oy - feed_len - 1.0),
            _round(ox + gnd_w / 2.0), _round(oy + l),
        ],
    }


# --------------------------------------------------------------------------- IFA / PIFA


def design_ifa(
    freq_hz: float = 2.45e9,
    *,
    substrate_er: float = 4.4,
    substrate_h_mm: float = 1.6,
    copper_t_mm: float = 0.035,
    meander_turns: int = 3,
    feed_kind: str = "microstrip",
    feed_z0: float = 50.0,
    short_spacing_mm: Optional[float] = None,
    height_mm: Optional[float] = None,
    velocity_factor: Optional[float] = None,
) -> dict:
    """Inverted-F antenna: a short to ground, an arm along the ground edge, and a feed between.

    The path from the short to the open end is::

        L_total = velocity_factor · c / (4 f)

    ``meander_turns`` folds the arm to shorten its span. Folds cancel part of one another, so each
    turn needs a longer path; 0 is a straight arm, which has the widest band. The defaults suit a
    board whose ground is about a third of a wavelength on a side.
    """
    f = float(freq_hz)
    if f <= 0:
        raise ValueError("freq_hz must be > 0")
    er = float(substrate_er)
    h_mm = float(substrate_h_mm)
    feed = synthesize_feed_width(
        feed_z0, substrate_er=er, substrate_h_mm=h_mm,
        copper_t_mm=copper_t_mm, kind=feed_kind,
    )
    turns = max(0, int(meander_turns))
    vf = _path_factor(velocity_factor, _ifa_factor(f, er, h_mm, turns))
    l_total = vf * C0_MM_S / (4.0 * f)
    # Height of the "F" above the ground edge; the rest is the arm.
    h_ifa = float(height_mm) if height_mm is not None else min(0.05 * C0_MM_S / f, l_total / 3.0)
    arm = max(l_total - h_ifa, l_total * 0.6)
    # Put the feed on a straight section before the folds. Every down/up
    # excursion uses two depths of the available guided quarter-wave path.
    short_s = float(short_spacing_mm) if short_spacing_mm is not None else max(
        0.0286 * C0_MM_S / f, float(feed["width_mm"]) / 2.0 + 0.5)
    if not 0 < short_s < arm:
        raise ValueError("feed tap must be inside the IFA arm; reduce substrate height or frequency")
    meander_depth = min((arm - short_s) / (4 * turns), h_ifa / 2) if turns else 0.0
    span = arm - 2 * turns * meander_depth
    pitch = (span - short_s) / (2 * turns + 1)
    w_trace = min(float(feed["width_mm"]), pitch * 0.5, short_s * 0.5)
    if w_trace < 0.1 or short_s <= (float(feed["width_mm"]) + 0.6) / 2:
        raise ValueError("IFA cannot clear the short or folds; reduce turns or feed width")
    dims = {
        "kind": "ifa",
        "freq_hz": f,
        "freq_ghz": _round(f / 1e9, 6),
        "substrate_er": er,
        "substrate_h_mm": h_mm,
        "copper_t_mm": float(copper_t_mm),
        "total_length_mm": _round(l_total, 4),
        "arm_length_mm": _round(arm, 4),
        "height_mm": _round(h_ifa, 4),
        "span_mm": _round(span, 4),
        "meander_turns": turns,
        "meander_pitch_mm": _round(pitch, 4),
        "meander_depth_mm": _round(meander_depth, 4),
        "short_spacing_mm": _round(short_s, 4),
        "trace_width_mm": _round(w_trace, 4),
        "velocity_factor": _round(vf, 6),
        "feed": feed,
        "bandwidth_frac": _IFA_BAND,
        "bandwidth_hz": _round(_IFA_BAND * f, 1),
        "formula": "L_total = vf·c/(4f) inverted-F",
    }

    def geometry(origin: Sequence[float] = (0.0, 0.0),
                 *, layer: str = "F.Cu", ground_layer: str = "B.Cu",
                 net: str = "ANT", gnd_net: str = "GND",
                 id_prefix: str = "") -> dict:
        return _geometry_ifa(dims, origin, layer=layer, ground_layer=ground_layer,
                             net=net, gnd_net=gnd_net, id_prefix=id_prefix)

    return {"dimensions": dims, "geometry": geometry, "kind": "ifa"}


def design_pifa(
    freq_hz: float = 2.45e9,
    *,
    substrate_er: float = 4.4,
    substrate_h_mm: float = 1.6,
    copper_t_mm: float = 0.035,
    meander_turns: int = 2,
    feed_kind: str = "microstrip",
    feed_z0: float = 50.0,
    velocity_factor: Optional[float] = None,
) -> dict:
    """Planar inverted-F (PIFA-class) — thin-board meandered IFA alias.

    On a PCB the classic 3-D PIFA collapses to a planar inverted-F; this is the
    same calculator as :func:`design_ifa` with a ``kind='pifa'`` tag and a
    slightly wider short patch for the ground return.
    """
    res = design_ifa(
        freq_hz, substrate_er=substrate_er, substrate_h_mm=substrate_h_mm,
        copper_t_mm=copper_t_mm, meander_turns=meander_turns,
        feed_kind=feed_kind, feed_z0=feed_z0, velocity_factor=velocity_factor,
    )
    dims = dict(res["dimensions"])
    dims["kind"] = "pifa"
    dims["formula"] = "L_total = vf·c/(4f) planar inverted-F"
    geom_fn = res["geometry"]

    def geometry(origin: Sequence[float] = (0.0, 0.0), **kw) -> dict:
        g = geom_fn(origin, **kw)
        g["kind"] = "pifa"
        return g

    return {"dimensions": dims, "geometry": geometry, "kind": "pifa"}


def _geometry_ifa(dims: dict, origin: Sequence[float], *, layer: str,
                  ground_layer: str, net: str, gnd_net: str,
                  id_prefix: str) -> dict:
    ox, oy = float(origin[0]), float(origin[1])
    h = float(dims["height_mm"])
    span = float(dims["span_mm"])
    turns = int(dims["meander_turns"])
    pitch = float(dims["meander_pitch_mm"])
    depth = float(dims["meander_depth_mm"])
    short_s = float(dims["short_spacing_mm"])
    w = float(dims["trace_width_mm"])
    fw = float(dims["feed"]["width_mm"])
    feed_len = max(h * 0.8, 3.0)

    next_t = _id_gen(f"{id_prefix}t")
    next_z = _id_gen(f"{id_prefix}z")
    next_p = _id_gen(f"{id_prefix}p")
    next_v = _id_gen(f"{id_prefix}v")

    tracks: List[dict] = []
    # Short via/stub at x=ox (left), from ground up to height h.
    short_top = (ox, oy + h)
    tracks.append(_seg(next_t(), gnd_net, layer, w, [ox, oy], list(short_top)))
    # Horizontal arm + meanders starting at short top going +x.
    pts: List[List[float]] = [[ox, oy + h]]
    x = ox
    y = oy + h
    if turns <= 0:
        pts.append([ox + span, y])
    else:
        x += short_s
        for _ in range(turns):
            x += pitch
            pts.append([x, y])
            y = oy + h - depth
            pts.append([x, y])
            x += pitch
            pts.append([x, y])
            y = oy + h
            pts.append([x, y])
        # final stub to reach span
        if x < ox + span:
            pts.append([ox + span, oy + h])
    for a, b in zip(pts, pts[1:]):
        tracks.append(_seg(next_t(), net, layer, w, a, b))

    # Feed tap between short and open end (short_spacing from short).
    feed_x = ox + short_s
    tracks.append(_seg(next_t(), net, layer, fw,
                       [feed_x, oy - feed_len], [feed_x, oy]))
    tracks.append(_seg(next_t(), net, layer, w, [feed_x, oy], [feed_x, oy + h]))
    # Connect feed vertical to the arm at y=oy+h (already crosses).
    feed_pad = _pad(next_p(), net, [feed_x, oy - feed_len], [fw, fw], layer=layer)

    # Via shorting the short-stub to ground plane.
    via = {
        "id": next_v(),
        "net": gnd_net,
        "at": [_round(ox), _round(oy)],
        "drill": 0.3,
        "diameter": 0.6,
        "layers": [layer, ground_layer],
        "type": "through",
    }
    # Ground pour under the feed / left of the antenna keepout.
    gnd_w = max(span * 1.2, 12.0)
    gnd = _zone(next_z(), gnd_net, ground_layer,
                [[ox - 2.0, oy - feed_len - 1.0],
                 [ox + gnd_w, oy - feed_len - 1.0],
                 [ox + gnd_w, oy],
                 [ox - 2.0, oy]])

    xs = [p[0] for t in tracks for p in (t["p1"], t["p2"])]
    ys = [p[1] for t in tracks for p in (t["p1"], t["p2"])]
    return {
        "kind": dims.get("kind", "ifa"),
        "origin": [_round(ox), _round(oy)],
        "layer": layer,
        "ground_layer": ground_layer,
        "net": net,
        "gnd_net": gnd_net,
        "tracks": tracks,
        "zones": [gnd],
        "pads": [feed_pad],
        "vias": [via],
        "footprints": [],
        "bbox_mm": [
            _round(min(xs) - 2.0), _round(min(ys) - 1.0),
            _round(max(xs) + 2.0), _round(max(ys) + 1.0),
        ],
    }


# --------------------------------------------------------------------------- public entry


def design_antenna(
    kind: str,
    freq_hz: float,
    *,
    substrate_er: float = 4.4,
    substrate_h_mm: float = 1.6,
    copper_t_mm: float = 0.035,
    feed_kind: str = "microstrip",
    feed_z0: float = 50.0,
    **opts: Any,
) -> dict:
    """Dispatch parametric antenna design.

    Parameters
    ----------
    kind:
        ``'patch'`` | ``'monopole'`` | ``'ifa'`` | ``'pifa'``.
    freq_hz:
        Target resonant frequency (Hz).
    substrate_er, substrate_h_mm, copper_t_mm:
        Board dielectric / copper.
    feed_kind, feed_z0:
        Feed line type and target impedance (Ω).
    **opts:
        Kind-specific options forwarded to the designer (``meander_turns``,
        ``velocity_factor``, ``inset_frac``, ``trace_width_mm``, …).

    Returns
    -------
    dict with keys:
      * ``kind`` — antenna class
      * ``dimensions`` — closed-form sizes + feed
      * ``geometry(origin=(0,0), **kw)`` — callable emitting board copper dicts
    """
    k = (kind or "").strip().lower()
    loss_tangent = float(opts.get("loss_tangent", 0.02))
    common = dict(
        substrate_er=substrate_er,
        substrate_h_mm=substrate_h_mm,
        copper_t_mm=copper_t_mm,
        feed_kind=feed_kind,
        feed_z0=feed_z0,
    )
    if k == "patch":
        return design_patch(freq_hz, inset_frac=opts.get("inset_frac"),
                            loss_tangent=loss_tangent, velocity_factor=opts.get("velocity_factor"),
                            **common)
    if k == "monopole":
        design = design_monopole(
            freq_hz,
            velocity_factor=opts.get("velocity_factor"),
            trace_width_mm=opts.get("trace_width_mm"),
            **common,
        )
    elif k == "ifa":
        design = design_ifa(
            freq_hz,
            meander_turns=int(opts.get("meander_turns", 3)),
            short_spacing_mm=opts.get("short_spacing_mm"),
            height_mm=opts.get("height_mm"),
            velocity_factor=opts.get("velocity_factor"),
            **common,
        )
    elif k == "pifa":
        design = design_pifa(
            freq_hz,
            meander_turns=int(opts.get("meander_turns", 2)),
            velocity_factor=opts.get("velocity_factor"),
            **common,
        )
    else:
        raise ValueError(f"unknown antenna kind {kind!r}; expected one of {SUPPORTED_KINDS}")
    design["dimensions"]["loss_tangent"] = loss_tangent  # their size rule ignores it; a simulation does not
    return design


def linear_array(design: dict, array_count: int = 1, spacing_mm: float = 0.0,
                 steer_deg: float = 0.0) -> dict | None:
    """Equal-amplitude transmit weights along +X, e^(jωt) convention.

    Off-broadside angles use the principal plane containing the array axis.
    See Analog Dialogue, Phased Array Antenna Patterns parts 1 and 2.
    """
    if type(array_count) is not int or not 1 <= array_count <= 64:
        raise ValueError("array_count must be an integer from 1 to 64")
    if not math.isfinite(spacing_mm) or spacing_mm < 0 or not -90 <= steer_deg <= 90:
        raise ValueError("spacing_mm must be nonnegative and steer_deg in [-90,90]")
    if array_count == 1:
        if steer_deg or spacing_mm:
            raise ValueError("steering and spacing require array_count >= 2")
        return None

    wavelength = C0_MM_S / design["dimensions"]["freq_hz"]
    spacing = spacing_mm or wavelength / 2
    ratio = spacing / wavelength
    if ratio > 16:
        raise ValueError("spacing_mm exceeds 16 wavelengths")
    envelope = design_geometry(design, None, (0.0, 0.0))["bbox_mm"]
    if spacing <= envelope[2] - envelope[0]:
        raise ValueError(f"elements overlap; use spacing_mm > {envelope[2] - envelope[0]:.4f}")

    sine = math.sin(math.radians(steer_deg))
    step = -360 * ratio * sine
    aliases = []
    # Other fully coherent directions satisfy d/λ (sin θ - sin θ0) = m.
    bound = math.ceil(2 * ratio)
    for m in range(-bound, bound + 1):
        u = sine + m / ratio
        if m and abs(u) <= 1 + 1e-12:
            aliases.append(_round(math.degrees(math.asin(max(-1.0, min(1.0, u))))))
    pattern = []
    for theta in range(-90, 91):
        delta = 2 * math.pi * ratio * (math.sin(math.radians(theta)) - sine)
        field = sum(complex(math.cos(i * delta), math.sin(i * delta)) for i in range(array_count))
        pattern.append(_round(20 * math.log10(max(abs(field) / array_count, 1e-4)), 3))
    return {
        "count": array_count, "spacing_mm": spacing, "wavelength_mm": wavelength,
        "span_mm": spacing * (array_count - 1), "steer_deg": steer_deg,
        "phase_step_deg": _round(step), "phases_deg": [_round(step * i) % 360 for i in range(array_count)],
        "grating_lobes_deg": aliases, "pattern_db": pattern,
        "note": ("Ideal uniform linear array along +X. Transmit phases use exp(+jωt). "
                 "Normalized array factor from -90 to +90 degrees off broadside in 1 degree steps, "
                 "floor -80 dB. Excludes element pattern, mutual coupling and feed losses."),
    }


def design_geometry(design: dict, array: dict | None, origin: Sequence[float],
                    net: str = "ANT", gnd_net: str = "GND") -> dict:
    """Emit the same copper for preview and board placement, one pad per RF feed."""
    if not all(math.isfinite(v) for v in origin):
        raise ValueError("origin must be finite")
    if not net.strip() or not gnd_net.strip() or net == gnd_net:
        raise ValueError("provide distinct, nonempty feed and ground nets")
    count = array["count"] if array else 1
    pitch = array["spacing_mm"] if array else 0.0
    feeds = [f"{net}{i+1}" for i in range(count)] if array else [net]
    if gnd_net in feeds:
        raise ValueError("array feed name collides with ground net")
    elements = [design["geometry"]((origin[0] + i * pitch, origin[1]),
                                   net=feed, gnd_net=gnd_net, id_prefix=f"a{i+1}_" if array else "")
                for i, feed in enumerate(feeds)]
    geom = dict(elements[0])
    if array:
        geom["net"] = None
    geom["feed_nets"] = feeds
    for key in ("tracks", "pads", "vias", "zones"):
        geom[key] = [obj for element in elements for obj in element[key]]
    # Include copper widths and ground extents in the placement envelope.
    xs, ys = [], []
    for zone in geom["zones"]:
        for x, y in zone["polygon"]:
            xs.append(x)
            ys.append(y)
    for track in geom["tracks"]:
        r = track["width"] / 2
        for x, y in (track["p1"], track["p2"]):
            xs.extend((x - r, x + r))
            ys.extend((y - r, y + r))
    for via in geom["vias"]:
        x, y = via["at"]
        r = via["diameter"] / 2
        xs.extend((x - r, x + r))
        ys.extend((y - r, y + r))
    geom["bbox_mm"] = [min(xs), min(ys), max(xs), max(ys)]
    return geom


def place_antenna_on_board(
    board: dict,
    design: dict,
    origin: Sequence[float] = (0.0, 0.0),
    *,
    layer: str = "F.Cu",
    ground_layer: str = "B.Cu",
    net: str = "ANT",
    gnd_net: str = "GND",
    id_prefix: str = "",
) -> dict:
    """Merge a design's geometry into an existing board document (in place).

    Ensures ``net`` / ``gnd_net`` exist, appends tracks/zones/pads/vias, and
    returns the geometry dict that was placed.
    """
    if not isinstance(board, dict):
        raise TypeError("board must be a pcb document dict")
    geom_fn = design.get("geometry")
    if not callable(geom_fn):
        raise ValueError("design must expose a geometry() callable")

    geom = geom_fn(origin, layer=layer, ground_layer=ground_layer,
                   net=net, gnd_net=gnd_net, id_prefix=id_prefix or "ant")
    return place_geometry(board, geom, id_prefix=id_prefix)


def place_geometry(board: dict, geom: dict, *, id_prefix: str = "") -> dict:
    """Attach one antenna or a strip of independent feeds to a staged board."""
    from services.ecad import schema

    nets = board.setdefault("nets", [])
    names = {n["name"] for n in nets}
    for name in [*(geom.get("feed_nets") or [geom["net"]]), geom["gnd_net"]]:
        if name not in names:
            nets.append({"name": name, "class": "default"})
            names.add(name)

    for key, prefix in (("tracks", "t"), ("zones", "z"), ("vias", "v")):
        start = int(schema.next_id(board, prefix)[len(prefix):])
        for i, item in enumerate(geom[key]):
            if not id_prefix:
                item["id"] = f"{prefix}{start + i}"
            board.setdefault(key, []).append(item)

    footprints = board.setdefault("footprints", [])
    refs = {fp.get("ref") for fp in footprints}
    start = int(schema.next_id(board, "fp")[2:])
    geom["footprints"] = []
    ref_number = 1
    for i, pad in enumerate(geom["pads"]):
        while f"ANT{ref_number}" in refs:
            ref_number += 1
        fp = {
            "id": f"{id_prefix}fp{i+1}" if id_prefix else f"fp{start+i}",
            "ref": f"ANT{ref_number}",
            "value": geom["kind"],
            "fpid": f"Antenna:{geom['kind']}_feed",
            "pos": pad["pos"], "side": "top", "angle": 0.0,
            "pads": [{**pad, "id": "1", "number": "1", "pos": [0.0, 0.0]}],
        }
        ref_number += 1
        footprints.append(fp)
        geom["footprints"].append(fp)
    return geom


__all__ = [
    "SUPPORTED_KINDS",
    "linear_array",
    "design_geometry",
    "place_geometry",
    "FEED_KINDS",
    "C0",
    "C0_MM_S",
    "synthesize_feed_width",
    "design_patch",
    "design_monopole",
    "design_ifa",
    "design_pifa",
    "design_antenna",
    "place_antenna_on_board",
]
