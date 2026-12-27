"""Simulation EVIDENCE tools — the release packet and the independent-solver cross-check.

  sim_probe(...)            samples the solver curves used in printed reports.
  sim_report(...)           writes a printable review of one completed study.

  sim_evidence_packet(...)  writes one self-contained directory per case (inputs, result,
                            convergence table, hashes, provenance, annotated render) and
                            pre-fills the runbook's evidence checklist, marking only the
                            items the packet itself proves.
  verify_packet(folder)     reads a packet folder back and reports whether its files
                            describe the SAME run (one geometry hash, one engine build,
                            one result.json the convergence table and provenance both
                            cite, reduction disclosure present) — the check to run before
                            citing a packet.
  polymesh_cli(...)         drives the Polyhedral-FEA command-line binary directly — the
                            runbook's step 11 "cross-check the critical case in the other
                            solver with identical assumptions", outside the engine's own
                            in-process solver path.

A packet is never overwritten. Writing into a folder that already holds one MOVES the
existing set into `superseded_<date>_<short-hash>/` first and records what it displaced
in the new provenance.json's `superseded_from`; `overwrite=True` is the only way to
replace in place. The rule used to live only in the project's runbook, which meant the
only thing enforcing it was the agent's memory — and on 2026-09-05 a re-run of one case
destroyed the previous run's released packet.

The checklist items are copied VERBATIM from the project's Simulation Runbook (EVIDENCE
CHECKLIST FOR EVERY RELEASED RESULT). Editing their wording here silently un-couples the
packet from the document a reviewer holds, so keep them literal and add machine evidence
in the item's own fields instead.

Nothing here fabricates a satisfied item. An item is `auto_satisfied` only when the value
that closes it is present in the packet; everything else is returned in
`unsatisfied_checklist` with what is still missing, because a checklist that marks itself
complete is exactly the failure mode the runbook exists to prevent.
"""

from __future__ import annotations

from mcp.server.fastmcp import FastMCP
from pathlib import Path
from typing import Optional, Union
import datetime
import hashlib
import json
import os
import re
import shutil
import subprocess
import zipfile

from .cad_common import (
    archive_before_write,
    coerce_json_or_repr,
    file_sha256,
    require_list,
    require_mapping,
    SUPERSEDED_PREFIX,
    _dumps,
    _solve_sync_or_handoff,
    resolve_agent_path,
    _err,
)
from .daemon_bridge import resolve_hostd_bin
from .model_card import read_member
from services import child_memory
from services.sim import loose_elements, part_movement, result_version


# --------------------------------------------------------------------------------- shared

def _utc_now() -> str:
    """The packet timestamp, ISO-8601 UTC with a Z suffix (same shape as provenance)."""
    return (
        datetime.datetime.now(datetime.timezone.utc)
        .replace(microsecond=0)
        .isoformat()
        .replace("+00:00", "Z")
    )


def _sha256(path: Union[str, Path]) -> Optional[dict]:
    """{path, sha256, bytes} for a real file, or None — a hash of nothing is not evidence."""
    p = Path(path)
    if not p.is_file():
        return None
    h = hashlib.sha256()
    size = 0
    with p.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
            size += len(chunk)
    return {"path": str(p.resolve()), "sha256": h.hexdigest(), "bytes": size}


def _require_out_dir(path, arg: str) -> Path:
    """The absolute output directory, created if needed (relative = project-root relative)."""
    p = Path(resolve_agent_path(path, arg))
    p.mkdir(parents=True, exist_ok=True)
    return p


# ----------------------------------------------------------------------- evidence packet

#: The runbook's EVIDENCE CHECKLIST FOR EVERY RELEASED RESULT, verbatim and in order.
_CHECKLIST = (
    "Case ID and requirement ID",
    "Geometry path, revision, hash, units, solid count",
    "Solver binary/revision and timestamp",
    "Material E, nu, density, yield, source",
    "Fixture/load faces and annotated image",
    "Load magnitude, direction, distribution, dynamic factor rationale",
    "Mesh family, size, order, element/DOF counts, quality",
    "Three-mesh convergence table or justified adaptive convergence",
    "Applied load vs nodal sum and reaction equilibrium",
    "Max displacement and location",
    "Non-singular monitored stress and location",
    "Peak stress singularity assessment",
    "Factor of safety with explicit allowable",
    "Hand calculation and/or independent solver comparison",
    "Limitations and what remains unverified",
    "VTU/JSON/log/plot artifact paths",
)

#: Keys a study/render result may carry an image path under. render_part and the measure
#: tools each name it differently, and the packet must not miss the annotated view because
#: of a spelling.
_IMAGE_KEYS = (
    "annotated_image_path",
    "annotated_path",
    "image_path",
    "render_path",
    "png_path",
    "path",
    "image",
    "png",
)


def _find_image(result: dict) -> Optional[str]:
    """The first existing image file the study result points at, searched one level deep."""
    candidates: list = []
    for key in _IMAGE_KEYS:
        value = result.get(key)
        if isinstance(value, str):
            candidates.append(value)
    for nested in ("render", "image", "annotated_render", "measure", "screenshot"):
        sub = result.get(nested)
        if isinstance(sub, str):
            candidates.append(sub)
        elif isinstance(sub, dict):
            for key in _IMAGE_KEYS:
                if isinstance(sub.get(key), str):
                    candidates.append(sub[key])
    for cand in candidates:
        p = Path(cand)
        if p.is_file() and p.suffix.lower() in (".png", ".jpg", ".jpeg", ".webp"):
            return str(p)
    return None


def _convergence_table(result: dict) -> list:
    """The convergence rows a result carries, from run_fea_convergence or the adaptive passes."""
    table = result.get("table")
    if isinstance(table, list) and all(isinstance(r, dict) for r in table):
        return table
    passes = result.get("passes")
    if isinstance(passes, list) and all(isinstance(r, dict) for r in passes):
        return passes
    return []


def _convergence_md(
    case_id: str, result: dict, rows: list, result_sha256: Optional[str] = None
) -> str:
    """The convergence table as markdown — the artifact a reviewer reads, not JSON.

    The header cites the sha256 of the result.json this table was written beside, which
    is what makes the two files checkable against each other: verify_packet re-hashes
    result.json and refuses a packet where the table describes a different run.
    """
    cols: list = []
    for row in rows:
        for key in row:
            if key not in cols and not isinstance(row[key], (dict, list)):
                cols.append(key)
    lines = [
        f"# Convergence — {case_id}",
        "",
        f"monitor: `{result.get('monitor', 'max_von_mises_mpa')}`  "
        f"tol_pct: `{result.get('tol_pct')}`  "
        f"converged: `{result.get('converged')}`  "
        f"final_delta_pct: `{result.get('final_delta_pct')}`",
        "",
        f"result_sha256: `{result_sha256}`" if result_sha256 else
        "result_sha256: `unrecorded`",
        "",
        "| " + " | ".join(cols) + " |",
        "| " + " | ".join("---" for _ in cols) + " |",
    ]
    for row in rows:
        lines.append(
            "| " + " | ".join("" if row.get(c) is None else str(row.get(c)) for c in cols) + " |"
        )
    lines.append("")
    return "\n".join(lines)


def _checklist_state(
    *,
    case_id: str,
    requirement_id: str,
    result: dict,
    geometry: Optional[dict],
    vtu: Optional[dict],
    material_source: str,
    load_rationale: str,
    notes: str,
    image: Optional[str],
    rows: list,
    artifacts: list,
) -> list:
    """Each runbook item with the evidence the packet actually holds for it.

    `auto_satisfied` is True only where the packet closes the item on its own. Items whose
    remaining part is a human statement (a location, a singularity judgement, an allowable,
    a hand calculation) stay False with the missing piece named — they are the reviewer's
    work, and pre-ticking them would launder the guess the runbook is guarding against.
    """
    summary = result.get("summary") if isinstance(result.get("summary"), dict) else {}
    provenance = result.get("provenance") if isinstance(result.get("provenance"), dict) else {}
    mesh_quality = (
        result.get("mesh_quality") if isinstance(result.get("mesh_quality"), dict) else {}
    )
    reactions = result.get("reactions") if isinstance(result.get("reactions"), dict) else {}
    adapt = result.get("adapt") if isinstance(result.get("adapt"), dict) else {}
    def marked(key):
        text = loose_elements.note(summary, key)
        return f" {text}" if text else ""

    # What the reported peak IS. The solver's summary max_von_mises_mpa skips the two
    # element rings around ideal fixtures (a clamp singularity), so on a case whose
    # fixture faces ARE the feature of interest the reported peak is not the peak
    # there — one released packet quoted 105.98 MPa as "the peak at the keyway
    # bolt-hole edge" while the same solve's field peaked at 402.93 MPa on that edge.
    # Every stress/FoS item below therefore carries the reduction and its unmasked twin.
    reduction = summary.get("max_von_mises_reduction")
    raw_peak = summary.get("max_von_mises_raw_mpa")
    if reduction is None:
        reduction_note = (
            "the result predates the reduction disclosure (no "
            "summary.max_von_mises_reduction), so whether it is masked is UNKNOWN — "
            "re-solve with the current engine before releasing this number"
        )
    elif reduction == "node_averaged":
        reduction_note = "reduction=node_averaged over ALL nodes (nothing excluded)"
    else:
        reduction_note = (
            f"reduction={reduction} — it EXCLUDES "
            f"{summary.get('summary_nodes_excluded')} of "
            f"{summary.get('summary_nodes_total')} nodes (two element rings around the "
            f"fixtures{' and the strip under each weld bead' if 'weld' in str(reduction) else ''})"
            f"{', and counts the stress at the fixed face, read from outside those rings' if str(reduction).endswith('_plus_fixed_face') else ''}; unmasked peak max_von_mises_raw_mpa={raw_peak} MPa, "
            f"min_fos_raw={summary.get('min_fos_raw')}"
        )

    def item(text: str, ok: bool, evidence: str) -> dict:
        return {"item": text, "auto_satisfied": bool(ok), "evidence": evidence}

    state = [
        item(
            _CHECKLIST[0],
            bool(case_id and requirement_id),
            f"case_id={case_id!r}, requirement_id={requirement_id!r}",
        ),
        item(
            _CHECKLIST[1],
            False,
            (
                f"inputs.json records the geometry path + sha256 "
                f"({geometry['sha256'][:12] + '…' if geometry else 'NO FILE HASHED'}); "
                "revision, units and solid count are not machine-readable from the study "
                "result — state them in notes."
            ),
        ),
        item(
            _CHECKLIST[2],
            bool(provenance.get("solver") and provenance.get("timestamp_utc")),
            (
                f"provenance.json: solver={provenance.get('solver')!r}, "
                f"engine_build_id={provenance.get('engine_build_id')!r}, "
                f"polymesh_commit={provenance.get('polymesh_commit')!r}, "
                f"timestamp_utc={provenance.get('timestamp_utc')!r}"
            )
            if provenance
            else "the study result carries no `provenance` block",
        ),
        item(
            _CHECKLIST[3],
            bool(material_source),
            (
                f"material={result.get('material')!r}, source={material_source!r} "
                "(E/nu/density/yield as solved are in result.json)"
            ),
        ),
        item(
            _CHECKLIST[4],
            bool(image),
            f"annotated render copied into the packet: {Path(image).name}"
            if image
            else "the study result carries no image path — render the fixture/load faces "
            "and re-run the packet with that result",
        ),
        item(
            _CHECKLIST[5],
            bool(load_rationale),
            f"load_rationale={load_rationale!r}" if load_rationale else "load_rationale is empty",
        ),
        item(
            _CHECKLIST[6],
            bool(mesh_quality) and result.get("n_dof") is not None,
            (
                f"mesher={provenance.get('mesher')!r}, order={mesh_quality.get('order')}, "
                f"n_nodes={mesh_quality.get('n_nodes', result.get('n_nodes'))}, "
                f"n_elems={mesh_quality.get('n_elems', result.get('n_elems'))}, "
                f"n_dof={result.get('n_dof')}, aspect_max={mesh_quality.get('aspect_max')}, "
                f"jacobian_min={mesh_quality.get('jacobian_min')}, "
                f"pct_poor={mesh_quality.get('pct_poor')}"
            )
            if mesh_quality
            else "the study result carries no `mesh_quality` block",
        ),
        item(
            _CHECKLIST[7],
            (len(rows) >= 3 and result.get("converged") is True)
            or adapt.get("eta_target_met") is True,
            (
                f"convergence.md holds {len(rows)} mesh rows, converged="
                f"{result.get('converged')}"
                if rows
                else "no convergence table and no adaptive convergence metadata — run "
                "run_fea_convergence over three sizes or run_fea_adaptive"
            ),
        ),
        item(
            _CHECKLIST[8],
            isinstance(reactions.get("equilibrium_error_pct"), (int, float)),
            (
                f"applied_force_n={reactions.get('applied_force_n')}, "
                f"reaction_force_n={reactions.get('reaction_force_n')}, "
                f"equilibrium_error_pct={reactions.get('equilibrium_error_pct')}"
            )
            if reactions
            else "the study result carries no `reactions` block",
        ),
        item(
            _CHECKLIST[9],
            False,
            f"max_disp_mm={summary.get('max_disp_mm')}; its LOCATION is not in the result — "
            "state the face/node." + marked("max_disp_mm"),
        ),
        item(
            _CHECKLIST[10],
            False,
            f"max_von_mises_mpa={summary.get('max_von_mises_mpa')} is a REPORTED peak, "
            f"not a non-singular monitored value ({reduction_note}) — name the monitored "
            "location and its stress, and say which of the two peaks your monitored "
            "value is being compared against." + marked("max_von_mises_mpa"),
        ),
        item(
            _CHECKLIST[11],
            False,
            "a peak that keeps growing with refinement is a singularity: judge it against "
            f"convergence.md and record the assessment. {reduction_note} — the solver "
            "already withheld the fixture-adjacent nodes from the reported peak and reads the "
            "stress at a fixed face from outside them, so this assessment is about the peak "
            "that REMAINS. Where a warning says the fixed face could not be read, quote the "
            "unmasked value for it.",
        ),
        item(
            _CHECKLIST[12],
            False,
            f"min_fos={summary.get('min_fos')} is reported against the solver's yield and "
            f"is derived from max_von_mises_mpa ({reduction_note}); state the explicit "
            "allowable (yield/SF) you release against, and whether the released FoS is "
            "the masked one (min_fos) or the unmasked one (min_fos_raw)." + marked("min_fos")
            if not part_movement.no_safety_factor(summary) else
            part_movement.no_safety_factor(summary).rstrip(".") + ". There is no margin to release.",
        ),
        item(
            _CHECKLIST[13],
            False,
            "record the hand calculation and/or the polymesh_cli cross-check result "
            "(runbook step 11); differences are explained, never averaged.",
        ),
        item(
            _CHECKLIST[14],
            bool(notes),
            f"notes={notes!r}" if notes else "notes is empty — state limitations and what "
            "remains unverified",
        ),
        item(
            _CHECKLIST[15],
            bool(artifacts) and vtu is not None,
            (
                f"packet files: {', '.join(artifacts)}; "
                f"vtu sha256={vtu['sha256'][:12] + '…' if vtu else 'NO VTU'}"
            ),
        ),
    ]
    caveats = [
        entry.get("resolution_caveat")
        for entry in [summary, *rows]
        if entry.get("resolution_caveat")
    ]
    if caveats:
        caveat = "; ".join(dict.fromkeys(caveats))
        for index in (6, 10, 12, 14):
            state[index]["auto_satisfied"] = False
            state[index]["evidence"] += " " + caveat
    return state


def _checklist_md(case_id: str, requirement_id: str, state: list) -> str:
    """The checklist as markdown, ticked only where the packet proves the item."""
    lines = [
        f"# Evidence checklist — {case_id} / {requirement_id}",
        "",
        "Items are verbatim from the Simulation Runbook (EVIDENCE CHECKLIST FOR EVERY",
        "RELEASED RESULT). `[x]` means the packet itself carries the evidence quoted",
        "beneath it; `[ ]` is yours to close before release.",
        "",
    ]
    for row in state:
        lines.append(f"- [{'x' if row['auto_satisfied'] else ' '}] {row['item']}")
        lines.append(f"      - {row['evidence']}")
    lines.append("")
    return "\n".join(lines)


# ------------------------------------------------------------- never overwrite a packet

#: Every file the packet writer may produce. An existing packet is archived as a SET: a
#: folder whose result.json came from one run and whose checklist.md came from another is
#: not evidence, it is a collage.
_PACKET_FILES = (
    "inputs.json",
    "result.json",
    "provenance.json",
    "convergence.md",
    "checklist.md",
)

#: The annotated render is copied in under whatever extension it arrived with.
_PACKET_IMAGE_STEM = "annotated_render"


def _packet_targets(packet: Path) -> list:
    """Every path in this folder the writer is about to replace."""
    out = [packet / name for name in _PACKET_FILES]
    out.extend(sorted(packet.glob(f"{_PACKET_IMAGE_STEM}.*")))
    return out


def _prior_packet_identity(packet: Path) -> dict:
    """What the packet ALREADY in this folder says about itself, read before it moves.

    Recorded into the new provenance.json as `superseded_from`, so the replacement names
    the run it displaced (result hash, engine build, when it was written) even after the
    old bytes have moved into the archive directory. `chained_from` carries the previous
    packet's own `superseded_from.archived_to`, which makes the lineage walkable back
    through every re-run of the case.
    """
    out: dict = {}
    result = packet / "result.json"
    if result.is_file():
        out["result_sha256"] = file_sha256(result)
        prior, _ = _read_packet_json(result)
        if isinstance(prior, dict):
            prov = prior.get("provenance")
            if isinstance(prov, dict):
                out["engine_build_id"] = prov.get("engine_build_id")
                out["solver_timestamp_utc"] = prov.get("timestamp_utc")
    prov_file = packet / "provenance.json"
    if prov_file.is_file():
        prior_prov, _ = _read_packet_json(prov_file)
        if isinstance(prior_prov, dict):
            out["packet_written_utc"] = prior_prov.get("packet_written_utc")
            chain = prior_prov.get("superseded_from")
            if isinstance(chain, dict) and chain.get("archived_to"):
                out["chained_from"] = chain["archived_to"]
    return out


def _supersede_packet(packet: Path, *, overwrite: bool) -> tuple:
    """(archive | None, superseded_from | None) — protect an existing packet, or record
    the deliberate in-place replacement of one.

    With `overwrite=False` (the default) every existing packet file is MOVED into
    `<packet>/superseded_<YYYY-MM-DD>_<short-hash of the old result.json>/` before a byte
    is written. With `overwrite=True` nothing is archived — but the displaced run is
    still named in `superseded_from`, because a released number whose inputs vanished
    without trace is exactly what the never-overwrite rule exists to prevent.
    """
    targets = _packet_targets(packet)
    if not any(p.is_file() for p in targets):
        return None, None
    prior = _prior_packet_identity(packet)
    if overwrite:
        return None, {
            "mode": "overwrite_in_place",
            "archived_to": None,
            "replaced_utc": _utc_now(),
            **prior,
        }
    archive = archive_before_write(
        targets, anchor=packet, hash_source=packet / "result.json"
    )
    return archive, {"mode": "archived", **(archive or {}), **prior}


# ------------------------------------------------------------------- packet verification

#: convergence.md cites the sha256 of the result.json it was written beside. A packet
#: whose result.json no longer hashes to that value has had one file replaced without the
#: others — the shape of the 2026-09-05 overwrite, and unciteable either way.
_CITED_HASH_RE = re.compile(r"result_sha256:\s*`?([0-9a-f]{64})`?", re.IGNORECASE)

#: The reported peak is masked around ideal fixtures, so a packet that does not carry the
#: disclosure cannot be read: the reader has no way to know whether the number they are
#: about to cite is the field's maximum.
_REDUCTION_FIELDS = (
    "max_von_mises_reduction",
    "max_von_mises_raw_mpa",
    "min_fos_raw",
)


def _read_packet_json(path: Path) -> tuple:
    """(obj | None, problem | None) — an unparseable packet file is a FINDING, not a raise."""
    if not path.is_file():
        return None, f"{path.name} is missing"
    try:
        return json.loads(path.read_text(encoding="utf-8")), None
    except Exception as e:  # noqa: BLE001
        return None, f"{path.name} does not parse as JSON: {e}"


def _packet_checks(packet: Path) -> list:
    """Every mutual-consistency check over one packet folder, as ordered rows.

    Each row is {check, ok, detail, severity}. Nothing here re-solves or re-derives a
    number: the checks compare what the packet's own files say about each other, which is
    the only question a reader has before citing it.

    `severity` separates the two ways a check can be not-ok, because they need different
    responses. "mismatch" is a CONTRADICTION — two files describing different runs, or
    required evidence absent; the packet is not citeable. "unrecorded" means the packet
    simply predates the result-hash stamp (every packet written before 2026-09-06), so a
    single-file swap can be neither shown nor ruled out; re-running sim_evidence_packet on
    the same study_result archives it and re-stamps the replacement.
    """
    checks: list = []

    def check(name: str, ok, detail: str, severity: str = "mismatch") -> None:
        checks.append(
            {
                "check": name,
                "ok": bool(ok),
                "detail": detail,
                "severity": "" if ok else severity,
            }
        )

    result, r_err = _read_packet_json(packet / "result.json")
    inputs, i_err = _read_packet_json(packet / "inputs.json")
    prov, p_err = _read_packet_json(packet / "provenance.json")
    problems = [e for e in (r_err, i_err, p_err) if e]
    check(
        "core_files_readable",
        not problems,
        "; ".join(problems) if problems else
        "result.json, inputs.json and provenance.json all parse",
    )
    result = result if isinstance(result, dict) else {}
    inputs = inputs if isinstance(inputs, dict) else {}
    prov = prov if isinstance(prov, dict) else {}

    checklist_md = packet / "checklist.md"
    convergence_md = packet / "convergence.md"

    case_ids = {
        "inputs.json": inputs.get("case_id"),
        "provenance.json": prov.get("case_id"),
    }
    named = {v for v in case_ids.values() if v}
    check(
        "case_id_agrees",
        len(named) == 1 and all(case_ids.values()),
        f"case ids: {case_ids}"
        + (
            ""
            if len(named) == 1 and all(case_ids.values())
            else " — the files describe different cases or one is unnamed"
        ),
    )

    geo_in = inputs.get("geometry") if isinstance(inputs.get("geometry"), dict) else {}
    geo_prov = (
        prov.get("geometry_sha256") if isinstance(prov.get("geometry_sha256"), dict) else {}
    )
    in_hash = geo_in.get("sha256")
    prov_hash = geo_prov.get("sha256")
    check(
        "input_hash_agrees",
        bool(in_hash) and in_hash == prov_hash,
        f"inputs.json geometry sha256={in_hash}, provenance.json={prov_hash}"
        if in_hash or prov_hash
        else "neither file records a geometry sha256 — the solved revision is unpinned, "
        "so nothing in this packet can be tied to a geometry file",
    )

    res_build = (
        result.get("provenance").get("engine_build_id")
        if isinstance(result.get("provenance"), dict)
        else None
    )
    prov_build = (
        prov.get("solver_provenance").get("engine_build_id")
        if isinstance(prov.get("solver_provenance"), dict)
        else None
    )
    check(
        "engine_build_id_agrees",
        bool(res_build) and res_build == prov_build,
        f"result.json engine_build_id={res_build!r}, "
        f"provenance.json solver_provenance.engine_build_id={prov_build!r}",
    )

    actual = file_sha256(packet / "result.json")
    cited_prov = prov.get("result_sha256")
    check(
        "provenance_cites_this_result",
        bool(actual) and cited_prov == actual,
        f"provenance.json result_sha256={cited_prov}, result.json hashes to {actual}"
        if cited_prov
        else "provenance.json records no result_sha256 — it predates the archive-then-"
        "write guard, so it cannot prove it describes THIS result.json",
        "mismatch" if cited_prov else "unrecorded",
    )

    rows = _convergence_table(result)
    adapt = result.get("adapt") if isinstance(result.get("adapt"), dict) else {}
    if convergence_md.is_file():
        text = convergence_md.read_text(encoding="utf-8", errors="replace")
        m = _CITED_HASH_RE.search(text)
        cited = m.group(1).lower() if m else None
        if cited is None:
            detail = (
                "convergence.md cites no result_sha256 — it cannot be tied to this "
                "result.json"
            )
        elif cited == actual:
            detail = f"convergence.md cites result_sha256={cited}, and result.json hashes to it"
        else:
            detail = (
                f"convergence.md cites result_sha256={cited} but result.json hashes to "
                f"{actual} — they are from DIFFERENT runs"
            )
        check(
            "convergence_cites_this_result",
            cited is not None and cited == actual,
            detail,
            "mismatch" if cited is not None else "unrecorded",
        )
    else:
        check(
            "convergence_evidence_present",
            adapt.get("eta_target_met") is True,
            "no convergence.md; result.json carries adaptive convergence "
            f"(eta_target_met={adapt.get('eta_target_met')})"
            if adapt
            else "no convergence.md and no adaptive convergence metadata — the packet "
            "cites a single mesh, which the runbook does not accept",
        )
    if rows and not convergence_md.is_file():
        check(
            "convergence_table_written",
            False,
            f"result.json carries {len(rows)} convergence rows but the packet has no "
            "convergence.md — re-run sim_evidence_packet on this result",
        )

    summary = result.get("summary") if isinstance(result.get("summary"), dict) else {}
    if "max_von_mises_mpa" in summary:
        missing = [k for k in _REDUCTION_FIELDS if summary.get(k) is None]
        check(
            "reduction_fields_present",
            not missing,
            f"summary carries {[k for k in _REDUCTION_FIELDS if k not in missing]}"
            if not missing
            else f"summary is MISSING {missing} — whether max_von_mises_mpa is the "
            "field's maximum or a fixture-masked value is unknown, so the number "
            "cannot be released",
        )

    vtu = prov.get("vtu_sha256") if isinstance(prov.get("vtu_sha256"), dict) else {}
    if vtu.get("path"):
        vtu_now = file_sha256(vtu["path"])
        check(
            "vtu_matches_provenance",
            bool(vtu_now) and vtu_now == vtu.get("sha256"),
            f"{vtu['path']}: recorded {vtu.get('sha256')}, now {vtu_now}"
            if vtu_now
            else f"{vtu['path']} is gone — the field the packet's numbers came from is "
            "no longer on disk",
        )

    if checklist_md.is_file():
        text = checklist_md.read_text(encoding="utf-8", errors="replace")
        absent = [item for item in _CHECKLIST if item not in text]
        open_items = [
            line.split("] ", 1)[1].strip()
            for line in text.splitlines()
            if line.startswith("- [ ] ")
        ]
        check(
            "checklist_is_the_runbook_list",
            not absent,
            f"all {len(_CHECKLIST)} runbook items present; {len(open_items)} still open"
            if not absent
            else f"checklist.md does not carry {len(absent)} runbook item(s): {absent}",
        )
    else:
        check("checklist_present", False, "checklist.md is missing")
    return checks



# --------------------------------------------------------------------------- polymesh CLI

_POLYMESH_ACTIONS = ("check", "mesh", "solve", "diag")

#: The staged binary's basename. It is installed beside chudware-hostd/libchudware by
#: core/cmake/ProvisionPolymesh.cmake, so hostd resolution finds the whole family at once.
_POLYMESH_BIN = "polymesh.exe" if os.name == "nt" else "polymesh"

#: The CLI's own element ceiling when --max-elems is not passed.
_POLYMESH_DEFAULT_ELEMS = 589824
#: Peak bytes per element, measured with the polymesh CLI on a 141 x 141 x 4 mm plate
#: (2026-12-17, Linux): `mesh` at h=2 mm, 242,944 tets -> 385 MB peak (~1.6 KB/element);
#: `solve` at h=1.5 mm, 433,888 curved tet10 -> past 12 GB before it finished (~28 KB).
#: Rounded up. The CLI's --max-elems compares against its PREDICTED count, which ran
#: 4-7x low on that plate, so these ceilings are a first line only: the child also runs
#: as the OOM killer's first choice.
_POLYMESH_BYTES_PER_ELEMENT = {"mesh": 2_000, "diag": 30_000, "solve": 30_000}


def _budget_note(budget) -> str:
    return (f" (this machine allows one tool about {child_memory.gib(budget)})"
            if budget else "")


def _polymesh_element_ceiling(action: str, requested, budget):
    """--max-elems for one run: the request, else the CLI default capped by the budget.

    A request the memory budget cannot hold is refused before anything is launched."""
    per = _POLYMESH_BYTES_PER_ELEMENT.get(action)
    affordable = budget // per if budget and per else None
    if requested is not None:
        if affordable is not None and requested > affordable:
            raise ValueError(
                f"max_elems={requested} needs about {child_memory.gib(requested * per)} for "
                f"a polymesh {action}, more than this machine allows one tool "
                f"({child_memory.gib(budget)}). Use max_elems <= {affordable} and a coarser "
                "h_m (halving h_m multiplies the element count 4-8x).")
        return requested
    if affordable is not None and affordable < _POLYMESH_DEFAULT_ELEMS:
        return int(affordable)
    return None


def _polymesh_mem_gb(requested, budget):
    """--max-mem (GB) for a solve: the request within the budget, else the budget."""
    limit = budget / float(1 << 30) if budget else None
    if requested is None:
        return round(limit, 2) if limit else None
    value = _num(requested, "max_mem_gb")
    if limit is not None and value > limit:
        raise ValueError(
            f"max_mem_gb={_fmt(value)} is more than this machine allows one tool "
            f"({child_memory.gib(budget)}); pass max_mem_gb <= {limit:.2f} or omit it.")
    return value


def _resolve_polymesh_cli() -> tuple:
    """(path | None, searched[]) — env override, then beside hostd, then PATH."""
    searched: list = []
    env = os.environ.get("CHUDWARE_POLYMESH_CLI")
    if env:
        searched.append(f"$CHUDWARE_POLYMESH_CLI={env}")
        p = Path(env)
        if p.is_file() and os.access(p, os.X_OK):
            return str(p.resolve()), searched
    hostd = resolve_hostd_bin()
    if hostd:
        beside = Path(hostd).parent
        # The Linux package keeps the engine family in usr/lib and hostd in usr/bin.
        for cand in (beside / _POLYMESH_BIN, beside.parent / "lib" / _POLYMESH_BIN):
            searched.append(str(cand))
            if cand.is_file() and os.access(cand, os.X_OK):
                return str(cand.resolve()), searched
    else:
        searched.append("<beside chudware-hostd> (no hostd binary resolved)")
    which = shutil.which(_POLYMESH_BIN)
    searched.append(f"PATH ({_POLYMESH_BIN})")
    if which:
        return which, searched
    return None, searched


def _box(value, arg: str) -> list:
    """A six-number axis-aligned box X0 Y0 Z0 X1 Y1 Z1, in the CLI's own units (metres)."""
    vals = require_list(value, arg, "six numbers: X0 Y0 Z0 X1 Y1 Z1 (metres)")
    if len(vals) != 6:
        raise ValueError(f"{arg} needs exactly 6 numbers (X0 Y0 Z0 X1 Y1 Z1), got {len(vals)}.")
    out = [_num(v, f"{arg}[{i}]", positive=False) for i, v in enumerate(vals)]
    for i in range(3):
        if out[i + 3] <= out[i]:
            raise ValueError(
                f"{arg} is degenerate on axis {'XYZ'[i]}: max ({out[i + 3]}) must exceed "
                f"min ({out[i]})."
            )
    return out


def _dir3(value, arg: str) -> list:
    """A three-number direction; zero length cannot orient a load."""
    vals = require_list(value, arg, "three numbers: DX DY DZ")
    if len(vals) != 3:
        raise ValueError(f"{arg} needs exactly 3 numbers (DX DY DZ), got {len(vals)}.")
    out = [_num(v, f"{arg}[{i}]", positive=False) for i, v in enumerate(vals)]
    if not any(out):
        raise ValueError(f"{arg} must not be the zero vector.")
    return out


def _num(value, arg: str, *, positive: bool = True) -> float:
    """A required finite scalar, named in the error — the CLI argv has no defaults."""
    if value is None:
        raise ValueError(f"{arg} is required for this action.")
    if isinstance(value, bool) or not isinstance(value, (int, float, str)):
        raise ValueError(f"{arg} must be a finite number, got {value!r}.")
    try:
        v = float(value)
    except ValueError:
        raise ValueError(f"{arg} must be a finite number, got {value!r}.") from None
    if v != v or v in (float("inf"), float("-inf")):
        raise ValueError(f"{arg} must be a finite number.")
    if positive and v <= 0.0:
        raise ValueError(f"{arg} must be > 0.")
    return v


def _fmt(v: float) -> str:
    """A plain decimal for argv — an exponent spelling ("2e+11") is not worth risking on
    someone else's argument parser when E is routinely 2e11 pascals. A value too small to
    render as a decimal keeps the exponent form rather than becoming a silent zero."""
    text = f"{v:.10g}"
    if "e" not in text and "E" not in text:
        return text
    plain = f"{v:.12f}".rstrip("0").rstrip(".")
    return plain if plain and float(plain) == float(text) else text


def _report_inputs(study, study_result, doc_id):
    from .cad_common import _doc, cb
    from services.deliverables.simulation_report import validate_result

    if isinstance(study, str):
        rows = cb.call("sim_study_list", {"doc_id": _doc(doc_id)}).get("studies", [])
        matches = [r for r in rows if study and study in (r.get("id"), r.get("name"))]
        if len(matches) != 1:
            raise ValueError("Identify exactly one stored study by id or name.")
        study = matches[0]
    setup = dict(require_mapping(study, "study", "a simulation setup with a type"))
    stored = setup.pop("results", None) or setup.pop("result", None)
    if study_result is None:
        if setup.get("stale"):
            raise ValueError("Re-run the study before reporting changed settings.")
        if setup.get("type") == "topology" and setup.get("runs"):
            run = setup["runs"][-1]
            # Use the run snapshot, never today's editor settings for yesterday's solve.
            setup = {key: setup.get(key) for key in ("id", "name", "type")}
            setup["settings"] = run.get("settings", {})
            stored = run.get("result")
        if isinstance(stored, dict):
            study_result = {key: setup[key] for key in ("n_dof", "n_elems", "n_nodes", "solver_notes",
                                                        "warnings", "hot_spots", "adapt") if key in setup}
            if not stored:
                raise ValueError("The study has no saved results.")
            study_result.update(stored)
            if result_version.is_old(study):
                said = study_result.get("warnings")
                study_result["warnings"] = [result_version.OLD_RESULT,
                                            *(said if isinstance(said, list) else [])]
    result = require_mapping(coerce_json_or_repr(study_result), "study_result",
                             "the finished simulation result")
    validate_result(result)
    if setup.get("id") and result.get("study_id") and result["study_id"] != setup["id"]:
        raise ValueError("The solver result belongs to a different study.")
    return setup, result


def register_sim_evidence_tools(mcp: FastMCP) -> None:
    """Release-evidence packets and the independent Polyhedral-FEA CLI cross-check."""

    @mcp.tool()
    def sim_probe(study: Union[dict, str], study_result: Optional[Union[dict, str]] = None,
                  doc_id: Optional[str] = None, series: Optional[int] = None,
                  samples: Optional[list] = None) -> str:
        """List solver curves, or read exact samples from one series (1-based).

        Pass a saved study id/name or a setup dict and full solver reply as for sim_report.
        Omit series and samples to list curves. Then supply a series number and 1 to 100
        sample numbers. No interpolation or extrapolation. For spatial VTU data use fea_probe.
        """
        try:
            from services.deliverables.simulation_report import result_plots

            setup, result = _report_inputs(study, study_result, doc_id)
            curves = list(result_plots(result))
            if not curves:
                raise ValueError("No graph series in this result. For spatial VTU samples use fea_probe.")
            reply = {"ok": True, "study_id": setup.get("id") or result.get("study_id")}
            if result_version.OLD_RESULT in (result.get("warnings") or []):
                reply["warnings"] = [result_version.OLD_RESULT]
            if series is None and samples is None:
                reply["series"] = [
                    {"series": i, "title": curve["title"], "x_label": curve["x_label"],
                     "y_label": curve["y_label"], "count": len(curve["x"])}
                    for i, curve in enumerate(curves, 1)]
            else:
                if type(series) is not int or not 1 <= series <= len(curves):
                    raise ValueError("Choose a listed series number.")
                curve = curves[series - 1]
                xs, ys = curve["x"], curve["y"]
                if (len(xs) != len(ys) or not isinstance(samples, list) or not 1 <= len(samples) <= 100
                        or any(type(i) is not int or not 1 <= i <= len(xs) for i in samples)):
                    raise ValueError("Supply 1 to 100 valid sample numbers for a paired series.")
                reply["samples"] = [
                    {"Series": curve["title"], "Sample": i,
                     curve["x_label"]: _num(xs[i-1], "x", positive=False),
                     curve["y_label"]: _num(ys[i-1], "y", positive=False)}
                    for i in samples]
            return _dumps(reply)
        except Exception as exc:
            return _err(exc)

    @mcp.tool()
    def sim_report(
        output_path: str,
        study: Union[dict, str],
        study_result: Optional[Union[dict, str]] = None,
        doc_id: Optional[str] = None,
        probes: Optional[list] = None,
        plots: Optional[list] = None,
        review: Optional[Union[dict, str]] = None,
    ) -> str:
        """Save a printable, offline HTML report for one finished simulation.

        Pass a stored study name/id (and doc_id), or the setup dict including type,
        name and boundary conditions together with the full solver/sim_results reply.
        Probes are rows of readings with unit-bearing column names, or the samples
        from fea_probe(points=...). Plots are optional additional series with title,
        x_label, y_label (include units) and paired numeric x and y lists. Known
        solver series are graphed automatically. Existing reports are archived.
        This is a review document, not release approval or a convergence check.

        review adds the record that a design review or NASA-STD-7009B asks for; {} prints it empty, to be
        filled in by hand. Text fields: intended_use, decision, consequence, influence, acceptance,
        setup_reasons, assumptions, validation, sensitivity, deviations, risk, analyst, reviews. Also
        inputs: [{input, value, source, scatter}], and levels: {factor: {achieved, needed, reason}}, 0 to 4,
        for data_pedigree, verification, validation, development_review, development_process, use,
        input_pedigree, uncertainty, robustness, use_review, use_process. Write only what the user or a
        document said. Leave the rest out: it prints as "Not given". Never invent a review, a source, a
        qualification or a level.
        """
        try:
            from services.deliverables.simulation_report import render
            path = Path(resolve_agent_path(output_path, "output_path"))
            if path.suffix.lower() != ".html" or path.is_dir():
                raise ValueError("output_path must name an .html file.")
            setup, result = _report_inputs(study, study_result, doc_id)
            samples = []
            for reading in probes or []:
                if not isinstance(reading, dict) or reading.get("ok") is False:
                    raise ValueError("Each probe must be a successful reading.")
                if "fields" in reading and "point_mm" in reading:
                    reading = {"Point (mm)": reading["point_mm"], **reading["fields"]}
                samples.append(reading)
            if review is not None:
                review = require_mapping(coerce_json_or_repr(review), "review", "the review record")
            rendered = render({"study": setup, "result": result, "probes": samples,
                               "plots": plots or [], "review": review})
            if not rendered["ok"]:
                return _dumps(rendered)
            path.parent.mkdir(parents=True, exist_ok=True)
            archived = archive_before_write([path])
            with path.open("x", encoding="utf-8") as out:
                out.write(rendered["html"])
            return _dumps({"ok": True, "path": str(path), "sha256": file_sha256(path),
                           "archive": archived})
        except Exception as exc:
            return _err(exc)

    @mcp.tool()
    def sim_evidence_packet(
        case_id: str,
        requirement_id: str,
        out_dir: str,
        study_result: Union[dict, str],
        geometry_path: str = "",
        material_source: str = "",
        load_rationale: str = "",
        notes: str = "",
        overwrite: bool = False,
    ) -> str:
        """Write ONE released-result evidence packet and pre-fill the runbook checklist.

        A solved number is not a released number: the runbook requires inputs, commands,
        logs, JSON/VTU, the convergence table, the hand calculation and the limitations to
        travel together. This writes that directory and tells you what is still missing.

        case_id : the load-case id, e.g. "WHEEL-RADIAL-3G". Also the packet's directory name.
        requirement_id : the requirement this case closes.
        out_dir : parent directory; the packet is written to <out_dir>/<case_id>/. A relative
                   path is project-root relative.
        study_result : the FULL result dict/JSON from run_fea_static / run_fea_adaptive /
                   run_fea_convergence / sim_results — pass it verbatim. Its "provenance",
                   "mesh_quality", "reactions", "vtu_path" and (for a convergence run)
                   "table" plus "released_leg" are what the checklist is scored against.
                   A convergence reply run with vtu_dir names the released leg's field in
                   released_leg.vtu_path, and that is the .vtu this packet hashes — so a
                   ladder no longer has to be re-solved once more just to have a field to
                   release.
        geometry_path : the exact STEP/geometry revision that was solved; sha256'd here. A
                   relative path is project-root relative.
        material_source : where E/nu/density/yield came from (registry row, datasheet, MMPDS
                   table) — a material with no source cannot be released.
        load_rationale : magnitude, direction, distribution and dynamic-factor justification.
        notes : limitations and what remains unverified.
        overwrite : DANGEROUS, default False. A packet folder that already holds a packet
                   is never written over: the existing inputs.json / result.json /
                   provenance.json / convergence.md / checklist.md / annotated render are
                   MOVED, as a set, into
                   <packet>/superseded_<YYYY-MM-DD>_<short-hash of the old result.json>/
                   before anything is written, the reply names that directory in
                   `archived_to`, and the new provenance.json records what it displaced in
                   `superseded_from` (old result sha256, engine build, when it was
                   written, and the previous archive so the lineage is walkable). Pass
                   True ONLY to replace a packet in place — nothing is archived then, and
                   the displaced run survives only as the `superseded_from` note.

        The stress and FoS checklist items quote the result's OWN reduction disclosure
        (summary.max_von_mises_reduction / max_von_mises_raw_mpa / min_fos_raw): the
        solver's reported peak excludes two element rings around ideal fixtures and reads
        the stress at the fixed face from outside them, so the .vtu can show a higher
        number there, and the packet says so instead of letting the reader assume the
        reported number is the field's maximum. A result carrying no reduction key
        predates the disclosure and is flagged as UNKNOWN rather than assumed unmasked.

        Writes inputs.json, result.json, provenance.json, checklist.md, convergence.md
        (when the result carries a table; its header cites result.json's sha256, which is
        what verify_packet checks the folder's mutual consistency against) and a copy of
        the annotated render when the result points at one. Returns {ok, packet_dir,
        files, unsatisfied_checklist, checklist, geometry_sha256, vtu_sha256,
        result_sha256, archived_to, superseded_from}. `unsatisfied_checklist` is the
        release gate: it is non-empty until a human closes the judgement items.
        `archived_to` is non-null exactly when this call displaced an earlier packet.
        """
        try:
            if not isinstance(case_id, str) or not case_id.strip():
                raise ValueError("case_id must be a non-empty load-case id.")
            case_id = case_id.strip()
            if any(sep in case_id for sep in ("/", "\\", os.sep)) or case_id in (".", ".."):
                raise ValueError(
                    f"case_id {case_id!r} must be a single directory name, not a path."
                )
            requirement_id = (requirement_id or "").strip()
            result = require_mapping(
                coerce_json_or_repr(study_result),
                "study_result",
                "the full result dict from a run_fea_* / sim_results call",
            )
            packet = _require_out_dir(out_dir, "out_dir") / case_id
            packet.mkdir(parents=True, exist_ok=True)

            # Everything the packet points AT is resolved before anything moves: a
            # geometry path, a .vtu or a render that lives in this folder would otherwise
            # be hashed after the archive had already renamed it away.
            geometry = (_sha256(resolve_agent_path(geometry_path, "geometry_path"))
                        if geometry_path else None)
            # A single solve names its field at the top level; a run_fea_convergence
            # reply names the RELEASED leg's field under released_leg (the ladder as a
            # whole has no single field, and the released number came from exactly one
            # leg). Either way the packet records the field its numbers came from.
            vtu_path = result.get("vtu_path")
            if not isinstance(vtu_path, str):
                released = result.get("released_leg")
                vtu_path = (
                    released.get("vtu_path") if isinstance(released, dict) else None
                )
            vtu = _sha256(vtu_path) if isinstance(vtu_path, str) else None
            rows = _convergence_table(result)
            image = _find_image(result)

            # Never overwrite: the previous packet moves aside, as a set, before the
            # first byte of this one is written.
            archive, superseded_from = _supersede_packet(packet, overwrite=bool(overwrite))
            if image and not Path(image).is_file():
                # The render WAS this folder's annotated_render.* — it went into the
                # archive with the rest of the old set, so copy it from there instead of
                # dropping the annotated view from the new packet.
                moved = (
                    Path(archive["archived_to"]) / Path(image).name if archive else None
                )
                image = str(moved) if moved and moved.is_file() else None

            files: list = []

            def write(name: str, text: str) -> None:
                (packet / name).write_text(text, encoding="utf-8")
                files.append(name)

            write(
                "inputs.json",
                json.dumps(
                    {
                        "case_id": case_id,
                        "requirement_id": requirement_id,
                        "created_utc": _utc_now(),
                        "geometry": geometry,
                        "geometry_path_arg": geometry_path or None,
                        "material": result.get("material"),
                        "material_source": material_source or None,
                        "load_rationale": load_rationale or None,
                        "notes": notes or None,
                        "doc_id": result.get("doc_id"),
                        "monitor": result.get("monitor"),
                        "tol_pct": result.get("tol_pct"),
                    },
                    indent=2,
                ),
            )
            write("result.json", json.dumps(result, indent=2))
            result_sha256 = file_sha256(packet / "result.json")
            write(
                "provenance.json",
                json.dumps(
                    {
                        "case_id": case_id,
                        "packet_written_utc": _utc_now(),
                        "solver_provenance": result.get("provenance"),
                        "mesh_quality": result.get("mesh_quality"),
                        "reactions": result.get("reactions"),
                        "geometry_sha256": geometry,
                        "vtu_sha256": vtu,
                        "result_sha256": result_sha256,
                        "superseded_from": superseded_from,
                    },
                    indent=2,
                ),
            )
            if rows:
                write(
                    "convergence.md",
                    _convergence_md(case_id, result, rows, result_sha256),
                )
            if image:
                dest = packet / f"annotated_render{Path(image).suffix.lower()}"
                shutil.copyfile(image, dest)
                files.append(dest.name)

            state = _checklist_state(
                case_id=case_id,
                requirement_id=requirement_id,
                result=result,
                geometry=geometry,
                vtu=vtu,
                material_source=(material_source or "").strip(),
                load_rationale=(load_rationale or "").strip(),
                notes=(notes or "").strip(),
                image=image,
                rows=rows,
                artifacts=list(files),
            )
            write("checklist.md", _checklist_md(case_id, requirement_id, state))

            unsatisfied = [row["item"] for row in state if not row["auto_satisfied"]]
            note = (
                f"{len(unsatisfied)} of {len(state)} checklist items are NOT closed "
                "by the packet itself — they are judgement calls (locations, "
                "singularity assessment, allowable, hand calculation) and must be "
                "written into checklist.md before release."
            )
            if archive:
                note = (
                    f"the packet already in this folder was moved to "
                    f"{archive['archived_to']} before writing; provenance.json records it "
                    f"as superseded_from. {note}"
                )
            elif superseded_from:
                note = (
                    "overwrite=True REPLACED the packet already in this folder in place; "
                    "only provenance.json's superseded_from now names the displaced run. "
                    + note
                )
            return _dumps(
                {
                    "ok": True,
                    "packet_dir": str(packet.resolve()),
                    "files": sorted(files),
                    "checklist": state,
                    "unsatisfied_checklist": unsatisfied,
                    "geometry_sha256": geometry["sha256"] if geometry else None,
                    "vtu_sha256": vtu["sha256"] if vtu else None,
                    "result_sha256": result_sha256,
                    "archived_to": archive["archived_to"] if archive else None,
                    "superseded_from": superseded_from,
                    "note": note,
                }
            )
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def verify_packet(folder: str) -> str:
        """Check ONE evidence-packet folder for mutual consistency BEFORE citing it.

        A packet is a set of files that must describe the same run. This reads the folder
        and reports whether they do — nothing is re-solved and no number is re-derived;
        the only question answered is the one a reader has before quoting the packet.

        folder : path to a packet directory (the `packet_dir` sim_evidence_packet
                   returned, i.e. <out_dir>/<case_id>/). A relative path is project-root
                   relative.

        Checks, each returned as {check, ok, detail, severity}:
          core_files_readable         result/inputs/provenance present and parse
          case_id_agrees              inputs.json and provenance.json name the same case
          input_hash_agrees           the SAME geometry sha256 in both, and one exists
          engine_build_id_agrees      result.json's provenance and provenance.json's
                                      solver_provenance name the same engine build
          provenance_cites_this_result / convergence_cites_this_result
                                      provenance.json's result_sha256 and convergence.md's
                                      cited result_sha256 both equal the CURRENT sha256 of
                                      result.json — this is what catches a folder where one
                                      file was replaced and the others were not
          convergence_evidence_present  no table: adaptive convergence must be in the result
          reduction_fields_present    summary carries max_von_mises_reduction /
                                      max_von_mises_raw_mpa / min_fos_raw, so the reader
                                      knows whether the reported peak is fixture-masked
          vtu_matches_provenance      the recorded .vtu still exists and still hashes the same
          checklist_is_the_runbook_list  all 16 runbook items are present verbatim

        Returns {ok, consistent, packet_dir, files, checks, problems, unverifiable,
        open_checklist_items, superseded_from, archives}. Two distinct failures:
          `problems` (reason "packet_inconsistent") — files CONTRADICT each other or
            required evidence is absent. Do not cite the packet.
          `unverifiable` (reason "packet_unverifiable") — the packet predates the
            result-hash stamp, so a single-file swap can neither be shown nor ruled out.
            Re-run sim_evidence_packet on the same study_result: it archives this packet
            and stamps the replacement.
        `ok` is true only when neither list has entries. `consistent` is true when
        `problems` is empty, whatever `unverifiable` says. Open checklist items are
        reported but never fail the check — they are the human release gate, not a
        consistency defect. `archives` lists the folder's superseded_* directories
        (previous runs of this case) and `superseded_from` is what the current
        provenance.json says it displaced.
        """
        try:
            packet = Path(resolve_agent_path(folder, "folder"))
            if not packet.is_dir():
                return _dumps(
                    {
                        "ok": False,
                        "reason": "packet_not_found",
                        "packet_dir": str(packet),
                        "error": f"{str(packet)!r} is not a directory.",
                    }
                )
            checks = _packet_checks(packet)
            problems = [
                f"{row['check']}: {row['detail']}"
                for row in checks
                if not row["ok"] and row["severity"] != "unrecorded"
            ]
            unverifiable = [
                f"{row['check']}: {row['detail']}"
                for row in checks
                if not row["ok"] and row["severity"] == "unrecorded"
            ]
            prov, _ = _read_packet_json(packet / "provenance.json")
            checklist = packet / "checklist.md"
            open_items = (
                [
                    line.split("] ", 1)[1].strip()
                    for line in checklist.read_text(
                        encoding="utf-8", errors="replace"
                    ).splitlines()
                    if line.startswith("- [ ] ")
                ]
                if checklist.is_file()
                else []
            )
            consistent = not problems
            out = {
                "ok": consistent and not unverifiable,
                "consistent": consistent,
                "packet_dir": str(packet.resolve()),
                "files": sorted(p.name for p in packet.iterdir() if p.is_file()),
                "checks": checks,
                "problems": problems,
                "unverifiable": unverifiable,
                "open_checklist_items": open_items,
                "superseded_from": (prov or {}).get("superseded_from")
                if isinstance(prov, dict)
                else None,
                "archives": sorted(
                    p.name
                    for p in packet.iterdir()
                    if p.is_dir() and p.name.startswith(SUPERSEDED_PREFIX)
                ),
            }
            if problems:
                out["reason"] = "packet_inconsistent"
                out["note"] = (
                    f"{len(problems)} consistency check(s) FAILED — do not cite this "
                    "packet until they are resolved; a packet whose files describe "
                    "different runs is not evidence."
                )
            elif unverifiable:
                out["reason"] = "packet_unverifiable"
                out["note"] = (
                    f"nothing contradicts, but {len(unverifiable)} check(s) have nothing "
                    "to compare against: this packet predates the result-hash stamp, so a "
                    "swapped file cannot be ruled out. Re-run sim_evidence_packet with the "
                    "same study_result — it archives this packet and stamps the new one."
                )
            elif open_items:
                out["note"] = (
                    f"the files agree, but {len(open_items)} checklist item(s) are still "
                    "open (judgement calls) — those are the release gate, not this check."
                )
            return _dumps(out)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def polymesh_cli(
        action: str,
        step_path: str,
        out_dir: str,
        h_m: Optional[float] = None,
        fix_box: Optional[Union[list, str]] = None,
        load_box: Optional[Union[list, str]] = None,
        load_dir: Optional[Union[list, str]] = None,
        force_n: Optional[float] = None,
        E_pa: Optional[float] = None,
        nu: Optional[float] = None,
        adapt: int = 0,
        eta_target: Optional[float] = None,
        max_mem_gb: Optional[float] = None,
        max_dof: Optional[int] = None,
        max_elems: Optional[int] = None,
        model_units: str = "mm",
        extra_args: Optional[Union[list, str]] = None,
        timeout_s: Optional[float] = None,
        overwrite: bool = False,
    ) -> str:
        """Run the Polyhedral-FEA CLI directly — the runbook's INDEPENDENT cross-check lane.

        The engine's run_fea_* tools call the same mesher in-process. This shells out to the
        standalone `polymesh` binary with explicitly stated boxes/loads instead, so a
        critical case can be re-solved outside the engine path and the two answers compared
        (step 11: explain differences, never average them).

        action : "check"  — geometry validity of step_path (no BCs needed)
                 "mesh"   — graded BC-aware mesh -> <out_dir>/<case>_mesh.vtu
                 "solve"  — linear static (optionally adaptive) -> <case>_result.vtu
                 "diag"   — setup diagnostics as JSON -> <case>_diag.json (parsed back into
                            the reply's "json" field)
        step_path : path to the exact STEP revision, or a .step+ file: its saved geometry
                   is written to <out_dir>/<case>_input.step and used. A relative path is
                   project-root relative.
        model_units : units the STEP file itself is written in — "mm" (default; every
                   Chudware export) or "m". With "mm" the CLI is invoked with
                   `--scale 0.001`, which converts the loaded geometry to metres BEFORE
                   any check/mesh/solve/diag work. So EVERY value you pass here is
                   METRES in that scaled frame: h_m, fix_box and load_box are metres,
                   i.e. the model's mm coordinates divided by 1000. force_n is newtons;
                   E_pa is PASCALS, not MPa. Pass model_units="m" only for a STEP that
                   is already metre-based; then no scaling is applied.
        out_dir : output directory (a relative path is project-root relative); its own
                   basename is the artifact prefix, so
                   .../Simulation_Output/WHEEL-RADIAL writes WHEEL-RADIAL_mesh.vtu etc.
        h_m : characteristic element size in metres (required except for "check").
        fix_box / load_box : six numbers X0 Y0 Z0 X1 Y1 Z1 (metres, scaled frame)
                   selecting the fixed and loaded regions. FREEZE these before running —
                   the runbook forbids running the template with unfrozen boxes.
        load_dir : DX DY DZ load direction ("solve"/"diag").
        force_n : total applied force in newtons ("solve"/"diag").
        E_pa / nu : Young's modulus in PASCALS and Poisson's ratio ("solve").
        adapt : adaptive pass count ("solve"); 0 leaves the flag off.
        eta_target : adaptive error target ("solve"); requires adapt > 0.
        max_mem_gb / max_dof : solver ceilings ("solve"). max_mem_gb defaults to this
                   machine's per-tool memory budget (a share of its memory, or of the
                   container's limit) and may not exceed it.
        max_elems : element-count ceiling passed as --max-elems. Unset, it is the CLI's
                   589824 or, if smaller, what the memory budget can hold; a value the
                   budget cannot hold is refused before anything runs. Size h_m for the
                   part: a 4 mm plate does not need a 1.5 mm element.
        extra_args : additional argv strings appended verbatim.
        timeout_s : kill the run after this many seconds; unset, it runs to the end. A
                   long run replies with a job_id (wait_job / sim_cancel).
        overwrite : DANGEROUS, default False. The artifacts of a previous run of this
                   action in the same out_dir (`<case>_result.vtu` / `<case>_mesh.vtu` /
                   `<case>_diag.json` and `<action>.log`) are MOVED into
                   `<out_dir>/superseded_<YYYY-MM-DD>_<short-hash>/` before the CLI is
                   launched, and the reply names that directory in `archived_to`. A
                   cross-check field is evidence too, and out_dir is usually the case's
                   packet folder. Pass True only to overwrite them in place.

        The CLI runs as the process the system's out-of-memory killer takes first, so an
        oversized mesh ends the tool (reported as killed for memory), not the session.

        Returns {ok, argv, exit_code, outputs, json, log_path, archived_to}. stdout+stderr
        always land in <out_dir>/<action>.log. With no binary anywhere it refuses with
        {ok:false, reason:"polymesh_cli_unavailable", searched:[...]} — an absent
        cross-check solver is a SKIP to be reported, never a passed cross-check. Nothing
        is archived on that refusal: a run that never starts displaces nothing.
        """
        try:
            action = (action or "").strip().lower()
            if action not in _POLYMESH_ACTIONS:
                raise ValueError(
                    f"action must be one of {list(_POLYMESH_ACTIONS)}, got {action!r}."
                )
            step = Path(resolve_agent_path(step_path or "", "step_path"))
            if not step.is_file():
                raise ValueError(f"step_path does not exist: {str(step)!r}")
            out = _require_out_dir(out_dir, "out_dir")
            prefix = out / out.name

            cli, searched = _resolve_polymesh_cli()
            if not cli:
                return _dumps(
                    {
                        "ok": False,
                        "reason": "polymesh_cli_unavailable",
                        "searched": searched,
                        "error": (
                            "no polymesh CLI binary found. Set CHUDWARE_POLYMESH_CLI to it, "
                            "or build the core with Polyhedral-FEA staged beside "
                            "chudware-hostd. This lane is the independent cross-check: "
                            "without it, report the cross-check as NOT performed."
                        ),
                    }
                )

            extra = (
                []
                if extra_args is None
                else [
                    str(a)
                    for a in require_list(extra_args, "extra_args", "a list of argv strings")
                ]
            )
            units = (model_units or "").strip().lower()
            if units not in ("mm", "m"):
                raise ValueError(f'model_units must be "mm" or "m", got {model_units!r}.')
            if zipfile.is_zipfile(step):  # a native .step+ carries its geometry as STEP
                with zipfile.ZipFile(step) as package:
                    if "geometry.step" not in package.namelist():
                        raise ValueError(f"{step.name} holds no saved geometry; rebuild and save "
                                         "it, or export a .step file.")
                    geometry = read_member(package, "geometry.step", 256 << 20)
                    step = Path(f"{prefix}_input.step")
                    step.write_bytes(geometry)
            argv = [cli, action, str(step)]
            if units == "mm":
                # The STEP is millimetre-based; scale it to metres before any work so
                # h_m / fix_box / load_box are genuinely metres.
                argv += ["--scale", "0.001"]
            outputs: list = []
            budget = child_memory.memory_budget_bytes()
            if action != "check":
                argv += ["--mesher", "graded", "-h", _fmt(_num(h_m, "h_m"))]
                if max_elems is not None:
                    if (
                        isinstance(max_elems, bool)
                        or not isinstance(max_elems, int)
                        or max_elems <= 0
                    ):
                        raise ValueError("max_elems must be a positive integer.")
                ceiling = _polymesh_element_ceiling(action, max_elems, budget)
                if ceiling is not None:
                    argv += ["--max-elems", str(ceiling)]
            if action == "mesh":
                argv.append("--bc-grade")
            if action != "check":
                argv += ["--fix-box"] + [_fmt(v) for v in _box(fix_box, "fix_box")]
                argv += ["--load-box"] + [_fmt(v) for v in _box(load_box, "load_box")]
            if action == "solve":
                if isinstance(adapt, bool) or not isinstance(adapt, int) or adapt < 0:
                    raise ValueError("adapt must be a non-negative integer pass count.")
                if adapt:
                    argv += ["--adapt", str(adapt)]
                    if eta_target is not None:
                        argv += ["--eta-target", _fmt(_num(eta_target, "eta_target"))]
                elif eta_target is not None:
                    raise ValueError("eta_target only applies with adapt > 0.")
                argv += ["-E", _fmt(_num(E_pa, "E_pa"))]
                poisson = _num(nu, "nu", positive=False)
                if not -1.0 < poisson < 0.5:
                    raise ValueError("nu must lie in (-1, 0.5).")
                argv += ["-nu", _fmt(poisson)]
            if action in ("solve", "diag"):
                argv += ["--load-dir"] + [_fmt(v) for v in _dir3(load_dir, "load_dir")]
                argv += ["--force", _fmt(_num(force_n, "force_n"))]
            if action == "solve":
                mem_gb = _polymesh_mem_gb(max_mem_gb, budget)
                if mem_gb is not None:
                    argv += ["--max-mem", _fmt(mem_gb)]
                if max_dof is not None:
                    if isinstance(max_dof, bool) or not isinstance(max_dof, int) or max_dof <= 0:
                        raise ValueError("max_dof must be a positive integer.")
                    argv += ["--max-dof", str(max_dof)]
                target = f"{prefix}_result.vtu"
                argv += ["-o", target]
                outputs.append(target)
            elif action == "mesh":
                target = f"{prefix}_mesh.vtu"
                argv += ["-o", target]
                outputs.append(target)
            elif action == "diag":
                target = f"{prefix}_diag.json"
                argv += ["--json", target]
                outputs.append(target)
            argv += extra

            log_path = out / f"{action}.log"
            # A re-run of the cross-check must not truncate the previous one. Done after
            # the binary resolved and the argv validated, so a refused call moves nothing.
            archive = (
                None
                if overwrite
                else archive_before_write(
                    [*outputs, str(log_path)],
                    anchor=out,
                    hash_source=outputs[0] if outputs else None,
                )
            )
            limit = None if timeout_s is None else _num(timeout_s, "timeout_s")
            progress: dict = {}

            def _run() -> dict:
                proc = subprocess.Popen(
                    child_memory.disposable_argv(argv),
                    stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                    encoding="utf-8", errors="replace",
                    cwd=str(out),
                )
                progress["solver_pid"] = proc.pid  # sim_cancel ends this process
                timed_out = False
                try:
                    stdout, stderr = proc.communicate(timeout=limit)
                except subprocess.TimeoutExpired:
                    timed_out = True
                    proc.kill()
                    stdout, stderr = proc.communicate()
                finally:
                    progress.pop("solver_pid", None)
                exit_code = None if timed_out else proc.returncode
                captured = (stdout or "") + (stderr or "")
                log_path.write_text(
                    f"$ {' '.join(argv)}\n\n{captured}"
                    + ("\n\n*** TIMEOUT after "
                       f"{limit:.0f}s — the process was killed ***\n" if timed_out else ""),
                    encoding="utf-8",
                )
                written = [p for p in outputs if Path(p).is_file()]
                parsed = None
                if action == "diag" and written:
                    try:
                        parsed = json.loads(Path(written[0]).read_text(encoding="utf-8"))
                    except (OSError, ValueError) as exc:
                        parsed = {"parse_error": str(exc)}
                reply = {
                    "ok": (not timed_out) and exit_code == 0 and len(written) == len(outputs),
                    "action": action,
                    "cli": cli,
                    "argv": argv,
                    "exit_code": exit_code,
                    "outputs": written,
                    "log_path": str(log_path),
                    "archived_to": archive["archived_to"] if archive else None,
                    "tail": captured[-2000:],
                }
                if parsed is not None:
                    reply["json"] = parsed
                if timed_out:
                    reply["error"] = (
                        f"polymesh {action} exceeded timeout_s={limit:.0f} and was killed; "
                        "coarsen h_m, lower --adapt, or raise timeout_s."
                    )
                elif progress.get("cancelled"):
                    reply["error"] = f"polymesh {action} was cancelled; the cross-check did NOT run."
                elif child_memory.killed_for_memory(exit_code):
                    reply["reason"] = "out_of_memory"
                    reply["error"] = (
                        f"polymesh {action} was killed by the system, almost certainly for "
                        f"running out of memory{_budget_note(budget)}. The mesh at "
                        f"h_m={h_m} is too large for this machine: coarsen "
                        "h_m (halving it multiplies the element count 4-8x) or lower max_elems. "
                        "The cross-check did NOT run."
                    )
                elif exit_code != 0:
                    reply["error"] = (
                        f"polymesh {action} exited {exit_code}; see {log_path} — the "
                        "cross-check did NOT run."
                    )
                elif len(written) != len(outputs):
                    missing = [p for p in outputs if p not in written]
                    reply["error"] = (
                        f"polymesh {action} reported success but did not write {missing}; "
                        "refusing to report an artifact that does not exist."
                    )
                return reply

            return _dumps(_solve_sync_or_handoff("polymesh_cli", _run, progress))
        except Exception as e:  # noqa: BLE001
            return _err(e)
