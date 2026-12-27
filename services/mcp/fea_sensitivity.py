"""How far a finished FEA answer moves when its inputs are not exactly what was entered.

One setup is solved as given, then once with each uncertain input at its low and once at its high end. That gives
the influence of each input, and all of them together as independent errors (the root of the sum of squares).
"""
from __future__ import annotations

import copy
import math
import time
from typing import Any, Callable, Optional

from services.sim import jobs as simjobs

INPUTS = {
    "stiffness": "E of every material",
    "density": "density of every material",
    "strength": "yield, ultimate and endurance strength of every material",
    "expansion": "thermal expansion of every material",
    "loads": "forces, pressures and moments",
    "masses": "attached masses",
    "shaking": "level of the vibration or shock (in g, also for a random spectrum)",
    "damping": "damping ratio",
    "friction": "friction coefficients",
    "preload": "preload or torque of every bolt",
}
_MATERIAL = {"stiffness": ("E_mpa",), "density": ("density_g_cm3",), "expansion": ("alpha_per_k",),
             "strength": ("yield_mpa", "ultimate_mpa", "endurance_mpa")}
_SHOWN_MODES = 6


def _scaled(value: Any, by: float) -> Any:
    return [_scaled(v, by) for v in value] if isinstance(value, list) else value * by


def _scale_keys(target: Any, keys: tuple, by: float) -> int:
    found = [k for k in keys if isinstance(target, dict) and target.get(k) is not None]
    for key in found:
        target[key] = _scaled(target[key], by)
    return len(found)


def vary(study: dict, name: str, by: float) -> dict:
    """A copy of the solver's study with one input multiplied by `by`. ValueError when the study has no such input."""
    out = copy.deepcopy(study)
    changed = 0
    if name in _MATERIAL:
        mat = out.get("material") or {}
        leaves = [*mat["per_body"].values(), *([mat["default"]] if "default" in mat else [])] if "per_body" in mat else [mat]
        changed = sum(_scale_keys(leaf, _MATERIAL[name], by) for leaf in leaves)
    elif name == "loads":
        changed = sum(_scale_keys(load, ("vector", "magnitude", "moment"), by) for load in out.get("loads") or [])
    elif name == "masses":
        changed = sum(_scale_keys(m, ("mass_g",), by) for m in out.get("masses") or [])
    elif name == "preload":
        changed = sum(_scale_keys(b, ("preload_n", "torque_nm"), by) for b in out.get("bolts") or [])
        if out.get("bolts") and changed < len(out["bolts"]):
            raise ValueError("scatter.preload needs preload_n or torque_nm on every bolt.")
    elif name == "friction":
        contact = out.get("contact") or {}
        changed = _scale_keys(contact, ("friction",), by) + _scale_keys(out, ("bolt_friction",), by)
        for row in contact.get("friction_pairs") or []:
            row[2] *= by
            changed += 1
    elif name == "damping":
        base = out.get("base_motion") or {}
        changed = _scale_keys(base, ("damping",), by)
        for row in base.get("damping_levels") or []:
            row[1] *= by
        if any(row[1] >= 1.0 for row in [[0, base.get("damping", 0.0)], *(base.get("damping_levels") or [])]):
            raise ValueError("scatter.damping takes a damping ratio to 1 or more.")
    elif name == "shaking":
        base = out.get("base_motion") or {}
        changed = _scale_keys(base, ("accel_g",), by)
        for key, power in (("sine_levels", 1), ("shock_levels", 1), ("psd", 2)):  # a spectrum is in g squared
            for i, row in enumerate(base.get(key) or []):
                base[key][i] = [row[0], row[1] * by ** power]
                changed += 1
    if not changed:
        raise ValueError(f"scatter.{name} has nothing to vary: this setup states no {INPUTS[name]}.")
    return out


def checked_scatter(scatter: Any) -> dict[str, float]:
    if not isinstance(scatter, dict) or not scatter:
        raise ValueError(f'scatter must be percent by input, e.g. {{"stiffness": 3, "loads": 10}}. Inputs: {", ".join(INPUTS)}.')
    for name, percent in scatter.items():
        if name not in INPUTS:
            raise ValueError(f"unknown input {name!r} in scatter. Use {', '.join(INPUTS)}.")
        if isinstance(percent, bool) or not isinstance(percent, (int, float)) or not 0.0 < percent < 100.0:
            raise ValueError(f"scatter.{name} must be a percentage above 0 and below 100.")
    return {name: float(percent) for name, percent in scatter.items()}


def answers(result: dict) -> dict[str, float]:
    """The numbers of a solver reply that a decision rests on."""
    out: dict[str, float] = {}

    def take(prefix: str, block: Any, keys: tuple) -> None:
        for key in keys:
            value = block.get(key) if isinstance(block, dict) else None
            if isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value):
                out[prefix + key] = float(value)

    def joints(prefix: str, block: dict) -> None:
        faces = [f.get("slip_safety_factor") for f in (block.get("bolts") or block.get("joint") or {}).get("clamped_faces") or []]
        if faces := [f for f in faces if isinstance(f, (int, float))]:
            out[prefix + "slip_safety_factor"] = float(min(faces))
        used = [w.get("used") for w in (block.get("welds") or {}).get("welds") or []]
        if used := [u for u in used if isinstance(u, (int, float))]:
            out[prefix + "weld_used"] = float(max(used))

    moving = [f for f in result.get("freqs_hz") or [] if f > 0.0][int(result.get("n_rigid_modes") or 0):]
    out.update({f"mode_{i}_hz": float(f) for i, f in enumerate(moving[:_SHOWN_MODES], 1)})
    take("", result.get("summary"), ("max_von_mises_mpa", "min_fos", "max_disp_mm"))
    if "summary" in result:
        joints("", result)
    for prefix, block in _shaken(result):
        take(prefix, block, ("max_von_mises_mpa", "min_fos", "endurance_fos", "max_disp_mm", "life_s"))
        joints(prefix, block)
    # The solver writes 15 for every higher factor, so a change could not be seen there.
    return {k: v for k, v in out.items() if v != 0.0 and not (k.endswith("fos") and v >= 15.0)}


def _shaken(result: dict) -> list[tuple[str, dict]]:
    """Each block of the shaking and what its numbers are called: "sine." or, along several axes, "X.sine."."""
    shaking = result.get("shaking") or {}
    axes = [(f"{axis['name']}.", axis) for axis in shaking.get("axes") or []] or [("", shaking)]
    return [(f"{name}{kind}.", axis[kind]) for name, axis in axes for kind in ("sine", "random", "shock") if isinstance(axis.get(kind), dict)]


def mesh_errors(result: dict) -> dict[str, float]:
    """The solver's own estimate of what its mesh does to those numbers, in percent."""
    out = {}
    rigid = int(result.get("n_rigid_modes") or 0)
    for i, error in enumerate((result.get("mesh_error_percent") or [])[rigid:rigid + _SHOWN_MODES], 1):
        out[f"mode_{i}_hz"] = error
    for prefix, block in [("", result.get("summary")), *_shaken(result)]:
        if isinstance(block, dict):
            for key in ("max_von_mises_mpa", "min_fos"):
                out[prefix + key] = block.get("peak_stress_mesh_error_percent")
    return {k: float(v) for k, v in out.items() if isinstance(v, (int, float))}


def table(base: dict, runs: dict[str, tuple[Optional[dict], Optional[dict]]], scatter: dict[str, float]) -> dict:
    """The reply: for each number its value, what each input does to it, and the range with all of them."""
    nominal, mesh, rows = answers(base), mesh_errors(base), []
    ends = {name: tuple(answers(r) if r else {} for r in pair) for name, pair in runs.items()}
    for key, value in nominal.items():
        moves, missing = {}, []
        for name, pair in ends.items():
            if any(key not in end for end in pair):
                missing.append(name)
                continue
            moves[name] = [round(100.0 * (end[key] / value - 1.0), 2) for end in pair]
        down = [min(0.0, *m) for m in moves.values()]
        up = [max(0.0, *m) for m in moves.values()]
        if key in mesh:  # a frequency reads too high on a coarse mesh, a stress can be off either way
            down.append(-abs(mesh[key]))
            up.append(0.0 if key.startswith("mode_") else abs(mesh[key]))
        low, high = (math.sqrt(sum(x * x for x in side)) for side in (down, up))
        row = {"result": key, "value": value, "percent_at_low_and_high": moves,
               "range": [value * max(0.0, 1.0 - low / 100.0), value * (1.0 + high / 100.0)],
               "range_percent": [round(-low, 2), round(high, 2)]}
        if key in mesh:
            row["mesh_error_percent"] = mesh[key]
        if missing:
            row["not_known_for"] = missing
        if moves:
            row["most_from"] = max(moves, key=lambda n: max(abs(x) for x in moves[n]))
        rows.append(row)
    return {"scatter_percent": scatter, "results": rows,
            "how": "Each input alone at its low and high end. The range adds them and the mesh error as the root of the sum of "
                   "squares, so it holds for inputs that vary independently, and at the same confidence as the scatter you gave.",
            "not_varied": "Dimensions, how far real supports and joints give way, the assumptions of the study, and every input "
                          "not listed. A range is no comparison with a test."}


class Runner:
    """Solves the setup and its variants one at a time: two at once would split the memory."""

    def __init__(self, solve: tuple[str, str, dict], scatter: dict[str, float], reply: dict, tidy: Callable[[dict], dict]):
        self.kind, self.stage, self.payload = solve
        self.scatter, self.reply, self.tidy = scatter, reply, tidy
        study = self._study(self.payload)
        self.plan: list = [(None, 0, self.payload)]
        for name, percent in scatter.items():
            for end in (-1, 1):
                payload = copy.deepcopy(self.payload)
                holder = payload["params"] if "params" in payload else payload
                holder["study"] = vary(study, name, 1.0 + end * percent / 100.0)
                holder["study"].pop("vtu_path", None)
                self.plan.append((name, end, payload))
        self.done: list = []
        self.job: Optional[str] = None
        self.progress: dict = {"solves_total": len(self.plan), "solves_done": 0}

    @staticmethod
    def _study(payload: dict) -> dict:
        return (payload["params"] if "params" in payload else payload)["study"]

    def pump(self, deadline: Optional[float]) -> Optional[dict]:
        """Goes on until all is solved, or returns None at the deadline."""
        while len(self.done) < len(self.plan):
            name, end, payload = self.plan[len(self.done)]
            if self.job is None:
                self.job = simjobs.start(self.kind, self.stage, payload, {})["job_id"]
                self.progress["current_job_id"] = self.job
            wait = 0.02
            while (state := simjobs.status(self.job).get("state")) not in (simjobs.DONE, simjobs.FAILED, simjobs.CANCELLED, "unknown"):
                if deadline is not None and time.time() >= deadline:
                    return None
                time.sleep(wait)
                wait = min(0.4, wait * 1.5)
            result = simjobs.raw_result(self.job) if state == simjobs.DONE else None
            if result is None:
                said = (simjobs.refusal_result(self.job) or {}).get("error") or simjobs.status(self.job).get("error") or state
                if name is None or state == simjobs.CANCELLED:
                    return {"ok": False, **self.reply, "error": f"{'The setup as given' if name is None else name} did not solve: {said}"}
                self.reply.setdefault("failed", []).append({"input": name, "end": "low" if end < 0 else "high", "error": said})
            self.done.append((name, end, result))
            self.job = None
            self.progress["solves_done"] = len(self.done)
        runs = {name: tuple(r for n, _, r in self.done if n == name) for name in self.scatter}
        base = self.done[0][2]
        out = {"ok": True, **self.reply, **table(base, runs, self.scatter)}
        said = list(base.get("warnings") or [])
        if any(r and r.get("n_nodes") != base.get("n_nodes") for _, _, r in self.done):
            said.append("meshes_differ: not every solve got the same mesh, so part of each change comes from the mesh. Set a "
                        "mesh size in the setup, or free some memory, and run it again.")
        if said:
            out["warnings"] = said
        if self.reply.get("failed"):
            out["ok"] = False
            out["error"] = "Some variants did not solve, so the ranges leave them out: see failed and not_known_for."
        return self.tidy(out)
