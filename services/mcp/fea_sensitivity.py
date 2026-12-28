"""The changed parts of run_fea_sensitivity: which dimension moves how far, and which face is which afterwards.

The engine solves them (core/sim/input_scatter.cpp). A changed part also gets another mesh, whose noise can be as large
as the change. So a dimension moves by more than its tolerance, and the engine brings the answer back to it.
"""
from __future__ import annotations

import math
import re
from typing import Any, Callable


def checked_dimensions(dimensions: Any, tree: dict) -> list[dict]:
    """Each dimension with its name, its value now, the steps to solve at and `op(value)`, the edit that sets it."""
    form = ('{"variable": "Thick", "tolerance": 0.1}, {"feature": "Plate", "param": "depth", "tolerance": 0.1} or '
            '{"feature": "Outline", "constraint": "c8", "tolerance": 0.1}')
    if not isinstance(dimensions, list) or not dimensions:
        raise ValueError(f"dimensions must be a list of {form}.")
    out: list[dict] = []
    for row in dimensions:
        if not isinstance(row, dict) or set(row) not in ({"variable", "tolerance"}, {"feature", "param", "tolerance"},
                                                         {"feature", "constraint", "tolerance"}):
            raise ValueError(f"a dimension is {form}, got {row!r}.")
        size = row["tolerance"]
        if isinstance(size, bool) or not isinstance(size, (int, float)) or not (size > 0.0 and math.isfinite(size)):
            raise ValueError(f"tolerance must be above 0, in the unit of the dimension, got {size!r}.")
        name, value, op, place = _dimension(row, tree)
        if any(name == d["name"] for d in out):
            raise ValueError(f"{name!r} is there twice.")
        # A position can be 0, so it says nothing about how far it may move.
        wide = 5.0 * size if place else min(max(5.0 * size, 0.02 * abs(value)), 0.1 * abs(value))
        out.append({"name": name, "value": value, "tolerance": float(size), "op": op,
                    "steps": [wide, float(size)] if wide > size else [float(size)]})
    return out


def _dimension(row: dict, tree: dict) -> tuple[str, float, Callable[[float], dict], bool]:
    if "variable" in row:
        name = row["variable"]
        known = {g["name"]: g["expr"] for g in (tree.get("equations") or {}).get("globals") or []}
        if name not in known:
            raise ValueError(f"no variable {name!r} in this part. It has {', '.join(known) or 'none'}.")
        try:
            value = float(known[name])
        except ValueError:
            raise ValueError(f"{name} is computed ({known[name]}): vary the variables it comes from.") from None
        return name, value, lambda v: {"op": "eq_set", "name": name, "expr": repr(v)}, False
    rows = tree.get("features") or []
    found = [f for f in rows if row["feature"] in (f["id"], f.get("name"))]
    if len(found) != 1:
        raise ValueError(f"{'several features are' if found else 'no feature is'} called {row['feature']!r}. "
                         f"Features: {', '.join(f['id'] + '=' + str(f.get('name')) for f in rows)}.")
    feature, params = found[0], found[0].get("params") or {}
    if "constraint" in row:
        key = row["constraint"]
        held = {c["id"]: c for c in params.get("constraints") or [] if "value" in c}
        if key not in held:
            raise ValueError(f"{row['feature']} has no dimension {key!r}. It has {', '.join(held) or 'none'}.")
        if held[key].get("driven"):
            raise ValueError(f"{row['feature']}.{key} only reads a size, it does not set one.")
        value = _plain(held[key]["value"], f"{row['feature']}.{key}")
        return f"{row['feature']}.{key}", value, lambda v: {"op": "sketch_set_dim", "sketch": feature["id"], "id": key, "value": v}, False
    key = str(row["param"])
    base, index = (m[1], int(m[2])) if (m := re.fullmatch(r"(\w+)\[(\d)\]", key)) else (key, None)
    now = params.get(base)
    if index is not None:
        if not isinstance(now, list) or index >= len(now):
            raise ValueError(f"{row['feature']} has no {key!r}.")
        value = _plain(now[index], f"{row['feature']}.{key}")
        return (f"{row['feature']}.{key}", value,
                lambda v: {"op": "edit_feature", "id": feature["id"], "params": {base: [*now[:index], v, *now[index + 1:]]}}, True)
    if now is None or isinstance(now, (bool, str, list)):
        sizes = [k for k, v in params.items() if isinstance(v, (int, float, dict)) and not isinstance(v, bool)]
        raise ValueError(f"{row['feature']} has no size {key!r}. It has {', '.join(sizes) or 'none'}.")
    value = _plain(now, f"{row['feature']}.{key}")
    return f"{row['feature']}.{key}", value, lambda v: {"op": "edit_feature", "id": feature["id"], "params": {base: v}}, False


def _plain(now: Any, name: str) -> float:
    if isinstance(now, dict):
        if now.get("expr"):
            raise ValueError(f"{name} follows {now['expr']}: vary the variable instead.")
        now = now.get("value")
    if isinstance(now, bool) or not isinstance(now, (int, float)):
        raise ValueError(f"{name} is not a number.")
    return float(now)


def with_faces_of(setup: Any, before: list[dict], after: list[dict]) -> Any:
    """The setup with each face id replaced by that of the same face in the changed part, or ValueError."""
    def same(rows: list[dict]) -> list[tuple]:
        return [tuple(f.get(k) for k in ("body", "topo", "owner_feature", "hint_index", "surf")) for f in rows]
    if same(before) != same(after):
        raise ValueError("that adds or removes faces, so the faces of the setup cannot be found again")
    new = {(old["body"], old["sid"]): now["sid"] for old, now in zip(before, after)}
    alone = {sid: now for (_, sid), now in new.items()}

    def walk(x: Any) -> Any:
        if isinstance(x, str):
            return alone.get(x.strip(), x)
        if isinstance(x, list):
            return [walk(v) for v in x]
        if isinstance(x, dict):
            out = {k: walk(v) for k, v in x.items()}
            if isinstance(x.get("sid"), str):
                out["sid"] = new.get((x.get("body"), x["sid"].strip()), out["sid"])
            return out
        return x
    return walk(setup)
