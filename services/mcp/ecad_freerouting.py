"""Freerouting glue for the ECAD tools: the board's Specctra DSN, a routing run, and SES import.

ecad_export(kind='dsn'), ecad_autoroute(engine='freerouting') and ecad_import_ses share these.
The routing run works on a copy of the board and changes the board only once Freerouting has
finished, in one op batch at the revision it started from.
"""
from __future__ import annotations

import copy
import os
import shutil
import tempfile
from typing import Any, Callable, Iterable

from services.ecad import freerouting, specctra
from .ecad_common import OpError, _compile_of, _ecad_scratch_dir, _job_progress, ecad_session

_INSTALL_HINT = ("Freerouting is set up with Chudware's other helper programs; the status bar "
                 "shows the progress. On a source checkout, put freerouting-cli on PATH or set "
                 "CHUDWARE_FREEROUTING_JAR to a Freerouting release jar (needs Java 21+).")


def names(value: Any) -> list[str]:
    """A list argument that may also come as a comma-separated string."""
    if isinstance(value, str):
        value = value.split(",")
    return [str(v).strip() for v in value or () if str(v).strip()]


def write_dsn(session, dsn_path: str, *, skip_nets: Iterable[str] = (),
              layers: Iterable[str] = (), clear: bool = False) -> dict[str, Any]:
    """Write the DSN of *session*'s board as it is in memory now, from a saved copy, so neither
    the board nor its file changes. *clear* leaves the unlocked tracks and vias out of it."""
    doc = copy.deepcopy(session.doc)
    if clear:
        for kind in ("tracks", "vias"):
            doc[kind] = [item for item in doc.get(kind) or [] if item.get("locked")]
    planes = specctra.plane_layers(doc, layers)
    with tempfile.TemporaryDirectory(prefix="dsn-board-", dir=_ecad_scratch_dir()) as work:
        trial = ecad_session.open_session(doc)
        try:
            board = os.path.join(work, "board.kicad_pcb")
            ecad_session.save(trial, board)
            info = specctra.export_dsn(board, dsn_path, planes=planes, skip_nets=skip_nets)
        finally:
            ecad_session.close_session(trial.doc_id)
    info["plane_layers"] = planes
    return info


def airwires(session) -> dict[str, int]:
    """Net -> airwires still to route."""
    counts: dict[str, int] = {}
    for wire in _compile_of(session).get("ratsnest") or []:
        counts[str(wire.get("net"))] = counts.get(str(wire.get("net")), 0) + 1
    return counts


def apply_session(session, ses: dict, layers: dict[str, str], *, base_revision: int | None,
                  extra_ops: list[dict] | None = None, base_doc: dict | None = None) -> dict:
    """Put a read session on the board in one op batch, then refill the pours."""
    ops, report = specctra.ses_ops(base_doc if base_doc is not None else session.doc, ses, layers)
    ops = list(extra_ops or []) + ops
    warnings: list[str] = []
    if report["unknown_nets"]:
        warnings.append(f"{len(report['unknown_nets'])} net(s) of the session are not on this board "
                        f"and were left out: {', '.join(report['unknown_nets'][:8])}")
    if report["unknown_layers"]:
        warnings.append("the session routes on layer(s) this board does not have, which were left "
                        f"out: {', '.join(report['unknown_layers'])}")
    if ops:
        resp = ecad_session.apply_ops(session, base_revision, ops)
        warnings += [str(w) for w in resp.get("warnings") or []]
    if session.doc.get("zones") and ops:
        # A fill made around the old copper shorts every new track crossing the pour (#376).
        try:
            ecad_session.mutate_rpc(session, "ecad_fill_zones", {})
        except OpError as e:
            warnings.append(f"the pours were not refilled ({e.message}); run ecad_fill_zones() "
                            "before ecad_run_drc")
    report["warnings"] = warnings
    report["revision"] = session.revision
    return report


def drc_summary(run_drc: Callable[..., str], doc_id: str) -> dict:
    """The board's DRC in brief: counts, and findings per rule."""
    import json

    try:
        drc = json.loads(run_drc(doc_id=doc_id))
    except Exception as exc:  # noqa: BLE001 - the routing stands without it
        return {"ran": False, "error": str(exc)}
    if not drc.get("ok"):
        return {"ran": False, "error": drc.get("error")}
    return {"ran": True, "source": drc.get("source"), "errors": drc.get("errors"),
            "warnings": drc.get("warnings"),
            "by_rule": {group["rule"]: group["count"] for group in drc.get("by_rule") or []}}


def route(session, *, run_drc: Callable[..., str], out_dir: str, passes: int, threads: int,
          timeout_s: float, layers: list[str], skip_nets: list[str], clear_existing: bool,
          dry_run: bool) -> dict:
    """The whole Freerouting run: DSN, router, SES, board, DRC. Returns the tool's reply."""
    try:
        freerouting.command()
    except freerouting.RouterUnavailable as e:
        return {"ok": False, "code": "freerouting_unavailable", "error": str(e),
                "board_changed": False, "hint": _INSTALL_HINT,
                "next_actions": ["ecad_autoroute()  # the native router needs nothing else"]}
    revision = session.revision
    before = airwires(session)
    removal = []
    if clear_existing:
        removal = [{"op": f"pcb_delete_{kind[:-1]}", "id": item["id"]}
                   for kind in ("tracks", "vias")
                   for item in session.doc.get(kind) or [] if not item.get("locked")]
    work = tempfile.mkdtemp(prefix="freerouting-", dir=_ecad_scratch_dir())
    try:
        dsn, ses = os.path.join(work, "board.dsn"), os.path.join(work, "board.ses")
        _job_progress(stage="exporting the Specctra DSN")
        try:
            info = write_dsn(session, dsn, skip_nets=skip_nets, layers=layers, clear=clear_existing)
        except specctra.SpecctraError as e:
            return {"ok": False, "code": e.code, "error": f"could not write the DSN: {e.message}",
                    "board_changed": False,
                    "hint": "Freerouting reads the board as a Specctra DSN, which KiCad 10 writes.",
                    "next_actions": ["ecad_kicad_status()", "ecad_autoroute()  # native router"]}
        _job_progress(stage="routing", engine="freerouting", pass_limit=passes,
                      plane_layers=info["plane_layers"])
        neck = float((session.doc.get("rules") or {}).get("track_width_min") or 0.0)
        run = freerouting.route(dsn, ses, passes=passes, threads=threads, timeout_s=timeout_s,
                                neck_width_mm=neck, on_progress=lambda p: _job_progress(**p))
        kept = {}
        if not dry_run:
            os.makedirs(out_dir, exist_ok=True)
            for name, path in (("dsn_path", dsn), ("ses_path", ses)):
                if os.path.isfile(path):
                    kept[name] = os.path.join(out_dir, "freerouting" + os.path.splitext(path)[1])
                    shutil.copyfile(path, kept[name])
        router = {key: run.get(key) for key in ("state", "pass", "optimizer_pass", "unrouted",
                                                "unrouted_start", "violations", "elapsed_s",
                                                "exit_code")}
        if not run["session_written"]:
            return {"ok": False, "code": "freerouting_failed", "board_changed": False,
                    "error": "Freerouting wrote no session"
                             + (" (it overran its time limit and was stopped)" if run["killed"] else ""),
                    "router": router, "log": run["log_tail"], **kept,
                    "hint": "Nothing on the board changed. The log lines say what stopped it.",
                    "next_actions": ["ecad_autoroute(engine='freerouting', timeout_s=1200)",
                                     "ecad_autoroute()  # native router"]}
        _job_progress(stage="importing the session")
        ses_data = specctra.read_session(open(ses, encoding="utf-8", errors="replace").read())
        target = session
        if dry_run:
            doc = copy.deepcopy(session.doc)
            if removal:
                for kind in ("tracks", "vias"):
                    doc[kind] = [item for item in doc.get(kind) or [] if item.get("locked")]
            # Bound to a file in the scratch folder, so the pour refill saves nowhere else.
            target = ecad_session.open_session(doc, os.path.join(work, "trial.kicad_pcb"))
        try:
            base_doc = None
            if removal and not dry_run:
                gone = {op["id"] for op in removal}
                base_doc = {**session.doc, **{kind: [item for item in session.doc.get(kind) or []
                                                     if item.get("id") not in gone]
                                              for kind in ("tracks", "vias")}}
            try:
                applied = apply_session(target, ses_data, info["layers"],
                                        base_revision=None if dry_run else revision,
                                        extra_ops=None if dry_run else removal, base_doc=base_doc)
            except OpError as e:
                changed = e.code == "stale_revision"
                return {"ok": False, "code": e.code, "board_changed": False,
                        "error": ("the board was edited while Freerouting ran, so its routing "
                                  "was not applied" if changed else
                                  f"the routing could not be put on the board: {e.message}"),
                        "router": router, **kept,
                        "hint": ("Import the saved session onto the board as it is now with "
                                 "ecad_import_ses, or route again." if kept else e.message),
                        "next_actions": ([f"ecad_import_ses({kept['ses_path']!r})"] if kept else [])
                        + ["ecad_autoroute(engine='freerouting')"]}
            after = airwires(target)
            drc = drc_summary(run_drc, target.doc_id)
            reply = _reply(target, ses_data, applied, before, after, info, router, drc, dry_run)
        finally:
            if dry_run:
                ecad_session.close_session(target.doc_id)
        reply.update(kept)
        if dry_run:
            reply.update(doc_id=session.doc_id, revision=session.revision)
        return reply
    finally:
        shutil.rmtree(work, ignore_errors=True)


def _reply(target, ses: dict, applied: dict, before: dict[str, int], after: dict[str, int],
           info: dict, router: dict | None, drc: dict, dry_run: bool) -> dict:
    """The reply shape ecad_autoroute's native engine gives, for a session put on the board."""
    skipped = set(info.get("skipped_nets") or [])
    wanted = [net for net in {**before, **after} if net not in skipped]
    failed = sorted(net for net in wanted if after.get(net))
    routed = sorted(net for net in wanted if not after.get(net))
    total_before, total_after = sum(before.values()), sum(after.values())
    head = (f"Freerouting routed {len(routed)} net(s), {len(failed)} left unrouted; ratsnest "
            f"{total_before} -> {total_after} airwire(s); {applied['vias']} via(s), "
            f"{applied['length_mm']} mm of track.")
    if drc.get("ran"):
        head += f" DRC ({drc.get('source')}): {drc.get('errors')} error(s), {drc.get('warnings')} warning(s)."
    next_actions = []
    if failed:
        next_actions.append(f"{len(failed)} net(s) still have airwires ({', '.join(failed[:6])}): "
                            "route them by hand with ecad_route_pad_to_pad, or give Freerouting "
                            "more passes or time.")
    if drc.get("errors"):
        next_actions.append("ecad_run_drc()  # read the findings by rule")
    if not failed and not drc.get("errors"):
        next_actions.append("ecad_run_dfm()  # then ecad_export('gerber')")
    reply = {
        "ok": True, "engine": "freerouting", "doc_id": target.doc_id, "revision": target.revision,
        "dry_run": dry_run, "board_changed": not dry_run and bool(applied["tracks_added"] or applied["vias"]),
        "routed_nets": routed, "failed_nets": failed,
        "airwires_before": total_before, "airwires_after": total_after,
        "ratsnest_remaining": total_after,
        "vias": applied["vias"], "length_mm": applied["length_mm"],
        "tracks_added": applied["tracks_added"],
        "tracks_replaced": applied["tracks_removed"], "vias_replaced": applied["vias_removed"],
        "plane_layers": info.get("plane_layers") or [],
        "skipped_nets": sorted(skipped),
        "drc": drc,
        "warnings": applied["warnings"]
        + ([f"skip_nets not on the board: {', '.join(info['unknown_skip_nets'])}"]
           if info.get("unknown_skip_nets") else []),
        "hint": head + (" Dry run: nothing was applied or saved; call again without dry_run "
                        "to route the board." if dry_run else ""),
        "next_actions": next_actions,
    }
    if router is not None:
        reply["router"] = router
        reply["timed_out"] = router.get("state") not in (None, "COMPLETED")
    return reply


def import_session(session, ses_path: str, dsn_path: str, *, run_drc: Callable[..., str]) -> dict:
    """ecad_import_ses: put a Specctra session file on the board."""
    with open(ses_path, encoding="utf-8", errors="replace") as handle:
        ses = specctra.read_session(handle.read())
    layers = specctra.session_layers(ses_path, dsn_path)
    before = airwires(session)
    applied = apply_session(session, ses, layers, base_revision=session.revision)
    after = airwires(session)
    reply = _reply(session, ses, applied, before, after, {}, None, drc_summary(run_drc, session.doc_id),
                   dry_run=False)
    reply.pop("engine")
    reply["routed_nets"] = [net for net in applied["nets"] if not after.get(net)]
    reply["failed_nets"] = [net for net in applied["nets"] if after.get(net)]
    reply["session_nets"] = len(ses["nets"])
    reply["hint"] = reply["hint"].replace("Freerouting routed", "The session routed", 1)
    return reply
