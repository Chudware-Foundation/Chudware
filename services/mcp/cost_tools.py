"""CAM cost estimates and user-reviewed supplier handoffs (contracts/fabrication_services.md)."""
from __future__ import annotations

import contextlib
from pathlib import Path
import webbrowser
from typing import Any, Iterator, Optional

from mcp.server.fastmcp import FastMCP

from services.mcp.cad_tools import _dumps, _err
from services.mcp import core_bridge as cb
from services.parts.fabrication import SITES as _QUOTE_SITES, valid_export, _export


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


@contextlib.contextmanager
def _opened_copy(path: str) -> Iterator[dict]:
    """The file opened as a hidden copy that does not own `path`, closed on exit.

    A second document bound to the file makes the engine refuse every save of the one the
    user or the agent already has open there (path_bound_to_other_doc).
    """
    opened = cb.call("doc_open", {"path": path, "detach_path": True, "internal": True})
    opened = opened if isinstance(opened, dict) else {}
    try:
        yield opened
    finally:
        if opened.get("doc_id"):
            with contextlib.suppress(Exception):
                cb.call("doc_close", {"doc_id": opened["doc_id"]})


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
            cycle_time_s: Optional[float] = None
            mat = material
            with _opened_copy(str(doc_path)) as opened:
                doc_id = opened.get("doc_id")
                volume = opened.get("volume")
                volume_mm3 = float(volume) if isinstance(volume, (int, float)) else None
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

        xometry, protolabs or fictiv take STEP. sendcutsend and oshcut take STEP or a DXF in mm.
        oshpark, jlcpcb and pcbway take a Gerber ZIP. A native .step+ document exports to STEP.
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


def _prepare_quote(doc_path, vendor, quantity, material, layers, finish, open_browser):
    site = vendor.strip().lower()
    site = {"cnc": "xometry", "xom": "xometry", "mechanical": "xometry",
            "jlc": "jlcpcb", "board": "jlcpcb", "pcb": "jlcpcb"}.get(site, site)
    if site not in _QUOTE_SITES:
        return {"ok": False, "reason": "unknown_vendor", "hint": "Choose " + ", ".join(_QUOTE_SITES)}
    if quantity < 1 or ("zip" in _QUOTE_SITES[site][2] and layers < 1):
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
        with _opened_copy(str(path)) as opened:
            if not opened.get("doc_id"):
                return {"ok": False, "reason": "open_failed", "hint": "Open and rebuild the design first."}
            try:
                path = _export(opened["doc_id"], False)
            except ValueError:
                return {"ok": False, "reason": "export_failed", "hint": "Check the STEP export."}
    try:
        hint = "" if valid_export(path, fmt) else "Check the exported file contents."
    except ValueError as exc:
        hint = str(exc)
    if hint:
        return {"ok": False, "reason": "invalid_geometry", "hint": hint}
    spec = {"quantity": quantity, "material": material, "finish": finish}
    if fmt == "zip":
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
