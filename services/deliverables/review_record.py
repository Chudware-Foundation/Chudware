"""The part of a simulation report that a reviewer needs: what is not known, and who decided what.

The fields follow the reporting requirements of NASA-STD-7009B (docs/simulation/NASA_STD_7009B.md). A field that
nobody filled in is printed as "Not given", because a gap that shows is worth more than one that does not.
"""
from __future__ import annotations

from typing import Any

FIELDS = {
    "intended_use": "Intended use of this result",
    "decision": "Decision it supports, and who makes it",
    "consequence": "What happens if the result is wrong",
    "influence": "How far the decision rests on this result",
    "acceptance": "Result that is acceptable, and the error allowed",
    "setup_reasons": "Why it was set up this way",
    "assumptions": "Assumptions and simplifications of this model",
    "validation": "Measurements it was compared with",
    "sensitivity": "Inputs varied, and how far the result moved",
    "deviations": "Unmet criteria, waivers and open defects",
    "risk": "Risk accepted, by whom and why",
    "analyst": "Analyst and qualification",
    "reviews": "Reviews held, and their findings",
}
FACTORS = {
    "data_pedigree": "Data pedigree", "verification": "Verification", "validation": "Validation",
    "development_review": "Development technical review", "development_process": "Development process",
    "use": "Use assessment", "input_pedigree": "Input pedigree", "uncertainty": "Uncertainty",
    "robustness": "Robustness", "use_review": "Use technical review", "use_process": "Use process",
}
STRUCTURAL = {"static", "contact", "modal", "freq_response", "buckling", "fatigue"}
_NOT_GIVEN = "Not given"


def check(review: Any) -> dict:
    """The review as a dict, or a ValueError that says what is wrong with it."""
    if not isinstance(review, dict):
        raise ValueError("review must be an object. {} prints an empty record.")
    unknown = sorted(set(review) - set(FIELDS) - {"inputs", "levels"})
    if unknown:
        raise ValueError(f"unknown review field {unknown[0]!r}. Use {', '.join([*FIELDS, 'inputs', 'levels'])}")
    for key in FIELDS:
        if review.get(key) is not None and not isinstance(review[key], str):
            raise ValueError(f"review.{key} must be text.")
    inputs = review.get("inputs") or []
    if not isinstance(inputs, list) or not all(isinstance(r, dict) and r.get("input") for r in inputs):
        raise ValueError("review.inputs must be a list of {input, value?, source?, scatter?}.")
    levels = review.get("levels") or {}
    if not isinstance(levels, dict) or set(levels) - set(FACTORS):
        raise ValueError(f"review.levels takes {', '.join(FACTORS)}.")
    for name, level in levels.items():
        if not isinstance(level, dict) or type(level.get("achieved")) is not int or not 0 <= level["achieved"] <= 4:
            raise ValueError(f"review.levels.{name} must be {{achieved: 0 to 4, needed?: 0 to 4, reason?}}.")
        if level.get("needed") is not None and (type(level["needed"]) is not int or not 0 <= level["needed"] <= 4):
            raise ValueError(f"review.levels.{name}.needed must be 0 to 4.")
    return review


def _find(result: dict, key: str) -> Any:
    for place in (result, result.get("summary"), result.get("provenance"), result.get("mesh_quality")):
        if isinstance(place, dict) and place.get(key) is not None:
            return place[key]
    return None


def _numbers(values: list) -> list:
    return [v for v in values if isinstance(v, (int, float)) and not isinstance(v, bool)]


def not_known(study: dict, result: dict) -> list[str]:
    """What the numbers of this report leave out, in sentences."""
    lines = []
    errors = _find(result, "mesh_error_percent")
    shaken = result.get("shaking") or {}
    shaking = [b for axis in (shaken.get("axes") or [shaken]) for b in axis.values() if isinstance(b, dict)]
    life = result.get("mesh_error") if isinstance(result.get("mesh_error"), dict) else {}
    peaks = _numbers([_find(result, "peak_stress_mesh_error_percent"), life.get("stress_percent"),
                      *(b.get("peak_stress_mesh_error_percent") for b in shaking)])
    if isinstance(errors, list) and _numbers(errors):
        lines.append(f"The mesh makes the frequencies wrong by an estimated {max(_numbers(errors)):.2g} % at most.")
    elif _numbers([errors]):
        lines.append(f"The mesh makes the buckling load too high by about {errors:.2g} %, an estimate.")
    if peaks:
        lines.append(f"The mesh makes the peak stress wrong by about {max(peaks):.2g} %, an estimate.")
    if _numbers([result.get("critical_load_factor")]):
        design = result.get("design_load_factor")
        lines.append("The buckling load is that of a perfect elastic part. Yielding and dents lower it"
                     + (f": judge the part by a load factor of {design:.3g}, an estimate." if _numbers([design]) else "."))
    if not lines:
        lines.append("The error of the mesh was not estimated. Solve again with smaller elements to see it.")
    damping = ", the damping" if study.get("type", "").removeprefix("fea_") in ("freq_response", "frequency_response") else ""
    ranges = result.get("ranges") or {}
    if ranges.get("results"):
        rigid = "joints" if "supports" in (ranges.get("scatter_percent") or {}) else "supports and joints"
        lines.append(f"How far the results can move counts only the inputs listed there, and not how far real {rigid} give way.")
    else:
        lines.append(f"No other uncertainty is in these numbers: not the scatter of the material, the loads and the dimensions{damping}, "
                     "and not how far real supports and joints give way.")
    lines.append("This model was not compared with a measurement of this part, unless the review record says so.")
    return lines


def rows(review: dict) -> tuple[list, list, list]:
    """Rows of the record, of its inputs and of its levels."""
    record = [(label, review.get(key) or _NOT_GIVEN) for key, label in FIELDS.items()]
    inputs = [(r["input"], r.get("value"), r.get("source") or _NOT_GIVEN, r.get("scatter") or _NOT_GIVEN)
              for r in review.get("inputs") or []]
    levels = []
    for key, label in FACTORS.items():
        level = (review.get("levels") or {}).get(key)
        if not level:
            continue
        needed = level.get("needed")
        gap = "Not set" if needed is None else "Met" if level["achieved"] >= needed else f"{needed - level['achieved']} short"
        levels.append((label, level["achieved"], needed, gap, level.get("reason") or _NOT_GIVEN))
    return record, inputs, levels
