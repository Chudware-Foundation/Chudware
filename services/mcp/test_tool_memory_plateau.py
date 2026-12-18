"""The CAD tool layer's Python heap must plateau over a long agent-style session.

A two-hour agent session makes hundreds of tool calls in one worker process, so any
per-call retention (results, images, meshes, per-document state of closed parts)
eventually kills it. This repeats the common modelling round (new part, features,
render, measure, inspect, close) and checks that the traced Python heap does not keep
growing once the first rounds have warmed the caches. tools/memprof/pyworker_soak.py
is the long-form version with per-tool numbers.
"""
from __future__ import annotations

import asyncio
import gc
import json
import tracemalloc

import pytest

from services.mcp import core_bridge as cb

pytestmark = pytest.mark.skipif(
    not cb.available(),
    reason="libchudware not staged; engine-backed MCP tools unavailable",
)

WARM_ROUNDS = 3  # fills the bounded per-view caches
MEASURED_ROUNDS = 5
# Observed: ~0.03 MiB per round once warm. A leak of one render or mesh per round is
# several MiB per round.
MAX_GROWTH_MIB = 2.0


def _call(name: str, args: dict):
    from services.mcp import server

    return asyncio.run(server.mcp.call_tool(name, args))


def _text(result) -> str:
    if isinstance(result, tuple):
        result = result[0]
    for item in result if isinstance(result, (list, tuple)) else [result]:
        if getattr(item, "type", None) == "text":
            return item.text
    return ""


def _round(index: int) -> None:
    created = json.loads(_text(_call("new_part", {"name": f"plateau{index}", "fresh": True})))
    doc = created["doc_id"]
    ops = [
        cb.feat("box", "Plate", {"length": cb.dim(60), "width": cb.dim(40),
                                 "height": cb.dim(10)}),
        cb.feat("hole", "Bore", {"style": "simple", "end": "through_all",
                                 "diameter": cb.dim(8)},
                {"face": {"of": "face", "side": "top"}}),
    ]
    built = json.loads(_text(_call("add_features", {"ops": ops, "doc_id": doc})))
    assert built["ok"], built
    _call("render_part", {"doc_id": doc})
    _call("measure_part", {"doc_id": doc})
    _call("get_part", {"doc_id": doc})
    _call("list_parts", {})
    closed = json.loads(_text(_call("close_part", {"doc_id": doc, "discard": True})))
    assert closed.get("ok", True), closed


def test_tool_rounds_plateau():
    # Trace from the first round: a cache entry allocated before tracing starts is invisible,
    # so its replacement during the measured rounds would read as growth.
    tracemalloc.start(1)  # one frame keeps tracing cheap; the site still names the line
    try:
        for index in range(WARM_ROUNDS):
            _round(index)
        gc.collect()
        start, _ = tracemalloc.get_traced_memory()
        base = tracemalloc.take_snapshot()
        for index in range(WARM_ROUNDS, WARM_ROUNDS + MEASURED_ROUNDS):
            _round(index)
        gc.collect()
        end, _ = tracemalloc.get_traced_memory()
        growth = (end - start) / 2**20
        if growth > MAX_GROWTH_MIB:
            top = tracemalloc.take_snapshot().compare_to(base, "traceback")[:8]
            sites = "\n".join(
                f"{s.size_diff / 1024:+.0f} KiB "
                + " <- ".join(f"{f.filename}:{f.lineno}" for f in reversed(s.traceback))
                for s in top)
            pytest.fail(f"Python heap grew {growth:.2f} MiB over {MEASURED_ROUNDS} rounds:\n"
                        f"{sites}")
    finally:
        tracemalloc.stop()
