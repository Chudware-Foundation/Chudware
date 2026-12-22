"""Python building-code compliance helpers: deterministic rules + user-corpus retrieval.

Two-layer approach
------------------
1. **Deterministic rule engine** — IDS/ifctester pattern (each rule is a callable that
   returns a :class:`RuleResult`).  Encodes formulas and limits as Python code with
   clause citations; no copyrighted text is reproduced.  Three rules in v1:

   * :func:`check_deflection`  — L/360 live-load limit (IBC 1604.3).
   * :func:`check_post_span`   — crushing of a lumber post. It can fail a post, never
     pass one: height, buckling, species and grade are not known here.
   * :func:`check_fastener_schedule` — looks up a typical fastener by connection name.
     It never passes a connection.

   A rule that could not decide returns ``status="not_checked"``, ``passed=False`` and
   the reason in ``detail``.

2. **Agentic RAG** — :func:`agentic_rag` retrieves jurisdiction-specific citations from
   *user-supplied* PDF documents in a local corpus directory.  It does **not** scrape
   copyrighted public code viewers at runtime.

Copyright fence (binding)
-------------------------
Building codes (IBC, ASCE 7, AISC 360, NDS full text) are copyrighted.  This module:
  * Encodes **formulas and numeric limits** as code — these are mathematical facts.
  * Carries **clause citations** (§ numbers) so the engineer can look up the source.
  * Does **not** quote, paraphrase, or cache any standard body's prose.
  * The RAG side indexes only user-provided documents; nothing copyrighted ships.

Disclaimer
----------
Every :class:`RuleResult` and the :func:`run_checks` aggregate output carry the same
mandatory disclaimer as :data:`~services.structural.checks.DISCLAIMER` (imported, not
redefined):

    "Preliminary check — not sealed engineering. Verify with a licensed structural
    engineer before construction."
"""
from __future__ import annotations

import os
from dataclasses import dataclass, field, asdict
from typing import Optional, Protocol, runtime_checkable

# Import the byte-exact disclaimer from checks.py — not redefined here.
from services.structural.checks import DISCLAIMER

# Dressed-lumber section properties come from the Python section library
# (services/structural/data/lumber_table.json — ANSI/AWC PS 20 dressed dims).
from services.structural.sections import get_lumber_section

# --------------------------------------------------------------------------- RuleResult


@dataclass
class RuleResult:
    """Result from a single deterministic compliance rule.

    Attributes
    ----------
    rule_id:
        Machine-readable rule identifier (e.g. ``"deflection_L360"``).
    passed:
        True if the element satisfies the limit.  Always False when ``status`` is
        ``"not_checked"``.
    value:
        The computed demand value (same units as ``limit``).
    limit:
        The allowable/code limit value.
    unit:
        Unit string for both ``value`` and ``limit`` (e.g. ``"mm"``, ``"kN"``).
    citation:
        Clause reference — e.g. ``"IBC 1604.3 (L/360 live load)"``.
    detail:
        Human-readable explanation of the result.
    status:
        ``"evaluated"``, or ``"not_checked"`` when the rule could not decide.
    disclaimer:
        Always :data:`~services.structural.checks.DISCLAIMER`.
    """

    rule_id: str
    passed: bool
    value: float
    limit: float
    unit: str
    citation: str
    detail: str
    status: str = "evaluated"
    disclaimer: str = field(default_factory=lambda: DISCLAIMER)

    def to_dict(self) -> dict:
        return asdict(self)


# --------------------------------------------------------------------------- deterministic rules


def check_deflection(span_mm: float, deflection_mm: float) -> RuleResult:
    """Check live-load deflection against the L/360 limit (IBC 1604.3).

    Formula: allowable deflection = span / 360.  The element passes if::

        deflection_mm < span_mm / 360

    Parameters
    ----------
    span_mm:
        Clear span of the member in millimetres.
    deflection_mm:
        Computed maximum live-load deflection in millimetres (absolute value used).

    Returns
    -------
    :class:`RuleResult` with ``rule_id="deflection_L360"``.

    Notes
    -----
    The L/360 ratio is the IBC live-load limit for floor members (IBC Table 1604.3).
    Other limits (L/240 for roof, L/480 for brittle finishes) are deferred to later rules.
    """
    if span_mm <= 0:
        return RuleResult(
            rule_id="deflection_L360",
            passed=False,
            value=abs(deflection_mm),
            limit=0.0,
            unit="mm",
            citation="IBC 1604.3 deflection limits (L/360 live load)",
            detail="Invalid span (≤ 0): cannot compute deflection limit.",
        )

    limit_mm = span_mm / 360.0
    defl = abs(deflection_mm)
    passed = defl < limit_mm

    if passed:
        detail = (
            f"Deflection {defl:.2f} mm < L/360 = {limit_mm:.2f} mm "
            f"(span {span_mm:.0f} mm) — PASS."
        )
    else:
        detail = (
            f"Deflection {defl:.2f} mm ≥ L/360 = {limit_mm:.2f} mm "
            f"(span {span_mm:.0f} mm) — FAIL."
        )

    return RuleResult(
        rule_id="deflection_L360",
        passed=passed,
        value=defl,
        limit=limit_mm,
        unit="mm",
        citation="IBC 1604.3 deflection limits (L/360 live load)",
        detail=detail,
    )


# NDS Supplement reference Fc of Douglas Fir-Larch No.2 dimension lumber, 1350 psi. No common
# post is stronger along the grain, and stability only lowers it, so it bounds the capacity.
_FC_MPA = 9.307


def check_post_span(post_size: str, load_kn: float) -> RuleResult:
    """Compare a lumber post's load with its crushing load, before any stability factor.

    A load above the crushing load fails.  A load below it is ``not_checked``: buckling
    governs most posts, and it needs the post's height, species and grade.

    Parameters
    ----------
    post_size:
        Nominal lumber size string, e.g. ``"4x4"``, ``"6x6"``.  Case-insensitive.
    load_kn:
        Applied compressive load in kilonewtons.
    """
    rule = {"rule_id": "post_compression_NDS_ASD", "passed": False, "unit": "kN",
            "citation": "NDS 3.6 and 3.7 (wood columns)"}
    demand = abs(load_kn)
    try:
        area_mm2 = get_lumber_section((post_size or "").strip().lower().replace(" ", ""))["A"]
    except KeyError:
        return RuleResult(**rule, value=demand, limit=0.0, status="not_checked",
                          detail=f"Not checked: post size {post_size!r} is not in the lumber table.")
    crushing_kn = _FC_MPA * area_mm2 / 1000.0
    if demand > crushing_kn:
        return RuleResult(**rule, value=demand, limit=round(crushing_kn, 3), detail=(
            f"Fails: {demand:.2f} kN is above the {crushing_kn:.2f} kN at which even a short "
            f"{post_size} post crushes."))
    return RuleResult(**rule, value=demand, limit=round(crushing_kn, 3), status="not_checked", detail=(
        f"Not a pass: buckling is not checked, because the post's height, species and grade are "
        f"not known here. The {crushing_kn:.2f} kN limit is for crushing of a very short post only."))


# Typical fasteners by connection name: a starting point for the user, not a verified schedule.
_FASTENER_SCHEDULE: dict[str, tuple[str, int]] = {
    "ledger_to_band_joist": ("1/2 in lag screw or through-bolt", 2),
    "post_base": ("structural post base connector rated for the uplift", 1),
    "rim_joist_to_sill": ("16d common nail", 3),
    "rafter_to_top_plate": ("hurricane or rafter tie rated for the uplift", 1),
    "shear_wall_anchor": ("1/2 in anchor bolt with plate washer", 2),
}


def check_fastener_schedule(connection_type: str) -> RuleResult:
    """Look up a typical fastener for a connection name.

    Always ``not_checked``: nothing here knows the fasteners, spacing, embedment or load
    of the real connection.
    """
    key = (connection_type or "").strip().lower().replace("-", "_").replace(" ", "_")
    typical = _FASTENER_SCHEDULE.get(key)
    if typical is None:
        detail = (f"Not checked: connection type {connection_type!r} is not in the list of typical "
                  "fasteners. Use IBC Table 2304.10.1 and a licensed structural engineer.")
    else:
        detail = (f"Not a pass: only the connection's name was looked up; its fasteners, spacing, "
                  f"embedment and load are not checked. Typical starting point: {typical[1]} x "
                  f"{typical[0]}.")
    return RuleResult(rule_id="fastener_schedule", passed=False, value=0.0,
                      limit=float(typical[1]) if typical else 0.0, unit="count",
                      citation="IBC Table 2304.10.1 (not checked here)", detail=detail,
                      status="not_checked")


# --------------------------------------------------------------------------- RAG layer


@runtime_checkable
class RAGProvider(Protocol):
    """Protocol for citation retrieval backends.

    Implementations must be fence-safe: no copyrighted text is scraped or cached.
    """

    def retrieve(self, query: str, jurisdiction: str, max_results: int = 5) -> list[dict]:
        """Return a list of citation dicts: ``{text, source_url, section, confidence}``."""
        ...


class UserCorpusProvider:
    """Default RAG backend: searches user-supplied PDFs in a local corpus directory.

    Set ``CHUDWARE_CODE_CORPUS_PATH`` to a directory containing user-licensed PDF copies of
    building codes. If the directory is absent or empty, returns a no-corpus
    advisory citation with ``confidence="none"`` (never a provider call).

    Text extraction uses ``pdfminer.six`` (MIT) if available; degrades gracefully
    when absent.

    **No copyrighted text is bundled or fetched** — the user provides their own licensed
    documents. This backend retrieves local text snippets without an LLM/provider call.
    """

    _DEFAULT_CORPUS_DIR = os.path.join(
        os.path.expanduser("~"),
        ".local", "share", "Chudware", "code_corpus",
    )

    def __init__(self, corpus_dir: Optional[str] = None):
        self.corpus_dir = corpus_dir or os.environ.get(
            "CHUDWARE_CODE_CORPUS_PATH", self._DEFAULT_CORPUS_DIR
        )

    def _list_pdfs(self) -> list[str]:
        if not os.path.isdir(self.corpus_dir):
            return []
        return [
            os.path.join(self.corpus_dir, fn)
            for fn in os.listdir(self.corpus_dir)
            if fn.lower().endswith(".pdf")
        ]

    def _extract_text(self, pdf_path: str, max_chars: int = 50_000) -> str:
        """Extract text from a PDF using pdfminer.six (MIT) if available."""
        try:
            from pdfminer.high_level import extract_text as _pdfminer_extract
            text = _pdfminer_extract(pdf_path)
            return (text or "")[:max_chars]
        except ImportError:
            return ""
        except Exception:  # noqa: BLE001
            return ""

    def _keyword_score(self, text: str, query: str) -> float:
        """Simple BM25-style keyword overlap score (stdlib only)."""
        import re
        query_words = set(re.findall(r"\w+", query.lower()))
        if not query_words:
            return 0.0
        text_lower = text.lower()
        hits = sum(1 for w in query_words if w in text_lower)
        return hits / len(query_words)

    def retrieve(self, query: str, jurisdiction: str, max_results: int = 5) -> list[dict]:
        """Search user corpus for relevant passages; return citation list."""
        pdfs = self._list_pdfs()
        if not pdfs:
            return [{
                "text": (
                    "No user corpus found. Add licensed building-code PDFs to "
                    f"{self.corpus_dir} (or set CHUDWARE_CODE_CORPUS_PATH) to enable "
                    "jurisdiction-specific citations."
                ),
                "source_url": f"file://{self.corpus_dir}",
                "section": "corpus_advisory",
                "confidence": "none",
            }]

        scored: list[tuple[float, str, str]] = []  # (score, path, snippet)
        for pdf_path in pdfs:
            text = self._extract_text(pdf_path)
            if not text:
                continue
            score = self._keyword_score(text, query + " " + jurisdiction)
            if score > 0:
                # Extract a short snippet around the first keyword hit
                import re
                words = re.findall(r"\w+", query.lower())
                snippet = ""
                for w in words:
                    idx = text.lower().find(w)
                    if idx >= 0:
                        start = max(0, idx - 120)
                        end = min(len(text), idx + 300)
                        snippet = text[start:end].strip()
                        break
                scored.append((score, pdf_path, snippet[:400]))

        scored.sort(key=lambda x: x[0], reverse=True)
        citations = []
        for score, pdf_path, snippet in scored[:max_results]:
            citations.append({
                "text": snippet or "(passage extracted — see source document)",
                "source_url": f"file://{pdf_path}",
                "section": "user_corpus",
                "confidence": "user_supplied",
            })

        return citations or [{
            "text": (
                f"Query '{query}' found no matches in user corpus for {jurisdiction}. "
                "Add more licensed PDFs to improve coverage."
            ),
            "source_url": f"file://{self.corpus_dir}",
            "section": "corpus_advisory",
            "confidence": "none",
        }]


class MockRAGProvider:
    """Deterministic mock for tests — no network, no file I/O."""

    def __init__(self, citations: Optional[list[dict]] = None):
        self._citations = citations or [
            {
                "text": "Mock citation: L/360 live-load deflection limit.",
                "source_url": "mock://test",
                "section": "IBC 1604.3",
                "confidence": "mock",
            }
        ]

    def retrieve(self, query: str, jurisdiction: str, max_results: int = 5) -> list[dict]:
        return list(self._citations)[:max_results]


def agentic_rag(
    query: str,
    jurisdiction: str,
    provider: Optional[RAGProvider] = None,
    max_results: int = 5,
) -> list[dict]:
    """Retrieve jurisdiction-specific compliance citations using the configured RAG backend.

    Parameters
    ----------
    query:
        Natural-language query describing the compliance topic (e.g. "deflection limit
        for floor joists under live load").
    jurisdiction:
        Two-letter US state code (e.g. ``"CA"``).  Used to filter/scope retrieval.
    provider:
        Optional :class:`RAGProvider` instance.  Defaults to :class:`UserCorpusProvider`.
        Pass a :class:`MockRAGProvider` in tests.
    max_results:
        Maximum number of citations to return.

    Returns
    -------
    List of citation dicts: ``{text, source_url, section, confidence}``.
    Every citation is marked ``"agent_retrieved": true`` and carries a retrieval caveat.

    Copyright fence
    ---------------
    The default :class:`UserCorpusProvider` only reads user-supplied PDFs.
    It does not scrape public building-code viewers; retrieved snippets retain
    their local source citations and the user-supplied confidence classification.
    """
    if provider is None:
        provider = UserCorpusProvider()

    raw = provider.retrieve(query, jurisdiction, max_results=max_results)
    # Tag every citation with agent_retrieved + caveat
    tagged = []
    for c in raw:
        c2 = dict(c)
        c2["agent_retrieved"] = True
        c2.setdefault(
            "caveat",
            "Agent-retrieved citation — accuracy not guaranteed; verify with the current "
            "edition of the applicable code and a licensed structural engineer.",
        )
        tagged.append(c2)
    return tagged


# --------------------------------------------------------------------------- orchestrator


def run_checks(
    span_mm: Optional[float] = None,
    deflection_mm: Optional[float] = None,
    post_size: Optional[str] = None,
    post_load_kn: Optional[float] = None,
    connection_type: Optional[str] = None,
    jurisdiction: str = "CA",
    rag_query: Optional[str] = None,
    rag_provider: Optional[RAGProvider] = None,
) -> dict:
    """Run all applicable deterministic rules + agentic RAG.

    Calls whichever deterministic checks have sufficient inputs; skips rules whose
    required parameters are ``None``.  Appends RAG citations when ``rag_query`` is given.

    Returns
    -------
    ``{rule_results: [...], citations: [...], disclaimer: str}``
    """
    rule_results: list[dict] = []

    if span_mm is not None and deflection_mm is not None:
        rule_results.append(check_deflection(span_mm, deflection_mm).to_dict())

    if post_size is not None and post_load_kn is not None:
        rule_results.append(check_post_span(post_size, post_load_kn).to_dict())

    if connection_type is not None:
        rule_results.append(check_fastener_schedule(connection_type).to_dict())

    citations: list[dict] = []
    if rag_query:
        citations = agentic_rag(rag_query, jurisdiction, provider=rag_provider)

    return {
        "rule_results": rule_results,
        "citations": citations,
        "disclaimer": DISCLAIMER,
    }
