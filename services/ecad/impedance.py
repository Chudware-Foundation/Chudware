"""Controlled-impedance + propagation-delay calculators for PCB traces.

Trace geometry (width, dielectric height, copper thickness, relative permittivity) in, characteristic
impedance ``Z0`` and propagation delay out. ``core/ecad/impedance.cpp`` is the same maths in the
engine, behind the ``ecad_impedance`` RPC; ``services/ecad/test_impedance.py`` holds the two together
and holds both to the 2-D field solver in :mod:`services.ecad.field2d`.

  * **Microstrip** -- Hammerstad and Jensen (1980), with their copper-thickness correction.
  * **Stripline** -- Wheeler (1978), centred between two planes. Off centre, each side is half of a
    centred line of its own height, and the two halves add as capacitances.
  * **Grounded coplanar (CPWG)** -- conformal mapping, plus the side walls of the copper. The grounds
    beside the trace can only lower ``Z0``, so the microstrip value is an upper bound.
  * **Edge-coupled pair** -- the odd mode: Kirschning and Jansen (1984) for microstrip, Cohn (1955)
    for stripline, plus the capacitance between the facing side walls.

Largest difference from the field solver over the ranges the tests sweep: microstrip 2 %, stripline
1 %, stripline up to 3.5 times nearer one plane 5 % (13 % at 10 times), CPWG 5 %, pairs 4 % (7 % in
70 um copper). All are quasi-static: no loss, roughness, dispersion or solder mask. ``ecad_check_impedance`` and ``ecad_stackup_solve``
use the field solver, which models the mask and the etch.

All geometry is in **millimetres**. Delay is one-way, in ps/mm.
"""
from __future__ import annotations

import math
from typing import Any

# Speed of light in vacuum (mm/s) -- delay is reported per-mm so we keep mm units throughout.
_C_MM_PER_S = 299_792_458_000.0
# One-way delay of a vacuum line, ps per mm (1/c expressed in ps/mm).
_PS_PER_MM_VACUUM = 1.0e12 / _C_MM_PER_S  # ~3.3356 ps/mm
_ETA0 = 376.730313668  # impedance of free space, ohm


def _delay_ps_per_mm(eeff: float) -> float:
    return _PS_PER_MM_VACUUM * math.sqrt(eeff)


def _line(z0: float, eeff: float, model: str) -> dict[str, Any]:
    return {"z0": z0, "eeff": eeff, "delay_ps_per_mm": _delay_ps_per_mm(eeff), "model": model}


def _check(name: str, er: float, t: float, **positive: float) -> None:
    if (not all(math.isfinite(v) and v > 0 for v in positive.values())
            or not math.isfinite(t) or t < 0 or not math.isfinite(er) or er < 1.0):
        raise ValueError(f"{name}: {','.join(positive)} must be finite and > 0 mm, t finite and "
                         ">= 0 mm, er finite and >= 1")


def _with_wall(z0: float, eeff: float, wall: float) -> tuple[float, float]:
    """The line with ``wall`` (capacitance per length over eps0) added between it and its return,
    in air: the facing side walls of thick copper."""
    c = math.sqrt(eeff) * _ETA0 / z0 + wall
    c_air = _ETA0 / (z0 * math.sqrt(eeff)) + wall
    return _ETA0 / math.sqrt(c * c_air), c / c_air


# --------------------------------------------------------------------------- microstrip


def _hj_air(u: float) -> float:
    """Hammerstad-Jensen impedance of a zero-thickness strip ``u`` = w/h over a plane, in air."""
    f = 6.0 + (2.0 * math.pi - 6.0) * math.exp(-((30.666 / u) ** 0.7528))
    return _ETA0 / (2.0 * math.pi) * math.log(f / u + math.sqrt(1.0 + 4.0 / (u * u)))


def _hj_eeff(u: float, er: float) -> float:
    a = (1.0 + math.log((u ** 4 + (u / 52.0) ** 2) / (u ** 4 + 0.432)) / 49.0
         + math.log(1.0 + (u / 18.1) ** 3) / 18.7)
    b = 0.564 * ((er - 0.9) / (er + 3.0)) ** 0.053
    return (er + 1.0) / 2.0 + (er - 1.0) / 2.0 * (1.0 + 10.0 / u) ** (-a * b)


def microstrip_z0(w: float, h: float, t: float, er: float) -> dict[str, Any]:
    """Surface microstrip, E. Hammerstad and O. Jensen, IEEE MTT-S 1980: width ``w``, dielectric
    height ``h`` to the plane, copper thickness ``t`` (all mm), permittivity ``er``.

    Thickness widens the strip by one amount in air and a smaller one on the substrate. Returns
    ``{z0, eeff, delay_ps_per_mm, model}``."""
    w = float(w); h = float(h); t = float(t); er = float(er)
    _check("microstrip_z0", er, t, w=w, h=h)
    u = w / h
    du_air = du = 0.0
    if t > 0.0:
        coth = 1.0 / math.tanh(math.sqrt(6.517 * u))
        du_air = t / h / math.pi * math.log(1.0 + 4.0 * math.e * h / (t * coth * coth))
        du = 0.5 * (1.0 + 1.0 / math.cosh(math.sqrt(er - 1.0))) * du_air
    z_sub, eeff = _hj_air(u + du), _hj_eeff(u + du, er)
    return _line(z_sub / math.sqrt(eeff), eeff * (_hj_air(u + du_air) / z_sub) ** 2,
                 "microstrip-hammerstad-jensen")


# --------------------------------------------------------------------------- stripline


def _wheeler_air(w: float, b: float, t: float) -> float:
    """H. A. Wheeler, IEEE MTT-26 (1978): strip centred between planes ``b`` apart, in air."""
    x = t / b
    widen = 0.0
    if x > 0.0:
        m = 2.0 / (1.0 + 2.0 * x / (3.0 * (1.0 - x)))
        widen = x / (math.pi * (1.0 - x)) * (1.0 - 0.5 * math.log(
            (x / (2.0 - x)) ** 2 + (0.0796 * x / (w / b + 1.1 * x)) ** m))
    q = 1.0 / (w / (b - t) + widen)
    p = 8.0 / math.pi * q
    return 30.0 * math.log(1.0 + 4.0 / math.pi * q * (p + math.sqrt(p * p + 6.27)))


def stripline_z0(w: float, h: float, t: float, er: float) -> dict[str, Any]:
    """Stripline centred between two planes ``h`` apart, copper included (mm / er).

    The field is entirely in the dielectric, so ``eeff == er``."""
    w = float(w); h = float(h); t = float(t); er = float(er)
    _check("stripline_z0", er, t, w=w, h=h)
    if t >= h:
        raise ValueError("stripline_z0: the copper must be thinner than the plane spacing")
    return _line(_wheeler_air(w, h, t) / math.sqrt(er), er, "stripline-wheeler")


def _offset_stripline(w: float, h1: float, er1: float, h2: float, er2: float,
                      t: float) -> dict[str, Any]:
    """Stripline ``h1`` of dielectric from one plane and ``h2`` from the other."""
    c1, c2 = (0.5 / _wheeler_air(w, 2.0 * h + t, t) for h in (h1, h2))
    c, c_air = er1 * c1 + er2 * c2, c1 + c2
    return _line(1.0 / math.sqrt(c * c_air), c / c_air, "stripline-wheeler")


# --------------------------------------------------------------------------- CPWG


def _agm(b: float) -> float:
    """Arithmetic-geometric mean of 1 and ``b``; ``K(k) = pi / (2 agm(1, k'))``."""
    a = 1.0
    while abs(a - b) > 1e-15 * a:
        a, b = (a + b) / 2.0, math.sqrt(a * b)
    return a


def _tanh_ratio(x: float, y: float | None = None) -> float:
    """``K(k)/K(k')`` for ``k = tanh(x)`` or ``tanh(x)/tanh(y)``, x < y, without losing k' as k
    nears 1."""
    if y is None:
        k, kp = math.tanh(x), 1.0 / math.cosh(x)
    else:
        tx, ty = math.tanh(x), math.tanh(y)
        k = tx / ty
        kp = math.sqrt(math.sinh(y - x) / (math.cosh(x) * math.cosh(y)) * (tx + ty)) / ty
    return _agm(k) / _agm(kp)


# Side walls of the copper, as a multiple of their parallel-plate capacitance, for CPWG.
_CPWG_WALL = 1.3


def coplanar_z0(w: float, s: float, h: float, t: float, er: float) -> dict[str, Any]:
    """Grounded coplanar waveguide: trace ``w``, gap ``s`` to the ground each side, dielectric ``h``
    over a plane, copper ``t``, permittivity ``er``.

    With ``a = w/2``, ``b = w/2 + s`` and K the complete elliptic integral::

        k1  = a/b,   k3 = tanh(pi*a/(2h)) / tanh(pi*b/(2h)),   ri = K(ki)/K(ki')
        eeff = (r1 + er*r3) / (r1 + r3),   Z0 = 60*pi / sqrt(eeff) / (r1 + r3)

    exact if no field crosses the gap at the board surface. Returns ``{z0, eeff, delay_ps_per_mm,
    model}``."""
    w = float(w); s = float(s); h = float(h); t = float(t); er = float(er)
    _check("coplanar_z0", er, t, w=w, s=s, h=h)
    a, b = w / 2.0, w / 2.0 + s
    r1 = _agm(a / b) / _agm(math.sqrt(s * (w + s)) / b)
    r3 = _tanh_ratio(math.pi * a / (2.0 * h), math.pi * b / (2.0 * h))
    eeff = (r1 + er * r3) / (r1 + r3)
    z0, eeff = _with_wall(_ETA0 / 2.0 / math.sqrt(eeff) / (r1 + r3), eeff, _CPWG_WALL * 2.0 * t / s)
    bare = microstrip_z0(w, h, t, er)
    if bare["z0"] < z0:
        z0, eeff = bare["z0"], bare["eeff"]
    return _line(z0, eeff, "cpwg-conformal")


# --------------------------------------------------------------------------- diff pair


def _odd_microstrip(w: float, s: float, h: float, er: float, z: float,
                    e: float) -> tuple[float, float]:
    """M. Kirschning and R. H. Jansen, IEEE MTT-32 (1984): static odd mode of two strips, from the
    single line's impedance ``z`` and effective permittivity ``e``."""
    u, g = w / h, s / h
    q1 = 0.8695 * u ** 0.194
    q2 = 1.0 + 0.7519 * g + 0.189 * g ** 2.31
    q3 = (0.1975 + (16.6 + (8.4 / g) ** 6) ** -0.387
          + math.log(g ** 10 / (1.0 + (g / 3.4) ** 10)) / 241.0)
    q4 = 2.0 * q1 / q2 / (math.exp(-g) * u ** q3 + (2.0 - math.exp(-g)) * u ** -q3)
    q5 = 1.794 + 1.14 * math.log(1.0 + 0.638 / (g + 0.517 * g ** 2.43))
    q6 = (0.2305 + math.log(g ** 10 / (1.0 + (g / 5.8) ** 10)) / 281.3
          + math.log(1.0 + 0.598 * g ** 1.154) / 5.1)
    q7 = (10.0 + 190.0 * g * g) / (1.0 + 82.3 * g ** 3)
    q8 = math.exp(-6.5 - 0.95 * math.log(g) - (g / 0.15) ** 5)
    q9 = math.log(q7) * (q8 + 1.0 / 16.5)
    q10 = (q2 * q4 - q5 * math.exp(math.log(u) * q6 * u ** -q9)) / q2
    ao = 0.7287 * (e - 0.5 * (er + 1.0)) * (1.0 - math.exp(-0.179 * u))
    bo = 0.747 * er / (0.15 + er)
    co = bo - (bo - 0.207) * math.exp(-0.414 * u)
    do = 0.593 + 0.694 * math.exp(-0.562 * u)
    eo = (0.5 * (er + 1.0) + ao - e) * math.exp(-co * g ** do) + e
    return z * math.sqrt(e / eo) / (1.0 - z / _ETA0 * math.sqrt(e) * q10), eo


def _odd_stripline_air(w: float, s: float, b: float, t: float) -> float:
    """S. B. Cohn, IRE MTT-3 (1955): odd mode of two centred strips, in air. Exact for ``t = 0``."""
    def fringe(x: float) -> float:
        edge = x * math.log(1.0 / (1.0 - x) ** 2 - 1.0) if x > 0.0 else 0.0
        return (2.0 * math.log(1.0 / (1.0 - x) + 1.0) - edge) / math.pi
    x = math.pi * w / (2.0 * b)
    y = math.pi * (w + s) / (2.0 * b)
    alone = _ETA0 / 4.0 / _tanh_ratio(x)
    pair = _ETA0 / 4.0 / _tanh_ratio(x, y)
    return 1.0 / (1.0 / pair + 1.0 / _wheeler_air(w, b, t) - 1.0 / alone
                  - 2.0 / _ETA0 * (fringe(t / b) - fringe(0.0)) + 2.0 * t / (_ETA0 * s))


def diff_pair_z0(w: float, s: float, h: float, t: float, er: float,
                 kind: str = "microstrip") -> dict[str, Any]:
    """Edge-coupled pair: two traces ``w`` wide with ``s`` between their edges. ``h`` is the
    dielectric height for microstrip and the plane spacing for stripline.

    Returns ``{z0_se, z0_diff, z0_odd, eeff, delay_ps_per_mm, kind, model}``. ``z0_se`` is one trace
    alone; ``z0_diff`` is twice the odd-mode ``z0_odd``, which ``eeff`` and the delay belong to."""
    w = float(w); s = float(s); h = float(h); t = float(t); er = float(er)
    _check("diff_pair_z0", er, t, w=w, s=s, h=h)
    kind = str(kind).lower()
    if kind in ("stripline", "strip"):
        base = stripline_z0(w, h, t, er)
        odd, eeff = _odd_stripline_air(w, s, h, t) / math.sqrt(er), er
        model = "diffpair-cohn"
    elif kind == "microstrip":
        base = microstrip_z0(w, h, t, er)
        odd, eeff = _with_wall(*_odd_microstrip(w, s, h, er, base["z0"], base["eeff"]), 2.0 * t / s)
        model = "diffpair-kirschning-jansen"
    else:
        raise ValueError("diff_pair_z0: kind must be 'microstrip' or 'stripline'")
    odd = min(odd, base["z0"])  # the neighbour can only add capacitance
    line = _line(odd, eeff, model)
    return {"z0_se": base["z0"], "z0_diff": 2.0 * odd, "z0_odd": odd, "eeff": eeff,
            "delay_ps_per_mm": line["delay_ps_per_mm"], "kind": kind, "model": model}


# --------------------------------------------------------------------------- stackup helpers


def _copper_thickness(layer: dict, default: float = 0.035) -> float:
    return float(layer.get("thickness", default) or default)


def _track_length_mm(board: dict, net: str | None, layer: str | None) -> float:
    """Sum the length of every routed segment/arc on ``net`` (optionally restricted to ``layer``)."""
    total = 0.0
    for tr in board.get("tracks", []):
        if net is not None and tr.get("net") != net:
            continue
        if layer is not None and tr.get("layer") != layer:
            continue
        if tr.get("kind", "segment") == "arc":
            r = float(tr.get("radius", 0.0))
            a0 = math.radians(float(tr.get("a0", 0.0)))
            a1 = math.radians(float(tr.get("a1", 0.0)))
            total += abs(a1 - a0) * r
        else:
            p1 = tr.get("p1", [0.0, 0.0]); p2 = tr.get("p2", [0.0, 0.0])
            total += math.hypot(p2[0] - p1[0], p2[1] - p1[1])
    return total


def _stackup_geometry(board: dict, layer: str) -> dict[str, Any]:
    """Classify a copper layer in the stackup and pull the controlled-impedance geometry.

    Reference-plane assumptions (documented, deterministic):

      * The physical ``stackup.layers`` list is ordered top->bottom and alternates copper /
        dielectric (per pcb_schema.md sec.2).
      * **Outer copper** (``F.Cu`` / ``B.Cu``, the first/last copper in the stack) is treated as a
        **microstrip** over the *nearest single dielectric* to the adjacent copper layer (its
        reference plane). ``h`` = that one dielectric's thickness, ``er`` = its ``er``.
      * **Inner copper** (``In*.Cu``) is treated as a **stripline** at its real height between the
        planes: ``sides`` = ((h_above, er_above), (h_below, er_below)). ``h`` = their total and
        ``er`` = their thickness-weighted mean are reported for reference.
      * ``t`` = the copper layer's own thickness (default 0.035 mm if unset).
      * ``er`` defaults to 4.3 (typical FR-4) when a dielectric omits it.

    Returns ``{kind: 'microstrip'|'stripline', h, t, er, ref_planes: int}``.
    """
    layers = board.get("stackup", {}).get("layers", [])
    # Index of copper layers in physical order.
    copper_idx = [i for i, ly in enumerate(layers) if ly.get("type") == "copper"]
    # Find the requested copper layer's position in the physical list.
    pos = None
    for i, ly in enumerate(layers):
        if ly.get("id") == layer and ly.get("type") == "copper":
            pos = i
            break
    if pos is None:
        # Layer not in the explicit stackup -> fall back to a default 1.6mm/2 FR-4 microstrip.
        return {"kind": "microstrip", "h": 0.2, "t": 0.035, "er": 4.3, "ref_planes": 1}

    t = _copper_thickness(layers[pos])
    is_outer = pos == copper_idx[0] or pos == copper_idx[-1]

    def _diel(i: int) -> dict | None:
        if 0 <= i < len(layers) and layers[i].get("type") != "copper":
            return layers[i]
        return None

    if is_outer:
        # Microstrip: the single dielectric between this copper and the next copper inward.
        d = _diel(pos + 1) if pos == copper_idx[0] else _diel(pos - 1)
        h = float(d.get("thickness", 0.2)) if d else 0.2
        er = float(d.get("er", 4.3)) if d and d.get("er") is not None else 4.3
        return {"kind": "microstrip", "h": h, "t": t, "er": er, "ref_planes": 1}

    # Inner stripline: dielectric above + below to the nearest reference copper layers.
    above = _diel(pos - 1)
    below = _diel(pos + 1)
    h_above = float(above.get("thickness", 0.2)) if above else 0.2
    h_below = float(below.get("thickness", 0.2)) if below else 0.2
    er_above = float(above.get("er", 4.3)) if above and above.get("er") is not None else 4.3
    er_below = float(below.get("er", 4.3)) if below and below.get("er") is not None else 4.3
    h = h_above + h_below
    er = (er_above * h_above + er_below * h_below) / h if h > 0 else er_above
    return {"kind": "stripline", "h": h, "t": t, "er": er, "ref_planes": 2,
            "sides": ((h_above, er_above), (h_below, er_below))}


def track_impedance(board: dict, track_or_net: Any) -> dict[str, Any]:
    """Controlled-impedance estimate for a routed track or a whole net on a board.

    Convenience wrapper: pulls the trace **width** from the track, the dielectric **height** and
    **er** from the stackup (nearest reference plane, see :func:`_stackup_geometry`), classifies
    the layer as **microstrip** (outer copper) vs **stripline** (inner copper), and returns the
    characteristic impedance, delay, and the absolute one-way delay over the routed length.

    ``track_or_net`` may be:
      * a track dict (``{"net","layer","width","p1","p2",...}``) -- impedance for that one segment's
        geometry; routed length is the full net length on that layer.
      * a track id string (``"t3"``) -- looked up in ``board['tracks']``.
      * a net name string -- uses the first routed track on that net for width/layer.

    Returns ``{z0, eeff, delay_ps_per_mm, kind, model, width, h, er, t, layer, net,
    length_mm, delay_ps}`` (``delay_ps`` = one-way delay over the routed length on that layer).
    Reference-plane assumptions are documented on :func:`_stackup_geometry`.
    """
    tracks = board.get("tracks", [])
    track: dict | None = None
    net: str | None = None

    if isinstance(track_or_net, dict):
        track = track_or_net
        net = track.get("net")
    elif isinstance(track_or_net, str):
        # Track id first, else treat as a net name.
        for tr in tracks:
            if tr.get("id") == track_or_net:
                track = tr
                net = tr.get("net")
                break
        if track is None:
            net = track_or_net
            for tr in tracks:
                if tr.get("net") == net:
                    track = tr
                    break
    if track is None:
        raise ValueError(f"track_impedance: no track found for {track_or_net!r}")

    width = float(track.get("width", 0.25))
    layer = track.get("layer", "F.Cu")
    geo = _stackup_geometry(board, layer)
    h, t, er = geo["h"], geo["t"], geo["er"]

    if geo["kind"] == "stripline":
        (h1, er1), (h2, er2) = geo["sides"]
        z = _offset_stripline(width, h1, er1, h2, er2, t)
    else:
        z = microstrip_z0(width, h, t, er)

    length_mm = _track_length_mm(board, net, layer)
    delay_ps = z["delay_ps_per_mm"] * length_mm
    return {
        "z0": z["z0"],
        "eeff": z["eeff"],
        "delay_ps_per_mm": z["delay_ps_per_mm"],
        "kind": geo["kind"],
        "model": z["model"],
        "width": width,
        "h": h,
        "er": er,
        "t": t,
        "layer": layer,
        "net": net,
        "length_mm": length_mm,
        "delay_ps": delay_ps,
    }
