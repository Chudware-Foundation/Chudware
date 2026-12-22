"""Building-code compliance MCP tools.

Registers:
  code_check(doc_path, jurisdiction, load_combo, rag_query,
             post_size, post_load_kn, connection_type) -> dict
    Deterministic rule checks (deflection L/360, post compression, fastener schedule) +
    agentic RAG citations from the user's local code corpus.  Never scrapes copyrighted
    public code viewers.

Logic lives in ``engine_oracle/structural/code_check.py`` (stays Python — its
agentic_rag/UserCorpusProvider is corpus retrieval, not ported); this file is thin
glue only.  The deflection analysis it consumes is dispatched to the C++ core via
``core_bridge`` (``struct_analyze`` RPC) so the module keeps working after the legacy
structural oracle modules are deleted.  Oracle imports stay lazy (inside the handler)
so an absent dep never crashes server startup.
"""
from __future__ import annotations

import json

from mcp.server.fastmcp import FastMCP

from . import core_bridge as cb
from .core_bridge import CoreError
from .fs_tools import _canonical_target

from services.mcp.cad_tools import _dumps, _err


def register_code_compliance_tools(mcp: FastMCP) -> None:

    @mcp.tool()
    def code_check(
        doc_path: str = "",
        jurisdiction: str = "CA",
        load_combo: str = "DEAD_LIVE",
        rag_query: str = "",
        post_size: str = "",
        post_load_kn: float = 0.0,
        connection_type: str = "",
    ) -> str:
        """Screen a structural document against a few building-code rules; not a code approval.

        Three deterministic rules. Each returns ``status``: "evaluated", or "not_checked"
        when it could not decide, which is never a pass.

        * **deflection_L360** — member deflection against L/360 (IBC 1604.3, live load on
          floor members).  Requires ``doc_path`` to be an ``aicad.structure/1`` JSON document
          with a live load; it uses the factored combination, not the live load alone.
        * **post_compression_NDS_ASD** — fails a lumber post whose load is above its crushing
          load.  Buckling is not checked (height, species and grade are not asked for), so
          this rule never passes a post.
        * **fastener_schedule** — names a typical fastener for the connection type.  The real
          fasteners and loads are not checked, so this rule never passes a connection.

        Strength, buckling and shear of members are in struct_check, not here.  Seismic,
        fire, connections and foundations are not checked by either tool.

        Agentic RAG citations are retrieved from the user's local code corpus
        (``CHUDWARE_CODE_CORPUS_PATH`` env var or ``~/.local/share/Chudware/code_corpus/``).
        Set ``rag_query`` to request jurisdiction-scoped citations.  No copyrighted text
        is scraped or cached; citations come from user-supplied licensed PDFs only.

        Args:
            doc_path: Path to a JSON ``aicad.structure/1`` document.  When empty or
                absent, structural analysis is skipped and only the standalone rules
                (``post_size``/``post_load_kn`` and ``connection_type``) can run.
            jurisdiction: Two-letter US state code (e.g. ``"CA"``, ``"TX"``).  Used to
                scope jurisdiction metadata and RAG retrieval.  Defaults to ``"CA"``.
            load_combo: ASCE 7 load combination for deflection analysis — ``"DEAD_ONLY"``,
                ``"DEAD_LIVE"`` (default), or ``"DEAD_LIVE_WIND"``.
            rag_query: Optional natural-language query for agentic RAG retrieval.  When
                empty, no citations are fetched.
            post_size: Optional nominal lumber post size (e.g. ``"4x4"``, ``"6x6"``).
                When non-empty, runs the post compression check with ``post_load_kn``.
            post_load_kn: Applied compressive post load in kN (used with ``post_size``).
            connection_type: Optional connection key for the fastener-schedule check
                (e.g. ``"post_base"``, ``"ledger_to_band_joist"``).  When non-empty,
                runs the fastener-schedule lookup.

        Returns:
            JSON ``{ok, complete, rules_passed, reason, jurisdiction, rule_results: [...],
            citations: [...], disclaimer}``.

            * ``complete`` is false, and so are ``ok`` and ``rules_passed``, when a rule is
              "not_checked"; ``reason`` says why.  ``rules_passed`` is null when no rule ran.
            * ``rule_results`` — list of ``{rule_id, status, passed, value, limit, unit,
              citation, detail, disclaimer}`` dicts; one per applied rule.
            * ``citations`` — list of ``{text, source_url, section, confidence,
              agent_retrieved, caveat}`` dicts from the user corpus.  Empty when
              ``rag_query`` is omitted or no corpus is configured.
            * ``disclaimer`` — byte-exact: "Preliminary check — not sealed engineering.
              Verify with a licensed structural engineer before construction."
        """
        if doc_path and doc_path.strip():
            target, blocked = _canonical_target(doc_path)
            if blocked:
                return _dumps(blocked)
            doc_path = str(target)

        try:
            from services.structural.code_check import (
                DISCLAIMER,
                UserCorpusProvider,
                agentic_rag,
                check_deflection,
                check_fastener_schedule,
                check_post_span,
            )
            from services.structural.jurisdiction_meta import get_jurisdiction
        except ImportError as e:
            return _dumps({
                "ok": False,
                "error": "code compliance engine unavailable",
                "code": "import_error",
                "detail": str(e),
            })

        try:
            rule_results: list[dict] = []
            meta: dict = {}

            # Jurisdiction metadata (graceful if unknown)
            try:
                meta = get_jurisdiction(jurisdiction)
            except KeyError:
                meta = {}

            # Deflection check — requires a structure doc + analysis (C++ core RPC)
            if doc_path and doc_path.strip():
                try:
                    import json as _json
                    with open(doc_path, "r", encoding="utf-8") as fh:
                        structure = _json.load(fh)

                    # element_id -> span (mm) map, straight from the raw doc
                    span_by_id = {
                        el.get("id"): el.get("length_mm")
                        for el in structure.get("elements", [])
                        if isinstance(el, dict)
                    }

                    analysis_out = cb.call(
                        "struct_analyze", {"doc_path": doc_path, "load_combo": load_combo})
                    if analysis_out.get("code") and analysis_out.get("message"):
                        # In-band soft failure from the core (bad schema, solver error).
                        raise RuntimeError(analysis_out["message"])

                    # A load outside the combination makes the deflection too small, and
                    # without a live load there is no live-load deflection to judge.
                    left_out = sorted({load["kind"] for load in
                                       analysis_out.get("loads_not_included", [])})
                    has_live = any(
                        str(case.get("kind", "dead")).lower() == "live"
                        for case in structure.get("load_cases", []) if isinstance(case, dict))
                    gap = ""
                    if left_out:
                        gap = (f"the {' and '.join(left_out)} load is not in load combination "
                               f"{load_combo}")
                    elif not has_live:
                        gap = "the document has no live load"

                    for row in analysis_out.get("results", []):
                        defl = row.get("deflection_mm")
                        span = span_by_id.get(row.get("element_id", ""))
                        if span is not None and defl is not None:
                            rule = check_deflection(span, abs(float(defl))).to_dict()
                            rule["element_id"] = row["element_id"]
                            if gap and rule["passed"]:
                                rule.update(passed=False, status="not_checked",
                                            detail=f"Not a pass: {gap}.")
                            rule_results.append(rule)
                except FileNotFoundError:
                    rule_results.append({
                        "rule_id": "deflection_L360",
                        "passed": False,
                        "status": "not_checked",
                        "value": 0.0,
                        "limit": 0.0,
                        "unit": "mm",
                        "citation": "IBC 1604.3",
                        "detail": f"Document not found: {doc_path}",
                        "disclaimer": DISCLAIMER,
                    })
                except CoreError as exc:
                    # C++ engine unavailable (libchudware not staged / stale lib without
                    # the struct_* dispatch) — record an advisory row instead of
                    # silently returning ok:true with no deflection result.
                    rule_results.append({
                        "rule_id": "deflection_L360",
                        "passed": False,
                        "skipped": True,
                        "status": "not_checked",
                        "value": 0.0,
                        "limit": 0.0,
                        "unit": "mm",
                        "citation": "IBC 1604.3",
                        "detail": (
                            "deflection check skipped: structural solver unavailable "
                            f"({exc}) — stage libchudware with the struct_* RPCs to enable "
                            "structural deflection analysis."
                        ),
                        "disclaimer": DISCLAIMER,
                    })
                except Exception as exc:  # noqa: BLE001
                    rule_results.append({
                        "rule_id": "deflection_L360",
                        "passed": False,
                        "status": "not_checked",
                        "value": 0.0,
                        "limit": 0.0,
                        "unit": "mm",
                        "citation": "IBC 1604.3",
                        "detail": f"Analysis error: {exc}",
                        "disclaimer": DISCLAIMER,
                    })

            # Post compression check — standalone kwargs
            if post_size and post_size.strip():
                rule_results.append(
                    check_post_span(post_size.strip(), post_load_kn).to_dict()
                )

            # Fastener schedule check — standalone kwarg
            if connection_type and connection_type.strip():
                rule_results.append(
                    check_fastener_schedule(connection_type.strip()).to_dict()
                )

            # RAG citations
            citations: list[dict] = []
            if rag_query and rag_query.strip():
                citations = agentic_rag(
                    rag_query.strip(),
                    jurisdiction,
                    provider=UserCorpusProvider(),
                )

            open_rules = [r for r in rule_results if r["status"] == "not_checked"]
            failed = [r for r in rule_results
                      if r["status"] != "not_checked" and not r["passed"]]
            verdict = {
                "ok": not open_rules,
                "complete": not open_rules,
                "rules_passed": not open_rules and not failed if rule_results else None,
            }
            if failed or open_rules:
                verdict["reason"] = " ".join(
                    dict.fromkeys(r["detail"] for r in (failed + open_rules)[:3]))

            return _dumps({
                **verdict,
                "jurisdiction": jurisdiction,
                "jurisdiction_meta": meta,
                "rule_results": rule_results,
                "citations": citations,
                "disclaimer": DISCLAIMER,
            })

        except Exception as e:  # noqa: BLE001
            return _err(e)
