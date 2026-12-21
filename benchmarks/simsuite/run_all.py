#!/usr/bin/env python3
"""simsuite runner — discovers *_bench.py modules, runs them serially, writes
results.json + REPORT.md. See README.md for the per-case dict contract."""

from __future__ import annotations

import argparse
import datetime as _dt
import hashlib
import importlib.util
import json
import math
import os
import platform
import subprocess
import sys
import traceback
from pathlib import Path

SUITE_DIR = Path(__file__).resolve().parent
REPO = SUITE_DIR.parent.parent

REQUIRED_KEYS = {"domain", "case", "total_s", "status"}
NUMERIC_KEYS = ("setup_s", "mesh_s", "solve_s", "total_s", "metric", "ref", "abs_err", "rel_err")


def _discover(only: set[str] | None) -> list[Path]:
    mods = sorted(SUITE_DIR.glob("*_bench.py"))
    if only is not None:
        missing = only - {m.stem.removesuffix("_bench") for m in mods}
        if missing:
            raise ValueError(f"unknown benchmark modules: {', '.join(sorted(missing))}")
        mods = [m for m in mods if m.stem.removesuffix("_bench") in only]
    if not mods:
        raise ValueError("no benchmark modules selected")
    return mods


def _load(path: Path):
    spec = importlib.util.spec_from_file_location(path.stem, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)  # type: ignore[union-attr]
    return mod


def _validate(case: dict, src: str) -> dict:
    missing = REQUIRED_KEYS - case.keys()
    if missing:
        raise ValueError(f"{src}: case missing keys {sorted(missing)}: {case}")
    for k in ("domain", "case"):
        if not isinstance(case[k], str) or not case[k].strip():
            raise ValueError(f"{src}: {k} must be a non-empty string")
    label = f"{src}: {case['case']}"
    if case["status"] not in ("ok", "fail", "skip"):
        raise ValueError(f"{label}: unknown status {case['status']!r}")
    for k in NUMERIC_KEYS:
        v = case.get(k)
        if v is None and k != "total_s":
            continue
        if isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(v):
            raise ValueError(f"{label}: {k} must be a finite number")
        if (k.endswith("_s") or k.endswith("_err")) and v < 0:
            raise ValueError(f"{label}: {k} must be non-negative")
    metric, ref = case.get("metric"), case.get("ref")
    if ref is not None and metric is None and case["status"] == "ok":
        raise ValueError(f"{label}: missing measurement for reference")
    if metric is not None and ref is not None:
        absolute = abs(metric - ref)
        # Relative error has no meaning at zero, e.g. lossless transmission in dB.
        relative = absolute / abs(ref) if ref else None
        for k, value in (("abs_err", absolute), ("rel_err", relative)):
            if case.get(k) is not None and (value is None or not math.isclose(case[k], value)):
                raise ValueError(f"{label}: inconsistent {k}")
            case[k] = value
    elif case.get("rel_err") is not None or case.get("abs_err") is not None:
        raise ValueError(f"{label}: error requires a measurement and reference")
    case.setdefault("detail", "")
    if not isinstance(case["detail"], str):
        raise ValueError(f"{label}: detail must be a string")
    # Catch invalid values in nested diagnostics before writing the combined report.
    json.dumps(case, allow_nan=False)
    return case


def _provenance() -> dict:
    # The bridge can fall back to another build if the requested file is absent.
    # Record the library it actually opened, without forcing a load in Python-only runs.
    dll = getattr(sys.modules.get("services.mcp.core_bridge"), "_dll", None)
    engine_hash = None
    if dll is not None:
        with open(dll._name, "rb") as stream:
            engine_hash = hashlib.file_digest(stream, "sha256").hexdigest()
    try:
        def git(*args):
            return subprocess.check_output(
                ["git", *args], cwd=REPO, text=True, stderr=subprocess.DEVNULL).strip()

        revision = git("rev-parse", "HEAD")
        dirty = bool(git("status", "--porcelain", "--untracked-files=no"))
    except (OSError, subprocess.CalledProcessError):
        revision = dirty = None
    return {"source_commit": revision, "tracked_changes": dirty,
            "core_bridge_sha256": engine_hash, "python": platform.python_version(),
            "platform": platform.platform()}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--quick", action="store_true", help="coarse/fast smoke mode")
    ap.add_argument("--only", help="comma-separated module names without _bench.py")
    ap.add_argument("--out", default="", help="results dir override")
    ap.add_argument("--require-all", action="store_true", help="fail if any selected case skips")
    args = ap.parse_args()

    only = None if args.only is None else {s.strip() for s in args.only.split(",") if s.strip()}
    try:
        modules = _discover(only)
    except ValueError as exc:
        ap.error(str(exc))
    os.environ["CHUDWARE_ENGINE_DAEMON"] = "0"
    sys.path.insert(0, str(SUITE_DIR))
    import resguard
    budget = resguard.install()  # before any engine/solver library loads

    stamp = _dt.datetime.now(_dt.timezone.utc).strftime("%Y-%m-%dT%H%M%SZ")
    out_dir = Path(args.out) if args.out else SUITE_DIR / "results" / stamp
    out_dir.mkdir(parents=True, exist_ok=True)

    all_cases: list[dict] = []
    module_errors: dict[str, str] = {}
    seen = set()
    for mod_path in modules:
        name = mod_path.stem.removesuffix("_bench")
        if resguard.should_abort():
            module_errors[name] = "skipped: resource budget exhausted by an earlier module"
            print(f"[simsuite] {name} SKIPPED (resource budget)", file=sys.stderr)
            continue
        print(f"[simsuite] {name} ...", flush=True)
        try:
            mod = _load(mod_path)
            cases = mod.run(quick=args.quick)
            if not isinstance(cases, list) or not cases:
                raise ValueError(f"{name}: expected a non-empty list of cases")
            for index, case in enumerate(cases):
                try:
                    row = _validate(dict(case), name)
                    key = (row["domain"], row["case"])
                    if key in seen:
                        raise ValueError(f"duplicate case {key}")
                    seen.add(key)
                    all_cases.append(row)
                except (TypeError, ValueError, OverflowError) as exc:
                    # A malformed row must fail the run without erasing its peers.
                    module_errors[f"{name}[{index}]"] = str(exc)
        except (KeyboardInterrupt, MemoryError):
            # resguard watchdog hard-stop or RLIMIT backstop: record and move on;
            # should_abort() gates the remaining modules
            module_errors[name] = "aborted by resguard (memory budget exceeded)"
            print(f"[simsuite] {name} ABORTED by resguard", file=sys.stderr)
        except Exception:
            module_errors[name] = traceback.format_exc()
            print(f"[simsuite] {name} FAILED to run:\n{module_errors[name]}", file=sys.stderr)

    failed = [c for c in all_cases if c["status"] == "fail"]
    skipped = [c for c in all_cases if c["status"] == "skip"]
    executed = len(all_cases) - len(skipped)
    if not executed:
        module_errors["runner"] = "no benchmark cases executed"
    try:
        provenance = _provenance()
    except OSError as exc:
        provenance = {}
        module_errors["provenance"] = str(exc)
    success = not (failed or module_errors or (args.require_all and skipped))
    payload = {
        "timestamp": stamp,
        "quick": args.quick,
        "modules": [p.stem.removesuffix("_bench") for p in modules],
        "require_all": args.require_all,
        "success": success,
        "provenance": provenance,
        "host": os.uname().nodename if hasattr(os, "uname") else os.environ.get("COMPUTERNAME", "?"),
        "budget": {"mem_gb": round(budget.mem_bytes / 2**30, 2),
                   "total_gb": round(budget.total_bytes / 2**30, 2),
                   "workers": budget.workers},
        "cases": all_cases,
        "module_errors": module_errors,
    }
    (out_dir / "results.json").write_text(json.dumps(payload, indent=2, allow_nan=False),
                                          encoding="utf-8")

    # REPORT.md — accuracy table + slowest-first timing table
    lines = [f"# simsuite baseline — {stamp}{' (quick)' if args.quick else ''}", ""]
    lines += [f"**Run {'passed' if success else 'failed'}** ({executed} executed, "
              f"require all = {args.require_all})", "",
              f"{len(all_cases)} cases, {len(failed)} failed, {len(skipped)} skipped, "
              f"{len(module_errors)} module errors", ""]
    lines += [f"- {k}: `{v if v is not None else 'unavailable'}`"
              for k, v in provenance.items()]
    lines += ["", "An ok status means the case's own checks passed. Some cases only "
              "measure timing or a trend. Relative error is undefined for a zero reference.", ""]
    lines += ["## Timing (slowest first)", "",
              "| domain | case | setup_s | mesh_s | solve_s | total_s | status |",
              "|---|---|---|---|---|---|---|"]
    for c in sorted(all_cases, key=lambda c: -(c.get("total_s") or 0)):
        lines.append("| {domain} | {case} | {setup} | {mesh} | {solve} | {total:.2f} | {status} |".format(
            domain=c["domain"], case=c["case"],
            setup=_fmt(c.get("setup_s")), mesh=_fmt(c.get("mesh_s")),
            solve=_fmt(c.get("solve_s")), total=c.get("total_s") or 0.0, status=c["status"]))
    lines += ["", "## Reference comparisons", "",
              "| domain | case | metric | ref | abs_err | rel_err | status |",
              "|---|---|---|---|---|---|---|"]
    for c in all_cases:
        if c.get("ref") is None:
            continue
        lines.append("| {domain} | {case} | {m} | {r:.6g} | {a} | {e} | {status} |".format(
            domain=c["domain"], case=c["case"], m=_fmt(c.get("metric"), "{:.6g}"),
            r=c["ref"], a=_fmt(c.get("abs_err"), "{:.6g}"),
            e=_fmt(c.get("rel_err"), "{:.3%}"), status=c["status"]))
    lines += ["", "## Case details", ""]
    for c in all_cases:
        if c["detail"] or c["status"] != "ok":
            lines.append(f"- **{c['status']}** `{c['domain']}/{c['case']}` "
                         + " ".join(c["detail"].splitlines()))
    if module_errors:
        lines += ["", "## Module errors", ""]
        for k, v in module_errors.items():
            lines += [f"### {k}", "```", v.strip()[-2000:], "```", ""]
    (out_dir / "REPORT.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"[simsuite] {'passed' if success else 'failed'}, wrote {out_dir}/results.json and REPORT.md "
          f"({len(failed)} failed, {len(skipped)} skipped, {len(module_errors)} module errors)")
    return 0 if success else 1


def _fmt(v, spec="{:.2f}"):
    return "-" if v is None else spec.format(v)


if __name__ == "__main__":
    sys.path.insert(0, str(REPO))
    raise SystemExit(main())
