"""IP-18 regen-diagnosis MCP surface — the callable backend seam for rebuild-failure repair.

When a parametric document fails to rebuild, ``diagnose_failed_document`` runs the IP-18
diagnosis (``services.agent.regen_diagnosis``), verifies the proposed fix against the live core
when present, and returns a fix-preview card (``services.agent.regen_card``). The model call
is logged as an IP-18 correction trace via the agent LoggingProvider.

The model step is one tool-free completion through the OMP runtime
(``providers.omp_provider.helper_provider``); an explicit offline/local-only
configuration binds an offline-safe provider instead. When the step cannot run, the card
still carries the detected failures and the runtime's reason.

This is the shared surface the copilot / orchestrator call on a rebuild-failure event.
LIVE: ``add_features`` never calls this module on a rebuild failure (it attaches only the
model-free ``structural_findings``); a model-proposed fix happens only on an explicit
``regen_diagnose`` call. ``regen_resolve`` records the user's accept/edit/reject as an ``ai_artifact_action``
correction trace. When no caller-supplied event sink exists (the MCP tool path), events are
journaled to ``CACHE/telemetry/events.jsonl`` (the spec_sheet_matcher precedent) so the
"every LLM call is flywheel-logged" guarantee stays real.
"""
from __future__ import annotations

import json
from typing import Callable, Optional

from services.agent.omp_host import HelperCompletionError
from services.agent.providers.base import ProviderUnreachable
from services.agent.regen_diagnosis import detect_failures, diagnostic_failures


def _journal_sink() -> Callable[[dict], None]:
    """Durable default event sink: append each telemetry event to the journal.

    Mirrors engine/spec_sheet_matcher._make_journal_sink — used when no caller-supplied
    sink exists (the MCP tool path), so IP-18 correction traces persist instead of being
    dropped. Failures are swallowed; telemetry must never break a call.
    """
    def _sink(event: dict) -> None:
        try:
            from services import paths
            out = paths.CACHE / "telemetry" / "events.jsonl"
            out.parent.mkdir(parents=True, exist_ok=True)
            with out.open("a", encoding="utf-8") as fh:
                fh.write(json.dumps(event, ensure_ascii=False, default=str) + "\n")
        except Exception:  # noqa: BLE001
            pass
    return _sink


def _resolve_provider(cancel: Optional[Callable[[], bool]] = None):
    """The helper provider for the fixer's model step (see ``helper_provider``)."""
    from services.agent.providers.omp_provider import helper_provider
    return helper_provider("fixer", cancel=cancel)


def _verify(document: dict, diagnosis, reference_document: Optional[dict]):
    """A successful rebuild alone or structural fixture scan cannot establish geometry."""
    from services.agent.regen_verify import make_live_verifier, rebuild_only, verify_live

    claimed = diagnosis.n_applied > 0
    opener, compare_fn = make_live_verifier()
    if opener is None:
        return None, {"mode": "fixture", "anomaly_gone": not detect_failures(
            diagnosis.fixed_document), "reason": "native geometry verification unavailable"}
    if reference_document is not None:
        score, _, detail = verify_live(diagnosis.fixed_document, claimed, reference_document,
                                       opener=opener, compare_fn=compare_fn)
        source = document.get("tree", document)
        fixed = diagnosis.fixed_document.get("tree", diagnosis.fixed_document)
        source_ids = {f.get("id") for f in source.get("features", []) if isinstance(f, dict)}
        fixed_ids = {f.get("id") for f in fixed.get("features", []) if isinstance(f, dict)}
        removed = sorted(str(fid) for fid in source_ids - fixed_ids if fid)
        if removed:
            detail["removed_features"] = removed
            detail["verdict"] = "fail"
            return 0.0, detail
        return (None if detail.get("verdict") == "error" else score), detail
    detail = rebuild_only(diagnosis.fixed_document, opener=opener)
    detail["reason"] = "no pre-failure reference geometry available for comparison"
    return (0.0 if not claimed or not detail["rebuilt"] else None), detail


def _no_llm_result(document: dict, reason: str) -> dict:
    """The honest ``ok=False`` card: no model was consulted, but the failures still are.

    ``detect_failures`` is pure analysis, so a missing or unreachable provider costs the
    caller the PROPOSED FIX, not the diagnosis. Returning the failure list keeps the tool
    useful and gives an agent something concrete to act on.
    """
    return {
        "ok": False,
        "reason": reason,
        "failures": [f.to_dict() for f in diagnostic_failures(document)],
    }


def diagnose_failed_document(document: dict, *, provider=None,
                             reference_document: Optional[dict] = None,
                             engine_error: Optional[str] = None,
                             on_event=None, consent_fn=None, verify: bool = True,
                             cancel: Optional[Callable[[], bool]] = None) -> dict:
    """Diagnose a failed-rebuild ``document`` and return a fix-preview card.

    ``document`` is a full aicad.part/1 doc or a ``{revision, tree, owner_map}`` wrapper.
    ``reference_document`` (optional) is the last known-good revision, enabling the compare_parts
    drift check. ``provider`` defaults to the helper provider (OMP runtime online, the
    bound offline-safe provider offline); ``cancel`` stops its model step. When the model step
    cannot be set up or does not answer, the tool returns ``ok=False`` with the detected
    failures (still useful) and the reason, rather than guessing.
    """
    prov = provider
    if prov is None:
        try:
            prov = _resolve_provider(cancel)
        except Exception as e:  # noqa: BLE001 -- offline refusal / role resolution is result data
            return _no_llm_result(
                document, f"no model available for regen diagnosis: {type(e).__name__}: {e}")
    if on_event is None:
        # No caller sink (the MCP tool path) -> journal the IP-18 correction trace
        # to CACHE/telemetry/events.jsonl instead of dropping it on the floor.
        on_event = _journal_sink()

    from services.agent.regen_diagnosis import diagnose
    from services.agent.regen_card import build_fix_preview

    try:
        d = diagnose(document, prov, engine_error=engine_error,
                     on_event=on_event, consent_fn=consent_fn)
    except ProviderUnreachable as e:
        # A configured-but-down endpoint (typically a local LM Studio that is not
        # running) must not turn a diagnosis into a crash: failure DETECTION needs no
        # model, so hand back the same honest card the no-provider path returns.
        return _no_llm_result(document, f"provider unreachable: {e}")
    except HelperCompletionError as e:
        # The runtime's own reason: cancelled, over budget, model rejected, provider error.
        return _no_llm_result(document, f"model step failed: {e}")
    score, detail = _verify(document, d, reference_document) if verify else (None, {})
    card = build_fix_preview(document, d, verifier_score=score, verifier_detail=detail)
    return {"ok": True, "artifact_id": d.artifact_id, "card": card}


def _rebuilt_cleanly(rebuilt: dict) -> bool:
    """Whether a ``doc_rebuild`` reply leaves nothing to repair, not even a warning."""
    rebuild = rebuilt.get("rebuild", rebuilt)
    rows = rebuild.get("feature_status")
    if not rows or any(not row.get("ok") or row.get("warning") for row in rows):
        return False
    if (rebuilt.get("equation_errors") or rebuilt.get("warnings")
            or (rebuilt.get("model_history") or {}).get("findings")):
        return False
    if "components" not in rebuild:
        return rebuild.get("ok") is True
    return bool(rebuild.get("complete") and rebuild.get("converged")
                and not rebuild.get("over_defined")
                and (rebuild.get("doc_status") or {}).get("mates") == "ok"
                and all(c.get("ok") and not c.get("dangling_refs") for c in rebuild["components"]))


def register_regen_tools(mcp) -> None:
    """Register the ``regen_diagnose`` MCP tool onto *mcp* (append-only, IP-18)."""

    @mcp.tool()
    def regen_diagnose(document_json: str = "", reference_json: str = "",
                       engine_error: str = "", doc_id: Optional[str] = None) -> str:
        """Diagnose a document that FAILED TO REBUILD and return a fix-preview card the user can
        accept/edit/reject.

        Pass doc_id to inspect an open document, or document_json for a supplied failed
        document (not both). reference_json optionally supplies the last known-good revision
        for geometry comparison. engine_error adds native failure context.

        Returns a JSON card: ``{ok, artifact_id, card:{diagnosis, fix_ops, changes, semantic_diff,
        verifier, actions}}``. The fix ops are editable doc-ops (R1 parity). The call is logged as
        an IP-18 correction trace. ``ok=false`` (with the detected failures and the reason) when
        the model step is unavailable or fails. ``card=null`` with a ``reason`` when the open
        document rebuilds without a failure or warning: there is nothing to fix, so no model is
        called. reference_json or engine_error asks the model anyway.
        """
        if bool(document_json.strip()) == bool(doc_id):
            return json.dumps({"ok": False, "error": "Pass exactly one of doc_id or document_json."})
        try:
            if doc_id:
                from services.mcp import core_bridge as cb
                cb.lease_document(doc_id)
                document = cb.call("doc_tree", {"doc_id": doc_id})
                rebuilt = cb.call("doc_rebuild", {"doc_id": doc_id})
                document["rebuild"] = rebuilt.get("rebuild", rebuilt)
                if (not engine_error and not reference_json.strip() and _rebuilt_cleanly(rebuilt)
                        and not diagnostic_failures(document)):
                    return json.dumps({
                        "ok": True, "card": None, "failures": [],
                        "reason": "the document rebuilds without a failure or warning; "
                                  "no model was called"})
            else:
                document = json.loads(document_json)
            if not isinstance(document, dict):
                raise ValueError("document must be a JSON object")
        except Exception as e:
            return json.dumps({"ok": False, "error": str(e)})
        reference = None
        if reference_json.strip():
            try:
                reference = json.loads(reference_json)
            except json.JSONDecodeError as e:
                return json.dumps({"ok": False, "error": f"reference_json: invalid JSON — {e}"})
        result = diagnose_failed_document(
            document, reference_document=reference, engine_error=engine_error or None)
        return json.dumps(result, default=str)

    @mcp.tool()
    def regen_resolve(card_json: str, action: str, edit_ops_json: str = "",
                      note: str = "") -> str:
        """Record the user's/agent's verdict on a regen fix-preview card: accept, edit, or reject.

        ``card_json``: the ``card`` object from ``regen_diagnose``.
        ``action``: ``"accept"`` | ``"edit"`` |
        ``"reject"``. ``edit_ops_json`` (edit only): the amended fix-ops JSON array, re-applied
        to the ORIGINAL corrupted document.

        Emits the ``ai_artifact_action`` correction trace (journaled to the telemetry
        events log, correlated to the diagnosis's IP-18 artifact and carrying its verifier
        score). Returns ``{ok, action, document}`` — ``document`` is the fixed doc to load on
        accept/edit (null on reject, or when the card carries no document handles).
        """
        try:
            card = json.loads(card_json)
        except json.JSONDecodeError as e:
            return json.dumps({"ok": False, "error": f"card_json: invalid JSON — {e}"})
        if not isinstance(card, dict) or card.get("kind") != "fix_preview_card":
            return json.dumps({"ok": False,
                               "error": "card_json must be a fix_preview_card object"})
        edit_ops = None
        if edit_ops_json.strip():
            try:
                edit_ops = json.loads(edit_ops_json)
            except json.JSONDecodeError as e:
                return json.dumps({"ok": False, "error": f"edit_ops_json: invalid JSON — {e}"})
        from services.agent.regen_card import ACCEPT, EDIT, REJECT, resolve
        if action not in (ACCEPT, EDIT, REJECT):
            return json.dumps({"ok": False,
                               "error": f"action must be one of {(ACCEPT, EDIT, REJECT)}"})
        try:
            from services.agent.config import consent_tier, load_config
            consent = consent_tier(load_config())
        except Exception:  # noqa: BLE001
            consent = "meta"
        doc = resolve(card, action, _journal_sink(), edit_ops=edit_ops,
                      consent=consent, note=note)
        return json.dumps({"ok": True, "action": action, "document": doc}, default=str)
