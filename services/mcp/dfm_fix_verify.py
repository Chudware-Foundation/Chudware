"""Verify proposed operations on a private detached document, never on the source."""
from __future__ import annotations

import time

from services.mcp import core_bridge as cb
from services.mcp.dfm_common import ShadowSource, num

# What one check may spend trying fixes. A trial is a full rebuild and often a remeasurement,
# several seconds each on a filleted part; the findings must not wait on all of them.
FIX_TRIALS_S = 60.0


class FixTrials:
    """The fix trials of one check on one document. They share a time limit, and the
    unchanged document is saved once, and measured once per check, rather than per trial."""

    def __init__(self, doc_id, seconds=FIX_TRIALS_S):
        self.doc_id = doc_id
        self._seconds = seconds
        self._spent = 0.0
        self._source = {}
        self.saved = {}

    def builds(self, batches):
        """Whether each list of ops builds on its own: one ``verify_fix_ops`` result each,
        without measurements."""
        if self._spent >= self._seconds:
            return [_result(self._late()) for _ in batches]
        started = time.monotonic()
        try:
            return _dry_runs(self.doc_id, batches, self._seconds - self._spent)
        finally:
            self._spent += time.monotonic() - started

    def _late(self):
        return ("Not tried: this check already spent "
                f"{self._spent:.0f} s trying fixes. Name this check alone in "
                "dfm_check(checks=[...]) to try it.")

    def verify(self, ops, measure, key=None):
        """``verify_fix_ops``; ``key`` names what ``measure`` measures on the source."""
        if self._spent >= self._seconds:
            return _result(self._late())
        started = time.monotonic()
        try:
            return verify_fix_ops(self.doc_id, ops, measure, self._source.setdefault(key, {}),
                                  self.saved)
        finally:
            self._spent += time.monotonic() - started


def _result(error=None):
    return {"builds": None, "before": None, "after": None,
            "side_effects": {"volume_delta_mm3": None, "failed_features": [],
                             "fit_and_clearance": "not_evaluated",
                             "assembly_interference": "not_evaluated"}, "error": error}


def _dry_runs(doc_id, batches, seconds):
    """Whether each list of ops builds, from the engine's dry runs: no copy to open, mesh or
    measure, and several at once."""
    if not batches:
        return []
    try:
        revision = (cb.call("doc_tree", {"doc_id": doc_id}) or {}).get("revision")
        runs = cb.call("doc_dry_run_ops", {"doc_id": doc_id, "batches": batches,
                                           "budget_ms": max(1, int(seconds * 1000))})["results"]
    except Exception as exc:  # noqa: BLE001 -- a trial that did not run proves nothing
        return [_result(str(exc)) for _ in batches]
    return [_dry_run(doc_id, ops, revision, dry) for ops, dry in zip(batches, runs)]


def _dry_run(doc_id, ops, revision, dry):
    result = _result()
    try:
        if dry.get("skipped") == "isolation_unavailable":  # Windows
            dry = cb.call("doc_dry_run_ops", {"doc_id": doc_id, "ops": ops}) or {}
        rebuild = dry.get("rebuild") or {}
        statuses = rebuild.get("feature_status") or []
        failed = [s for s in statuses if s.get("ok") is False or s.get("rolled_back") is True]
        result["side_effects"].update(failed_features=failed, feature_status=statuses)
        if dry.get("skipped"):
            result["error"] = dry.get("error")
        elif revision is None or dry.get("source_revision", revision) != revision:
            result["error"] = "Source revision changed during verification"
        else:
            result["builds"] = bool(dry.get("ok") and rebuild.get("ok") and statuses and not failed)
            if not result["builds"]:
                result["error"] = (next((s["error"] for s in failed if s.get("error")), None)
                                   or dry.get("error") or "The dry run returned no feature status")
    except Exception as exc:  # noqa: BLE001 -- a trial that did not run proves nothing
        result["error"] = str(exc)
    return result


def _saved_copy(doc_id, revision, saved):
    """The ``ShadowSource`` of this revision, kept in ``saved`` for the next trial. The file
    goes when ``saved`` does, or as soon as the document changes."""
    if saved.get("revision") != revision:
        saved.clear()
        shadow = ShadowSource(doc_id).__enter__()
        saved.update(revision=revision, shadow=shadow)
    return saved["shadow"]


def verify_fix_ops(doc_id, ops, measure=None, source=None, saved=None):
    """Build ops in a shadow clone and optionally measure both documents.

    ``measure`` is a callable accepting a document ID and returning JSON evidence.
    A successful build alone is not proof of an intended geometric effect; callers
    must compare before and after when claiming an effect was verified.
    ``source`` keeps the source's measurements, and ``saved`` the copy that clones are
    opened from, for later trials at the same revision.
    """
    result = _result()
    source = {} if source is None else source
    saved = {} if saved is None else saved
    try:
        revision = (cb.call("doc_tree", {"doc_id": doc_id}) or {}).get("revision")
        if revision is None:
            raise ValueError("Source revision unavailable")
        if source.get("revision") != revision:
            source.clear()
            if measure is not None:
                source["measured"] = measure(doc_id)
            try:
                source["volume"] = num((cb.call("eval_mass", {"doc_id": doc_id}) or {}).get("volume_mm3"))
            except Exception:  # noqa: BLE001 -- volume is optional evidence
                source["volume"] = None
            source["revision"] = revision
        result["before"] = source.get("measured")
        before_volume = source["volume"]
        with _saved_copy(doc_id, revision, saved).clone() as clone:
            response = cb.call("doc_apply_ops", {"doc_id": clone, "ops": ops, "with_tess": False}) or {}
            rebuild = response.get("rebuild") or {}
            statuses = rebuild.get("feature_status") or []
            failed = [s for s in statuses if isinstance(s, dict)
                      and (s.get("ok") is False or s.get("rolled_back") is True)]
            result["side_effects"]["failed_features"] = failed
            result["side_effects"]["feature_status"] = statuses
            if (response.get("ok") is False or response.get("rejected_tree")
                    or rebuild.get("ok") is False or failed or not statuses):
                result["builds"] = False
                result["error"] = response.get("error") or "Clone rebuild failed or returned no feature status"
            else:
                result["builds"] = True
                if measure is not None:
                    result["after"] = measure(clone)
                try:
                    after_volume = num((cb.call("eval_mass", {"doc_id": clone}) or {}).get("volume_mm3"))
                    if before_volume is not None and after_volume is not None:
                        result["side_effects"]["volume_delta_mm3"] = after_volume - before_volume
                except Exception:  # noqa: BLE001 -- volume is optional evidence
                    pass
        current = (cb.call("doc_tree", {"doc_id": doc_id}) or {}).get("revision")
        if current != revision:
            result["builds"] = None
            result["error"] = "Source revision changed during verification"
    except Exception as exc:  # noqa: BLE001 -- a failed measurement is never verification
        result["builds"] = None
        result["error"] = str(exc)
    return result


def verify_row_fixes(ctx, row, producer):
    """Keep only bounded proposals that clear the same finding on a detached clone.

    ``producer`` receives a fresh DfmContext and returns the corresponding row.
    A changed status is geometric evidence only to the extent of that row's basis.
    """
    from dataclasses import replace

    proposals = row.get("fix_ops") or []
    if not proposals:
        return row
    if ctx.options.get("verify_fixes", True) is False:
        return {**row, "fix_ops": [], "fix_verification_rejected": [{"reason": "Fix verification disabled"}]}
    kept = []
    rejected = []
    for proposal in proposals[:5]:
        ops = proposal.get("ops") if isinstance(proposal, dict) else None
        if ops is None and isinstance(proposal, dict) and proposal.get("op"):
            ops = [proposal]
        if not isinstance(ops, list) or not ops:
            rejected.append({"reason": "Proposal has no executable operations"})
            continue

        def measure(doc):
            # Only the row's check, status and error are read, so a producer may skip the rest.
            fresh = replace(ctx, doc_id=doc, options={**ctx.options, "verify_fixes": False,
                                                      "status_only": True}, _cache={})
            return producer(fresh)

        result = ctx.fix_trials().verify(ops, measure, row.get("check"))
        before = result.get("before") or {}
        after = result.get("after") or {}
        if (result.get("builds") is True and before.get("check") == row.get("check")
                and after.get("check") == row.get("check")
                and before.get("status") in ("fail", "warn") and after.get("status") == "pass"
                and not before.get("error") and not after.get("error")):
            kept.append({**proposal, "verified": True,
                         "verification": {"before": before.get("status"), "after": after.get("status"),
                                          "side_effects": result["side_effects"]}})
        else:
            rejected.append({"reason": result.get("error") or
                             "The same check did not change from fail/warn to pass",
                             "before": before.get("status"), "after": after.get("status")})
    if len(proposals) > 5:
        rejected.append({"reason": "Verification cap reached", "count": len(proposals) - 5})
    return {**row, "fix_ops": kept, "fix_verification_rejected": rejected}
