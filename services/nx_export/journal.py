"""Write a Chudware build plan (:mod:`services.sw_export.plan`) as a Siemens NX journal.

The plan is the CAD-neutral feature list the SolidWorks export uses; this module writes it as
one NXOpen Python journal (``<stem>.nx.py``). Run in NX (File > Execute > NX Open, or
``run_journal``), the journal builds ``<stem>.prt`` beside itself as NX features: sketches,
extrude and revolve (new, join and cut), edge blend, chamfer, shell, linear and circular feature
patterns, mirror feature and general holes. Each feature runs in its own try/except; the first
one NX refuses ends the rebuild and the journal imports Chudware's exact solid from
``<stem>.step`` instead. At the end it compares volume, centre of mass and body count with
Chudware's (the checks :func:`services.sw_export.com_build.verify` makes), replaces a rebuild
that is not close with the exact solid too, and writes ``<stem>.report.json``.

NOT YET RUN IN REAL NX: the NXOpen calls (all in :mod:`services.nx_export.journal_lib`) are
checked only against a recording stub of the API in the tests.

Coordinates: the plan is in SolidWorks model axes (Y up); NX is Z up like the engine, so every
point and direction maps back with engine = (x_sw, -z_sw, y_sw).
"""

from __future__ import annotations

import json
import os

_LIB = os.path.join(os.path.dirname(os.path.abspath(__file__)), "journal_lib.py")
LIB_BEGIN = "# --- Chudware NX journal library"
LIB_END = "# --- end of the Chudware NX journal library"

# Plan steps the journal writes as NX features (the rest have no NX writer yet).
WRITTEN = ("sketch3", "extrude", "revolve", "fillet", "chamfer", "shell", "linear_pattern",
           "circular_pattern", "mirror", "hole")
# The default planes a mirror names, as an engine plane through the origin.
_MIRROR_NORMAL = {"Top Plane": (0.0, 0.0, 1.0), "Front Plane": (0.0, 1.0, 0.0),
                  "Right Plane": (1.0, 0.0, 0.0)}


def to_nx(p) -> list[float]:
    """A SolidWorks model point/direction (the plan's frame) -> NX/engine (x, -z, y)."""
    return [float(p[0]), -float(p[2]), float(p[1])]


def _n(x: float) -> str:
    x = float(x)
    if abs(x) < 1e-12:
        return "0"
    s = format(x, ".12g")
    return s if any(c in s for c in ".en") else s + ".0"


def _pt(p) -> str:
    return "[" + ", ".join(_n(c) for c in to_nx(p)) + "]"


def _s(text) -> str:
    return json.dumps(str(text))


def _c(text) -> str:
    """Text for a comment: a name from a file stays on its one line."""
    return _s(text)[1:-1]


def _nx_reason(text: str) -> str:
    return str(text).replace("SolidWorks", "NX")


def nx_rows(rows: list[dict]) -> list[dict]:
    """The planner's unsupported/degraded rows, worded for NX."""
    return [{**r, "reason": _nx_reason(r.get("reason", ""))} for r in rows]


def unwritten(plan: dict) -> list[dict]:
    """Plan steps that map in SolidWorks but have no NX writer yet, as unsupported rows."""
    return [{"id": s.get("id"), "name": s.get("name"), "type": s["op"],
             "reason": f"{s['op']} has no NX journal export yet"}
            for s in plan.get("steps") or [] if s["op"] not in WRITTEN]


def expected_in_nx(expected: dict) -> dict:
    """The plan's check values (SolidWorks axes) in NX axes."""
    com = expected.get("com_sw_mm")
    out = {"volume_mm3": expected.get("volume_mm3"), "com_mm": to_nx(com) if com else None}
    if expected.get("body_count") is not None:
        out["body_count"] = expected["body_count"]
    return out


class _Writer:
    def __init__(self, steps: list[dict]):
        self.sketch_normal: dict[str, list[float]] = {}
        self.funcs: list[tuple[str, str]] = []   # (label, function source)
        self.steps = steps

    def add(self, s: dict, label: str, body: list[str]) -> None:
        k = len(self.funcs) + 1
        head = f"def step_{k}(b):\n    # {_c(s.get('id') or '-')} {_c(s['name'])} ({s['op']})\n"
        self.funcs.append((label, head + "\n".join("    " + ln for ln in body) + "\n"))

    @staticmethod
    def _body(s: dict) -> tuple[str, str]:
        body = s.get("body") or {}
        mode = body.get("mode", "merge")
        return _s(mode), _s(body["target"]) if body.get("target") else "None"

    # -- sketches ----------------------------------------------------------------------------
    def sketch3(self, s: dict) -> None:
        o, n = s["plane"]["origin"], s["plane"]["normal"]
        self.sketch_normal[s["name"]] = to_nx(n)
        curves, axis = [], None
        for e in s["entities"]:
            t = e["type"]
            if e.get("construction"):
                if t == "line" and axis is None:
                    axis = f"({_pt(e['p1'])}, {_pt(e['p2'])})"
                continue
            if t == "line":
                curves.append(f'("line", {_pt(e["p1"])}, {_pt(e["p2"])}),')
            elif t == "arc3":
                curves.append(f'("arc", {_pt(e["p1"])}, {_pt(e["pm"])}, {_pt(e["p2"])}),')
            elif t == "circle":
                curves.append(f'("circle", {_pt(e["center"])}, {_n(e["radius"])}),')
            elif t == "spline":
                curves.append('("spline", [' + ", ".join(_pt(q) for q in e["points"]) + "]),")
            # sketch points place nothing in a solid: not drawn
        body = [f"b.sketch({_s(s['name'])}, {_pt(o)}, {_pt(n)}, ["]
        body += ["    " + c for c in curves]
        body.append("]" + (f", axis={axis})" if axis else ")"))
        self.add(s, f"sketch {s['name']}", body)

    # -- solids ------------------------------------------------------------------------------
    def extrude(self, s: dict) -> None:
        n = self.sketch_normal[s["sketch"]]
        d = [-x for x in n] if s.get("flip") else n
        end, end2 = s["end"], s.get("end2", "none")
        depth, depth2 = float(s["depth"]), float(s.get("depth2") or 0.0)
        if end == "through_all":          # the engine spans the body both ways
            start, stop = '"through_all"', '"through_all"'
        elif end == "mid_plane":
            start, stop = _n(-depth / 2), _n(depth / 2)
        else:
            stop = _n(depth)
            start = {"none": "0", "blind": _n(-depth2), "through_all": '"through_all"'}[end2]
        mode, target = self._body(s)
        simple = s["body"]["mode"] == "cut" and end == "blind" and end2 == "none" and \
            not s.get("flip")
        self.add(s, f"extrude {s['name']}", [
            f"b.extrude({_s(s['id'])}, {_s(s['name'])}, {_s(s['sketch'])}, "
            f"[{', '.join(_n(x) for x in d)}],",
            f"          {start}, {stop}, {mode}, {target}"
            + (", flip_if_empty=True)" if simple else ")")])

    def revolve(self, s: dict) -> None:
        mode, target = self._body(s)
        reverse = bool(s.get("flip")) ^ (s["angle"] < 0)
        self.add(s, f"revolve {s['name']}", [
            f"b.revolve({_s(s['id'])}, {_s(s['name'])}, {_s(s['sketch'])}, "
            f"{_n(abs(s['angle']))}, {reverse}, {mode}, {target})"])

    # -- dress-ups ---------------------------------------------------------------------------
    def _points(self, pts) -> str:
        return "[" + ", ".join(_pt(q) for q in pts) + "]"

    def fillet(self, s: dict) -> None:
        self.add(s, f"blend {s['name']}", [
            f"b.blend({_s(s['id'])}, {_s(s['name'])}, {_n(s['size'])}, "
            f"{self._points(s['edge_points'])})"])

    def chamfer(self, s: dict) -> None:
        self.add(s, f"chamfer {s['name']}", [
            f"b.chamfer({_s(s['id'])}, {_s(s['name'])}, {_n(s['size'])}, "
            f"{self._points(s['edge_points'])})"])

    def shell(self, s: dict) -> None:
        at = [f["point"] for f in s["remove"] if "point" in f]
        facing = [f["normal"] for f in s["remove"] if "normal" in f]
        self.add(s, f"shell {s['name']}", [
            f"b.shell({_s(s['id'])}, {_s(s['name'])}, {_n(s['thickness'])}, "
            f"{bool(s['outward'])}, at={self._points(at)}, facing={self._points(facing)})"])

    # -- patterns ----------------------------------------------------------------------------
    def linear_pattern(self, s: dict) -> None:
        dirs = ", ".join(f"({_pt(d['dir'])}, {int(d['count'])}, {_n(d['spacing'])})"
                         for d in s["dirs"])
        self.add(s, f"pattern {s['name']}", [
            f"b.linear_pattern({_s(s['id'])}, {_s(s['name'])}, {json.dumps(s['seeds'])}, "
            f"[{dirs}])"])

    def circular_pattern(self, s: dict) -> None:
        # The engine's step: angle / count with equal spacing (a full 360 wraps cleanly),
        # else the angle itself (document.cpp circular_pattern).
        pitch = s["angle"] / s["count"] if s["equal_spacing"] else s["angle"]
        self.add(s, f"pattern {s['name']}", [
            f"b.circular_pattern({_s(s['id'])}, {_s(s['name'])}, {json.dumps(s['seeds'])}, "
            f"{_pt(s['axis']['origin'])}, {_pt(s['axis']['dir'])}, {int(s['count'])}, "
            f"{_n(pitch)})"])

    def mirror(self, s: dict) -> None:
        n = _MIRROR_NORMAL[s["plane"]]
        self.add(s, f"mirror {s['name']}", [
            f"b.mirror({_s(s['id'])}, {_s(s['name'])}, {json.dumps(s['seeds'])}, [0, 0, 0], "
            f"[{', '.join(_n(x) for x in n)}])"])

    def hole(self, s: dict) -> None:
        _mode, target = self._body(s)
        args = [f"b.hole({_s(s['id'])}, {_s(s['name'])}, {_s(s['style'])}, "
                f"{_n(s['diameter'])},",
                f"       {self._points([q['point'] for q in s['positions']])},",
                f"       {_s(s['end'])}"]
        if s["end"] == "blind":
            args[-1] += f", depth={_n(s['depth'])}, tip_angle={_n(s.get('tip_angle', 0.0))}"
        if s["style"] == "cbore":
            args[-1] += f", cbore=({_n(s['cbore_d'])}, {_n(s['cbore_depth'])})"
        elif s["style"] == "csink":
            args[-1] += f", csink=({_n(s['csink_d'])}, {_n(s['csink_angle'])})"
        args[-1] += f", target={target})"
        self.add(s, f"hole {s['name']}", args)


def library_text() -> str:
    with open(_LIB, encoding="utf-8") as fh:
        text = fh.read()
    return text[text.index(LIB_BEGIN):]


def journal_text(plan: dict, stem: str, fallback_step: str = "", body_only: str = "") -> str:
    """The journal for ``plan``. ``fallback_step``: the exact STEP file name beside it.
    ``body_only``: write no features, only import that STEP (the reason is reported)."""
    w = _Writer(plan.get("steps") or [])
    if not body_only:
        for step in w.steps:
            if step["op"] not in WRITTEN:
                raise ValueError(f"{step['op']} has no NX journal export yet")
            getattr(w, step["op"])(step)
    exp = expected_in_nx(plan.get("expected") or {})
    name = str(plan.get("name") or stem)
    features = sum(1 for label, _ in w.funcs if not label.startswith("sketch "))
    head = (
        f"# Chudware -> Siemens NX feature journal for {_s(name)}.\n"
        f"# Run it in NX (File > Execute > NX Open..., or run_journal {_c(stem)}.nx.py). It builds\n"
        f"# {_c(stem)}.prt beside itself as NX features, checks it against Chudware's part (volume,\n"
        f"# centre of mass, body count) and writes {_c(stem)}.report.json. A feature NX refuses, or\n"
        f"# a rebuild that does not match, is replaced by the exact solid in "
        f"{_c(fallback_step or '(no STEP)')}.\n"
        "# Generated by Chudware (services/nx_export). NOT YET RUN IN REAL NX: see the library\n"
        "# notes below.\n\n")
    tail = [
        "",
        f"NAME = {_s(name)}",
        f"STEM = {_s(stem)}",
        f"FALLBACK = {_s(os.path.basename(fallback_step))}",
        f"BODY_ONLY = {_s(body_only) if body_only else 'None'}",
        "EXPECTED = " + json.dumps({k: v for k, v in exp.items() if v is not None},
                                   sort_keys=True),
        "",
    ]
    for _label, src in w.funcs:
        tail += ["", src.rstrip("\n"), ""]
    tail += ["", "STEPS = ["]
    tail += [f"    ({_s(label)}, step_{k}),"
             for k, (label, _src) in enumerate(w.funcs, 1)]
    tail += ["]", "", "",
             "def main():",
             f"    return Build(STEM, NAME, FALLBACK, EXPECTED, {features}).run(STEPS, BODY_ONLY)",
             "", "",
             'if __name__ == "__main__":',
             "    main()", ""]
    return head + library_text() + "\n".join(tail)


def write_journal(plan: dict, path: str, fallback_step: str = "", body_only: str = "") -> str:
    """Write ``plan`` as an NX journal to ``path`` (``<stem>.nx.py``); see journal_text."""
    base = os.path.basename(path)
    stem = base[:-len(".nx.py")] if base.lower().endswith(".nx.py") else \
        os.path.splitext(base)[0]
    text = journal_text(plan, stem, fallback_step, body_only)
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(text)
    return path
