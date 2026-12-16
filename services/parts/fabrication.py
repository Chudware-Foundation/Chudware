"""Prepare a single reviewed design for multiple suppliers. See contracts/fabrication_services.md."""
from __future__ import annotations

from decimal import Decimal, ROUND_HALF_UP
from pathlib import Path
import re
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
        layers = params.get("layers", 2)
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
            packet["layers"] = layers
            estimate = pcb_estimate(params.get("width_mm"), params.get("height_mm"), layers, count)
            if estimate:
                packet["oshpark_prototype"] = estimate
        from .live_quotes import offer_live
        offer_live(packet, category, params)
        return packet
    except Exception as exc:
        return {"ok": False, "reason": f"Could not prepare fabrication files. {exc}"}


def valid_export(path: Path, fmt: str) -> bool:
    if fmt == "step":
        from services.browser.cad_validate import validate_cad
        return validate_cad(path, requested_format="step")["ok"]
    if fmt == "dxf":
        with path.open("rb") as stream:
            header = stream.read(4096)
        return header.startswith(b"AutoCAD Binary DXF") or bool(
            re.search(rb"(?m)^\s*0\s+SECTION\s+2\s+(?:HEADER|ENTITIES|TABLES)\b", header))
    try:
        with zipfile.ZipFile(path) as archive:
            return any(entry.file_size and Path(entry.filename).suffix.lower() in
                       {".gbr", ".ger", ".gtl", ".gbl", ".gko", ".gts", ".gbs"}
                       for entry in archive.infolist())
    except zipfile.BadZipFile:
        return False
