"""Explicit desktop quote requests. See contracts/fabrication_services.md §8."""
from __future__ import annotations

from hashlib import sha256
import math
from pathlib import Path
import secrets
import threading
from time import monotonic

from services.agent.request_context import in_cell

_lock = threading.Lock()
_jobs = {}
_MAX_FILE = 10 * 1024 * 1024


def _drawing(path):
    with Path(path).open("rb") as stream:
        data = stream.read(_MAX_FILE + 1)
    if len(data) > _MAX_FILE:
        raise ValueError("Live quoting supports files up to 10 MB.")
    return data


def offer_live(packet, category, params):
    """Bind consent to this preparation, not a path supplied by a later caller."""
    path = Path(packet["path"])
    qty = packet["quantity"]
    spec = {"quantity": qty}
    if category == "custom_fab.pcb":
        w, h = packet["width_mm"], packet["height_mm"]
        if not packet.get("oshpark_prototype") or packet["layers"] != 2 or not (
                10 <= w <= 400 and 10 <= h <= 400 and qty in (5, 10, 20, 30, 50, 100)):
            packet["live_hint"] = "Live PCB prices need a 2-layer board, 10–400 mm per side, quantity 5, 10, 20, 30, 50 or 100."
            return
        spec.update(width=round(w, 2), height=round(h, 2))
        message = ("Send dimensions and quantity only to PCBWay and JLCPCB. "
                   "Standard two-layer FR-4, 1.6 mm, green, 1 oz, lead-free HASL. No board upload.")
    elif category == "custom_fab.laser_waterjet" and path.suffix.lower() == ".dxf":
        if path.stat().st_size > _MAX_FILE or qty > 1000:
            packet["live_hint"] = "Choose a DXF up to 10 MB and 1–1000 pieces for live pricing."
            return
        spec["files"] = {"dxf": (path, sha256(_drawing(path)).digest())}
        message = ("Share this DXF with Conroe Laser Solutions and FoxFab. Use millimeters, "
                   "16 ga (0.060 in) carbon steel, as cut. FoxFab specifies A1008. Check material equivalence.")
    elif category in ("custom_fab.cnc_machining", "custom_fab.metal_printing"):
        metal = category == "custom_fab.metal_printing"
        spec["files"] = {}
        if not metal and path.stat().st_size <= _MAX_FILE:
            spec["files"]["step"] = (path, sha256(_drawing(path)).digest())
            message = ("Send STEP to MonteMachining (EUR, ±0.1 mm, file retention up to 30 days). "
                       "6061-T6 aluminum, standard machining.")
        if params.get("doc_id"):
            # The marketplace STEP preview can report zero volume. Give it the
            # engine mesh of the same active part instead. Never send a sibling file.
            from services.mcp import core_bridge
            mesh = path.with_suffix(".stl")
            try:
                exported = core_bridge.call("export_file", {"doc_id": params["doc_id"],
                                            "format": "stl", "path": str(mesh)})
                # STL skips the B-rep round trip. Inspect the actual mesh checks.
                stages = exported.get("validation_stages", {})
                checks = ("serialized_facet_collapse", "source_solid_facet_incidence_and_orientation")
                if (exported.get("ok") is not False and exported.get("expected_solids") == 1
                        and all(stages.get(k, {}).get("status") == "passed" for k in checks)
                        and mesh.is_file() and 84 < mesh.stat().st_size <= _MAX_FILE):
                    # Calloy's reported volume is checked against the engine's solid.
                    volume = core_bridge.call("eval_mass", {"doc_id": params["doc_id"]}).get("volume_mm3")
                    if (isinstance(volume, (int, float)) and not isinstance(volume, bool)
                            and math.isfinite(volume) and volume > 0):
                        spec["stl_volume_cm3"] = volume / 1000
                        spec["files"]["stl"] = (mesh, sha256(_drawing(mesh)).digest())
            except (OSError, RuntimeError, ValueError, AttributeError):
                pass  # A STEP estimate can still be available.
        if metal and "stl" in spec["files"]:
            spec["metal"] = True
            message = ("Send STL only to Calloy for a USD marketplace estimate. "
                       "Stainless 316L, DMLS, as printed, ±0.125 mm. No bids requested.")
        elif "step" in spec["files"]:
            if "stl" in spec["files"]:
                message += " Send STL to Calloy for a separate USD estimate at ±0.125 mm."
        else:
            packet["live_hint"] = ("Export an active single solid with a checked STL up to 10 MiB."
                                   if metal else "Choose a STEP file up to 10 MiB.")
            return
    else:
        return
    with _lock:
        for key, job in list(_jobs.items()):
            if not job["running"] and monotonic() - job["created"] > 1800:
                del _jobs[key]
        if len(_jobs) >= 16:
            del _jobs[next(k for k, v in _jobs.items() if not v["running"])]
        token = secrets.token_urlsafe(24)
        _jobs[token] = {"spec": spec, "running": False, "created": monotonic(), "rows": []}
    packet.update(live_token=token, live_consent=message)


def _run(job):
    try:
        from .supplier_quotes import compare
        spec = job["spec"].copy()
        for fmt, (path, digest) in spec.pop("files", {}).items():
            data = _drawing(path)
            if sha256(data).digest() != digest:
                raise ValueError("Design changed. Prepare it again before sharing.")
            spec[fmt] = data

        def receive(row):
            with _lock:
                job["rows"].append(row)

        compare(spec, receive)
    except ValueError as exc:
        with _lock:
            job["error"] = str(exc)
    except Exception:
        with _lock:
            job["error"] = "Unable to run the supplier browser. Check the browser installation."
    finally:
        with _lock:
            job["running"] = False


def quote_status(params, _emit):
    """Start only on explicit approval. Subsequent polls are read-only."""
    if in_cell():
        return {"ok": False, "reason": "cell_refused"}
    token = params.get("token")
    with _lock:
        job = _jobs.get(token) if isinstance(token, str) else None
        if not job or (not job["running"] and monotonic() - job["created"] > 1800):
            return {"ok": False, "reason": "Quote request expired. Prepare the file again."}
        if params.get("approved") is True and not job["running"]:
            if any(j["running"] for j in _jobs.values()):
                return {"ok": False, "reason": "Another supplier check is still running."}
            job.update(running=True, rows=[], error="")
            threading.Thread(target=_run, args=(job,), daemon=True, name="supplier-prices").start()
        rows = sorted(job["rows"], key=lambda r: (r.get("currency") != "USD",
                                                   r.get("currency", "~"), r.get("subtotal", 0)))
        return {"ok": True, "running": job["running"], "rows": rows, "error": job.get("error", "")}


def active_count():
    with _lock:
        return sum(job["running"] for job in _jobs.values())
