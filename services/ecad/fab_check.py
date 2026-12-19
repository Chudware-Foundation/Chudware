"""Board-house limits, voltage spacing and trace current for aicad.pcb/1 boards.

The limits are data: ``fab/capabilities.json`` (read from the makers' own pages, sources and
date in the file) or a dict the caller supplies for any other house. :func:`apply_fab` tightens
the board rules to them, so the DRC engines enforce spacing against the house's minimum, and
:func:`check_fab` covers what those engines do not: hole aspect ratio, pad rings, spacing by
voltage and width by current. A limit the house does not publish is reported as unchecked.
Pure functions over the board document; lengths are millimetres.
"""
from __future__ import annotations

import json
import math
from pathlib import Path

_PATH = Path(__file__).resolve().parent / "fab" / "capabilities.json"

LIMIT_KEYS = ("trace", "space", "via_drill", "via_diameter", "annular_via", "annular_pad",
              "hole_to_hole", "edge_clearance", "mask_dam", "silk_width", "silk_text_height",
              "aspect_ratio")
#: fab limit -> board rule it tightens.
_BOARD_RULES = {"trace": "track_width_min", "space": "clearance", "via_drill": "via_drill_min",
                "via_diameter": "via_diameter_min", "annular_via": "annular_ring_min",
                "hole_to_hole": "hole_to_hole_min", "edge_clearance": "edge_clearance"}
#: fab limit -> threshold of the native DFM check.
_DFM_RULES = {"mask_dam": "mask_sliver_min", "silk_width": "silk_min_width",
              "silk_text_height": "silk_min_text", "via_drill": "drill_min_via"}

#: IPC-2221 Table 6-1 as quoted by Altair PollEx
#: (https://help.altair.com/pollex/topics/pollex/verification/dfe_ipc_material_r.htm).
#: Rows: (up to volts, internal B1, external uncoated B2, external coated B4), DC or AC peak.
SPACING_SOURCE = ("IPC-2221 Table 6-1 as quoted by Altair PollEx; newer IPC-2221 revisions and "
                  "safety standards (IEC 62368-1, 60664-1) can ask for more")
_SPACING = [(15, 0.05, 0.1, 0.05), (30, 0.05, 0.1, 0.05), (50, 0.1, 0.6, 0.13),
            (100, 0.1, 0.6, 0.13), (150, 0.2, 0.6, 0.4), (170, 0.2, 1.25, 0.4),
            (250, 0.2, 1.25, 0.4), (300, 0.2, 1.25, 0.4), (500, 0.25, 2.5, 0.8)]
_SPACING_PER_VOLT = (0.0025, 0.005, 0.00305)
CURRENT_SOURCE = "IPC-2221 I = k dT^0.44 A^0.725 (k 0.048 external, 0.024 internal; up to 35 A)"


def voltage_spacing_mm(volts: float, internal: bool = False, coated: bool = False) -> float:
    """Minimum conductor spacing for a peak voltage between the conductors."""
    volts = abs(float(volts))
    column = 0 if internal else 2 if coated else 1
    for row in _SPACING:
        if volts <= row[0]:
            return row[1 + column]
    return _SPACING[-1][1 + column] + (volts - 500.0) * _SPACING_PER_VOLT[column]


def current_width_mm(amps: float, thickness_mm: float, internal: bool = False,
                     rise_c: float = 10.0) -> float:
    """Trace width carrying ``amps`` for a temperature rise of ``rise_c``."""
    if not (amps > 0 and thickness_mm > 0 and rise_c > 0):
        raise ValueError("current, copper thickness and temperature rise must be positive")
    mil = 0.0254
    area = (amps / ((0.024 if internal else 0.048) * rise_c ** 0.44)) ** (1 / 0.725)
    return area / (thickness_mm / mil) * mil


def fabs() -> list[str]:
    return sorted(json.loads(_PATH.read_text(encoding="utf-8")))


def fab_limits(fab: str | dict, copper_layers: int, outer_copper_mm: float = 0.035) -> dict:
    """``{name, limits, sources}`` for a house, layer count and copper weight."""
    if isinstance(fab, dict):
        limits = fab.get("limits", fab)
        unknown = sorted(set(limits) - set(LIMIT_KEYS) - {"name", "source"})
        bad = [k for k in LIMIT_KEYS if k in limits and not (
            isinstance(limits[k], (int, float)) and not isinstance(limits[k], bool)
            and math.isfinite(limits[k]) and limits[k] > 0)]
        if unknown or bad:
            raise ValueError(f"fab limits: unknown {unknown}, not a positive number {bad}; "
                             f"use mm for {', '.join(LIMIT_KEYS)} (aspect_ratio is a ratio)")
        return {"name": str(fab.get("name", "custom")),
                "limits": {k: float(limits[k]) for k in LIMIT_KEYS if k in limits},
                "sources": [str(fab.get("source", "supplied by the caller"))]}
    data = json.loads(_PATH.read_text(encoding="utf-8"))
    name = str(fab).strip().lower().replace(" ", "")
    if name not in data:
        raise ValueError(f"unknown fab {fab!r}; known: {', '.join(sorted(data))}. For another "
                         "house pass its limits as a dict in mm")
    ounces = max(1, round(outer_copper_mm / 0.035))
    for row in data[name]["classes"]:
        if row["layers"][0] <= copper_layers <= row["layers"][1] and row["outer_copper_oz"] == ounces:
            return {"name": name, "limits": dict(row["limits"]), "sources": data[name]["sources"],
                    "read": data[name]["read"], "outer_copper_oz": ounces}
    raise ValueError(f"{data[name]['vendor']} has no published limits here for {copper_layers} "
                     f"layers with {ounces} oz outer copper; pass the limits as a dict in mm")


def _copper(board: dict) -> dict[str, float]:
    return {str(layer.get("id")): float(layer.get("thickness") or 0.035)
            for layer in (board.get("stackup") or {}).get("layers") or []
            if isinstance(layer, dict) and layer.get("type") == "copper"}


def apply_fab(board: dict, fab: str | dict) -> dict:
    """Record the house on the board and tighten the board rules to it (mutates ``board``).

    Rules already stricter than the house stay; nothing is loosened."""
    copper = _copper(board)
    found = fab_limits(fab, int((board.get("stackup") or {}).get("copper_layers") or 2),
                       max([copper.get("F.Cu", 0.035), copper.get("B.Cu", 0.035)]))
    rules = board.setdefault("rules", {})
    changed = {}
    for limit, rule in _BOARD_RULES.items():
        value = found["limits"].get(limit)
        if value is not None and value > float(rules.get(rule) or 0.0):
            changed[rule] = rules[rule] = value
    rules["fab"] = found
    return {**found, "rules_tightened": changed}


def dfm_rules(board: dict) -> dict:
    """Thresholds for the native DFM check from the board's house."""
    limits = ((board.get("rules") or {}).get("fab") or {}).get("limits") or {}
    return {rule: limits[key] for key, rule in _DFM_RULES.items() if key in limits}


def board_clearance(board: dict, name: str = "") -> float:
    """The clearance every net gets without a class of its own: the board rule and the
    default class (KiCad's Default netclass), whichever is larger; ``name`` itself excluded."""
    floor = float((board.get("rules") or {}).get("clearance") or 0.0)
    for key, entry in (board.get("net_classes") or {}).items():
        if key != name and str(key).lower() == "default" and isinstance(entry, dict):
            floor = max(floor, float(entry.get("clearance") or 0.0))
    return floor


def apply_voltage(board: dict, name: str, coated: bool = False) -> dict | None:
    """Raise a class's clearance to its ``voltage_v`` spacing (mutates ``board``), never below
    the board's own clearance: a class clearance under the Default netclass loosens spacing in
    KiCad's DRC (a 16 V class got 0.1 mm on a 0.15 mm board, #384). Returns where the clearance
    came from: ``{clearance, voltage_spacing, board_clearance, given}``.

    The spacing is for the class's voltage against ground, held against every other net: two
    nets of one class get more than they need, two classes of opposite polarity may need more
    than either asks for, so give those the voltage between them."""
    entry = board["net_classes"][name]
    if entry.get("voltage_v") is None:
        return None
    need = voltage_spacing_mm(entry["voltage_v"], coated=coated)
    given = entry.get("clearance")
    floor = board_clearance(board, name)
    entry["clearance"] = max(float(given or 0.0), need, floor)
    return {"clearance": entry["clearance"], "voltage_spacing": need, "board_clearance": floor,
            "given": given}


def _v(rule, severity, locs, items, message) -> dict:
    return {"rule": rule, "severity": severity,
            "locs": [[float(x), float(y), str(layer)] for x, y, layer in locs],
            "items": sorted(str(i) for i in items), "message": message}


def _pad_world(fp: dict, pad: dict) -> tuple[float, float]:
    x, y = (float(c) for c in pad.get("pos") or (0.0, 0.0))
    if fp.get("side") == "bottom":
        y = -y
    a = math.radians(float(fp.get("angle") or 0.0))
    px, py = (float(c) for c in fp.get("pos") or (0.0, 0.0))
    return px + x * math.cos(a) - y * math.sin(a), py + x * math.sin(a) + y * math.cos(a)


def check_fab(board: dict) -> dict:
    """``{violations, unchecked, fab}`` for the recorded house plus class voltage and current."""
    out, unchecked = [], []
    rules = board.get("rules") or {}
    fab = rules.get("fab") or {}
    limits = fab.get("limits") or {}
    copper = _copper(board)
    thickness = float((board.get("stackup") or {}).get("thickness") or 1.6)
    if not fab:
        unchecked.append("no board house chosen: widths, holes and spacing were compared with "
                         "Chudware's generic rules only (ecad_set_board_specs(fab=...))")
    else:
        unchecked += [f"{fab['name']}: no published {key} limit" for key in LIMIT_KEYS
                      if key not in limits]
    house = fab.get("name", "fab")

    def small(value, key):
        return key in limits and value < limits[key] - 1e-6

    for track in board.get("tracks") or []:
        width = float(track.get("width") or 0.0)
        if small(width, "trace"):
            p = track.get("p1") or [0, 0]
            out.append(_v("fab_trace_width", "error", [(p[0], p[1], track.get("layer"))],
                          [track.get("id")], f"track {track.get('id')} is {width:.3f} mm wide; "
                          f"{house} needs {limits['trace']:.3f} mm"))
    for via in board.get("vias") or []:
        drill, size = float(via.get("drill") or 0), float(via.get("diameter") or 0)
        at = via.get("at") or [0, 0]
        where, items = [(at[0], at[1], "F.Cu")], [via.get("id")]
        for value, key, text in ((drill, "via_drill", "hole"), (size, "via_diameter", "diameter"),
                                 ((size - drill) / 2, "annular_via", "annular ring")):
            if small(value, key):
                out.append(_v(f"fab_{key}", "error", where, items, f"via {via.get('id')} {text} "
                              f"is {value:.3f} mm; {house} needs {limits[key]:.3f} mm"))
        through = set(via.get("layers") or ["F.Cu", "B.Cu"]) >= {"F.Cu", "B.Cu"}
        if through and drill > 0 and "aspect_ratio" in limits and \
                thickness / drill > limits["aspect_ratio"] + 1e-6:
            out.append(_v("fab_aspect_ratio", "error", where, items,
                          f"via {via.get('id')}: {thickness:.2f} mm board / {drill:.2f} mm hole is "
                          f"{thickness / drill:.1f}:1; {house} plates up to "
                          f"{limits['aspect_ratio']:.0f}:1. Use a "
                          f"{thickness / limits['aspect_ratio']:.2f} mm hole or larger"))
    for fp in board.get("footprints") or []:
        for pad in fp.get("pads") or []:
            drill = pad.get("drill")
            hole = ([drill.get("diameter"), drill.get("width") or drill.get("diameter")]
                    if isinstance(drill, dict) else [drill, drill])
            size = pad.get("size") or []
            if not all(isinstance(d, (int, float)) and d > 0 for d in hole) or len(size) < 2 or \
                    pad.get("type") in ("np_tht", "np_thru_hole"):
                continue
            ring = min(s - d for s, d in zip(sorted(map(float, size[:2])), sorted(hole))) / 2
            if small(ring, "annular_pad"):
                x, y = _pad_world(fp, pad)
                name = f"{fp.get('ref')}.{pad.get('number') or pad.get('id')}"
                out.append(_v("fab_annular_pad", "error", [(x, y, "F.Cu")], [name],
                              f"pad {name} ring is {ring:.3f} mm; {house} needs "
                              f"{limits['annular_pad']:.3f} mm"))

    classes = board.get("net_classes") or {}
    members: dict[str, set] = {}
    for net in board.get("nets") or []:
        members.setdefault(net.get("class"), set()).add(net.get("name"))
    for name, entry in sorted(classes.items()):
        if not isinstance(entry, dict):
            continue
        volts, amps = entry.get("voltage_v"), entry.get("current_a")
        if volts is not None:
            need = voltage_spacing_mm(volts, coated=bool(rules.get("coated")))
            if float(entry.get("clearance") or 0.0) < need - 1e-6:
                out.append(_v("voltage_clearance", "error", [], [name],
                              f"class {name!r} carries {volts:g} V but its clearance is "
                              f"{float(entry.get('clearance') or 0):.2f} mm; IPC-2221 asks for "
                              f"{need:.2f} mm on outer layers"))
        if amps is not None:
            rise = float(entry.get("temp_rise_c") or 10.0)
            routed = False
            for track in board.get("tracks") or []:
                if track.get("net") not in members.get(name, ()):
                    continue
                routed = True
                layer = str(track.get("layer"))
                need = current_width_mm(amps, copper.get(layer, 0.035),
                                        internal=layer not in ("F.Cu", "B.Cu"), rise_c=rise)
                width = float(track.get("width") or 0.0)
                if width < need - 1e-6:
                    p = track.get("p1") or [0, 0]
                    out.append(_v("current_width", "warning", [(p[0], p[1], layer)],
                                  [track.get("id")], f"net {track.get('net')!r} track "
                                  f"{track.get('id')} is {width:.2f} mm; {amps:g} A at "
                                  f"+{rise:g} C needs {need:.2f} mm on {layer} unless a pour or "
                                  "parallel track shares it (ecad_run_pdn solves that)"))
            if not routed:
                unchecked.append(f"class {name!r}: {amps:g} A declared but no tracks to check")
    out.sort(key=lambda v: (v["rule"], v["items"], v["message"]))
    return {"violations": out, "unchecked": unchecked, "fab": fab.get("name")}
