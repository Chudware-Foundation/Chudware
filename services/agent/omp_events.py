"""Deterministic OMP RPC-frame to Chudware feed-event mapping.

Only streamed deltas produce visible assistant text. Completed message envelopes
are lifecycle records, so a final message cannot duplicate text already displayed.
Per-turn tool-call state retains bounded start arguments until the terminal frame.
"""

from __future__ import annotations

import hashlib
import json
import math
import re
import time
from collections import OrderedDict
from collections.abc import Mapping
from typing import Any

from services.agent import tool_images

_MAX_DELTA = 16 * 1024
_MAX_DETAIL = 4096
_MAX_PREVIEW = 2048
_MAX_LABEL = 240
_MAX_CALLS = 512
_MAX_TERMINALS = 4096
_MAX_TOOL_CONTENT = 64 * 1024
_MAX_ARTIFACTS = 8


class RpcFrameState:
    """One turn's bounded tool-start previews and terminal call identifiers."""

    def __init__(self) -> None:
        self._calls: OrderedDict[str, dict[str, Any]] = OrderedDict()
        self._terminals: OrderedDict[str, None] = OrderedDict()
        self._subagents: OrderedDict[str, str] = OrderedDict()
        self._nested_images: OrderedDict[str, set[str]] = OrderedDict()
        self._nested_blocks: dict[str, int] = {}
        self._image_blocks: OrderedDict[str, None] = OrderedDict()
        self._compactions = 0
        self._open_compaction = ""
        self._run_finished = False
        self._prompt_outcome: dict[str, Any] = {}
        self._turn_started_ms = 0

    def remember_turn_start(self, timestamp_ms: int) -> None:
        """The latest human message's OMP timestamp: the usage row's elapsed anchor."""
        if timestamp_ms > 0:
            self._turn_started_ms = timestamp_ms

    @property
    def turn_started_ms(self) -> int:
        return self._turn_started_ms

    def remember_prompt_outcome(self, data: Mapping[str, Any]) -> None:
        status = _name(data.get("status"))
        if status not in {"completed", "aborted", "error"}:
            status = "error"
        outcome: dict[str, Any] = {"status": status}
        error = data.get("error")
        if isinstance(error, Mapping):
            outcome["errorMessage"] = error.get("message", "")
            if error.get("model"):
                outcome["model"] = error["model"]
        elif error:
            outcome["errorMessage"] = error
        stop = _str(data, "stopReason", "stop_reason", "reason", limit=160)
        if stop:
            outcome["stop_reason"] = stop
        delegate = data.get("control_delegate")
        if stop == "manager_stop" and isinstance(delegate, Mapping):
            outcome["control_delegate"] = dict(delegate)
        self._prompt_outcome = outcome

    def finish_once(self) -> bool:
        if self._run_finished:
            return False
        self._run_finished = True
        return True

    def compaction_id(self, base: str, phase: str) -> str:
        """Shared id for one compaction's start, progress and end frames.

        OMP's compaction frames carry no id: ``phase`` "start" opens a new
        compaction, "end" closes the open one (opening one if none was seen).
        """
        if phase == "end" and not self._open_compaction and self._compactions:
            return ""
        if phase == "start" or not self._open_compaction:
            self._compactions += 1
            self._open_compaction = f"{base}:{self._compactions}"
        current = self._open_compaction
        if phase == "end":
            self._open_compaction = ""
        return current

    def remember_subagent(self, subagent_id: str, parent_tool_call_id: str) -> None:
        """Bind a task sub-agent to the parent ``task`` call that spawned it."""
        if not subagent_id or not parent_tool_call_id:
            return
        self._subagents[subagent_id] = parent_tool_call_id
        self._subagents.move_to_end(subagent_id)
        if len(self._subagents) > _MAX_CALLS:
            self._subagents.popitem(last=False)

    def subagent_parent(self, subagent_id: str) -> str:
        return self._subagents.get(subagent_id, "")

    def remember_images(self, owner: str, paths: list[str], blocks: list[str]) -> None:
        """Record what one call's row shows: for its owning Eval/bash call, the image
        paths; for every later row, the digests of the image blocks it accounted for."""
        if owner and (paths or blocks):
            self._nested_images.setdefault(owner, set()).update(paths)
            self._nested_images.move_to_end(owner)
            self._nested_blocks[owner] = self._nested_blocks.get(owner, 0) + len(blocks)
            if len(self._nested_images) > _MAX_CALLS:
                dropped, _ = self._nested_images.popitem(last=False)
                self._nested_blocks.pop(dropped, None)
        for digest in blocks:
            self._image_blocks[digest] = None
            if len(self._image_blocks) > _MAX_TERMINALS:
                self._image_blocks.popitem(last=False)

    def nested_images(self, call_id: str) -> set[str]:
        """Image paths already shown at the rows of the calls nested under *call_id*."""
        return self._nested_images.get(call_id, set())

    def nested_blocks(self, call_id: str) -> int:
        """How many image blocks the calls nested under *call_id* were sent."""
        return self._nested_blocks.get(call_id, 0)

    def image_block_seen(self, digest: str) -> bool:
        return digest in self._image_blocks

    def remember(self, call_id: str, data: Mapping[str, Any], *, executing: bool = False) -> None:
        if not call_id or call_id in self._terminals:
            return
        args = data.get("args", data.get("arguments", data.get("input")))
        display_args, xd_kind = _tool_display_args(args)
        preview = (
            "" if xd_kind else _str(data, "argsPreview", "args_preview", limit=_MAX_PREVIEW)
        )
        if (xd_kind == "call" or not preview) and display_args not in (None, {}, []):
            preview = _cap(_bounded(display_args), _MAX_PREVIEW)
        previous = self._calls.get(call_id, {})
        fields = {
            "tool_name": _str(data, "toolName", "tool_name", "tool", "name", limit=160),
            "target": _tool_target(display_args, data, xd_kind),
            "args_preview": preview,
            "args_digest": _digest(args) if args not in (None, {}, []) else "",
            "intent": _str(data, "intent", limit=_MAX_LABEL),
            "parent_id": _str(
                data, "parentToolCallId", "parent_tool_call_id", "parentId", "parent_id"
            ),
        }
        self._calls[call_id] = {
            key: value or previous.get(key, "") for key, value in fields.items()
        }
        # Streamed tool arguments can arrive well before execution. Time only
        # the first execution start, and keep its lifetime bounded by this entry.
        if "started_ns" in previous:
            self._calls[call_id]["started_ns"] = previous["started_ns"]
        elif executing:
            self._calls[call_id]["started_ns"] = time.monotonic_ns()
        self._calls.move_to_end(call_id)
        if len(self._calls) > _MAX_CALLS:
            self._calls.popitem(last=False)

    def complete(self, call_id: str) -> dict[str, Any] | None:
        if not call_id or call_id in self._terminals:
            return None
        saved = self._calls.pop(call_id, {})
        if "started_ns" in saved:
            saved["elapsed_ms"] = (time.monotonic_ns() - saved.pop("started_ns")) // 1_000_000
        self._terminals[call_id] = None
        if len(self._terminals) > _MAX_TERMINALS:
            self._terminals.popitem(last=False)
        return saved

    def terminal_seen(self, call_id: str) -> bool:
        return bool(call_id) and call_id in self._terminals

    def running_tool(self) -> str:
        """Name of the newest call still executing, or blank."""
        return next(
            (call["tool_name"] or "tool" for call in reversed(self._calls.values())
             if "started_ns" in call), "")


def _cap(value: Any, limit: int) -> str:
    if value is None:
        text = ""
    elif isinstance(value, str):
        text = value
    elif isinstance(value, (bool, int, float)):
        text = str(value)
    else:
        try:
            text = json.dumps(
                value, ensure_ascii=False, sort_keys=True, separators=(",", ":")
            )
        except (TypeError, ValueError):
            text = f"<{type(value).__name__}>"
    return text if len(text) <= limit else text[: limit - 1] + "…"


def _bounded(value: Any, depth: int = 0) -> Any:
    """Make unknown event data deterministic and bounded."""
    if depth >= 4:
        return _cap(value, 160)
    if value is None or isinstance(value, (bool, int, float)):
        return value
    if isinstance(value, str):
        return _cap(value, _MAX_DETAIL)
    if isinstance(value, Mapping):
        pairs = [(str(key), key) for key in value]
        pairs.sort(key=lambda pair: (pair[0], type(pair[1]).__name__))
        out = {
            _cap(text, 80): _bounded(value[key], depth + 1) for text, key in pairs[:32]
        }
        if len(pairs) > 32:
            out["_truncated_keys"] = len(pairs) - 32
        return out
    if isinstance(value, (list, tuple)):
        out = [_bounded(item, depth + 1) for item in value[:32]]
        if len(value) > 32:
            out.append({"_truncated_items": len(value) - 32})
        return out
    return f"<{type(value).__name__}>"


def _question_payload(q: Mapping[str, Any]) -> dict[str, Any]:
    """One contract-§2 question for the GUI card: known fields, bounded, structure kept.

    ``_bounded`` flattens below depth 4, which would turn every choice option of a
    batch into a string; the card needs ``options[i].value``/``label`` intact.
    """
    out: dict[str, Any] = {
        "id": _str(q, "id", limit=128),
        "kind": _str(q, "kind", limit=32) or "text",
        "prompt": _str(q, "prompt", limit=_MAX_DETAIL),
        "required": q.get("required") is True,
        "suggested": _bounded(q.get("suggested"), 2),
    }
    for key in ("why", "family", "proposal", "media", "doc_id"):
        text = _str(q, key, limit=_MAX_DETAIL if key in ("why", "proposal") else 128)
        if text:
            out[key] = text
    for key in ("multi", "multiline", "multiple"):
        if isinstance(q.get(key), bool):
            out[key] = q[key]
    options = q.get("options")
    if isinstance(options, list):
        rows = []
        for option in options[:32]:
            if isinstance(option, Mapping):
                row = {"value": _cap(option.get("value"), _MAX_LABEL)}
                label = _str(option, "label", limit=_MAX_LABEL)
                if label:
                    row["label"] = label
            else:
                row = {"value": _cap(option, _MAX_LABEL)}
            rows.append(row)
        out["options"] = rows
    for key in ("targets", "accept"):
        values = q.get(key)
        if isinstance(values, list):
            out[key] = [_cap(v, 64) for v in values[:16]]
    return out


def _canonical(value: Any) -> str:
    return json.dumps(
        _bounded(value), ensure_ascii=False, sort_keys=True, separators=(",", ":")
    )


def _digest(value: Any, length: int = 16) -> str:
    return hashlib.sha256(_canonical(value).encode("utf-8", "replace")).hexdigest()[
        :length
    ]


def _name(value: Any) -> str:
    return (
        str(value or "")
        .strip()
        .lower()
        .replace("-", "_")
        .replace(".", "_")
        .replace("/", "_")
    )


def _str(data: Mapping[str, Any], *keys: str, limit: int = _MAX_DETAIL) -> str:
    for key in keys:
        value = data.get(key)
        if isinstance(value, (str, int, float, bool)):
            return _cap(value, limit)
    return ""


def provider_error_detail(raw: Any) -> str:
    """Keep the HTTP status and provider message, without OMP's retry or request diagnostics."""
    if not isinstance(raw, str):
        return ""
    text = raw.partition("\nraw-http-request=")[0].strip()
    if text.startswith("Retry requires ") and "Original error: " in text:
        text = text.partition("Original error: ")[2].strip() or text
    status, _, body = text.partition(" ")
    if not (status.isdigit() and body.startswith("{")):
        return text
    try:
        parsed, _ = json.JSONDecoder().raw_decode(body)
    except (ValueError, RecursionError):
        return text
    error = parsed.get("error") if isinstance(parsed, Mapping) else None
    message = error.get("message") if isinstance(error, Mapping) else None
    if isinstance(message, str) and message.strip():
        return f"{status} {message.strip()}"
    return text


def _int(data: Mapping[str, Any], *keys: str, default: int = 0) -> int:
    for key in keys:
        value = data.get(key)
        if value is None or isinstance(value, bool):
            continue
        try:
            return max(0, int(value))
        except (TypeError, ValueError, OverflowError):
            pass
    return default


def _bool(data: Mapping[str, Any], *keys: str) -> bool | None:
    for key in keys:
        if key not in data:
            continue
        value = data[key]
        if isinstance(value, bool):
            return value
        if isinstance(value, (int, float)):
            return bool(value)
        if isinstance(value, str):
            value = value.strip().lower()
            if value in {"1", "true", "yes", "on"}:
                return True
            if value in {"0", "false", "no", "off"}:
                return False
    return None


def _flatten(frame: Mapping[str, Any]) -> tuple[str, dict[str, Any]]:
    """Prefer raw top-level AgentSessionEvent, but tolerate injected wrappers."""
    outer = dict(frame)
    body: Mapping[str, Any] = outer
    event = outer.get("event")
    if isinstance(event, Mapping):
        body = event
    elif isinstance(outer.get("params"), Mapping) and _name(outer.get("method")) in {
        "event",
        "agent_event",
        "rpc_event",
        "notification",
        "notify",
    }:
        body = outer["params"]
    nested = (
        body.get("data")
        if isinstance(body.get("data"), Mapping)
        else body.get("payload")
    )
    merged: dict[str, Any] = {}
    for source in (outer, body, nested if isinstance(nested, Mapping) else {}):
        for key, value in source.items():
            if key not in {"event", "params", "data", "payload"}:
                merged[key] = value
    event_name = event if isinstance(event, str) else ""
    if _name(body.get("type")) in {"custom", "custom_message"}:
        custom_type = body.get("customType", body.get("custom_type"))
        if isinstance(custom_type, str) and custom_type.strip():
            return _name(custom_type), merged
    for source in (body, merged):
        if event_name:
            break
        for key in ("event_type", "type", "kind", "name"):
            candidate = source.get(key)
            if isinstance(candidate, str) and _name(candidate) not in {
                "event",
                "agent_event",
                "rpc_event",
                "notification",
                "notify",
            }:
                event_name = candidate
                break
    return _name(event_name), merged


def _first(data: Mapping[str, Any], context: Mapping[str, Any], *keys: str) -> str:
    return _str(data, *keys) or _str(context, *keys)


def _link(
    data: Mapping[str, Any], context: Mapping[str, Any], event: str
) -> dict[str, Any]:
    run_id = _first(data, context, "run_id", "runId")
    session_id = _first(data, context, "session_id", "sessionId")
    node_id = (
        _first(
            data,
            context,
            "node_id",
            "nodeId",
            "agent_id",
            "agentId",
            "turn_id",
            "turnId",
        )
        or run_id
        or "run"
    )
    span_id = _str(
        data,
        "id",
        "event_id",
        "eventId",
        "span_id",
        "spanId",
        "tool_call_id",
        "toolCallId",
        "call_id",
        "callId",
        "message_id",
        "messageId",
    )
    if not span_id:
        span_id = "rpc-" + _digest({"event": event, "data": data, "context": context})
    parent_unknown = _bool(data, "parent_unknown") is True
    parent_id = "" if parent_unknown else _first(
        data,
        context,
        "parent_id",
        "parentId",
        "parent_span_id",
        "parentSpanId",
        "parent_tool_call_id",
        "parentToolCallId",
        "parent_call_id",
        "parentCallId",
    )
    actor = _first(data, context, "actor", "role", "agent_name", "agentName")
    out: dict[str, Any] = {"node_id": node_id, "id": span_id}
    if run_id:
        out["run_id"] = run_id
    if session_id:
        out["session_id"] = session_id
    if parent_id and parent_id != span_id:
        out["parent_id"] = parent_id
    if parent_unknown:
        out["parent_unknown"] = True
    if actor:
        out["actor"] = actor
    subagent_id = _str(data, "subagent_id", "subagentId")
    if subagent_id:
        out["subagent_id"] = subagent_id
    return out


def _linked(link: Mapping[str, Any], **payload: Any) -> dict[str, Any]:
    out = dict(link)
    out.update(payload)
    return out


def _status(
    link: Mapping[str, Any], phase: str, text: str, **extra: Any
) -> tuple[str, dict[str, Any]]:
    payload = _linked(link, phase=phase, text=_cap(text, _MAX_LABEL))
    payload.update(
        {key: value for key, value in extra.items() if value not in (None, "")}
    )
    return "status", payload


def _delta_text(data: Mapping[str, Any]) -> str:
    for key in ("text", "delta", "content", "value", "output"):
        value = data.get(key)
        if isinstance(value, str):
            return _cap(value, _MAX_DELTA)
        if isinstance(value, Mapping):
            nested = _delta_text(value)
            if nested or any(
                k in value for k in ("text", "delta", "content", "value", "output")
            ):
                return nested
    return ""


def _channel(event: str, data: Mapping[str, Any]) -> str:
    channel = _name(
        _str(
            data,
            "channel",
            "stream",
            "delta_type",
            "deltaType",
            "content_type",
            "contentType",
        )
    )
    if channel in {"thinking", "reasoning", "analysis", "thought"}:
        return "thinking"
    if any(word in event for word in ("thinking", "reasoning", "thought")):
        return "thinking"
    return "text"


def _tool_display_args(args: Any) -> tuple[Any, str]:
    """Unwrap OMP 18 journal CAD writes; read xd:// calls only consulted tool docs."""
    if not isinstance(args, Mapping) or not _str(args, "path").startswith("xd://"):
        return args, ""
    if "content" not in args:
        return {}, "docs"
    content = args["content"]
    if isinstance(content, Mapping):
        return content, "call"
    if isinstance(content, str) and len(content) <= _MAX_TOOL_CONTENT:
        try:
            parsed = json.loads(content)
        except (TypeError, ValueError):
            pass
        else:
            if isinstance(parsed, Mapping):
                return parsed, "call"
    return {}, "call"


def _tool_target(args: Any, data: Mapping[str, Any], xd_kind: str = "") -> str:
    if xd_kind == "docs":
        return "docs"
    explicit = _str(data, "target", "label", limit=120) if not xd_kind else ""
    if explicit:
        return explicit
    if isinstance(args, Mapping):
        tool = _name(_str(data, "toolName", "tool_name", "tool", limit=160))
        if tool in {"read", "fetch_cad_model"}:
            keys = ("url", "path", "name", "query")
        elif tool == "web_search" or tool.startswith("research_") or tool.endswith("_search"):
            keys = ("query", "url", "name", "path")
        elif tool.startswith("fs_"):
            keys = ("path", "file_path", "folder_path", "name")
        else:
            keys = (
                "name", "part_name", "assembly_name", "feature_name", "title",
                "query", "url", "file_path", "folder_path", "path", "doc_id",
                "feature", "feature_id", "id",
            )
        for key in keys:
            value = args.get(key)
            if isinstance(value, (str, int, float)) and str(value):
                return _cap(value, 120)
        family = _str(args, "family", limit=80)
        size = _str(args, "size", limit=80)
        if family or size:
            return _cap(" · ".join(part for part in (family, size) if part), 120)
    return ""


def _tool_progress(
    event: str, data: Mapping[str, Any], context: Mapping[str, Any]
) -> tuple[str, dict[str, Any]]:
    link = _link(data, context, event)
    call_id = _str(data, "toolCallId", "tool_call_id", "callId", "call_id")
    if call_id:
        link["id"] = call_id
    tool = _str(data, "toolName", "tool_name", "tool", "name", limit=160) or "tool"
    text = _str(
        data,
        "message",
        "statusText",
        "status_text",
        "text",
        "partialResult",
        "partial_result",
        limit=_MAX_LABEL,
    )
    # A host tool reports how far it is as ``{"progress_text": ...}``. Other structured
    # updates (a shell's streamed output) are not a status line.
    partial = data.get("partialResult")
    details = partial.get("details") if isinstance(partial, Mapping) else None
    progress = (
        _str(details, "progress_text", limit=_MAX_LABEL) if isinstance(details, Mapping) else ""
    )
    if not text:
        text = progress or "Running " + tool
    return _status(link, "tool", text, tool_name=tool, tool_call_id=call_id, progress=progress)


def _after_tool_end(link: Mapping[str, Any], state: RpcFrameState) -> tuple[str, dict[str, Any]]:
    """The status line once a call ended: calls run in parallel, so name one still open.

    Text only: the link is the ended call's, so a call id here would place the open call's
    row under the wrong parent.
    """
    tool = state.running_tool()
    return _status(link, "tool", "Running " + tool if tool else "Working")


def _result_text(result: Any) -> str:
    """Text of an OMP ``{content:[{type:"text",text}]}`` tool result.

    A failed builtin (unknown tool, a call skipped for a queued steer, a thrown
    tool error) reports its reason only here, with ``isError`` beside it.
    """
    if isinstance(result, str):
        return _cap(result, _MAX_PREVIEW)
    if not isinstance(result, Mapping) or not isinstance(result.get("content"), list):
        return ""
    parts = [
        item["text"]
        for item in result["content"][:8]
        if isinstance(item, Mapping)
        and item.get("type") == "text"
        and isinstance(item.get("text"), str)
    ]
    return _cap("\n".join(parts).strip(), _MAX_PREVIEW)


def _eval_failure_text(result: Any) -> str:
    """Prioritize an eval traceback and failed device calls over preceding stdout."""
    if not isinstance(result, Mapping):
        return _result_text(result)
    content = result.get("content")
    parts = [
        item["text"]
        for item in content[:8]
        if isinstance(item, Mapping)
        and item.get("type") == "text"
        and isinstance(item.get("text"), str)
    ] if isinstance(content, list) else []
    text = "\n".join(parts).strip()
    details = result.get("details")
    details = details if isinstance(details, Mapping) else {}
    if not text:
        cells = details.get("cells")
        if isinstance(cells, list):
            text = "\n".join(
                cell["output"] for cell in cells[:8]
                if isinstance(cell, Mapping) and isinstance(cell.get("output"), str)
            ).strip()
    marker = "Traceback (most recent call last):"
    pos = text.rfind(marker)
    traceback = text[pos:].strip() if pos >= 0 else ""
    sections: list[str] = []
    if traceback:
        lines = traceback.splitlines()
        # Python indents stack frames/source, but not the exception message.
        # Put that message first so the collapsed card shows the cause.
        for index, line in enumerate(lines[1:], 1):
            if line and not line[0].isspace():
                sections.append(_cap(line, 512))
                del lines[index]
                break
        traceback = "\n".join(lines)
        if len(traceback) > 1024:
            traceback = traceback[:511] + "…\n" + traceback[-511:]
        sections.append(traceback)
    events = details.get("statusEvents")
    if isinstance(events, list):
        for event in events[:32]:
            if not isinstance(event, Mapping) or event.get("hasError") is not True:
                continue
            reason = _str(event, "error", limit=256)
            if reason and reason not in traceback:
                # OMP 19 names the tool as ``op``; OMP 18 journals name its xd:// path.
                where = _str(event, "path", limit=160) or _str(event, "op", limit=160)
                sections.append(f"Tool error{f' ({where})' if where else ''}: {reason}")
                break
    if not sections:
        return _result_text(result) or _cap(text, _MAX_PREVIEW)
    stdout = text[:pos].strip() if pos >= 0 else text
    if stdout:
        sections.append("Earlier output:\n" + _cap(stdout, 600))
    return _cap("\n\n".join(sections), _MAX_PREVIEW)


def cad_result_payload(result: Any) -> Mapping[str, Any] | None:
    """The CAD tool's own structured result inside an OMP tool result.

    A direct host-tool call carries it as ``details``. A tool command run inside
    ``bash`` records it per command in ``details.toolCommands[].inner``; a failed
    command's payload wins over a later success. OMP 18 journals nest it as
    ``details.xdev.inner`` (``write xd://<tool>``). All reach OMP with ``isError``
    unset for a CAD ``{"ok": false, ...}`` result, a normal return, not an exception.
    """
    if not isinstance(result, Mapping):
        return None
    details = result.get("details")
    if isinstance(details, Mapping) and isinstance(details.get("toolCommands"), list):
        inner = [record.get("inner") for record in details["toolCommands"]
                 if isinstance(record, Mapping) and record.get("mode") == "execute"
                 and isinstance(record.get("inner"), Mapping)]
        failed = [payload for payload in inner if payload.get("ok") is False]
        details = (failed or inner or [None])[-1]
    elif isinstance(details, Mapping) and isinstance(details.get("xdev"), Mapping):
        details = details["xdev"].get("inner")
    return details if isinstance(details, Mapping) else None


def _image_refs(result: Any) -> list[dict[str, Any]]:
    """Every image reference a tool result's CAD payloads carry, in call order.

    A ``bash`` call can run several tool commands; each one's images count, not only
    those of the payload :func:`cad_result_payload` picks for the outcome.
    """
    details = result.get("details") if isinstance(result, Mapping) else None
    if isinstance(details, Mapping) and isinstance(details.get("toolCommands"), list):
        payloads = [record.get("inner") for record in details["toolCommands"]
                    if isinstance(record, Mapping) and record.get("mode") == "execute"]
    else:
        payloads = [cad_result_payload(result)]
    return tool_images.image_refs([item for item in payloads if isinstance(item, Mapping)])


def _withheld_images(paths: list[str], attached: int) -> set[str]:
    """The referenced images the model got no pixels for.

    Fallback for older envelopes and runtime tools without explicit delivery flags.
    Prefer unreadable files, then the last ones listed.
    """
    missing = len(paths) - attached
    if missing <= 0:
        return set()
    if attached == 0:
        return set(paths)
    withheld: list[str] = []
    for path in paths:
        try:
            tool_images.read_image_bytes(path)
        except tool_images.ImageUnavailable:
            withheld.append(path)
    withheld = withheld[:missing]
    for path in reversed(paths):
        if len(withheld) >= missing:
            break
        if path not in withheld:
            withheld.append(path)
    return set(withheld)


def _cad_failure(result: Any) -> Mapping[str, Any] | None:
    payload = cad_result_payload(result)
    return payload if payload is not None and payload.get("ok") is False else None


def _cad_failure_outcome(failure: Mapping[str, Any]) -> str:
    """``outcome_kind`` for a CAD ``ok:false`` payload (the feed's one vocabulary)."""
    status = _name(_str(failure, "status"))
    if status == "guardrail_blocked":
        return "guard_block"
    if failure.get("policy_refusal") is True:
        return "policy_refusal"
    if failure.get("timed_out") is True:
        return "timeout_unknown"
    try:
        from services.agent.tool_loop_guard import VALIDATION_FAILURE_STATUSES
    except Exception:  # noqa: BLE001 - classification is best-effort
        VALIDATION_FAILURE_STATUSES = frozenset()
    if status in VALIDATION_FAILURE_STATUSES:
        return "validation_error"
    return "tool_error"



def _tool_end(
    event: str,
    data: Mapping[str, Any],
    context: Mapping[str, Any],
    saved: Mapping[str, Any] | None = None,
    state: RpcFrameState | None = None,
) -> tuple[str, dict[str, Any]]:
    saved = saved or {}
    link = _link(data, context, event)
    call_id = _str(data, "toolCallId", "tool_call_id", "callId", "call_id")
    if call_id:
        link["id"] = call_id
    if saved.get("parent_id") and not _bool(data, "parent_unknown") and not _str(
        data, "parentToolCallId", "parent_tool_call_id", "parentId", "parent_id"
    ):
        link["parent_id"] = saved["parent_id"]
    tool = (
        _str(data, "toolName", "tool_name", "tool", "name", limit=160)
        or saved.get("tool_name")
        or "tool"
    )
    args = data.get("args", data.get("arguments", data.get("input", {})))
    result = data.get("result", data.get("output", data.get("response")))
    error = _str(
        data,
        "errorMessage",
        "error_preview",
        "error",
        "message",
        "reason",
        limit=_MAX_PREVIEW,
    )
    cancelled = event in {
        "tool_cancel",
        "tool_cancelled",
        "tool_canceled",
        "tool_call_cancelled",
        "tool_call_canceled",
        "host_tool_cancel",
    }
    ok = _bool(data, "ok", "success")
    if ok is None:
        is_error = _bool(data, "isError", "is_error")
        ok = not cancelled and is_error is not True and not bool(error)
    failure = _cad_failure(result)
    if failure is not None:
        ok = False
        error = error or _str(failure, "error", "reason", "status", limit=_MAX_PREVIEW)
    display_args, xd_kind = _tool_display_args(args)
    args_preview = (
        "" if xd_kind else _str(data, "argsPreview", "args_preview", limit=_MAX_PREVIEW)
    )
    if (xd_kind == "call" or not args_preview) and display_args not in (None, {}, []):
        args_preview = _cap(_bounded(display_args), _MAX_PREVIEW)
    args_preview = args_preview or saved.get("args_preview", "")
    target = _tool_target(display_args, data, xd_kind) or saved.get("target", "")
    payload: dict[str, Any] = {
        "tool_name": tool,
        "target": target,
        "args_digest": _str(data, "argsDigest", "args_digest", limit=64)
        or (saved.get("args_digest") if args in (None, {}, []) else None)
        or _digest(args),
        "result_digest": _str(data, "resultDigest", "result_digest", limit=64)
        or _digest(result),
        "ok": bool(ok),
        "latency_ms": _int(
            data, "latencyMs", "latency_ms", "durationMs", "duration_ms",
            default=saved.get("elapsed_ms", 0),
        ),
    }
    if args_preview:
        payload["args_preview"] = args_preview
    intent = _str(data, "intent", limit=_MAX_LABEL) or saved.get("intent", "")
    if intent:
        payload["intent"] = intent
    if not ok:
        payload["error_preview"] = (
            error
            or (_eval_failure_text(result) if tool.lower() == "eval" else _result_text(result))
            or ("cancelled" if cancelled else "tool failed")
        )
    outcome = _name(_str(data, "outcomeKind", "outcome_kind", "outcome"))
    if outcome in {
        "ok",
        "policy_refusal",
        "guard_block",
        "validation_error",
        "timeout_unknown",
        "internal_error",
        "tool_error",
    }:
        payload["outcome_kind"] = outcome
    elif failure is not None:
        payload["outcome_kind"] = _cad_failure_outcome(failure)
    executed = _bool(data, "executed")
    if executed is None and failure is not None:
        executed = _bool(failure, "executed")
    if executed is not None:
        payload["executed"] = executed
    bounded: list[dict[str, Any]] = []
    omitted = 0
    artifacts = data.get("artifacts")
    if isinstance(artifacts, list):
        for item in artifacts:
            if not isinstance(item, Mapping):
                continue
            path = _str(item, "path", limit=_MAX_PREVIEW)
            if not path:
                continue
            if len(bounded) >= _MAX_ARTIFACTS:
                omitted += 1
                continue
            kind = _name(_str(item, "kind"))
            bounded.append(
                {
                    "path": path,
                    "kind": kind if kind in {"image", "mesh", "file"} else "file",
                }
            )
    # Visual evidence the tool returned to the model (renders, section/clash
    # views) rides as path references, never inline bytes; failed geometry
    # checks carry diagnostic images too.
    evidence = cad_result_payload(result)
    referenced = []
    withheld = set()
    for ref in _image_refs(result):
        if ref["path"].strip():
            path = _cap(ref["path"], _MAX_PREVIEW)
            referenced.append(path)
            if ref.get("delivered") is False:
                withheld.add(path)
    # An explicit attachment failure also applies to an artifact already listed by OMP.
    for item in bounded:
        if item["kind"] == "image" and item["path"] in withheld:
            item["delivered"] = False
    blocks = tool_images.content_image_blocks(result)
    if isinstance(result, Mapping) and isinstance(result.get("content"), list):
        unmarked = [path for path in referenced if path not in withheld]
        withheld.update(_withheld_images(unmarked, len(blocks)))
    # A CAD call made from Eval or as a bash tool command has its own row, which
    # already shows its images: the owning row does not repeat them.
    nested = state.nested_images(call_id) if state is not None and call_id else set()
    seen = {item["path"] for item in bounded}
    shown: list[str] = []
    took_image = False
    for path in referenced:
        if path in nested:
            continue
        if path in seen:
            took_image = took_image or any(
                item["path"] == path and item["kind"] == "image" for item in bounded
            )
            continue
        seen.add(path)
        if len(bounded) >= _MAX_ARTIFACTS:
            omitted += 1
            continue
        entry: dict[str, Any] = {"path": path, "kind": "image"}
        if path in withheld:
            entry["delivered"] = False
        bounded.append(entry)
        shown.append(path)
        took_image = True
    # Pixels the model received with no path reference: what a runtime tool attached
    # itself (``read`` of an image file, a browser screenshot). Written to the render
    # cache so the row can show them. Eval attaches its bridged calls' images to the
    # cell result, resized or re-encoded: those are already on the nested rows, so they
    # are told apart by count as well as by content.
    digests = [
        hashlib.sha1(block["data"].encode("ascii", "replace")).hexdigest() for block in blocks
    ]
    fresh = [
        block for block, digest in zip(blocks, digests)
        if state is None or not state.image_block_seen(digest)
    ]
    accounted = state.nested_blocks(call_id) if state is not None and call_id else 0
    surplus = len(blocks) - max(len(referenced) - len(withheld), accounted)
    for block in fresh[-surplus:] if surplus > 0 else []:
        if len(bounded) >= _MAX_ARTIFACTS:
            omitted += 1
            continue
        path = tool_images.materialize_block(block)
        if path is None:
            continue
        bounded.append({"path": path, "kind": "image"})
        shown.append(path)
    if state is not None:
        owner = call_id.partition(":cmd:")[0] if ":cmd:" in call_id else (
            _str(data, "parentToolCallId", "parent_tool_call_id", "parentId", "parent_id")
            or saved.get("parent_id", "")
        )
        state.remember_images(owner, shown, digests)
    # A bounded copy per image under the conversation, which outlives the render cache.
    # A delegate session's id is not a conversation the GUI stores or deletes.
    conversation = None if context.get("delegate_session") else context.get("session_id")
    if isinstance(conversation, str) and conversation:
        for item in bounded:
            if item["kind"] != "image":
                continue
            copy = tool_images.transcript_copy(item["path"], conversation)
            if copy:
                item["thumb_path"] = copy
    if bounded:
        payload["artifacts"] = bounded
    if omitted:
        payload["artifacts_omitted"] = omitted
    caption = evidence.get("caption") if took_image and evidence is not None else None
    if isinstance(caption, str) and caption.strip():
        payload["image_caption"] = _cap(caption.strip(), _MAX_PREVIEW)
    usage = data.get("usage")
    if isinstance(usage, Mapping):
        payload["usage"] = {
            "prompt_tokens": _int(
                usage, "prompt_tokens", "input_tokens", "inputTokens"
            ),
            "context_tokens": _int(usage, "context_tokens", "contextTokens"),
            "cache_read": _int(
                usage, "cache_read", "cache_read_tokens", "cacheReadTokens"
            ),
        }
    return "agent.tool_call", _linked(link, **payload)


def _todos(
    data: Mapping[str, Any], context: Mapping[str, Any], event: str
) -> tuple[str, dict[str, Any]]:
    values = data.get("todos", data.get("items", data.get("tasks", [])))
    if not isinstance(values, list):
        values = []
    aliases = {
        "in_progress": "running",
        "inprogress": "running",
        "active": "running",
        "started": "running",
        "completed": "done",
        "complete": "done",
        "passed": "done",
        "pass": "done",
        "cancelled": "abandoned",
        "canceled": "abandoned",
        "skipped": "abandoned",
        "failed": "fail",
        "error": "fail",
        "open": "pending",
        "queued": "pending",
    }
    items = []
    for index, value in enumerate(values[:256]):
        item = {"title": value} if isinstance(value, str) else value
        if not isinstance(item, Mapping):
            continue
        raw_id = _str(item, "id", "todoId", "todo_id", "key", limit=120) or str(index)
        item_id = raw_id if ":" in raw_id else "todo:" + raw_id
        title = (
            _str(item, "title", "text", "content", "task", "name", limit=120)
            or f"Task {index + 1}"
        )
        status = _name(_str(item, "status", "state")) or "pending"
        status = aliases.get(
            status,
            status
            if status in {"pending", "running", "done", "fail", "abandoned"}
            else "pending",
        )
        row: dict[str, Any] = {
            "id": item_id,
            "title": title,
            "status": status,
            "kind": "task",
        }
        desc = _str(item, "desc", "description", "detail", limit=500)
        if desc:
            row["desc"] = desc
        parent = _str(item, "parentId", "parent_id", limit=120)
        if parent:
            row["parent_id"] = parent if ":" in parent else "todo:" + parent
        items.append(row)
    payload: dict[str, Any] = {
        "shape": "checklist",
        "title": _str(data, "title", limit=120) or "Plan",
        "revision": _int(data, "revision", "version"),
        "items": items,
    }
    summary = _str(data, "summary", limit=500)
    if summary:
        payload["summary"] = summary
    return "plan_state", _linked(_link(data, context, event), **payload)


def _subrun(
    data: Mapping[str, Any],
    context: Mapping[str, Any],
    event: str,
    status: str,
    default_purpose: str = "Subagent",
) -> tuple[str, dict[str, Any]]:
    link = _link(data, context, event)
    item_id = _str(data, "subagentId", "subagent_id", "agentId", "agent_id", "id")
    if item_id:
        link["id"] = item_id
        if "subagent" in event or _str(data, "subagentId", "subagent_id"):
            link["subagent_id"] = item_id
    purpose = _str(
        data, "purpose", "brief", "task", "title", "name", "message", limit=240
    )
    purpose = purpose or _str(data, "role", limit=120) or default_purpose
    payload: dict[str, Any] = {"purpose": purpose, "status": status}
    name = _str(data, "name", limit=160)
    if link.get("subagent_id") and name:
        payload["name"] = name
    parent_stage = _str(
        data, "parentStage", "parent_stage", "parentId", "parent_id", limit=120
    )
    if parent_stage:
        payload["parent_stage"] = parent_stage
    progress = data.get("progress")
    if isinstance(progress, (int, float)) and not isinstance(progress, bool):
        payload["progress"] = max(0.0, min(1.0, float(progress)))
    detail = _str(
        data,
        "detail",
        "output",
        "result",
        "error",
        "errorMessage",
        "finalError",
        "partialResult",
        limit=_MAX_DETAIL,
    )
    if detail:
        payload["detail"] = detail
    session_file = _str(data, "sessionFile", "session_file", limit=_MAX_PREVIEW)
    if session_file:
        payload["session_file"] = session_file
    return "sub_run", _linked(link, **payload)


def _terminal(
    data: Mapping[str, Any], context: Mapping[str, Any], default: bool
) -> bool:
    explicit = _bool(
        data, "isTerminal", "is_terminal", "terminal", "isFinal", "is_final", "final"
    )
    if explicit is None:
        explicit = _bool(context, "isTerminal", "is_terminal", "terminal")
    if explicit is not None:
        return explicit
    if _name(_str(data, "scope")) in {"run", "session", "root"}:
        return True
    if not _is_root(data, context):
        return False
    return default


def _is_root(data: Mapping[str, Any], context: Mapping[str, Any]) -> bool:
    """False for frames a nested agent produced inside the top-level stream."""
    subagent = _str(data, "subagentId", "subagent_id")
    agent = _str(data, "agentId", "agent_id")
    root = _str(context, "rootAgentId", "root_agent_id", "agentId", "agent_id")
    return not (
        subagent
        or (agent and root and agent != root)
        or _bool(context, "isSubagent", "is_subagent") is True
    )


def _conversation_root(data: Mapping[str, Any], context: Mapping[str, Any]) -> bool:
    """The conversation's own agent: neither a task sub-agent nor a delegate session.

    Gates the views OMP draws only for its main agent (usage rows, the wait row,
    the todo list); ``omp_roles`` marks a delegate's stream ``delegate_session``.
    """
    return _is_root(data, context) and _bool(context, "delegate_session") is not True


def _context_tokens(usage: Mapping[str, Any]) -> int:
    """OMP's ``calculateContextTokens``: the prefix the next request resends.

    Provider-reported occupancy wins; otherwise the completion total (the reply
    joins the prefix) minus provider orchestration tokens that never replay.
    """
    explicit = usage.get("contextTokens", usage.get("context_tokens"))
    if isinstance(explicit, (int, float)) and not isinstance(explicit, bool):
        return max(0, int(explicit))
    orchestration = usage.get("orchestration")
    replayless = (
        _int(orchestration, "input") + _int(orchestration, "output")
        + _int(orchestration, "cacheRead")
        if isinstance(orchestration, Mapping)
        else 0
    )
    total = _int(usage, "totalTokens", "total_tokens") or sum(
        _int(usage, key) for key in ("input", "output", "cacheRead", "cacheWrite")
    )
    return max(0, total - replayless)


def _assistant_context(
    data: Mapping[str, Any], context: Mapping[str, Any], link: Mapping[str, Any]
) -> tuple[str, dict[str, Any]] | None:
    """Measured occupancy from a finished top-level assistant message, if any."""
    message = data.get("message")
    if not isinstance(message, Mapping) or message.get("role") != "assistant":
        return None
    usage = message.get("usage")
    # OMP's own anchor skips aborted/error completions: their usage is partial.
    if not isinstance(usage, Mapping) or not _is_root(data, context) or _name(
        _str(message, "stopReason", "stop_reason")
    ) in {"error", "aborted"}:
        return None
    used = _context_tokens(usage)
    if used <= 0:
        return None
    return (
        "agent.context",
        _linked(
            link,
            used=used,
            cache_read=_int(usage, "cacheRead", "cache_read"),
            source="api",
            model=_str(message, "model", limit=200),
            provider=_str(message, "provider", limit=120),
        ),
    )


def _assistant_usage(
    data: Mapping[str, Any],
    context: Mapping[str, Any],
    link: Mapping[str, Any],
    state: RpcFrameState | None,
) -> tuple[str, dict[str, Any]] | None:
    """One billed top-level provider request: tokens, cache reads and timing.

    OMP's per-message usage row, read from the ``turn_end`` envelope so it lands
    after the tool calls that request made. Display-only; the prompt is untouched.
    """
    message = data.get("message")
    if not isinstance(message, Mapping) or message.get("role") != "assistant":
        return None
    usage = message.get("usage")
    if not isinstance(usage, Mapping) or not _conversation_root(data, context):
        return None
    payload: dict[str, Any] = {
        "input": _int(usage, "input"),
        "output": _int(usage, "output"),
        "cache_read": _int(usage, "cacheRead"),
        "cache_write": _int(usage, "cacheWrite"),
    }
    if not any(payload.values()):
        return None
    started = _int(message, "timestamp")
    completed = _int(message, "completedAt")
    for key, value in (
        ("timestamp_ms", started),
        ("completed_ms", completed),
        ("duration_ms", _int(message, "duration")),
        ("ttft_ms", _int(message, "ttft")),
    ):
        if value:
            payload[key] = value
    # OMP's Δ: from the human message that opened this turn to this completion.
    anchor = state.turn_started_ms if state is not None else 0
    if anchor and completed > anchor:
        payload["elapsed_ms"] = completed - anchor
    for key, value in (
        ("model", _str(message, "model", limit=200)),
        ("provider", _str(message, "provider", limit=120)),
        ("stop_reason", _str(message, "stopReason", limit=64)),
    ):
        if value:
            payload[key] = value
    row = _linked(link, **payload)
    row["id"] = f"usage:{started}" if started else "usage:" + str(link["id"])
    return "agent.usage", row


def _wait_row(
    event: str,
    data: Mapping[str, Any],
    context: Mapping[str, Any],
    call_id: str,
    terminal: bool,
) -> tuple[str, dict[str, Any]]:
    """OMP's builtin ``wait`` as one live row: "Waiting on 10 jobs" → "10 jobs settled".

    The tool streams ``details.jobs`` snapshots every half second while it blocks;
    the counts and wording follow OMP's own wait card.
    """
    result = data.get("result") if terminal else data.get("partialResult")
    details = result.get("details") if isinstance(result, Mapping) else None
    details = details if isinstance(details, Mapping) else {}
    raw_jobs = details.get("jobs")
    jobs = [j for j in raw_jobs if isinstance(j, Mapping)] if isinstance(raw_jobs, list) else []
    counts: dict[str, int] = {}
    for job in jobs:
        status = _name(job.get("status"))
        counts[status] = counts.get(status, 0) + 1
    total, running = len(jobs), counts.get("running", 0)
    agents = details.get("agents")
    agent_count = len(agents) if isinstance(agents, list) else 0

    def plural(n: int, word: str) -> str:
        return f"{n} {word}{'' if n == 1 else 's'}"

    waited = details.get("waited")
    sender = _str(details, "from", limit=120) or (
        _str(waited, "from", limit=120) if isinstance(waited, Mapping) else ""
    )
    if isinstance(waited, Mapping):
        purpose = f"Woke on a message from {sender}" if sender else "Woke on a message"
    elif details.get("interrupted") is True:
        purpose = "Wait interrupted"
    elif not total:
        if agent_count:
            purpose = f"{plural(agent_count, 'running agent')}, no jobs"
        else:
            purpose = "Nothing to wait for" if terminal else "Waiting on background jobs"
    elif running == total:
        purpose = f"Waiting on {plural(total, 'job')}"
    elif running:
        purpose = f"Waiting on {running} of {total} jobs"
    else:
        purpose = f"{plural(total, 'job')} settled"
    meta = [
        f"{counts[key]} {label}"
        for key, label in (("completed", "done"), ("failed", "failed"), ("cancelled", "cancelled"))
        if counts.get(key)
    ]
    if agent_count and total:
        meta.append(plural(agent_count, "agent"))
    if meta:
        purpose += " \u00b7 " + " \u00b7 ".join(meta)
    link = _link(data, context, event)
    if not terminal:
        status = "running"
    elif event in {"tool_cancel", "tool_cancelled", "tool_canceled"}:
        status = "cancelled"
    elif _bool(data, "isError", "is_error") is True:
        status = "fail"
    else:
        status = "done"
    row = _linked(link, id="wait:" + (call_id or link["id"]), purpose=purpose, status=status)
    if status == "fail":
        error = _result_text(result)
        if error:
            row["detail"] = error
    return "sub_run", row


_TODO_STATUS = {
    "pending": "pending",
    "in_progress": "running",
    "completed": "done",
    "abandoned": "abandoned",
    "blocked": "fail",
}


def _todo_phases(
    data: Mapping[str, Any], context: Mapping[str, Any], event: str, call_id: str
) -> tuple[str, dict[str, Any]] | None:
    """The root agent's OMP ``todo`` result (its full phased list) as ``plan_state``.

    Ids are ``todo:<phase>/<task>``: one writer scope, so a republished list
    prunes the tasks it removed. Statuses follow OMP; a blocked task is a failure
    whose blocker is its description.
    """
    result = data.get("result")
    details = result.get("details") if isinstance(result, Mapping) else None
    phases = details.get("phases") if isinstance(details, Mapping) else None
    if not isinstance(phases, list):
        return None
    items: list[dict[str, Any]] = []
    for phase in phases[:64]:
        tasks = phase.get("tasks") if isinstance(phase, Mapping) else None
        if not isinstance(tasks, list):
            continue
        name = _str(phase, "name", limit=120) or "Tasks"
        for task in tasks[:256]:
            content = _str(task, "content", limit=240) if isinstance(task, Mapping) else ""
            if not content or len(items) >= 512:
                continue
            row: dict[str, Any] = {
                "id": f"todo:{name}/{content}",
                "title": content,
                "status": _TODO_STATUS.get(_name(_str(task, "status")), "pending"),
                "kind": "task",
                "phase": name,
            }
            desc = _str(task, "blocker", "details", limit=500)
            if desc:
                row["desc"] = desc
            items.append(row)
    link = _link(data, context, event)
    link["id"] = "todo:" + (call_id or link["id"])
    return "plan_state", _linked(
        link, shape="phased_todo", title="Todo", revision=0, items=items
    )


def _finished(
    data: Mapping[str, Any], context: Mapping[str, Any], event: str
) -> tuple[str, dict[str, Any]]:
    status = _name(_str(data, "status", "outcome", "phase"))
    if status in {"ok", "success", "completed", "complete", "pass", "passed"}:
        status = "done"
    elif status in {"cancel", "canceled", "cancelled", "aborted"}:
        status = "cancelled"
    elif status in {"error", "failed", "failure"}:
        status = "failed"
    payload: dict[str, Any] = {"status": status or "done"}
    stop = _str(data, "stopReason", "stop_reason", "reason", limit=160)
    error = _str(
        data, "errorDetail", "error_detail", "errorMessage", "error", limit=_MAX_PREVIEW
    )
    human = _str(data, "errorHuman", "error_human", limit=500)
    model = _str(data, "model", "modelId", "model_id", limit=200)
    if stop:
        payload["stop_reason"] = stop
        delegate = data.get("control_delegate")
        if stop == "manager_stop" and isinstance(delegate, Mapping):
            payload["control_delegate"] = dict(delegate)
    if error:
        payload["error_detail"] = provider_error_detail(error)
    if human:
        payload["error_human"] = human
    if model:
        payload["model"] = model
    return "run_finished", _linked(_link(data, context, event), **payload)


def _unknown(
    event: str, data: Mapping[str, Any], context: Mapping[str, Any]
) -> tuple[str, dict[str, Any]]:
    label = event or "unknown"
    status = _name(_str(data, "status", "state")) or "done"
    status = {
        "started": "running",
        "start": "running",
        "active": "running",
        "in_progress": "running",
        "complete": "done",
        "completed": "done",
        "success": "done",
        "ok": "done",
        "failed": "fail",
        "failure": "fail",
        "error": "fail",
    }.get(status, status)
    payload = {
        "purpose": _cap("Agent · " + label.replace("_", " "), 120),
        "status": status,
        "rpc_event": _cap(label, 120),
        "detail": _cap(_canonical(data), _MAX_DETAIL),
    }
    parent = _first(
        data, context, "parentStage", "parent_stage", "parentId", "parent_id"
    )
    if parent:
        payload["parent_stage"] = _cap(parent, 120)
    return "sub_run", _linked(_link(data, context, label), **payload)


def _message_update(
    data: Mapping[str, Any], context: Mapping[str, Any], state: RpcFrameState | None
) -> list[tuple[str, dict[str, Any]]]:
    assistant_event = data.get("assistantMessageEvent")
    if not isinstance(assistant_event, Mapping):
        assistant_event = data.get("assistant_message_event")
    if not isinstance(assistant_event, Mapping):
        return [_unknown("message_update", data, context)]
    child = dict(assistant_event)
    message = data.get("message")
    if isinstance(message, Mapping):
        for key in ("id", "messageId", "message_id", "parentId", "parent_id", "role"):
            if key in message and key not in child:
                child[key] = message[key]
    for key in (
        "messageId",
        "message_id",
        "runId",
        "run_id",
        "sessionId",
        "session_id",
        "turnId",
        "turn_id",
        "agentId",
        "agent_id",
        "subagentId",
        "subagent_id",
    ):
        if key in data and key not in child:
            child[key] = data[key]
    if _name(child.get("type")) == "start":
        return _response_restarted(child, context)
    return map_rpc_frame(child, context, state)


def _response_restarted(
    data: Mapping[str, Any], context: Mapping[str, Any]
) -> list[tuple[str, dict[str, Any]]]:
    """A second ``start`` inside one assistant message: the provider request restarted.

    OMP turns a response's first ``start`` into ``message_start``; a later one
    means the stream was recovered (dropped/stalled connection, steer commit) and
    the partial output was discarded. It used to surface as an "Agent · start" row
    after minutes of silence.
    """
    ids = {
        key: data[key]
        for key in ("id", "messageId", "message_id", "runId", "run_id", "turnId", "turn_id")
        if key in data
    }
    link = _link(ids, context, "response_restart")
    row = _linked(
        link,
        id="response-restart:" + link["id"],
        purpose="Model response restarted",
        status="retry",
        detail="The provider stream was interrupted; the request was re-sent and its "
        "partial output discarded.",
    )
    return [
        ("sub_run", row),
        _status(link, "response_restart", "Waiting for model (response restarted)"),
    ]


_COMPACTION_TRIGGERS = {
    "overflow": " (window overflowed)",
    "idle": " (idle cleanup)",
    "incomplete": " (recovering an incomplete reply)",
}


def _compaction(
    event: str,
    data: Mapping[str, Any],
    context: Mapping[str, Any],
    link: Mapping[str, Any],
    state: RpcFrameState | None,
) -> tuple[str, dict[str, Any]]:
    """One ``sub_run`` per compaction, upserted from its start to its end frame.

    OMP's compaction frames carry no shared id, and their ``reason``
    (``threshold``) / ``action`` (``context-full``) are enum values. Until
    2026-10-04 the feed showed a "threshold" row that never closed beside a
    separate "context-full" row, and nothing said the agent was compacting.
    """
    # A trim (shake/spotlight) returns no ``result``. It worked when it carries no error, or
    # one that only says the tokens it reclaimed were not enough and another method follows.
    message = str(data.get("errorMessage") or "")
    trimmed = (data.get("action") in {"shake", "spotlight"} and data.get("skipped") is False
               and (not message or " reclaimed ~" in message))
    if event.endswith(("start", "started")):
        phase, status = "start", "running"
    elif event.endswith(("update", "progress")):
        phase, status = "update", "running"
    elif _bool(data, "aborted") is True:
        phase, status = "end", "cancelled"
    elif _bool(data, "skipped") is True:
        phase, status = "end", "skipped"
    elif trimmed:
        phase, status = "end", "done"
    elif (event.endswith("failed") or data.get("errorMessage")
          or (event in {"manual_compaction_end", "auto_compaction_end"}
              and not isinstance(data.get("result"), Mapping))):
        phase, status = "end", "fail"
    else:
        phase, status = "end", "done"
    item_id = _str(data, "compactionId", "compaction_id", "id", limit=160)
    if not item_id:
        base = "compaction:" + (_first(data, context, "run_id", "runId") or link["node_id"])
        item_id = state.compaction_id(base, phase) if state is not None else base
    verb = "Auto-compacting" if event.startswith("auto_") else "Compacting"
    if status == "running":
        trigger = _name(data.get("reason"))
        purpose = f"{verb} context" + _COMPACTION_TRIGGERS.get(trigger, "")
    elif status == "done":
        purpose = "Context compacted"
        result = data.get("result")
        if isinstance(result, Mapping):
            before = _int(result, "tokensBefore", "tokens_before")
            after = _int(result, "tokensAfter", "tokens_after")
            if before > 0 and after > 0:
                before_mark = "~" if result.get("tokensBeforeEstimated") is True else ""
                after_mark = "~" if result.get("tokensAfterEstimated") is True else ""
                purpose += f" ({before_mark}{before / 1000:.1f}k to {after_mark}{after / 1000:.1f}k tokens)"
            elif before > 0:
                mark = "~" if result.get("tokensBeforeEstimated") is True else ""
                purpose += f" (was {mark}{before / 1000:.1f}k tokens)"
    else:
        purpose = f"Context compaction {'failed' if status == 'fail' else status}"
    if status != "running" and _bool(data, "willRetry", "will_retry") is True:
        purpose += " \u00b7 retrying the request"
    row = _linked(link, id=item_id, purpose=purpose, status=status)
    error = _str(data, "errorMessage", "error", limit=_MAX_DETAIL)
    if error:
        row["detail"] = error
    return "sub_run", row


def _remember_tool_call(tool_call: Any, state: RpcFrameState | None) -> None:
    if state is None or not isinstance(tool_call, Mapping):
        return
    call_id = _str(tool_call, "toolCallId", "id")
    if not call_id:
        return
    normalized = dict(tool_call)
    normalized["toolName"] = _str(tool_call, "toolName", "name")
    state.remember(call_id, normalized)


_SUBAGENT_STATUS = {
    "pending": "running",
    "started": "running",
    "running": "running",
    "completed": "done",
    "failed": "fail",
    "aborted": "fail",
}
_SUBAGENT_TOOL_EVENTS = frozenset(
    {"tool_execution_start", "tool_execution_update", "tool_execution_end"}
)


def _number(data: Mapping[str, Any], key: str) -> float | None:
    """A present, finite, non-negative number; anything else is absent."""
    value = data.get(key)
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    if not math.isfinite(value) or value < 0:
        return None
    return float(value)


def _count(data: Mapping[str, Any], key: str) -> int | None:
    """``_number`` as an int."""
    value = _number(data, key)
    return None if value is None else int(value)


def _subagent_usage(body: Mapping[str, Any]) -> dict[str, Any]:
    """OMP's ``AgentProgress`` run totals for a task sub-agent's ``sub_run`` card.

    ``requests`` (assistant requests), ``tokens`` (input + output + cacheWrite
    over the run), ``context_tokens`` / ``context_window`` (the latest request's
    prefix against the model's window), ``cost_usd``, ``duration_ms`` and
    ``resolved_model`` are added only when the frame carries them as numbers
    (strings for the model): a lifecycle frame carries none, a progress frame
    all of them, so the consumer keeps the latest value of each.
    ``retry_state`` is a snapshot: present only while the sub-agent sleeps
    between provider retries, so a progress frame without it means none is pending.
    """
    usage: dict[str, Any] = {}
    for source, key in (
        ("requests", "requests"),
        ("tokens", "tokens"),
        ("contextTokens", "context_tokens"),
        ("contextWindow", "context_window"),
        ("durationMs", "duration_ms"),
    ):
        value = _count(body, source)
        if value is not None:
            usage[key] = value
    cost = _number(body, "cost")
    if cost is not None:
        usage["cost_usd"] = round(cost, 6)
    model = body.get("resolvedModel")
    if isinstance(model, str) and model.strip():
        usage["resolved_model"] = _cap(model.strip(), 200)
    retry = body.get("retryState")
    if isinstance(retry, Mapping):
        state: dict[str, Any] = {}
        for source, key in (
            ("attempt", "attempt"),
            ("maxAttempts", "max_attempts"),
            ("delayMs", "delay_ms"),
        ):
            value = _count(retry, source)
            if value is not None:
                state[key] = value
        error = retry.get("errorMessage")
        if isinstance(error, str) and error.strip():
            state["error"] = _cap(provider_error_detail(error), 160)
        usage["retry_state"] = state
    return usage


def _subagent_frame(
    kind: str,
    frame: Mapping[str, Any],
    ctx: Mapping[str, Any],
    state: RpcFrameState | None,
) -> list[tuple[str, dict[str, Any]]] | None:
    """Map OMP's ``subagent_*`` subscription frames with their lineage.

    ``subagent_lifecycle``/``subagent_progress`` upsert ONE ``sub_run`` per task
    sub-agent (id = the sub-agent id, parent = the spawning ``task`` call).
    ``subagent_event`` wraps the sub-agent's own AgentSessionEvent: its tool
    frames map exactly like the parent's, stamped with ``subagent_id`` and the
    ``task`` call as ``parent_id`` so the execution trace nests them; its text,
    thinking and lifecycle frames are the sub-agent's private transcript and
    must never render as the parent's reply. ``None`` falls back to the generic
    mapping for a shape this does not recognize.
    """
    payload = frame.get("payload")
    if not isinstance(payload, Mapping):
        return None
    if kind == "subagent_event":
        subagent_id = _str(payload, "id", limit=160)
        inner = payload.get("event")
        if not subagent_id or not isinstance(inner, Mapping):
            return None
        if _name(inner.get("type")) not in _SUBAGENT_TOOL_EVENTS:
            return []
        parent = state.subagent_parent(subagent_id) if state is not None else ""
        # Marked nested: root-only projections (wait row, todo plan) skip child calls.
        mapped = map_rpc_frame(inner, {**ctx, "is_subagent": True}, state)
        for _kind, body in mapped:
            body["subagent_id"] = subagent_id
            if parent:
                body["parent_id"] = parent
        return mapped
    if kind == "subagent_progress":
        progress = payload.get("progress")
        if not isinstance(progress, Mapping):
            return None
        body: Mapping[str, Any] = {**payload, **progress}
    else:
        body = payload
    subagent_id = _str(body, "id", limit=160)
    if not subagent_id:
        return None
    parent = _str(body, "parentToolCallId", "parent_tool_call_id", limit=160)
    if state is not None:
        parent = parent or state.subagent_parent(subagent_id)
        state.remember_subagent(subagent_id, parent)
    raw_status = _name(_str(body, "status"))
    # The id IS the spawner-assigned task name (`tasks[].name`, `Parent.Child` when
    # nested); `agent` is only the definition type ("task", "scout") and
    # `description` a late tiny-model label, so neither may stand in for the name.
    description = _str(body, "description", limit=240)
    work: dict[str, Any] = {
        "subagent_id": subagent_id,
        "purpose": description or subagent_id,
    }
    if parent:
        work["parent_tool_call_id"] = parent
    session_file = _str(body, "sessionFile", limit=_MAX_PREVIEW)
    if session_file:
        work["sessionFile"] = session_file
    detail = "aborted" if raw_status == "aborted" else _str(body, "lastIntent")
    if detail:
        work["detail"] = detail
    event, row = _subrun(work, ctx, kind, _SUBAGENT_STATUS.get(raw_status, "running"))
    row["name"] = subagent_id
    agent_type = _str(body, "agent", limit=120)
    if agent_type:
        row["agent_type"] = agent_type
    if description:
        row["description"] = description
    row.update(_subagent_usage(body))
    return [(event, row)]



# OMP IRC record customTypes -> agent.message channel. `irc:incoming` is a
# message delivered to the session whose stream carries it (the top-level stream
# is the main agent's); `irc:relay` mirrors sub-agent <-> sub-agent traffic onto
# the main session; `irc:workpool` is a workpool dispatch card.
_IRC_CHANNELS = {"irc:incoming": "irc", "irc:relay": "irc", "irc:workpool": "pool"}
_IRC_MAIN_AGENT = "Main"   # OMP MAIN_AGENT_ID
_IRC_HEADER = re.compile(r"^\[(?:IRC|pool)[^\]\n]{0,300}\]\s*", re.IGNORECASE)


def _irc_message(
    data: Mapping[str, Any], link: Mapping[str, Any]
) -> list[tuple[str, dict[str, Any]]]:
    """One ``irc_message`` frame as an ``agent.message`` transcript row.

    Display-only forwarding of inter-agent traffic: sender, recipient and the
    message body (never the rendered prompt wrapper around it).
    """
    message = data.get("message")
    if not isinstance(message, Mapping):
        return []
    raw_details = message.get("details")
    details: Mapping[str, Any] = raw_details if isinstance(raw_details, Mapping) else {}
    custom = _str(message, "customType", limit=64)
    content = _str(message, "content", limit=_MAX_DETAIL)
    sender = _str(details, "from", limit=120)
    if not sender:
        found = re.search(r"from agent `([^`]{1,120})`", content)
        sender = found.group(1) if found else ""
    recipient = _str(details, "to", limit=120)
    if not recipient and custom == "irc:incoming":
        recipient = _IRC_MAIN_AGENT
    text = _str(details, "message", "body", limit=_MAX_DETAIL)
    if not text:
        text = _IRC_HEADER.sub("", content, count=1).strip()
    if not text:
        return []
    payload = _linked(
        link,
        channel=_IRC_CHANNELS.get(custom, "irc"),
        to=recipient,
        text=text,
    )
    payload["from"] = sender or "agent"
    timestamp = _int(message, "timestamp")
    if timestamp:
        payload["timestamp"] = timestamp
    message_id = _str(details, "id", limit=160)
    if message_id:
        payload["message_id"] = message_id
    reply_to = _str(details, "replyTo", "reply_to", limit=160)
    if reply_to:
        payload["reply_to"] = reply_to
    mode = _str(details, "mode", limit=32)
    if mode:
        payload["mode"] = mode
    return [("agent.message", payload)]


def map_rpc_frame(
    frame: Mapping[str, Any],
    context: Mapping[str, Any] | None = None,
    state: RpcFrameState | None = None,
) -> list[tuple[str, dict[str, Any]]]:
    """Map one raw ``AgentSessionEvent`` to ordered Chudware feed shapes."""
    ctx: Mapping[str, Any] = context if isinstance(context, Mapping) else {}
    if not isinstance(frame, Mapping):
        return [_unknown("invalid_frame", {"value": _bounded(frame)}, ctx)]
    kind = _name(frame.get("type"))
    if kind in {"subagent_event", "subagent_lifecycle", "subagent_progress"}:
        mapped = _subagent_frame(kind, frame, ctx, state)
        if mapped is not None:
            return mapped
    event, data = _flatten(frame)
    if event in {
        "message_start",
        "message_started",
        "message_end",
        "message_completed",
        "message_complete",
        "turn_end",
        "turn_completed",
        "turn_complete",
    } and isinstance(data.get("message"), Mapping):
        if event in {"message_end", "message_completed", "message_complete"}:
            content = data["message"].get("content")
            if isinstance(content, list):
                for item in content[:32]:
                    if isinstance(item, Mapping) and _name(item.get("type")) == "toolcall":
                        _remember_tool_call(item, state)
        # Lifecycle frames carry linkage inside message; copy only identifiers.
        # Content remains intentionally suppressed because its deltas already rendered.
        normalized = dict(data)
        message = data["message"]
        for key in ("id", "messageId", "message_id", "parentId", "parent_id", "role"):
            if key in message and key not in normalized:
                normalized[key] = message[key]
        data = normalized
        if (
            state is not None
            and message.get("role") == "user"
            and message.get("attribution") != "agent"
        ):
            state.remember_turn_start(_int(message, "timestamp"))
    link = _link(data, ctx, event or "unknown")

    if event == "message_update":
        return _message_update(data, ctx, state)

    # RPC control snapshots and prompt correlations are not agent feed activity.
    # In particular, prompt_result follows agent_end and must not create a
    # second completion row; session_settled can arrive after background jobs.
    if event in {
        "available_commands_update",
        "available_commands_updated",
        "credential_pin",
        "credential_unpin",
        "eager_todo_prelude",
        "queue_update",
    }:
        return []
    if event == "prompt_result":
        if state is not None:
            state.remember_prompt_outcome(data)
        if _bool(data, "sessionSettled", "session_settled") is not True:
            return []
        if state is not None and not state.finish_once():
            return []
        return [_finished(state._prompt_outcome if state is not None else data, ctx, event)]
    if event == "session_settled":
        # A settlement can also follow session transitions or maintenance without
        # any admitted prompt. It must not manufacture a successful user turn.
        if state is None or not state._prompt_outcome or not state.finish_once():
            return []
        return [_finished(state._prompt_outcome, ctx, event)]
    if event == "session_exit":
        return [_status(link, "session_end", "Session exited")]
    if event == "title_change":
        title = _str(data, "title", limit=_MAX_LABEL)
        return [
            _status(link, "title_change", title or "Conversation title changed", title=title)
        ]
    if event in {"notice", "agent_progress_nudge"}:
        text = _str(data, "text", "message", "content", limit=_MAX_LABEL)
        if not text:
            return []
        if event == "notice":
            return [_status(link, "notice", text, lasting=data.get("lasting") is True or None)]
        # reason "turn_budget" marks the pre-expiry reminder of a budgeted turn.
        return [_status(link, "progress_nudge", text, reason=_str(data, "reason"),
                        budget_s=data.get("budget_s"), remaining_s=data.get("remaining_s"))]
    if event == "irc_message":
        return _irc_message(data, link)
    if event == "agent_question":
        questions = [
            _question_payload(q)
            for q in (data.get("questions") or [])[:8]
            if isinstance(q, Mapping)
        ]
        batch_id = _str(data, "batch_id", "batchId", limit=128)
        if not batch_id or not questions:
            return []
        payload = _linked(
            link,
            batch_id=batch_id,
            prompt=questions[0]["prompt"],
            questions=questions,
        )
        agent_id = _str(data, "agent_id", "agentId", limit=128)
        if agent_id:
            payload["agent_id"] = agent_id
        return [("agent.question", payload)]
    if event == "agent_answer":
        batch_id = _str(data, "batch_id", "batchId", limit=128)
        if not batch_id:
            return []
        payload = _linked(
            link,
            batch_id=batch_id,
            source=_str(data, "source", limit=32) or "cancelled",
        )
        answers = data.get("answers")
        if isinstance(answers, Mapping) and answers:
            payload["answers"] = _bounded(answers, 1)
        reply = _str(data, "reply", limit=_MAX_DETAIL)
        if reply:
            payload["reply"] = reply
        events = [("agent.answer", payload)]
        steer_id = _str(data, "steer_id", "steerId", limit=128)
        if payload["source"] == "reply" and steer_id:
            events.append(("agent.steer", _linked(link, steer_id=steer_id, status="delivered")))
        return events
    if event == "agent_steer":
        steer_id = _str(data, "steer_id", "steerId", limit=128)
        status = _str(data, "status", limit=32)
        if not steer_id or status not in {"delivered", "carried"}:
            return []
        return [("agent.steer", _linked(link, steer_id=steer_id, status=status))]

    # OMP session events with no feed row of their own. Without these they fell
    # through to _unknown() and showed their raw JSON in the chat.
    if event == "advisor_yielded":
        return []
    if event == "retry_fallback_succeeded":
        model = _str(data, "model", limit=160)
        return [_status(link, "notice", "Continued on fallback model" + (f" {model}" if model else ""))]
    if event == "ttsr_triggered":
        rules = data.get("rules") if isinstance(data.get("rules"), list) else []
        names = [_str(rule, "name", limit=80) for rule in rules[:8] if isinstance(rule, Mapping)]
        names = [name for name in names if name]
        return [_status(link, "notice", "Applied rule" + ("s" if len(names) != 1 else "")
                        + (": " + ", ".join(names) if names else ""))]
    if event == "goal_updated":
        goal = data.get("goal") if isinstance(data.get("goal"), Mapping) else {}
        objective = _str(goal, "objective", limit=_MAX_LABEL)
        status = _str(goal, "status", limit=40).replace("-", " ")
        if not objective:
            return [_status(link, "notice", "Goal cleared")]
        return [_status(link, "notice", f"Goal {status or 'updated'}: {objective}")]

    deltas = {
        "assistant_delta",
        "message_delta",
        "text_delta",
        "output_delta",
        "output_text_delta",
        "content_delta",
        "thinking_delta",
        "reasoning_delta",
        "thought_delta",
        "text",
        "thinking",
        "reasoning",
    }
    if event in deltas:
        # Empty/whitespace text flushes retain their text channel.  feed.cpp ignores
        # them as boundaries, so they cannot fragment an active Thinking box.
        return [
            (
                "assistant_delta",
                _linked(link, channel=_channel(event, data), text=_delta_text(data)),
            )
        ]

    # Assistant content-block boundaries. Each is fully represented by the stream it
    # brackets: text_*/thinking_* by their own deltas above, toolcall_* by the
    # tool_execution_* lifecycle that actually runs the call. The *_end frames also
    # carry the finished content/toolCall, which must never replay as visible text or
    # as a second tool row. They are boundaries, not activity — emit no row.
    # Until 2026-09-03 they fell through to _unknown() and every turn's live feed was
    # dozens of "Chudcode · toolcall delta" / "Chudcode · text end" rows that pushed
    # the actual answer out of view.
    if event == "toolcall_end":
        _remember_tool_call(data.get("toolCall"), state)
    if event in {
        "text_start",
        "text_end",
        "thinking_start",
        "thinking_end",
        "toolcall_start",
        "toolcall_delta",
        "toolcall_end",
        # Streamed tool arguments (edit previews): the tool_execution_* lifecycle owns the row.
        "tool_stream_update",
    }:
        return []

    if event in {"agent_start", "agent_started", "run_start", "run_started"}:
        payload = _linked(link, status="running")
        model = _str(data, "model", "modelId", "model_id", limit=200)
        if model:
            payload["model"] = model
        return [("run_started", payload)]
    lifecycle = {
        "session_start": ("session_start", "Session started"),
        "session_started": ("session_start", "Session started"),
        "session_created": ("session_start", "Session started"),
        # The provider request is in flight from turn_start until its first delta;
        # the chat's quiet-wait line shows this text with the elapsed silence.
        "turn_start": ("turn_start", "Waiting for model"),
        "turn_started": ("turn_start", "Waiting for model"),
        "message_start": ("message_start", "Waiting for model"),
        "message_started": ("message_start", "Waiting for model"),
        "message_end": ("message_end", "Message complete"),
        "message_completed": ("message_end", "Message complete"),
        "message_complete": ("message_end", "Message complete"),
        "turn_end": ("turn_end", "Turn complete"),
        "turn_completed": ("turn_end", "Turn complete"),
        "turn_complete": ("turn_end", "Turn complete"),
        "session_end": ("session_end", "Session ended"),
        "session_closed": ("session_end", "Session ended"),
        "prompt_result": ("prompt_result", "Prompt complete"),
    }
    if event in lifecycle:
        phase, fallback = lifecycle[event]
        # Never copy message/prompt-result final content into assistant_delta.
        mapped = [
            _status(
                link,
                phase,
                _str(data, "statusText", "message", limit=_MAX_LABEL) or fallback,
            )
        ]
        # OMP reports provider usage ONLY on the assistant message envelope.
        if phase == "message_end":
            measured = _assistant_context(data, ctx, link)
            if measured is not None:
                mapped.append(measured)
        elif phase == "turn_end":
            spent = _assistant_usage(data, ctx, link, state)
            if spent is not None:
                mapped.append(spent)
        return mapped

    tool_start = {
        "tool_start",
        "tool_started",
        "tool_call_start",
        "tool_call_started",
        "tool_execution_start",
        "builtin_tool_start",
        "host_tool_start",
        "host_tool_call",
    }
    tool_update = {
        "tool_update",
        "tool_progress",
        "tool_call_update",
        "tool_call_progress",
        "tool_execution_update",
        "update",
        "builtin_tool_update",
        "host_tool_update",
        "host_tool_progress",
    }
    tool_end = {
        "tool_end",
        "tool_completed",
        "tool_complete",
        "tool_result",
        "tool_call_end",
        "tool_call_completed",
        "tool_execution_end",
        "end",
        "builtin_tool_end",
        "builtin_tool_result",
        "host_tool_end",
        "host_tool_result",
    }
    tool_cancel = {
        "tool_cancel",
        "tool_cancelled",
        "tool_canceled",
        "tool_call_cancelled",
        "tool_call_canceled",
        "host_tool_cancel",
    }
    if event in tool_start | tool_update | tool_end | tool_cancel:
        call_id = _str(data, "toolCallId", "tool_call_id", "callId", "call_id")
        if not call_id and event.startswith("host_tool"):
            call_id = _str(data, "id")
        if state is not None and state.terminal_seen(call_id):
            return []
        # A synchronous host call carrying a result is already complete.
        terminal = event in tool_end | tool_cancel or (
            event == "host_tool_call" and any(
                key in data for key in ("result", "output", "isError")
            )
        )
        root = _conversation_root(data, ctx)
        tool = _name(_str(data, "toolName", "tool_name", "tool", "name", limit=160))
        if root and tool == "wait":
            if state is not None:
                if terminal:
                    state.complete(call_id)
                else:
                    state.remember(call_id, data)
            return [_wait_row(event, data, ctx, call_id, terminal)]
        if terminal:
            saved = state.complete(call_id) if state is not None else None
            mapped = [_tool_end(event, data, ctx, saved, state)]
            if root and _name(mapped[0][1]["tool_name"]) == "todo" and mapped[0][1]["ok"]:
                plan = _todo_phases(data, ctx, event, call_id)
                if plan is not None:
                    mapped.append(plan)
            if state is not None and saved and "elapsed_ms" in saved:
                mapped.append(_after_tool_end(_link(data, ctx, "status"), state))
            return mapped
        if state is not None and event in tool_start:
            state.remember(call_id, data, executing=True)
        return [_tool_progress(event, data, ctx)]

    if event in {
        "todo_update",
        "todo_updated",
        "todos",
        "todo_snapshot",
        "plan_update",
        "plan_state",
        "todo_auto_clear",
        "auto_clear",
    }:
        if (
            event in {"todo_auto_clear", "auto_clear"}
            and "todos" not in data
            and "items" not in data
        ):
            data = dict(data)
            data["todos"] = []
        return [_todos(data, ctx, event)]
    if event == "todo_reminder":
        # OMP's nudge about unfinished todos, not the list: the root `todo` result owns
        # the plan, and a reminder's open subset must not prune it.
        todos = data.get("todos")
        open_count = len(todos) if isinstance(todos, list) else 0
        return [_status(link, "todo_reminder", f"Todo reminder: {open_count} open")]

    if event in {
        "model_change",
        "model_changed",
        "model_update",
        "model_selected",
        "model_assignment",
        "succeeded",
    }:
        payload = {
            "depth": _int(data, "depth"),
            "task_class": _str(data, "taskClass", "task_class", limit=120) or "unknown",
            "picked_model": _str(
                data,
                "pickedModel",
                "picked_model",
                "model",
                "modelId",
                "model_id",
                limit=200,
            ),
            "picked_provider": _str(
                data, "pickedProvider", "picked_provider", "provider", limit=120
            ),
            "cost_tier": data.get("costTier", data.get("cost_tier")),
            "mode": _str(data, "mode", limit=80),
            "reason": _str(data, "reason", limit=160),
            "role": _str(data, "role", limit=120),
        }
        return [("agent.model_assignment", _linked(link, **payload))]
    if event in {
        "thinking_change",
        "thinking_changed",
        "thinking_level_change",
        "thinking_level_changed",
        "thinking_mode",
        "reasoning_effort_changed",
        "reasoning_change",
    }:
        mode = _str(
            data,
            "thinkingLevel",
            "thinking_level",
            "thinking",
            "mode",
            "effort",
            "reasoningEffort",
            "reasoning_effort",
            limit=120,
        )
        return [
            _status(
                link,
                "thinking_change",
                "Thinking mode" + (f" · {mode}" if mode else ""),
                thinking=mode,
            )
        ]

    if event in {"context_injected", "memory_injected", "prompt_context"}:
        payload: dict[str, Any] = {
            "source": _str(data, "source", limit=80) or "other",
            "label": _str(data, "label", "name", "title", limit=80) or "context",
        }
        tokens = _int(data, "tokenEst", "token_est", "tokens")
        if tokens:
            payload["token_est"] = tokens
        return [("agent.context_injected", _linked(link, **payload))]
    if event in {
        "usage",
        "usage_update",
        "token_usage",
        "provider_usage",
        "context_usage",
    }:
        usage = data.get("usage") if isinstance(data.get("usage"), Mapping) else data
        provider = {
            "provider": _str(usage, "provider", limit=120),
            "model": _str(usage, "model", "modelId", "model_id", limit=200),
            "prompt_tokens": _int(
                usage, "promptTokens", "prompt_tokens", "inputTokens", "input_tokens"
            ),
            "completion_tokens": _int(
                usage,
                "completionTokens",
                "completion_tokens",
                "outputTokens",
                "output_tokens",
            ),
            "total_tokens": _int(usage, "totalTokens", "total_tokens"),
            "context_tokens": _int(usage, "contextTokens", "context_tokens"),
            "source": _str(usage, "source", limit=80) or "api",
        }
        if not provider["total_tokens"]:
            provider["total_tokens"] = (
                provider["prompt_tokens"] + provider["completion_tokens"]
            )
        # agent.context is the frozen meter contract (`used`/`window`, see
        # agent_turn); `cache_read` feeds the bubble's per-turn cache figure.
        context_payload = {
            "used": provider["context_tokens"] or provider["prompt_tokens"],
            "cache_read": _int(
                usage, "cacheRead", "cache_read", "cacheReadTokens", "cache_read_tokens"
            ),
            "source": provider["source"],
        }
        return [
            ("agent.provider_usage", _linked(link, **provider)),
            ("agent.context", _linked(link, **context_payload)),
        ]
    if event == "session_bound":
        # Resume key for the GUI's conversation link, sent when the turn starts: a turn that
        # never returns (daemon/worker death) must still leave its session resumable.
        payload = {
            "omp_session_id": _str(data, "sessionId", "session_id", limit=256),
            "omp_session_file": _str(data, "sessionFile", "session_file", limit=4_096),
        }
        if not payload["omp_session_file"]:
            return []
        return [("agent.session", _linked(link, **payload))]
    if event in {"context_update", "context_changed", "context_window"}:
        payload: dict[str, Any] = {
            "cache_read": _int(
                data, "cacheRead", "cache_read", "cacheReadTokens", "cache_read_tokens"
            ),
        }
        # Absent keeps the previous value; explicit null invalidates a stale
        # pre-compaction value until the runtime has a new context measurement.
        for key in ("contextTokens", "context_tokens", "tokens"):
            if key in data:
                payload["used"] = None if data[key] is None else _int(data, key)
                break
        source = _str(data, "source", limit=40)
        if source:
            payload["source"] = source
        window = _int(data, "contextWindow", "context_window", "window")
        if window > 0:
            payload["window"] = window
            payload["window_source"] = _str(data, "windowSource", "window_source", limit=40)
        return [("agent.context", _linked(link, **payload))]

    compaction = {
        "auto_compaction_start",
        "auto_compaction_end",
        "manual_compaction_start",
        "manual_compaction_end",
        "compaction_start",
        "compaction_started",
        "compaction_update",
        "compaction_progress",
        "compaction_end",
        "compaction_completed",
        "compaction_failed",
    }
    if event in compaction:
        if state is not None and state._run_finished:
            return []
        mapped = _compaction(event, data, ctx, link, state)
        return [mapped] if mapped[1]["id"] else []

    retry_start = {
        "auto_retry_start",
        "retry",
        "retry_scheduled",
        "provider_retry",
        "request_retry",
    }
    if event in retry_start:
        attempt = _int(data, "attempt", "retry", default=1) or 1
        payload = {
            "provider": _str(data, "provider", limit=120),
            "model": _str(data, "model", "modelId", "model_id", limit=200),
            "attempt": attempt,
            "max_attempts": _int(data, "maxAttempts", "max_attempts"),
            "delay_ms": _int(data, "delayMs", "delay_ms"),
            "ok": False,
            "http_status": _int(data, "httpStatus", "http_status"),
            "latency_ms": _int(data, "latencyMs", "latency_ms"),
            "error_excerpt": provider_error_detail(
                _str(data, "errorMessage", "reason", "error", "message", limit=_MAX_PREVIEW)
            )
            or "retry scheduled",
            "request_id": _str(data, "requestId", "request_id", limit=160),
        }
        return [("provider_call", _linked(link, **payload))]
    if event == "auto_retry_end":
        work = dict(data)
        success = _bool(data, "success") is True
        # A retry the harness cancelled on purpose (a spent allowance will not come back by
        # waiting) is not a second failure next to the turn's own error.
        error = _str(data, "finalError", "final_error", "errorMessage", "error")
        if error:
            work["detail"] = provider_error_detail(error)
        cancelled = not success and "cancel" in error.lower()
        work.setdefault("purpose", "Retry " + (
            "succeeded" if success else "stopped" if cancelled else "failed"))
        return [_subrun(work, ctx, event, "done" if success or cancelled else "fail", "Retry")]
    if event in {
        "fallback",
        "provider_fallback",
        "model_fallback",
        "fallback_selected",
        "retry_fallback_applied",
    }:
        work = dict(data)
        work.setdefault(
            "id", _str(data, "fallbackId", "fallback_id") or "fallback:" + link["id"]
        )
        target = _str(data, "toModel", "to_model", "to", "model", "provider", limit=160)
        work.setdefault("purpose", "Fallback" + (f" · {target}" if target else ""))
        return [_subrun(work, ctx, event, "done", "Fallback")]

    if event in {"subagent_spawn", "subagent_spawned", "agent_spawn", "spawn"}:
        subagent = (
            _str(data, "subagentId", "subagent_id", "agentId", "agent_id", "id")
            or link["id"]
        )
        payload = {
            "subagent_id": subagent,
            "role": _str(data, "role", "agent", limit=120) or "worker",
            "spawn_kind": _str(data, "spawnKind", "spawn_kind", limit=80) or "worker",
            "brief": _str(data, "brief", "task", "purpose", limit=120),
            "budget_tokens": _int(
                data, "budgetTokens", "budget_tokens", "tokenBudget", "token_budget"
            ),
        }
        name = _str(data, "name", "title", limit=160)
        if name:
            payload["name"] = name
        return [("agent.spawn", _linked(link, **payload))]
    if event in {"subagent_start", "subagent_started"}:
        return [_subrun(data, ctx, event, "running")]
    if event in {
        "subagent_update",
        "subagent_progress",
        "subagent_event",
        "agent_progress",
    }:
        status = _name(_str(data, "status", "state")) or "running"
        status = {
            "in_progress": "running",
            "active": "running",
            "started": "running",
        }.get(status, status)
        return [_subrun(data, ctx, event, status)]
    if event in {
        "subagent_end",
        "subagent_completed",
        "subagent_result",
        "subagent_failed",
    }:
        raw = _name(_str(data, "status", "state", "outcome"))
        status = (
            "fail"
            if event.endswith("failed") or raw in {"fail", "failed", "error"}
            else "done"
        )
        return [_subrun(data, ctx, event, status)]
    # Generic subscription notifications retain lineage without requiring a frozen
    # OMP notification vocabulary.
    terminal_events = {
        "agent_end",
        "agent_completed",
        "agent_complete",
        "run_end",
        "run_completed",
        "run_complete",
    }
    error_events = {
        "error",
        "agent_error",
        "turn_error",
        "provider_error",
        "rpc_error",
        "protocol_error",
    }
    if (
        (
            _str(data, "subagentId", "subagent_id")
            or _str(data, "sessionFile", "session_file")
        )
        and event not in terminal_events
        and event not in error_events
    ):
        status = _name(_str(data, "status", "state"))
        if not status:
            status = "fail" if event.endswith(("error", "failed")) else "running"
        return [_subrun(data, ctx, event, status)]

    if event in {
        "extension_ui_request",
        "ui_request",
        "extension_request",
        "elicitation_request",
    }:
        # A UI request is only a question when its method is one of OMP's
        # four INTERACTIVE methods (protocol.py INTERACTIVE_EXTENSION_UI_METHODS:
        # select/confirm/input/editor). Every other method — notify, setStatus,
        # setWidget, setTitle, set_editor_text, open_url — is PASSIVE: it carries
        # information and expects no answer. Mapping the whole family to
        # "waiting" parked a spinner row in the feed that NOTHING could ever
        # resolve, because no terminal frame exists for a passive notice, so
        # every turn that emitted one ended looking hung.
        #
        # The interactive four cannot be answered either, but for the opposite
        # reason: the desktop host declines unsupported interactive prompts
        # rather than leaving an unanswerable pending request.
        method = _name(_str(data, "method"))
        interactive = method in {"select", "confirm", "input", "editor"}
        text = _str(data, "title", "label", "prompt", "message", "request", limit=240)
        if not interactive and not text:
            return []  # e.g. clearing a status line: nothing to show the user
        work = dict(data)
        work.setdefault("purpose", text or "Extension UI request")
        if interactive:
            work.setdefault(
                "detail", "declined: the desktop app has no interactive prompt"
            )
        result = _subrun(
            work,
            ctx,
            event,
            "fail" if interactive else "done",
            "Extension UI request",
        )
        result[1]["request"] = _bounded(data.get("request", data.get("ui", {})))
        return [result]
    if event in {"extension_error"}:
        work = dict(data)
        work.setdefault(
            "purpose", _str(data, "message", "error", limit=240) or "Extension error"
        )
        return [_subrun(work, ctx, event, "fail", "Extension error")]
    if event in {
        "command_output",
        "command_stdout",
        "command_stderr",
        "shell_output",
        "process_output",
    }:
        work = dict(data)
        stream = (
            "stderr"
            if "stderr" in event
            else _str(data, "stream", limit=40) or "stdout"
        )
        work.setdefault(
            "purpose",
            _str(data, "command", "cmd", "name", limit=160) or "Command " + stream,
        )
        work["detail"] = _str(
            data, "output", "text", "data", "chunk", limit=_MAX_DETAIL
        )
        work.setdefault(
            "id",
            _str(data, "commandId", "command_id", "processId", "process_id")
            or link["id"],
        )
        status = _name(_str(data, "status", "state")) or "running"
        if _bool(data, "done", "complete") is True:
            status = "done"
        return [_subrun(work, ctx, event, status, "Command output")]

    if event in {
        "error",
        "agent_error",
        "turn_error",
        "provider_error",
        "rpc_error",
        "protocol_error",
    }:
        if _terminal(data, ctx, False):
            error = (
                _str(
                    data,
                    "errorMessage",
                    "error",
                    "message",
                    "detail",
                    limit=_MAX_PREVIEW,
                )
                or "Agent error"
            )
            if event == "provider_error":
                error = provider_error_detail(error)
            status = _status(
                link,
                "error",
                error,
                stop_reason=_str(data, "stopReason", "stop_reason", limit=160)
                or "provider_error",
                error_detail=error,
                error_human=_str(data, "errorHuman", "error_human", limit=500),
            )
            if state is not None and not state.finish_once():
                return []
            failed = dict(data)
            failed["status"] = "failed"
            failed.setdefault("errorMessage", error)
            return [status, _finished(failed, ctx, event)]
        work = dict(data)
        work.setdefault(
            "purpose",
            _str(data, "message", "errorMessage", "error", limit=240) or "Agent error",
        )
        return [_subrun(work, ctx, event, "fail", "Agent error")]

    if event in {
        "agent_end",
        "agent_completed",
        "agent_complete",
        "run_end",
        "run_completed",
        "run_complete",
    }:
        # An OMP agent_end is a yield, not proof that async work has settled.
        if event.startswith("agent_") and _is_root(data, ctx) and _terminal(data, ctx, True):
            return []
        if event.startswith("run_") and _terminal(data, ctx, True):
            if state is not None and not state.finish_once():
                return []
            return [_finished(data, ctx, event)]
        raw = _name(_str(data, "status", "state", "outcome"))
        return [
            _subrun(
                data,
                ctx,
                event,
                "fail" if raw in {"fail", "failed", "error"} else "done",
                "Agent maintenance",
            )
        ]

    return [_unknown(event, data, ctx)]


__all__ = ["RpcFrameState", "map_rpc_frame"]
