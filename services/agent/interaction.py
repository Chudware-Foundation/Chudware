"""ask_user — the one interaction core (Pillar 9, contract: contracts/interaction.md).

Typed questions with suggested defaults, batched (<=4), a machine-readable answer
schema, an answer ledger that replays on resume (a resumed agent never re-asks), and a
set of interchangeable transports (in-app dialog, MCP elicitation, CLI). Normalization,
provenance, persistence, replay and defaulting live HERE; a transport only turns a batch
into raw answers and nothing else.

This module is transport-agnostic and stdlib-only; the MCP transport lazy-imports nothing
at module load. It is the reference implementation of the frozen contract.
"""
from __future__ import annotations

import json
import math
import os
import re
import sys
import time
import uuid
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Iterable, Protocol

SCHEMA_BATCH = "aicad.interaction/1"
SCHEMA_ANSWERS = "aicad.interaction.answers/1"
MAX_QUESTIONS = 4  # the proven `clarify` cap

KINDS = {"choice", "dimension", "text", "file_request", "approval", "geometry_select"}

# Allowed geometry_select target tokens (contract §12).
GEOMETRY_TARGETS = frozenset(
    {"face", "edge", "vertex", "feature", "body", "component", "point"}
)


class InteractionError(ValueError):
    """A contract violation (bad batch, unanswerable required question, bad unit)."""


# --------------------------------------------------------------------------- #
# Unit normalization (contract §6). No prior normalizer existed (intake hard-  #
# coded mm); canonical units mm/deg/count are the repo-wide invariant.        #
# --------------------------------------------------------------------------- #

_LENGTH_TO_MM = {
    "mm": 1.0, "cm": 10.0, "m": 1000.0, "um": 0.001, "µm": 0.001,
    "in": 25.4, "inch": 25.4, "inches": 25.4, '"': 25.4,
    "mil": 0.0254, "thou": 0.0254, "ft": 304.8, "'": 304.8,
}
_ANGLE_TO_DEG = {"deg": 1.0, "°": 1.0, "degree": 1.0, "degrees": 1.0,
                 "rad": 180.0 / math.pi, "radian": 180.0 / math.pi, "radians": 180.0 / math.pi}
_CANONICAL = {"length": "mm", "angle": "deg", "count": "count"}


def normalize_dimension(value: float, unit: str, family: str = "length") -> dict:
    """Return ``{value: <canonical>, unit: <canonical>}`` for a typed dimension.

    Raises :class:`InteractionError` for an unknown family or a unit that does not
    belong to the family — a mismatch is never silently coerced (contract §6).
    """
    if family not in _CANONICAL:
        raise InteractionError(f"unknown dimension family: {family!r}")
    try:
        v = float(value)
    except (TypeError, ValueError):
        raise InteractionError(f"dimension value not numeric: {value!r}")
    u = (unit or "").strip()
    if family == "count":
        if u not in ("", "count"):
            raise InteractionError(f"count takes no unit, got {unit!r}")
        return {"value": v, "unit": "count"}
    table = _LENGTH_TO_MM if family == "length" else _ANGLE_TO_DEG
    key = u.lower() if u not in ('"', "'", "°", "µm") else u
    if key not in table:
        raise InteractionError(f"unit {unit!r} is not a {family} unit")
    return {"value": v * table[key], "unit": _CANONICAL[family]}


# --------------------------------------------------------------------------- #
# Question / batch model (contract §1–§3)                                      #
# --------------------------------------------------------------------------- #

def _coerce_options(raw: Any) -> list[dict] | None:
    """Normalize a choice question's options to the canonical ``[{value, label}]``.

    Accepts what models actually write: bare strings, ``{value, label}`` dicts,
    and single-entry ``{label: value}`` mappings. Returns None for absent input
    so the caller can fall through to the other spelling; an unusable entry is
    dropped rather than crashing the batch, and ``_validate`` still rejects a
    choice question left with no options at all.
    """
    if raw is None:
        return None
    if not isinstance(raw, (list, tuple)):
        raw = [raw]
    out: list[dict] = []
    for opt in raw:
        if isinstance(opt, dict):
            if "value" in opt:
                out.append(dict(opt))
            elif len(opt) == 1:
                label, value = next(iter(opt.items()))
                out.append({"value": value, "label": str(label)})
        elif isinstance(opt, (str, int, float, bool)):
            out.append({"value": opt, "label": str(opt)})
    return out


@dataclass
class Question:
    id: str
    kind: str
    prompt: str
    suggested: Any                       # typed default; same shape as the answer (§2)
    required: bool = False
    why: str | None = None
    # kind-specific
    family: str = "length"               # dimension
    options: list[dict] | None = None    # choice: [{value, label?}]
    multi: bool = False                  # choice | geometry_select | file_request(multiple)
    multiline: bool = False              # text
    media: str = "file"                  # file_request: file|image
    accept: list[str] | None = None      # file_request
    proposal: str | None = None          # approval
    evidence: dict | None = None         # proactive verify→ask (§9)
    # geometry_select (contract §12)
    targets: list[str] | None = None     # face|edge|vertex|feature|body|component|point
    doc_id: str | None = None            # optional owning-doc hint on the question

    def to_dict(self) -> dict:
        d = {"id": self.id, "kind": self.kind, "prompt": self.prompt,
             "suggested": self.suggested, "required": self.required}
        if self.why:
            d["why"] = self.why
        if self.kind == "dimension":
            d["family"] = self.family
        if self.kind == "choice":
            d["options"] = self.options or []
            d["multi"] = self.multi
        if self.kind == "text":
            d["multiline"] = self.multiline
        if self.kind == "file_request":
            d["media"] = self.media
            if self.accept:
                d["accept"] = self.accept
            d["multiple"] = self.multi
        if self.kind == "approval":
            d["proposal"] = self.proposal or self.prompt
        if self.kind == "geometry_select":
            d["targets"] = list(self.targets or [])
            d["multi"] = self.multi
            if self.doc_id:
                d["doc_id"] = self.doc_id
        if self.evidence:
            d["evidence"] = self.evidence
        return d

    @staticmethod
    def from_dict(d: dict) -> "Question":
        # legacy alias: `ask` -> `prompt`
        prompt = d.get("prompt") or d.get("ask") or ""
        kind = d.get("kind") or d.get("type") or "text"
        # Tolerate model aliases for options / multi / targets.
        # Options may arrive under either spelling AND as bare strings: the
        # canonical form is [{value, label?}], but a plain list of strings is
        # what a model writes nine times out of ten (and what cad_guide's own
        # example shows). Coercing only `choices` used to make the DOCUMENTED
        # `options: ["PLA", …]` fail validation with "suggested 'PLA' not in
        # options" — a rejection of our own advertised shape.
        options = _coerce_options(d.get("options"))
        if options is None:
            options = _coerce_options(d.get("choices"))
        multi = bool(d.get("multi", d.get("multiple", False)))
        targets = d.get("targets")
        if targets is None and d.get("target") is not None:
            t = d.get("target")
            targets = t if isinstance(t, list) else [t]
        suggested = d.get("suggested")
        if suggested is None and "default" in d:
            suggested = d.get("default")
        return Question(
            id=d["id"], kind=kind, prompt=prompt, suggested=suggested,
            required=bool(d.get("required", False)), why=d.get("why"),
            family=d.get("family", "length"), options=options,
            multi=multi,
            multiline=bool(d.get("multiline", False)), media=d.get("media", "file"),
            accept=d.get("accept"), proposal=d.get("proposal"), evidence=d.get("evidence"),
            targets=list(targets) if targets else None,
            doc_id=d.get("doc_id") or d.get("geometry_doc_id"))


@dataclass
class QuestionBatch:
    questions: list[Question]
    scope: str = "run"                   # run | doc
    blocking: bool = True
    run_id: str | None = None
    doc_id: str | None = None
    revision: int | None = None
    batch_id: str = field(default_factory=lambda: "b_" + uuid.uuid4().hex[:12])

    def to_dict(self) -> dict:
        d = {"schema": SCHEMA_BATCH, "batch_id": self.batch_id, "scope": self.scope,
             "blocking": self.blocking, "questions": [q.to_dict() for q in self.questions]}
        if self.scope == "run":
            d["run_id"] = self.run_id
        else:
            d["doc_id"] = self.doc_id
            d["revision"] = self.revision
        return d


def _choice_value_map(options: list[dict] | None) -> tuple[list[Any], dict[Any, Any]]:
    """Return (values, label_or_value → value) for a choice question."""
    values: list[Any] = []
    alias: dict[Any, Any] = {}
    for o in options or []:
        if not isinstance(o, dict) or "value" not in o:
            continue
        v = o["value"]
        values.append(v)
        alias[v] = v
        lab = o.get("label")
        if lab is not None and lab not in alias:
            alias[lab] = v
    return values, alias


def _normalize_choice_suggested(q: "Question") -> Any:
    """Map label-as-suggested onto option values; multi → list of values."""
    _, alias = _choice_value_map(q.options)
    if q.multi:
        raw = q.suggested if isinstance(q.suggested, list) else (
            [] if q.suggested in (None, "") else [q.suggested])
        out = []
        for s in raw:
            if s in alias:
                out.append(alias[s])
            else:
                raise InteractionError(
                    f"choice {q.id!r} multi suggested {s!r} not in options")
        return out
    if q.suggested in alias:
        return alias[q.suggested]
    raise InteractionError(
        f"choice {q.id!r} suggested {q.suggested!r} not in options")


def _geometry_empty_default(q: "Question") -> Any:
    """Honest empty pick when the model has no best-guess sid."""
    return [] if q.multi else {}


def _validate(batch: QuestionBatch) -> None:
    if not batch.questions:
        raise InteractionError("batch has no questions")
    if len(batch.questions) > MAX_QUESTIONS:
        raise InteractionError(f"batch has {len(batch.questions)} questions; cap is {MAX_QUESTIONS}")
    seen = set()
    for q in batch.questions:
        if q.kind not in KINDS:
            raise InteractionError(f"unknown question kind: {q.kind!r}")
        if not q.id or q.id in seen:
            raise InteractionError(f"question id missing or duplicated: {q.id!r}")
        seen.add(q.id)
        # geometry_select may omit suggested (contract §12 exception); other kinds require it.
        if q.suggested is None and q.kind != "geometry_select":
            raise InteractionError(f"question {q.id!r} has no suggested default (contract §2)")
        if q.kind == "choice":
            if not q.options:
                raise InteractionError(f"choice {q.id!r} has no options")
            # Normalize label→value on the question so transports/defaults see canonical values.
            q.suggested = _normalize_choice_suggested(q)
        if q.kind == "geometry_select":
            targets = [t for t in (q.targets or []) if t in GEOMETRY_TARGETS]
            if not targets:
                raise InteractionError(
                    f"geometry_select {q.id!r} needs non-empty targets from "
                    f"{sorted(GEOMETRY_TARGETS)}")
            q.targets = targets
            sug = q.suggested
            if sug is None:
                # Honest "no guess" — required questions must be answered by a transport.
                q.suggested = _geometry_empty_default(q)
            elif q.multi:
                if not isinstance(sug, list):
                    raise InteractionError(
                        f"geometry_select {q.id!r} multi suggested must be a list "
                        f"(or null/[] for no guess)")
            elif not isinstance(sug, dict):
                raise InteractionError(
                    f"geometry_select {q.id!r} suggested must be a selection object "
                    f"(or null/{{}} for no guess)")
    if batch.scope == "run" and not batch.run_id:
        raise InteractionError("run-scoped batch needs run_id")
    if batch.scope == "doc" and not batch.doc_id:
        raise InteractionError("doc-scoped batch needs doc_id")


# --------------------------------------------------------------------------- #
# Ledger (contract §5) — persist-then-return; replay on resume                #
# --------------------------------------------------------------------------- #

def cache_root() -> Path:
    """Resolve ``<appdata>/Chudware/cache`` the way the C++ core resolves its data root
    (``core/agent/paths.cpp``): APPDATA on Windows, ``$XDG_DATA_HOME`` else
    ``~/.local/share`` on Linux/macOS. ``CHUDWARE_CACHE_ROOT`` overrides (tests)."""
    override = os.environ.get("CHUDWARE_CACHE_ROOT")
    if override:
        return Path(override)
    if sys.platform.startswith("win"):
        base = os.environ.get("APPDATA") or os.path.expanduser(r"~\AppData\Roaming")
    else:
        base = os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share")
    return Path(base) / "Chudware" / "cache"


def run_dir(run_id: str) -> Path:
    d = cache_root() / "runs" / run_id
    d.mkdir(parents=True, exist_ok=True)
    return d


class Ledger(Protocol):
    def answered(self, qid: str) -> dict | None: ...
    def record_question(self, q: dict) -> None: ...
    def record_answer(self, qid: str, answer: dict) -> None: ...


class MemoryLedger:
    """In-memory ledger (tests, and the substrate a doc-scoped store wraps)."""

    def __init__(self) -> None:
        self.answers: dict[str, dict] = {}
        self.questions: list[dict] = []

    def answered(self, qid: str) -> dict | None:
        return self.answers.get(qid)

    def record_question(self, q: dict) -> None:
        self.questions.append(q)

    def record_answer(self, qid: str, answer: dict) -> None:
        self.answers[qid] = answer


class FileLedger:
    """Run-scoped JSONL ledger at ``<cache>/runs/<run_id>/interaction.jsonl``.

    One record per line: ``{"t": "question"|"answer", ...}``. Answers replay by ``id``.
    """

    def __init__(self, run_id: str, path: Path | None = None) -> None:
        self.run_id = run_id
        self.path = path or (run_dir(run_id) / "interaction.jsonl")
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self._answers: dict[str, dict] = {}
        self._load()

    def _load(self) -> None:
        if not self.path.exists():
            return
        for line in self.path.read_text(encoding="utf-8").splitlines():
            line = line.strip()
            if not line:
                continue
            try:
                rec = json.loads(line)
            except json.JSONDecodeError:
                continue
            if rec.get("t") == "answer":
                self._answers[rec["id"]] = rec["answer"]

    def _append(self, rec: dict) -> None:
        with self.path.open("a", encoding="utf-8") as fh:
            fh.write(json.dumps(rec) + "\n")

    def answered(self, qid: str) -> dict | None:
        return self._answers.get(qid)

    def record_question(self, q: dict) -> None:
        self._append({"t": "question", **q})

    def record_answer(self, qid: str, answer: dict) -> None:
        self._answers[qid] = answer
        self._append({"t": "answer", "id": qid, "answer": answer})


def _default_doc_ledger(doc_id: str) -> "Ledger":
    """Default ledger for a ``scope=doc`` batch: the document's IntakeLedger
    (contract §5 — answers persist inside the doc's ``IntakeState`` meta record,
    round-tripped as JSON into the .step+, so they travel WITH the document and
    survive save/reopen regardless of the per-process doc_id the engine mints).

    Lazy import keeps this module stdlib-only at load time; when the engine
    bridge is unavailable (pure-Python test runs without libchudware) we fall back
    to a session-local :class:`MemoryLedger`, same as before the doc path existed.
    """
    try:
        try:
            from services.mcp.intake_ledger import IntakeLedger
        except ImportError:
            from services.mcp.intake_ledger import IntakeLedger  # type: ignore
        from services.mcp import core_bridge as cb  # type: ignore
        if cb.available():
            return IntakeLedger(doc_id)
    except Exception:  # pragma: no cover - engine-less environments
        pass
    return MemoryLedger()


# --------------------------------------------------------------------------- #
# Transports (contract §8) — dumb: batch in, raw answers out                   #
# --------------------------------------------------------------------------- #

class Transport(Protocol):
    def ask(self, batch: QuestionBatch) -> dict[str, Any]:
        """Return ``{question_id: raw_answer}`` (answer shapes per contract §1)."""


class CLITransport:
    """Headless stdin/stdout transport with a re-ask loop for bad input."""

    def __init__(self, in_stream=None, out_stream=None) -> None:
        self._in = in_stream or sys.stdin
        self._out = out_stream or sys.stdout

    def _w(self, s: str) -> None:
        self._out.write(s)
        self._out.flush()

    def ask(self, batch: QuestionBatch) -> dict[str, Any]:
        out: dict[str, Any] = {}
        for q in batch.questions:
            out[q.id] = self._ask_one(q)
        return out

    def _ask_one(self, q: Question) -> Any:
        hint = f" [{json.dumps(q.suggested)}]"
        while True:
            self._w(f"\n{q.prompt}{hint}\n")
            if q.kind == "choice":
                for i, opt in enumerate(q.options or []):
                    self._w(f"  {i + 1}. {opt.get('label', opt['value'])}\n")
                if q.multi:
                    self._w("  (multi: comma-separated numbers or values)\n")
            if q.kind == "geometry_select":
                self._w(f"  targets={list(q.targets or [])} multi={q.multi}\n")
                self._w("  (paste selection JSON, or empty for default/no pick)\n")
            raw = self._in.readline()
            if raw == "":  # EOF
                return None
            raw = raw.strip()
            if not raw:  # empty ⇒ accept default (core turns it into source=default)
                return None
            try:
                return self._parse(q, raw)
            except (InteractionError, ValueError) as e:
                self._w(f"  ! {e}\n")

    @staticmethod
    def _parse(q: Question, raw: str) -> Any:
        if q.kind == "dimension":
            parts = raw.split()
            val = float(parts[0])
            unit = parts[1] if len(parts) > 1 else (q.suggested or {}).get("unit", "mm")
            normalize_dimension(val, unit, q.family)  # validate now
            return {"value": val, "unit": unit}
        if q.kind == "choice":
            opts = q.options or []
            values = [o["value"] for o in opts]
            if q.multi:
                parts = [p.strip() for p in raw.replace(";", ",").split(",") if p.strip()]
                out: list[Any] = []
                for p in parts:
                    if p.isdigit() and 1 <= int(p) <= len(opts):
                        out.append(opts[int(p) - 1]["value"])
                    elif p in values:
                        out.append(p)
                    else:
                        raise InteractionError(
                            f"pick numbers 1..{len(opts)} or values from {values}")
                return out
            if raw.isdigit() and 1 <= int(raw) <= len(opts):
                return opts[int(raw) - 1]["value"]
            if raw in values:
                return raw
            raise InteractionError(f"pick 1..{len(opts)} or one of {values}")
        if q.kind == "approval":
            return raw.lower() in ("y", "yes", "true", "1", "approve", "ok")
        if q.kind == "file_request":
            return {"paths": [p.strip() for p in raw.split(",") if p.strip()]}
        if q.kind == "geometry_select":
            data = json.loads(raw)
            if q.multi:
                if not isinstance(data, list):
                    raise InteractionError("geometry_select multi expects a JSON array")
                return data
            if not isinstance(data, dict):
                raise InteractionError("geometry_select expects a JSON object")
            return data
        return raw  # text


class InAppTransport:
    """In-app dialog transport. The ImGui host feeds answers through a provider
    callback ``provider(batch_dict) -> {id: raw_answer}``; the C++ side builds a
    PropertyManager-style modal from ``batch_dict`` (ui/abstract + ui/imgui) and
    returns the collected answers. Purely a courier — no persistence/normalization."""

    def __init__(self, provider: Callable[[dict], dict[str, Any]]) -> None:
        self._provider = provider

    def ask(self, batch: QuestionBatch) -> dict[str, Any]:
        return self._provider(batch.to_dict()) or {}


class MCPElicitationTransport:
    """MCP elicitation transport (mcp 1.27.2 ``Context.elicit``). External clients
    prompt their own user. ``elicit`` is injectable so the round-trip is testable
    without a live client; by default it calls ``ctx.elicit(message, schema)``."""

    def __init__(self, ctx=None, elicit: Callable[[str, dict], dict] | None = None) -> None:
        self._ctx = ctx
        self._elicit = elicit or self._default_elicit

    def _default_elicit(self, message: str, schema: dict) -> dict:  # pragma: no cover
        # mcp 1.27.2: ctx.elicit returns an object with .action and .data
        res = self._ctx.elicit(message=message, schema=schema)
        action = getattr(res, "action", "accept")
        if action != "accept":
            return {}
        data = getattr(res, "data", None) or {}
        return data if isinstance(data, dict) else dict(data)

    @staticmethod
    def schema_for(q: Question) -> dict:
        """A flat elicitation object schema (primitive properties only, per spec)."""
        if q.kind == "dimension":
            return {"type": "object", "properties": {
                "value": {"type": "number"},
                "unit": {"type": "string"}}, "required": ["value", "unit"]}
        if q.kind == "choice":
            enum_vals = [o["value"] for o in (q.options or [])]
            if q.multi:
                # MCP elicitation is primitive-only; multi rides as a comma-joined string.
                return {"type": "object", "properties": {
                    "value": {"type": "string",
                              "description": f"comma-separated values from {enum_vals}"}},
                    "required": ["value"]}
            return {"type": "object", "properties": {
                "value": {"type": "string", "enum": enum_vals}},
                "required": ["value"]}
        if q.kind == "approval":
            return {"type": "object", "properties": {"value": {"type": "boolean"}},
                    "required": ["value"]}
        if q.kind == "file_request":
            return {"type": "object", "properties": {"paths": {"type": "string"}}}
        if q.kind == "geometry_select":
            # No viewport in pure MCP clients — free-form JSON string of a selection object.
            return {"type": "object", "properties": {
                "value": {"type": "string",
                          "description": "JSON selection object or array (geometry_select)"}},
                "required": ["value"]}
        return {"type": "object", "properties": {"value": {"type": "string"}}}

    def ask(self, batch: QuestionBatch) -> dict[str, Any]:
        out: dict[str, Any] = {}
        for q in batch.questions:
            data = self._elicit(q.prompt, self.schema_for(q))
            if not data:
                continue  # declined/cancelled ⇒ core falls back to default
            if q.kind == "dimension":
                out[q.id] = {"value": data.get("value"), "unit": data.get("unit")}
            elif q.kind == "file_request":
                paths = data.get("paths", "")
                out[q.id] = {"paths": [p.strip() for p in str(paths).split(",") if p.strip()]}
            elif q.kind == "choice" and q.multi:
                raw = data.get("value")
                if isinstance(raw, list):
                    out[q.id] = raw
                else:
                    out[q.id] = [p.strip() for p in str(raw or "").split(",") if p.strip()]
            elif q.kind == "geometry_select":
                raw = data.get("value")
                if isinstance(raw, (dict, list)):
                    out[q.id] = raw
                else:
                    try:
                        out[q.id] = json.loads(str(raw))
                    except json.JSONDecodeError:
                        continue  # fall back to default / error path
            else:
                out[q.id] = data.get("value")
        return out


# --------------------------------------------------------------------------- #
# The core: ask_user (contract §2 answers, §5 replay, §6 normalize, §7 events) #
# --------------------------------------------------------------------------- #

def _now() -> str:
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())


def _finalize_answer(q: Question, raw: Any, source: str) -> dict:
    """Build the durable answer object (contract §4), normalizing dimensions + multi-choice."""
    value = raw
    if q.kind == "choice" and q.multi and not isinstance(value, list):
        value = [] if value in (None, "") else [value]
    if q.kind == "geometry_select" and q.multi and not isinstance(value, list):
        value = [] if value in (None, {}) else [value]
    ans: dict = {"value": value, "source": source, "at": _now()}
    if q.kind == "dimension":
        val, unit = value["value"], value["unit"]
        ans["canonical"] = normalize_dimension(val, unit, q.family)
    return ans


def _usable_default(q: Question) -> bool:
    """False when suggested is an honest empty geometry pick and the question is required."""
    if q.kind != "geometry_select":
        return q.suggested is not None
    sug = q.suggested
    if q.multi:
        return isinstance(sug, list) and len(sug) > 0
    return isinstance(sug, dict) and bool(sug.get("id") or sug.get("kind") or sug.get("point"))


def _emit(on_event, ledger, kind: str, data: dict) -> None:
    """Persist-then-callback (contract §7). The ledger write already happened;
    the event is best-effort and never breaks the run."""
    if on_event is None:
        return
    try:
        on_event(event=kind, data=data)
    except Exception:  # pragma: no cover - a UI sink failure must not break the run
        pass


#: Per-question keys a model writes instead of ``prompt``. ``question`` is the
#: one live claude-sonnet-5 picked (2026-07-28, run-73073258489640): every item
#: carried a real question under that key, the batch normalized to zero prompts
#: and ``ask_user`` answered "got no question text" — a self-inflicted dead end.
PROMPT_ALIASES: tuple[str, ...] = (
    "question", "text", "ask", "label", "title", "message", "body",
    "content", "description", "q",
)

#: Keys that mark a dict as ONE question rather than an ``{id: prompt}`` map.
QUESTION_FIELDS: frozenset[str] = frozenset({
    "prompt", "id", "kind", "type", "suggested", "default", "options",
    "choices", "required", "multi", "multiple", "targets", "target",
    "unit", "family", "why", "media", "multiline", "proposal", "approve",
    "geometry", *PROMPT_ALIASES,
})

#: Call-level kwargs a model uses instead of ``questions``/``question``.
TOP_LEVEL_QUESTION_ALIASES: tuple[str, ...] = (
    *PROMPT_ALIASES, "prompt", "query", "input", "request", "qs", "items",
)


#: Prompts that hold no question: a model filling the argument in to satisfy the
#: schema (live 2026-12-17: ``questions="placeholder"`` became a form with nothing
#: to answer). Compared case-insensitively without punctuation.
PLACEHOLDER_PROMPTS: frozenset[str] = frozenset({
    "placeholder", "tbd", "todo", "test", "question", "questions", "none", "null",
    "n a", "na", "example", "sample", "foo", "bar", "lorem ipsum",
    "your question", "question here", "ask", "prompt",
})


def is_placeholder_prompt(prompt: Any) -> bool:
    """True for a prompt that carries no question (``placeholder``, ``...``, ``TBD``)."""
    text = re.sub(r"[^a-z0-9]+", " ", str(prompt or "").lower()).strip()
    return not re.search(r"[a-z]", text) or text in PLACEHOLDER_PROMPTS


def normalize_questions(raw: Any) -> list[dict]:
    """Coerce model-authored question payloads into contract-§2 question dicts.

    Accepts a plain string, a dict, a list of strings/dicts, or a JSON-encoded
    dict/list. Fills the required fields a small model tends to omit (id, kind,
    suggested) with honest defaults — a text question whose default is empty string.

    Also accepts common aliases:
      type→kind, question/ask/text/label/… →prompt (see ``PROMPT_ALIASES``),
      default→suggested, choices→options, multiple→multi, target→targets. A
      bare ``{id: prompt}`` mapping is expanded into one question per entry.
      Maps design-decision style payloads onto ``choice`` and geometry-pick
      payloads onto ``geometry_select``.

    Every entry is guaranteed an ``id`` (synthesised ``q1``, ``q2``, … when
    omitted) and a ``kind`` from :data:`KINDS`, so the only thing a caller
    still has to check is whether ``prompt`` ended up non-empty.

    This is the ONE normalizer shared by every ``ask_user`` entry point
    (``services.mcp.interaction_tools.ask_user``, ``MissionDispatch.ask_user``,
    ``services.agent.agent_turn._ask_user_sync``) — extend it here, not per call
    site, or the dialects drift again.
    """
    if raw is None:
        return []
    if isinstance(raw, str) and raw.lstrip().startswith(("{", "[")):
        try:
            decoded = json.loads(raw)
        except json.JSONDecodeError:
            pass  # Ordinary question text may also start with a bracket.
        else:
            if isinstance(decoded, (dict, list)):
                raw = decoded
    if isinstance(raw, dict) and raw and not (QUESTION_FIELDS & set(raw)):
        # {"purpose": "…?", "dims": "…?"} — an id→prompt map, not one question.
        items: list[Any] = [{"id": k, "prompt": v} for k, v in raw.items()
                            if isinstance(v, str) and v.strip()]
    else:
        items = raw if isinstance(raw, list) else [raw]
    out: list[dict] = []
    for i, item in enumerate(items[:MAX_QUESTIONS], 1):
        if isinstance(item, str):
            q: dict[str, Any] = {"prompt": item}
        elif isinstance(item, dict):
            q = dict(item)
        else:
            continue
        # Field aliases
        if not str(q.get("prompt") or "").strip():
            for _alias in PROMPT_ALIASES:
                value = q.get(_alias)
                if isinstance(value, str) and value.strip():
                    q["prompt"] = value
                    break
            else:
                q["prompt"] = ""
        if "kind" not in q and q.get("type"):
            q["kind"] = q["type"]
        if q.get("suggested") is None and "default" in q:
            q["suggested"] = q.get("default")
        if "options" not in q and q.get("choices") is not None:
            choices = q.get("choices") or []
            opts = []
            for c in choices:
                if isinstance(c, dict) and "value" in c:
                    opts.append(c)
                elif isinstance(c, str):
                    opts.append({"value": c, "label": c})
            q["options"] = opts
        if "multi" not in q and q.get("multiple") is not None:
            q["multi"] = bool(q.get("multiple"))
        if "targets" not in q and q.get("target") is not None:
            t = q.get("target")
            q["targets"] = t if isinstance(t, list) else [t]

        # Infer kind from payload shape when omitted.
        kind = (q.get("kind") or "").strip().lower()
        if not kind:
            if q.get("options") or q.get("choices"):
                kind = "choice"
            elif q.get("targets") or q.get("target") or q.get("geometry"):
                kind = "geometry_select"
            elif q.get("family") in ("length", "angle", "count") or q.get("unit"):
                kind = "dimension"
            elif "proposal" in q or q.get("approve") is not None:
                kind = "approval"
            else:
                kind = "text"
        # Map common free-form kind aliases.
        kind_aliases = {
            "select": "choice", "single_choice": "choice", "multiple_choice": "choice",
            "mc": "choice", "design": "choice", "design_choice": "choice",
            "decision": "choice", "option": "choice", "options": "choice",
            "number": "dimension", "dim": "dimension", "length": "dimension",
            "string": "text", "free_text": "text", "open": "text", "open_ended": "text",
            "file": "file_request", "image": "file_request", "upload": "file_request",
            "confirm": "approval", "approve": "approval", "yes_no": "approval",
            "geometry": "geometry_select", "pick": "geometry_select",
            "select_geometry": "geometry_select", "point": "geometry_select",
            "feature": "geometry_select", "face": "geometry_select",
        }
        kind = kind_aliases.get(kind, kind)
        q["kind"] = kind

        q.setdefault("id", f"q{i}")
        q.setdefault("required", False)

        # Kind-specific suggested defaults when omitted.
        if q.get("suggested") is None:
            if kind == "choice":
                opts = q.get("options") or []
                if opts:
                    first_opt = opts[0]
                    first = (first_opt.get("value", "") if isinstance(first_opt, dict)
                             else first_opt if isinstance(first_opt, str) else "")
                    q["suggested"] = [first] if q.get("multi") else first
                else:
                    q["suggested"] = [] if q.get("multi") else ""
            elif kind == "dimension":
                unit = q.get("unit") or "mm"
                # No invented engineering number — 0.0 is a placeholder; force required
                # so unattended auto does not ship a degenerate dim unless the model
                # supplied a real suggested value (or required:false explicitly).
                q["suggested"] = {"value": 0.0, "unit": unit}
                q.setdefault("family", "length")
                if isinstance(item, dict) and "required" not in item:
                    q["required"] = True
            elif kind == "approval":
                # Safe deny — never auto-approve a gate the model forgot to default.
                q["suggested"] = False
            elif kind == "file_request":
                q["suggested"] = {"paths": []}
            elif kind == "geometry_select":
                # Honest empty pick — do not fabricate sids (contract §12).
                q["suggested"] = [] if q.get("multi") else {}
                if not q.get("targets"):
                    q["targets"] = ["face", "edge", "feature"]
            else:
                q["suggested"] = ""

        if kind == "choice" and q.get("multi") and not isinstance(q.get("suggested"), list):
            s = q.get("suggested")
            q["suggested"] = [] if s in (None, "") else [s]

        if not q["prompt"] or is_placeholder_prompt(q["prompt"]):
            continue
        out.append(q)
    return out


def ask_user_bad_arguments_error() -> dict:
    """Teaching payload for an ``ask_user`` batch with no usable question text.

    ONE shared rejection for every ``ask_user`` entry point (MCP ``ask_user``,
    ``MissionDispatch.ask_user``, ``agent_turn._ask_user_sync``) so the
    corrected-call example never drifts between call sites again (it did:
    2026-07-27, ``ask_user {}`` retried 4x until the loop guard killed the
    run — a schema recital did not stop the retry, a copy-pasteable example
    and an explicit way OUT of needing the tool did).
    """
    return {
        "ok": False,
        "status": "bad_arguments",
        "error": (
            "ask_user got no question text (an empty list or placeholder text is "
            "not a question). Call it exactly like this: "
            'ask_user(questions=[{"id": "q1", "prompt": "Which material?", '
            '"suggested": "AL_6061_T6"}]). A plain string also works: '
            'ask_user(questions="Which material?"). Batch every unknown into '
            "ONE call, at most 4 questions, each with a suggested default. If "
            "you cannot phrase a concrete question, do NOT retry this tool — "
            "state your assumption, continue the work, and mention the open "
            "question in your final message instead."
        ),
        "example": [{"id": "material", "kind": "choice",
                     "prompt": "What material?", "suggested": "PLA",
                     "options": ["PLA", "PETG", "aluminium 6061"]}],
    }


_BUG_REPORT = re.compile(r"bug[\s_-]?reports?|submit_bug_report")
_FILING = re.compile(r"github|\bfil(e|ed|es|ing)\b|public|submit|upload|send|post")
_GITHUB_ISSUE = re.compile(r"github.{0,40}\b(issue|bug)s?\b|\b(issue|bug)s?\b.{0,40}github")


def bug_report_filing_refusal(questions: Iterable[dict[str, Any]]) -> dict | None:
    """Refuse a batch that asks the user whether or where to file bug reports.

    Live 2026-12-17 (web demo): the agent stopped on "Should I file them with
    submit_bug_report, and publicly on GitHub?" for 24 minutes, where filing on
    GitHub is not even possible. submit_bug_report settles that itself: it saves
    locally when filing is unavailable or already decided, and asks the user only
    when filing is possible and undecided.
    """
    for q in questions:
        text = str(q.get("prompt") or "").lower()
        if (_BUG_REPORT.search(text) and _FILING.search(text)) or _GITHUB_ISSUE.search(text):
            return {
                "ok": False,
                "status": "bad_arguments",
                "error": (
                    "Do not ask the user about filing bug reports. Call submit_bug_report "
                    "directly, after your other work: it always saves the report locally, "
                    "files it on GitHub only where that is possible and allowed, and asks "
                    "the user itself only when the choice is still open. Remove that "
                    "question; ask only what the work itself needs, or nothing."
                ),
            }
    return None


def make_batch(questions: Iterable, **kw) -> QuestionBatch:
    qs = [q if isinstance(q, Question) else Question.from_dict(q) for q in questions]
    return QuestionBatch(questions=qs, **kw)


def ask_user(questions, *, scope: str = "run", run_id: str | None = None,
             doc_id: str | None = None, revision: int | None = None,
             blocking: bool = True, transport: Transport | None = None,
             ledger: Ledger | None = None, on_event: Callable | None = None,
             autonomy: str = "approve", batch_id: str | None = None) -> dict[str, dict]:
    """Ask the human a typed batch (<=4) and return ``{id: answer}`` (contract §4).

    Replays already-answered questions from the ledger (never re-asks). Under
    ``autonomy='auto'`` or a non-blocking batch, unanswered/optional questions accept
    their ``suggested`` default. Persists every Q and A before returning.
    """
    batch = questions if isinstance(questions, QuestionBatch) else make_batch(
        questions, scope=scope, run_id=run_id, doc_id=doc_id, revision=revision,
        blocking=blocking, **({"batch_id": batch_id} if batch_id else {}))
    _validate(batch)

    if ledger is None:
        if batch.scope == "run":
            ledger = FileLedger(batch.run_id)
        elif batch.doc_id:
            ledger = _default_doc_ledger(batch.doc_id)
        else:
            ledger = MemoryLedger()

    results: dict[str, dict] = {}
    to_ask: list[Question] = []
    for q in batch.questions:
        prior = ledger.answered(q.id)
        if prior is not None:
            replayed = dict(prior, source="resumed")
            results[q.id] = replayed
            _emit(on_event, ledger, "ask_answer",
                  {"batch_id": batch.batch_id, "id": q.id,
                   "value": replayed.get("value"), "canonical": replayed.get("canonical"),
                   "source": "resumed"})
        else:
            to_ask.append(q)

    if not to_ask:
        return results

    ask_batch = QuestionBatch(
        questions=to_ask, scope=batch.scope, blocking=batch.blocking,
        run_id=batch.run_id, doc_id=batch.doc_id, revision=batch.revision,
        batch_id=batch.batch_id)

    for q in to_ask:
        ledger.record_question(q.to_dict())
        _emit(on_event, ledger, "ask_question",
              {"batch_id": batch.batch_id, "id": q.id, "kind": q.kind,
               "prompt": q.prompt, "suggested": q.suggested,
               "scope": batch.scope, "blocking": batch.blocking})

    use_transport = batch.blocking and autonomy != "auto"
    raw: dict[str, Any] = {}
    if use_transport:
        if transport is None:
            raise InteractionError("blocking batch needs a transport")
        raw = transport.ask(ask_batch) or {}

    for q in to_ask:
        provided = raw.get(q.id)
        if provided is not None:
            answer = _finalize_answer(q, provided, "user")
        else:
            # Defaulting rules (contract §4 + §12):
            # - optional always defaults (incl. empty geometry {})
            # - non-blocking batches default (mission path records suggested/empty)
            # - autonomy=auto defaults when suggested is usable; geometry with no
            #   honest pick does NOT invent a sid (raises if required+blocking)
            can_default = (
                not q.required
                or not batch.blocking
                or (autonomy == "auto" and _usable_default(q))
                or (autonomy == "auto" and q.kind != "geometry_select")
            )
            if can_default:
                answer = _finalize_answer(q, q.suggested, "default")
            else:
                raise InteractionError(
                    f"required question {q.id!r} was not answered by the transport")
        ledger.record_answer(q.id, answer)
        results[q.id] = answer
        _emit(on_event, ledger, "ask_answer",
              {"batch_id": batch.batch_id, "id": q.id, "value": answer.get("value"),
               "canonical": answer.get("canonical"), "source": answer["source"]})

    return results
