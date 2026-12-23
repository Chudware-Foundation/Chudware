"""Specctra DSN export and SES import: the board side of the Freerouting autorouter.

The DSN (design) is written by KiCad itself: its ``pcbnew`` Python module runs in KiCad's own
interpreter, a separate process, on the saved ``.kicad_pcb`` (contracts/licenses.md: KiCad
stays out of process). Chudware then edits the file in two ways the router needs:

* plane layers become ``power`` layers, so the router keeps signals off them and connects the
  pour's own nets to them with vias;
* the nets the caller skips are taken out of the netlist, so the router leaves them alone; their
  pads and tracks stay in the design as obstacles.

The SES (session) the router writes back is read here and turned into the board's own
``pcb_add_track`` / ``pcb_add_via`` ops, so the routing lands through the same op path, undo and
save as every other edit. Clean-room reader of the published Specctra grammar.
"""
from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path
from typing import Any, Iterable

from services.outside_env import outside_env

_EXPORT_TIMEOUT_S = 300.0

# Run by KiCad's interpreter, never imported here. KiCad's DSN leaves out netless copper
# graphics and text, which the router then crosses (a short in KiCad's DRC); their outlines
# go to argv[3] as keepouts: [layer name, left, top, right, bottom] in nm, y down.
_EXPORT_SCRIPT = """\
import json
import sys
import pcbnew

board = pcbnew.LoadBoard(sys.argv[1])
if not pcbnew.ExportSpecctraDSN(board, sys.argv[2]):
    sys.exit("KiCad could not write the Specctra DSN")
items = list(board.GetDrawings())
for footprint in board.GetFootprints():
    items += list(footprint.GraphicalItems()) + list(footprint.GetFields())
keepouts = []
for item in items:
    layer = item.GetLayer()
    if not pcbnew.IsCopperLayer(layer):
        continue
    if hasattr(item, "GetNetCode") and item.GetNetCode() > 0:
        continue
    if hasattr(item, "IsVisible") and not item.IsVisible():
        continue
    box = item.GetBoundingBox()
    keepouts.append([board.GetLayerName(layer), box.GetLeft(), box.GetTop(), box.GetRight(), box.GetBottom()])
with open(sys.argv[3], "w") as out:
    json.dump(keepouts, out)
"""


class SpecctraError(RuntimeError):
    """The DSN could not be written, or a session file could not be read."""

    def __init__(self, code: str, message: str) -> None:
        super().__init__(message)
        self.code = code
        self.message = message


# --------------------------------------------------------------------------- reader

class Atom(str):
    """A word of the file, with where it is."""

    start: int
    end: int


class Node(list):
    """``(head child ...)``, with where it is."""

    start: int
    end: int

    @property
    def head(self) -> str:
        return self[0] if self and isinstance(self[0], str) else ""

    def all(self, head: str) -> list["Node"]:
        return [child for child in self if isinstance(child, Node) and child.head == head]

    def first(self, head: str) -> "Node | None":
        return next(iter(self.all(head)), None)


def parse(text: str) -> Node:
    """Read a DSN or SES file. Strings are quoted with the file's ``string_quote`` (``"`` by
    default) and have no escapes; ``(string_quote ")`` itself is the one unbalanced quote."""
    stack: list[Node] = []
    root: Node | None = None
    quote = '"'
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c.isspace():
            i += 1
        elif c == "(":
            node = Node()
            node.start = i
            if stack:
                stack[-1].append(node)
            stack.append(node)
            i += 1
        elif c == ")":
            if not stack:
                raise SpecctraError("bad_specctra", f"unbalanced ')' at offset {i}")
            node = stack.pop()
            node.end = i + 1
            if not stack:
                root = node
                break
            i += 1
        else:
            if stack and stack[-1].head == "string_quote" and len(stack[-1]) == 1:
                j = i + 1  # the quote character itself, unquoted
                while j < n and not text[j].isspace() and text[j] != ")":
                    j += 1
                quote = text[i:j] or quote
                word, start, i = text[i:j], i, j
            elif c == quote:
                j = text.find(quote, i + 1)
                if j < 0:
                    raise SpecctraError("bad_specctra", f"unterminated string at offset {i}")
                word, start, i = text[i + 1:j], i, j + 1
            else:
                j = i
                while j < n and not text[j].isspace() and text[j] not in "()" and text[j] != quote:
                    j += 1
                word, start, i = text[i:j], i, j
            atom = Atom(word)
            atom.start, atom.end = start, i
            if not stack:
                raise SpecctraError("bad_specctra", "text outside the top-level list")
            stack[-1].append(atom)
    if root is None:
        raise SpecctraError("bad_specctra", "not a Specctra file: no complete top-level list")
    return root


def _quoted(word: str) -> str:
    return word if re.fullmatch(r"[A-Za-z0-9_.+-]+", word) else f'"{word}"'


def _edit(text: str, edits: Iterable[tuple[int, int, str]]) -> str:
    for start, end, new in sorted(edits, reverse=True):
        text = text[:start] + new + text[end:]
    return text


# --------------------------------------------------------------------------- layers

def copper_ids(count: int) -> list[str]:
    """KiCad's copper layer names, top to bottom."""
    return ["F.Cu", *(f"In{i}.Cu" for i in range(1, count - 1)), "B.Cu"] if count > 1 else ["F.Cu"]


def dsn_layers(design: Node) -> dict[str, str]:
    """DSN layer name -> KiCad copper layer, from each layer's index (KiCad names DSN layers
    after the board's own layer names, which a board can rename)."""
    structure = design.first("structure")
    layers = structure.all("layer") if structure is not None else []
    indexed: list[tuple[int, str]] = []
    for order, layer in enumerate(layers):
        index = order
        for prop in layer.all("property"):
            found = prop.first("index")
            if found is not None and len(found) > 1:
                try:
                    index = int(found[1])
                except ValueError:
                    pass
        indexed.append((index, str(layer[1])))
    ids = copper_ids(len(indexed))
    return {name: ids[rank] for rank, (_index, name) in enumerate(sorted(indexed))}


def plane_layers(doc: dict, signal_layers: Iterable[str] | None = None) -> list[str]:
    """The copper layers that are planes, as the native router decides them (core/ecad/
    autoroute.cpp, mark_planes): with explicit signal layers every other layer is a plane;
    otherwise a ``layer_roles`` plane_* layer, or an inner layer carrying a pour."""
    count = int((doc.get("stackup") or {}).get("copper_layers") or 2)
    ids = copper_ids(count)
    signal = [str(layer) for layer in signal_layers or ()]
    if signal:
        planes = [layer for layer in ids if layer not in signal]
        return planes if len(planes) < len(ids) else []
    roles = (doc.get("rules") or {}).get("layer_roles") or {}
    poured: set[str] = set()
    for zone in doc.get("zones") or []:
        if not zone.get("net") or zone.get("keepout") or zone.get("rule_area"):
            continue
        poured.update(str(layer) for layer in [zone.get("layer"), *(zone.get("layers") or [])] if layer)
    planes = []
    for rank, layer in enumerate(ids):
        role = roles.get(layer)
        if isinstance(role, str):
            if role.startswith("plane"):
                planes.append(layer)
        elif 0 < rank < count - 1 and layer in poured:
            planes.append(layer)
    return planes if len(planes) < len(ids) else []


# --------------------------------------------------------------------------- DSN export

def kicad_python() -> str | None:
    """A Python interpreter that has KiCad's ``pcbnew`` module: KiCad's own on Windows (beside
    kicad-cli), the system one KiCad's package installs into elsewhere."""
    candidates = []
    cli = shutil.which("kicad-cli")
    if cli:
        folder = Path(os.path.realpath(cli)).parent
        candidates += [folder / "python.exe"] if os.name == "nt" else [folder / "python3"]
    if os.name != "nt":
        candidates.append(Path("/usr/bin/python3"))
    for candidate in candidates:
        if candidate.is_file() and _has_pcbnew(str(candidate)):
            return str(candidate)
    return None


_PROBED: dict[str, bool] = {}


def _has_pcbnew(python: str) -> bool:
    if python not in _PROBED:
        try:
            done = subprocess.run([python, "-I", "-c", "import pcbnew"], capture_output=True,
                                  timeout=60, stdin=subprocess.DEVNULL, env=outside_env(), **_quiet())
            _PROBED[python] = done.returncode == 0
        except (OSError, subprocess.SubprocessError):
            _PROBED[python] = False
    return _PROBED[python]


def _quiet() -> dict:
    return {"creationflags": subprocess.CREATE_NO_WINDOW} if os.name == "nt" else {}


def export_dsn(pcb_path: str, dsn_path: str, *, planes: Iterable[str] = (),
               skip_nets: Iterable[str] = ()) -> dict[str, Any]:
    """Write the Specctra DSN of the saved board *pcb_path* to *dsn_path*.

    *planes* (KiCad layer names) become power layers; *skip_nets* leave the netlist. Returns
    what the file holds: its layers, nets, the power layers and the nets taken out.
    """
    python = kicad_python()
    if python is None:
        raise SpecctraError("kicad_unavailable",
                            "the Specctra DSN is written by KiCad 10's pcbnew module, and no "
                            "KiCad Python with pcbnew was found")
    os.makedirs(os.path.dirname(os.path.abspath(dsn_path)) or ".", exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="chudware-dsn-") as work:
        script = Path(work) / "export_dsn.py"
        script.write_text(_EXPORT_SCRIPT, encoding="utf-8")
        raw, extra = Path(work) / "board.dsn", Path(work) / "keepouts.json"
        try:
            done = subprocess.run([python, "-I", str(script), pcb_path, str(raw), str(extra)], cwd=work,
                                  capture_output=True, timeout=_EXPORT_TIMEOUT_S,
                                  stdin=subprocess.DEVNULL, env=outside_env(), **_quiet())
        except subprocess.TimeoutExpired as exc:
            raise SpecctraError("dsn_failed", f"KiCad took over {_EXPORT_TIMEOUT_S:.0f} s "
                                              "to write the DSN") from exc
        except OSError as exc:
            raise SpecctraError("dsn_failed", f"KiCad's Python did not start ({exc})") from exc
        if done.returncode != 0 or not raw.is_file():
            # pcbnew prints a SWIG notice per object it frees; the real reason is at the end.
            tail = [line for line in (done.stderr + done.stdout).decode("utf-8", "replace")
                    .splitlines() if line.strip() and "swig/python detected" not in line]
            raise SpecctraError("dsn_failed", "KiCad could not write the DSN: "
                                + (" ".join(tail[-3:]) or f"exit code {done.returncode}"))
        text = raw.read_text(encoding="utf-8", errors="replace")
        try:
            keepouts = json.loads(extra.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            keepouts = []
    text, info = adjust_dsn(text, planes=planes, skip_nets=skip_nets, keepouts=keepouts)
    with open(dsn_path, "w", encoding="utf-8", newline="\n") as out:
        out.write(text)
    return info


def adjust_dsn(text: str, *, planes: Iterable[str] = (), skip_nets: Iterable[str] = (),
               keepouts: Iterable[list] = ()) -> tuple[str, dict[str, Any]]:
    """Mark *planes* as power layers, take *skip_nets* out of the netlist of a DSN, and add
    *keepouts* (``[DSN layer, left, top, right, bottom]`` in nm, KiCad's y down)."""
    design = parse(text)
    layers = dsn_layers(design)
    wanted_planes = set(planes)
    skip = set(skip_nets)
    edits: list[tuple[int, int, str]] = []
    power = []
    structure = design.first("structure")
    areas = []
    for layer, left, top, right, bottom in keepouts:
        if layer in layers:
            x0, x1, y0, y1 = left / 1000, right / 1000, -bottom / 1000, -top / 1000
            areas.append(f'    (keepout "" (polygon {_quoted(layer)} 0  {x0:g} {y0:g}  {x1:g} {y0:g}  '
                         f'{x1:g} {y1:g}  {x0:g} {y1:g}  {x0:g} {y0:g}))\n')
    if areas and structure is not None:
        edits.append((structure.end - 1, structure.end - 1, "".join(areas) + "  "))
    for layer in structure.all("layer") if structure is not None else []:
        kind = layer.first("type")
        name = str(layer[1])
        if layers.get(name) in wanted_planes and kind is not None and len(kind) > 1:
            edits.append((kind[1].start, kind[1].end, "power"))
            power.append(layers[name])
        elif kind is not None and len(kind) > 1 and kind[1] == "power":
            power.append(layers[name])
    network = design.first("network")
    nets: list[str] = []
    skipped: list[str] = []
    if network is not None:
        for net in network.all("net"):
            name = str(net[1]) if len(net) > 1 else ""
            if name in skip:
                edits.append((net.start, net.end, ""))
                skipped.append(name)
            else:
                nets.append(name)
        for net_class in network.all("class"):
            for word in net_class[2:]:
                if isinstance(word, Atom) and word in skip:
                    edits.append((word.start, word.end, ""))
    info = {"layers": layers, "keepouts": len(areas), "power_layers": sorted(set(power), key=list(layers.values()).index),
            "nets": nets, "skipped_nets": sorted(skipped),
            "unknown_skip_nets": sorted(skip - set(skipped))}
    return _edit(text, edits), info


# --------------------------------------------------------------------------- SES import

_UNIT_MM = {"um": 0.001, "mil": 0.0254, "inch": 25.4, "mm": 1.0, "cm": 10.0}
_VIA_NAME = re.compile(r"_([0-9.]+):([0-9.]+)_(um|mil|mm)$")


def read_session(text: str) -> dict[str, Any]:
    """The routes of a Specctra session: ``{"design", "padstacks", "nets"}`` in mm, with the
    board frame's y up (as the DSN and Chudware's board model both have it)."""
    session = parse(text)
    if session.head != "session":
        raise SpecctraError("bad_session", "not a Specctra session file (it does not start "
                                           "with (session ...))")
    base = session.first("base_design")
    routes = session.first("routes")
    if routes is None:
        raise SpecctraError("bad_session", "the session has no routes")
    scale = _scale(routes.first("resolution"))
    padstacks: dict[str, dict] = {}
    library = routes.first("library_out")
    for padstack in library.all("padstack") if library is not None else []:
        layers, diameter = [], 0.0
        for shape in padstack.all("shape"):
            for circle in shape.all("circle"):
                if len(circle) > 2:
                    layers.append(str(circle[1]))
                    diameter = max(diameter, float(circle[2]) * scale)
        padstacks[str(padstack[1])] = {"layers": layers, "diameter": diameter}
    nets: dict[str, dict] = {}
    network = routes.first("network_out")
    for net in network.all("net") if network is not None else []:
        entry = nets.setdefault(str(net[1]), {"wires": [], "vias": []})
        for wire in net.all("wire"):
            fixed = _fixed(wire)
            for path in wire.all("path"):
                numbers = [float(word) * scale for word in path[3:] if isinstance(word, Atom)]
                points = [(numbers[i], numbers[i + 1]) for i in range(0, len(numbers) - 1, 2)]
                entry["wires"].append({"layer": str(path[1]), "width": float(path[2]) * scale,
                                       "points": points, "fixed": fixed})
        for via in net.all("via"):
            entry["vias"].append({"padstack": str(via[1]),
                                  "at": (float(via[2]) * scale, float(via[3]) * scale),
                                  "fixed": _fixed(via)})
    return {"design": str(base[1]) if base is not None and len(base) > 1 else "",
            "padstacks": padstacks, "nets": nets}


def _scale(resolution: Node | None) -> float:
    """mm per session coordinate: ``(resolution um 10)`` counts tenths of a micrometre."""
    if resolution is None or len(resolution) < 3:
        return 0.001
    unit = str(resolution[1]).lower()
    if unit not in _UNIT_MM:
        raise SpecctraError("bad_session", f"unknown session unit {unit!r}")
    return _UNIT_MM[unit] / float(resolution[2])


def _fixed(node: Node) -> bool:
    kind = node.first("type")
    return kind is not None and len(kind) > 1 and str(kind[1]) in ("protect", "fix")


def ses_ops(doc: dict, session: dict[str, Any], layers: dict[str, str]) -> tuple[list[dict], dict]:
    """The ops that put a read session on *doc*, and what they do.

    Each net the session routes has its unlocked tracks and vias replaced by the session's;
    locked copper and the router's fixed (protected) copper stay as they are. Nets the session
    does not name are not touched.
    """
    count = int((doc.get("stackup") or {}).get("copper_layers") or 2)
    ids = copper_ids(count)
    known = {str(net.get("name")) for net in doc.get("nets") or [] if net.get("name")}
    classes = doc.get("net_classes") or {}
    class_of = {str(net.get("name")): str(net.get("class") or "default") for net in doc.get("nets") or []}
    lookup = {**{layer: layer for layer in ids}, **layers}
    removals: list[dict] = []
    additions: list[dict] = []
    unknown_nets: list[str] = []
    unknown_layers: set[str] = set()
    vias = length = 0.0
    routed = []
    for name, routes in session["nets"].items():
        if name not in known:
            unknown_nets.append(name)
            continue
        new_tracks = new_vias = 0
        for wire in routes["wires"]:
            if wire["fixed"]:
                continue
            layer = lookup.get(wire["layer"])
            if layer is None:
                unknown_layers.add(wire["layer"])
                continue
            for a, b in zip(wire["points"], wire["points"][1:]):
                segment = ((a[0] - b[0]) ** 2 + (a[1] - b[1]) ** 2) ** 0.5
                if segment < 1e-6:
                    continue
                additions.append({"op": "pcb_add_track", "net": name, "layer": layer,
                                  "width": round(wire["width"], 6), "p1": _xy(a), "p2": _xy(b)})
                length += segment
                new_tracks += 1
        net_class = classes.get(class_of.get(name, "default")) or classes.get("default") or {}
        for via in routes["vias"]:
            if via["fixed"]:
                continue
            padstack = session["padstacks"].get(via["padstack"]) or {}
            spans = sorted({ids.index(lookup[layer]) for layer in padstack.get("layers") or []
                            if layer in lookup})
            span = [ids[spans[0]], ids[spans[-1]]] if len(spans) > 1 else [ids[0], ids[-1]]
            drill = _via_drill(via["padstack"]) or float(net_class.get("via_drill") or 0.4)
            diameter = padstack.get("diameter") or float(net_class.get("via_diameter") or 0.8)
            kind = ("through" if span == [ids[0], ids[-1]] else
                    "blind" if ids[0] in span or ids[-1] in span else "buried")
            additions.append({"op": "pcb_add_via", "net": name, "at": _xy(via["at"]),
                              "diameter": round(diameter, 6), "drill": round(drill, 6),
                              "layers": span, "type": kind})
            vias += 1
            new_vias += 1
        if new_tracks or new_vias:
            routed.append(name)
            for kind in ("track", "via"):
                removals += [{"op": f"pcb_delete_{kind}", "id": item["id"]}
                             for item in doc.get(f"{kind}s") or []
                             if item.get("net") == name and not item.get("locked")]
    report = {"nets": sorted(routed), "tracks_added": sum(op["op"] == "pcb_add_track" for op in additions),
              "vias": int(vias), "length_mm": round(length, 2),
              "tracks_removed": sum(op["op"] == "pcb_delete_track" for op in removals),
              "vias_removed": sum(op["op"] == "pcb_delete_via" for op in removals),
              "unknown_nets": sorted(unknown_nets), "unknown_layers": sorted(unknown_layers)}
    return removals + additions, report


def _xy(point: tuple[float, float]) -> list[float]:
    return [round(point[0], 6), round(point[1], 6)]


def _via_drill(name: str) -> float:
    """The drill KiCad writes into its via padstack names: ``Via[0-1]_600:300_um``."""
    found = _VIA_NAME.search(name)
    return float(found[2]) * _UNIT_MM[found[3]] if found else 0.0


def session_layers(ses_path: str, dsn_path: str = "") -> dict[str, str]:
    """The DSN layer names of a session: from its design file, named or found beside it under
    the session's ``base_design`` name; empty when there is none (KiCad's own names then)."""
    candidates = [dsn_path] if dsn_path else []
    if not dsn_path:
        folder, stem = os.path.dirname(os.path.abspath(ses_path)), Path(ses_path).stem
        try:
            base = read_session(Path(ses_path).read_text(encoding="utf-8", errors="replace"))["design"]
        except (OSError, SpecctraError):
            base = ""
        candidates += [os.path.join(folder, name + ".dsn") for name in dict.fromkeys(
            [Path(base).stem, stem]) if name]
    for candidate in candidates:
        if candidate and os.path.isfile(candidate):
            return dsn_layers(parse(Path(candidate).read_text(encoding="utf-8", errors="replace")))
    if dsn_path:
        raise SpecctraError("not_found", f"no DSN file at {dsn_path}")
    return {}
