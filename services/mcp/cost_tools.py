"""CAM cost estimates and user-reviewed supplier handoffs (contracts/fabrication_services.md)."""
from __future__ import annotations

from pathlib import Path
import re
import tempfile
import webbrowser
import zipfile
from typing import Any, Optional

from mcp.server.fastmcp import FastMCP

from services.mcp.cad_tools import _dumps, _err
from services.mcp import core_bridge as cb


def _cam_setup_material(tree: Any) -> Optional[str]:
    """Best-effort material from the first CAM setup's stock (``setup.stock.material``)."""
    if not isinstance(tree, dict):
        return None
    setups = tree.get("setups")
    if isinstance(setups, list):
        for s in setups:
            if not isinstance(s, dict):
                continue
            stock = s.get("stock")
            mat = stock.get("material") if isinstance(stock, dict) else None
            mat = mat or s.get("material")
            if mat:
                return str(mat)
    return None


def _total_cycle_time_s(sim: Any) -> Optional[float]:
    """Sum ``cycle_time_s`` across all simulated setups; ``None`` if the sim carried none."""
    if not isinstance(sim, dict):
        return None
    results = sim.get("results")
    if not isinstance(results, list):
        return None
    total = 0.0
    seen = False
    for r in results:
        if isinstance(r, dict) and isinstance(r.get("cycle_time_s"), (int, float)):
            total += float(r["cycle_time_s"])
            seen = True
    return total if seen else None


def register_cost_tools(mcp: FastMCP) -> None:
    """Attach the cost-estimate + quote-out tools to the FastMCP server."""

    @mcp.tool()
    def cam_cost_estimate(doc_path: str, material: Optional[str] = None,
                          quantity: int = 1, machine_rate_per_hr: Optional[float] = None) -> str:
        """Estimate the made-part cost of a doc that has CAM operations.

        Opens `doc_path`, reads its solid volume, the CAM setup's material (override with
        `material`), and the simulated total `cycle_time_s`, then returns the aicad.sourcing/1 §3
        cost_model object: material_cost + machine_cost + amortized setup_cost -> unit_cost, with a
        provenance block (rate $/kg, density, citation). Rates come from a seeded, config-overridable
        table — an unknown material or a missing input degrades to {"ok": false, "reason", "hint",
        "unit_cost": null} (price unknown), never a fabricated number. Returns {ok, cost}.
        """
        try:
            # estimate_made_cost is C++-dispatched via the sourcing RPC.
            opened = cb.call("doc_open", {"path": str(doc_path)})
            doc_id = opened.get("doc_id") if isinstance(opened, dict) else None
            volume = opened.get("volume") if isinstance(opened, dict) else None
            volume_mm3 = float(volume) if isinstance(volume, (int, float)) else None

            cycle_time_s: Optional[float] = None
            mat = material
            if doc_id:
                try:
                    sim = cb.call("cam_simulate", {"doc_id": doc_id})
                    cycle_time_s = _total_cycle_time_s(sim)
                except Exception:  # noqa: BLE001 (no CAM ops / sim unavailable -> unknown input)
                    cycle_time_s = None
                if mat is None:
                    try:
                        mat = _cam_setup_material(cb.call("cam_tree", {"doc_id": doc_id}))
                    except Exception:  # noqa: BLE001
                        mat = None

            cost = cb.call("estimate_made_cost", {
                "volume_mm3": volume_mm3, "material": mat, "cycle_time_s": cycle_time_s,
                "quantity": quantity, "machine_rate_per_hr": machine_rate_per_hr,
            })
            return _dumps({"ok": bool(cost.get("ok")), "cost": cost})
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def request_quote(doc_path: str, vendor: str, quantity: int = 1,
                      material: Optional[str] = None, layers: int = 2,
                      finish: Optional[str] = None, open_browser: bool = False) -> str:
        """Prepare a supplier website quote. The user uploads the design and verifies prices.

        xometry or fictiv accepts STEP. sendcutsend and oshcut take STEP or DXF.
        jlcpcb takes a Gerber ZIP. A native .step+ document exports to STEP.
        Call once per supplier. Only set open_browser after the user asks to open
        that supplier. No account keys, automatic upload, terms acceptance or order.
        upload_handoff_required means no price has been received.
        """
        from services.agent.request_context import in_cell
        if in_cell():
            return _dumps({"ok": False, "reason": "cell_refused",
                           "hint": "Supplier handoffs require the desktop app."})
        try:
            return _dumps(_prepare_quote(doc_path, vendor, quantity, material, layers, finish, open_browser))
        except Exception as exc:
            return _err(exc)


# Keep destinations fixed. A page, prompt or file name cannot redirect a handoff.
_QUOTE_SITES = {
    "sendcutsend": ("SendCutSend", "https://app.sendcutsend.com/customer", {"step", "dxf"}),
    "oshcut": ("OSH Cut", "https://app.oshcut.com/", {"step", "dxf"}),
    "xometry": ("Xometry", "https://get.xometry.com/quote", {"step"}),
    "fictiv": ("Fictiv", "https://www.fictiv.com/why-choose-fictiv/how-it-works", {"step"}),
    "jlcpcb": ("JLCPCB", "https://cart.jlcpcb.com/quote", {"zip"}),
}


def _valid_export(path: Path, fmt: str) -> bool:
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


def _prepare_quote(doc_path, vendor, quantity, material, layers, finish, open_browser):
    site = vendor.strip().lower()
    site = {"cnc": "xometry", "xom": "xometry", "mechanical": "xometry",
            "jlc": "jlcpcb", "board": "jlcpcb", "pcb": "jlcpcb"}.get(site, site)
    if site not in _QUOTE_SITES:
        return {"ok": False, "reason": "unknown_vendor", "hint": "Choose " + ", ".join(_QUOTE_SITES)}
    if quantity < 1 or (site == "jlcpcb" and layers < 1):
        return {"ok": False, "reason": "invalid_quantity_or_layers", "hint": "Use positive counts."}
    label, url, formats = _QUOTE_SITES[site]
    path = Path(doc_path).expanduser().resolve()
    fmt = path.suffix.lower().lstrip(".")
    if fmt in ("stp", "step+"):
        fmt = "step"
    if not path.is_file() or fmt not in formats:
        return {"ok": False, "reason": "unsupported_geometry",
                "hint": f"Choose an existing file for {label} in " + " or ".join(sorted(formats))}
    if path.suffix.lower() == ".step+":
        opened = cb.call("doc_open", {"path": str(path)})
        doc_id = opened.get("doc_id")
        if not doc_id:
            return {"ok": False, "reason": "open_failed", "hint": "Open and rebuild the design first."}
        try:
            path = Path(tempfile.mkdtemp(prefix="chudware-quote-")) / (path.stem + ".step")
            exported = cb.call("export_file", {"doc_id": doc_id, "format": "step", "path": str(path)})
            if exported.get("ok") is False or exported.get("validated") is False:
                return {"ok": False, "reason": "export_failed", "hint": "Check the STEP export."}
        finally:
            if not opened.get("reused"):
                cb.call("doc_close", {"doc_id": doc_id})
    if not _valid_export(path, fmt):
        return {"ok": False, "reason": "invalid_geometry", "hint": "Check the exported file contents."}
    spec = {"quantity": quantity, "material": material, "finish": finish}
    if site == "jlcpcb":
        spec["layers"] = layers
    opened = bool(open_browser and webbrowser.open_new_tab(url))
    quote = {"ok": False, "provider": site, "reason": "upload_handoff_required",
             "upload_url": url, "browser_opened": opened, "geometry_export": {"path": str(path), "format": fmt},
             **spec, "hint": "Review the file, units, material, finish and quantities on the supplier site. "
                             "Confirm ship-from location and arrival date. Share quoted totals, currency and lead times.",
             "ask_user": {"id": "fab_upload." + site, "kind": "approval", "required": True,
                          "suggested": False, "prompt": f"Review {path.name} for {quantity} units at {label}?",
                          "why": "Uploading shares the design with this supplier.",
                          "proposal": "You choose the file and complete the quote on the supplier site."}}
    return {"ok": False, "reason": quote["reason"], "hint": quote["hint"], "quote": quote}
