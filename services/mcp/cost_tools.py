"""CAM cost estimates and user-reviewed supplier handoffs (contracts/fabrication_services.md)."""
from __future__ import annotations

import contextlib
import os
from pathlib import Path
from typing import Any, Iterator, Optional

from mcp.server.fastmcp import FastMCP

from services.mcp.cad_tools import _dumps, _err
from services.mcp import cam_tools, core_bridge as cb
from services.open_url import open_url
from services.parts.fabrication import SITES as _QUOTE_SITES, valid_export, _export


class _NotPriced(Exception):
    """The machining time of a part is unknown, so it has no made-part price."""

    def __init__(self, reason: str, hint: str, **extra: Any) -> None:
        super().__init__(reason)
        self.cost = {"ok": False, "unit_cost": None, "reason": reason, "hint": hint, **extra}


def _file_key(path: Any) -> str:
    return os.path.normcase(os.path.realpath(os.path.expanduser(str(path))))


def _job_trees() -> dict[str, dict]:
    """The still-open CAM jobs this process created or opened, by job id."""
    trees: dict[str, dict] = {}
    for job in cam_tools._KNOWN_JOBS:
        with contextlib.suppress(cb.CoreError):  # closed since
            trees[job] = cb.call("cam_tree", {"doc_id": job}).get("tree") or {}
    return trees


def _job_file(tree: dict) -> Optional[str]:
    """The file of the part a CAM job machines, or None when it is unbound or unsaved."""
    part = tree.get("part") or {}
    if part.get("doc_id"):
        for row in cb.call("doc_list", {}).get("docs") or []:
            if row.get("doc_id") == part["doc_id"] and row.get("path"):
                return _file_key(row["path"])
    return _file_key(part["path"]) if part.get("path") else None


def _job_for(doc_path: str, cam_doc_id: Optional[str]) -> tuple[str, dict]:
    """The one CAM job that machines `doc_path`, or the job the caller named."""
    wanted = _file_key(doc_path)
    if cam_doc_id:
        tree = cb.call("cam_tree", {"doc_id": cam_doc_id}).get("tree") or {}
        bound = _job_file(tree)
        if bound and bound != wanted:
            raise _NotPriced(f"CAM job {cam_doc_id} machines another part: {bound}",
                             "Pass the job that machines this part, or omit cam_doc_id.")
        return cam_doc_id, tree
    jobs = {job: tree for job, tree in _job_trees().items() if _job_file(tree) == wanted}
    if not jobs:
        raise _NotPriced(
            "no open CAM job machines this part, so its machining time is unknown",
            "Open its saved job with cam_open, or program one with cam_new_job on the saved "
            "part. For a job made elsewhere or not bound to a part, pass cam_doc_id.")
    if len(jobs) > 1:
        raise _NotPriced(
            f"{len(jobs)} open CAM jobs machine this part: {', '.join(jobs)}",
            "Pass cam_doc_id to say which one to price.",
            cam_jobs=[{"cam_doc_id": job, "name": tree.get("name")} for job, tree in jobs.items()])
    return next(iter(jobs.items()))


def _machining(job: str, tree: dict) -> dict:
    """Simulated machining time of every setup of the job. A setup that cannot be timed
    refuses the price: a sum without it would pass for the whole job."""
    setups = [s for s in tree.get("setups") or [] if isinstance(s, dict)]
    problems = [] if setups else ["the job has no setups"]
    results = {r.get("setup_id"): r
               for r in cb.call("cam_simulate", {"doc_id": job}).get("results") or []}
    total, warnings = 0.0, []
    for setup in setups:
        result = results.get(setup.get("id")) or {}
        notes = [str(w) for w in result.get("warnings") or []]
        seconds = result.get("cycle_time_s")
        if not any(not op.get("suppressed") for op in setup.get("operations") or []):
            why = "it has no active operations"
        elif not result.get("ok") or result.get("incomplete"):
            why = "; ".join(filter(None, [result.get("error"), *notes])) or "the simulation failed"
        elif not isinstance(seconds, (int, float)) or seconds <= 0:
            why = "the simulation gave no machining time"
        else:
            total += seconds
            warnings += notes
            continue
        problems.append(f"setup {setup.get('name') or setup.get('id')}: {why}")
    if problems:
        raise _NotPriced(f"the machining time of CAM job {job} is incomplete: "
                         + "; ".join(problems),
                         "Fix or remove these in the job, then price it again.", cam_doc_id=job)
    return {"cam_doc_id": job, "cycle_time_s": total, "setups": len(setups), "warnings": warnings}


def _cam_setup_material(tree: dict) -> Optional[str]:
    """The stock material of the job's first setup that names one."""
    for setup in tree.get("setups") or []:
        if material := (setup.get("stock") or {}).get("material"):
            return str(material)
    return None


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
                          quantity: int = 1, machine_rate_per_hr: Optional[float] = None,
                          cam_doc_id: Optional[str] = None) -> str:
        """Estimate the made-part cost of a saved part from the CAM job that machines it.

        Uses the volume of the saved file `doc_path`, the job's stock material (override with
        `material`) and the simulated cycle time of all the job's setups. The job is the open one
        bound to that part. `cam_doc_id` picks one when there are several, or names a job that
        is not bound to a part. Returns {ok, cost, machining}: cost is the aicad.sourcing/1 §3
        cost_model object (material_cost + machine_cost + amortized setup_cost -> unit_cost, with
        rate, density and citation), machining says which job was priced and its cycle_time_s.
        No price is given (ok=false, cost.unit_cost=null, cost.reason, cost.hint) when no job or
        several jobs match, a setup has no complete machining time, or the material is unknown.
        """
        try:
            with _opened_copy(str(doc_path)) as opened:
                volume = opened.get("volume")
            job, tree = _job_for(str(doc_path), cam_doc_id)
            machining = _machining(job, tree)
            # estimate_made_cost is C++-dispatched via the sourcing RPC.
            cost = cb.call("estimate_made_cost", {
                "volume_mm3": float(volume) if isinstance(volume, (int, float)) else None,
                "material": material or _cam_setup_material(tree),
                "cycle_time_s": machining["cycle_time_s"],
                "quantity": quantity, "machine_rate_per_hr": machine_rate_per_hr,
            })
            return _dumps({"ok": bool(cost.get("ok")), "cost": cost, "machining": machining})
        except _NotPriced as e:
            return _dumps({"ok": False, "cost": e.cost})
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
    opened = bool(open_browser and open_url(url))
    quote = {"ok": False, "provider": site, "reason": "upload_handoff_required",
             "upload_url": url, "browser_opened": opened, "geometry_export": {"path": str(path), "format": fmt},
             **spec, "hint": "Review the file, units, material, finish and quantities on the supplier site. "
                             "Confirm ship-from location and arrival date. Share quoted totals, currency and lead times.",
             "ask_user": {"id": "fab_upload." + site, "kind": "approval", "required": True,
                          "suggested": False, "prompt": f"Review {path.name} for {quantity} units at {label}?",
                          "why": "Uploading shares the design with this supplier.",
                          "proposal": "You choose the file and complete the quote on the supplier site."}}
    return {"ok": False, "reason": quote["reason"], "hint": quote["hint"], "quote": quote}
