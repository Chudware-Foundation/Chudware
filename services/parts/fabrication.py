"""Prepare a single reviewed design for multiple suppliers. See contracts/fabrication_services.md."""
from __future__ import annotations

from decimal import Decimal, ROUND_HALF_UP
import math
from pathlib import Path
import re
import struct
import tempfile
import zipfile

# Only these fixed URLs are returned as external destinations.
SITES = {
    "oshpark": ("OSH Park", "https://oshpark.com/", {"zip"}),
    "pcbway": ("PCBWay", "https://www.pcbway.com/orderonline.aspx", {"zip"}),
    "jlcpcb": ("JLCPCB", "https://cart.jlcpcb.com/quote", {"zip"}),
    "sendcutsend": ("SendCutSend", "https://app.sendcutsend.com/customer", {"step", "dxf"}),
    "oshcut": ("OSH Cut", "https://app.oshcut.com/", {"step", "dxf"}),
    "xometry": ("Xometry", "https://get.xometry.com/quote", {"step"}),
    "protolabs": ("Protolabs", "https://www.protolabs.com/", {"step"}),
    "fictiv": ("Fictiv", "https://www.fictiv.com/why-choose-fictiv/how-it-works", {"step"}),
}


def pcb_estimate(width_mm, height_mm, layers, quantity):
    """Standard rectangular prototype board, sold in sets of three."""
    rate = {2: 5, 4: 10, 6: 15}.get(layers)
    if not rate or not all(isinstance(n, (int, float)) and not isinstance(n, bool)
                           and 0 < n < 100000 for n in (width_mm, height_mm)):
        return None
    area = Decimal(str(width_mm)) * Decimal(str(height_mm)) / Decimal("645.16")
    sets = (quantity + 2) // 3
    total = (rate * area * sets).quantize(Decimal("0.01"), rounding=ROUND_HALF_UP)
    return {"estimate_usd": float(total), "board_count": sets * 3, "rate_per_set_sq_in": rate,
            "source": "https://docs.oshpark.com/services/", "rate_date": "2026-12-15"}


def board_specs(doc_id):
    """Copper layers, width and height (mm) of an open board, from its stackup and outline."""
    from services.ecad import drc, threed
    from services.mcp import core_bridge
    board = core_bridge.call("ecad_tree", {"doc_id": doc_id})["tree"]
    edges = drc._outline_segments(board)
    try:
        loops = threed._chain_loops(edges)
    except threed.BoardGeometryError:
        loops = []
    shapes = (board.get("outline") or {}).get("shapes") or []
    arcs = [shape for shape in shapes if shape.get("type") == "arc"]
    # The import keeps Edge.Cuts polygons and curves as plain graphics, outside the outline.
    unread = any(shape.get("type") in ("gr_poly", "gr_curve", "gr_ellipse", "gr_ellipse_arc")
                 and ["layer", "Edge.Cuts"] in shape.get("kicad_extra", [])
                 for shape in board.get("graphics", [])) or not all("center" in arc for arc in arcs)
    if unread or not any(abs(threed._loop_area(loop)) > 1e-6 for loop in loops):
        raise ValueError("The size of this board is unknown. Draw a closed outline on Edge.Cuts "
                         "with lines, arcs, rectangles or circles, then try again.")
    points = [point for edge in edges for point in edge]
    for arc in arcs:  # edges are chords: add the true extremes of the curve
        (cx, cy), r = arc["center"], arc["radius"]
        low, high = sorted((arc["a0"], arc["a1"]))
        for quarter in range(math.ceil(low / 90), math.floor(high / 90) + 1):
            angle = math.radians(quarter * 90)
            points.append((cx + r * math.cos(angle), cy + r * math.sin(angle)))
    xs, ys = zip(*points)
    return (board["stackup"]["copper_layers"],
            round(max(xs) - min(xs), 3), round(max(ys) - min(ys), 3))


def _export(doc_id, pcb):
    from services.mcp import core_bridge
    root = Path(tempfile.mkdtemp(prefix="chudware-quote-")).resolve()
    if not pcb:
        target = root / "part.step"
        result = core_bridge.call("export_file", {"doc_id": doc_id, "format": "step", "path": str(target)})
        if result.get("ok") is False or result.get("validated") is False:
            raise ValueError("STEP export failed. Rebuild the part and check the export.")
        return target

    # Only package files reported by these exports. Never zip a project directory.
    files = {}
    for kind in ("gerber", "drill"):
        dest = root / kind
        dest.mkdir()
        result = core_bridge.call("ecad_export", {"doc_id": doc_id, "kind": kind, "path": str(dest)})
        if result.get("ok") is False or not result.get("paths"):
            raise ValueError(f"Missing {kind} export. Check the board and KiCad CLI installation.")
        if kind == "drill" and not any(Path(name).suffix.lower() in {".drl", ".xln"}
                                        for name in result["paths"]):
            raise ValueError("No Excellon drill file was exported.")
        for name in result["paths"]:
            path = Path(name)
            if (path.is_symlink() or path.resolve().parent != dest or not path.is_file()
                    or not path.stat().st_size or path.name.casefold() in files):
                raise ValueError("Check the board export for missing or duplicate files.")
            files[path.name.casefold()] = path
    target = root / "board.zip"
    with zipfile.ZipFile(target, "x", compression=zipfile.ZIP_DEFLATED) as bundle:
        for path in files.values():
            bundle.write(path, path.name)
    return target


def prepare_packet(params, _emit):
    """Worker entry point. Preparing the local file never opens a supplier website."""
    from services.agent.request_context import in_cell
    from .taxonomy import get_node
    if in_cell():
        return {"ok": False, "reason": "cell_refused"}
    try:
        category = params.get("category_id", "")
        node = get_node(category) if category.startswith("custom_fab.") else None
        if not node or not node.get("fab_services"):
            return {"ok": False, "reason": "Choose a fabrication process."}
        pcb = category == "custom_fab.pcb"
        count = params.get("quantity", 1)
        layers, width, height = params.get("layers", 2), params.get("width_mm"), params.get("height_mm")
        if pcb and params.get("doc_id"):
            layers, width, height = board_specs(params["doc_id"])
        if type(count) is not int or not 1 <= count <= 2147483647 or (
                pcb and (type(layers) is not int or not 1 <= layers <= 128)):
            return {"ok": False, "reason": "Check the quantity and layer count."}
        if params.get("doc_id"):
            path = _export(params["doc_id"], pcb)
        else:
            path = Path(params.get("path") or "").resolve()
        fmt = path.suffix.lower().lstrip(".")
        if fmt == "stp":
            fmt = "step"
        sites = [{"id": key, "label": SITES[key][0], "url": SITES[key][1]}
                 for key in node["fab_services"] if fmt in SITES[key][2]]
        if not sites or not path.is_file() or not valid_export(path, fmt):
            return {"ok": False, "reason": "Check the file contents and format for this process."}
        packet = {"ok": True, "path": str(path), "suppliers": sites, "quantity": count,
                  "process": node["label"], "status": "upload_handoff_required"}
        if pcb:
            packet.update(layers=layers, width_mm=width, height_mm=height)
            estimate = pcb_estimate(width, height, layers, count)
            if estimate:
                packet["oshpark_prototype"] = estimate
        from .live_quotes import offer_live
        offer_live(packet, category, params)
        return packet
    except Exception as exc:
        return {"ok": False, "reason": f"Could not prepare fabrication files. {exc}"}


# Every header variable of Chudware's own 2D DXF (R12, core/doc/dxf.cpp). R12 has no unit
# variable; that writer uses R12 only for millimeters.
_CHUDWARE_R12_HEADER = ["$ACADVER", "$DWGCODEPAGE", "$INSBASE", "$EXTMIN", "$EXTMAX",
                        "$LIMMIN", "$LIMMAX", "$LTSCALE", "$TEXTSTYLE"]


def _dxf_units(path: Path) -> int:
    """The $INSUNITS code of a text or binary DXF: 4 is millimeters, 0 is not stated."""
    from ezdxf.lldxf.tagger import ascii_tags_loader, binary_tags_loader
    names, units = [], 0
    with path.open("rb") as stream:
        binary = stream.read(18) == b"AutoCAD Binary DXF"
    with path.open(encoding="latin-1") as stream:
        for tag in binary_tags_loader(path.read_bytes()) if binary else ascii_tags_loader(stream):
            if tag.code in (0, 2) and not names:
                if tag.value.strip() not in ("SECTION", "HEADER"):
                    break  # the header comes first, or there is none
            elif tag.code == 0:
                break
            elif tag.code == 9:
                names.append(tag.value.strip())
            elif tag.code == 70 and names[-1:] == ["$INSUNITS"]:
                units = int(float(tag.value))
    return 4 if names == _CHUDWARE_R12_HEADER else units


def valid_export(path: Path, fmt: str) -> bool:
    """Whether the file holds what its format says. Raises ValueError for a DXF not in mm."""
    if fmt == "step":
        from services.browser.cad_validate import validate_cad
        return validate_cad(path, requested_format="step")["ok"]
    if fmt == "dxf":
        with path.open("rb") as stream:
            header = stream.read(4096)
        if not header.startswith(b"AutoCAD Binary DXF") and not re.search(
                rb"(?m)^\s*0\s+SECTION\s+2\s+(?:HEADER|ENTITIES|TABLES)\b", header):
            return False
        from ezdxf import DXFError
        try:
            units = _dxf_units(path)
        except (DXFError, LookupError, OverflowError, ValueError, struct.error):
            return False  # damaged file
        if not units:
            raise ValueError("This DXF does not say which units it uses. Save it in millimeters, "
                             "as AutoCAD 2000 or newer, then try again.")
        if units != 4:
            raise ValueError("This DXF is not in millimeters. Save it in millimeters, then try again.")
        return True
    try:
        with zipfile.ZipFile(path) as archive:
            return any(entry.file_size and Path(entry.filename).suffix.lower() in
                       {".gbr", ".ger", ".gtl", ".gbl", ".gko", ".gts", ".gbs"}
                       for entry in archive.infolist())
    except zipfile.BadZipFile:
        return False
