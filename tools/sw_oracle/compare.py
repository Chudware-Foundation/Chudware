"""Compare the native SolidWorks feature-tree reader against COM oracle dumps.

    python -m tools.sw_oracle.compare --oracle-dir DIR [--prov-dir DIR] [--filter TEXT] [--show N]
                                       [--field F]

For every oracle part (see ``com_dump``), runs ``sw_native.extract_part_native`` and scores each
field of the intermediate representation against what SolidWorks reported: the feature list
(names and kinds, in order), each sketch's plane, entities and relations, and each feature's
parameters. Prints per-field agreement and the first mismatches of each field.

With ``--prov-dir``, each part's body provenance (``extern/sldprt/chudware_driver.js
--provenance``, run with ``node``) is cached there and given to the reader, as the importer does.
"""
from __future__ import annotations

import argparse
import collections
import json
import math
import hashlib
import os
import subprocess
from pathlib import Path

from services.sw_import import sw_native


def _close(a, b, tol=1e-4) -> bool:
    if isinstance(a, (int, float)) and isinstance(b, (int, float)):
        return math.isclose(float(a), float(b), rel_tol=1e-6, abs_tol=tol)
    if isinstance(a, (list, tuple)) and isinstance(b, (list, tuple)):
        return len(a) == len(b) and all(_close(x, y, tol) for x, y in zip(a, b))
    if isinstance(a, dict) and isinstance(b, dict):
        return a.keys() == b.keys() and all(_close(a[k], b[k], tol) for k in a)
    return a == b


def _ent_key(e: dict):
    return {k: v for k, v in e.items() if k not in ("id",)}


def _norm_rel(c: dict):
    return (c["type"], tuple(sorted(c.get("refs") or [])))


_POINT_TOL_MM = 0.05


def _same_points(a, b) -> bool:
    """Point sets (edge/face picks) agree when every point has a partner within tolerance."""
    if not isinstance(a, list) or not isinstance(b, list) or len(a) != len(b):
        return False
    left = list(b)
    for p in a:
        q = next((q for q in left if math.dist(p, q) <= _POINT_TOL_MM), None)
        if q is None:
            return False
        left.remove(q)
    return True


def _same_axis_origin(o_origin, n_origin, axis) -> bool:
    """Axis origins agree when they lie on the same axis line."""
    if not n_origin or not axis:
        return False
    d = [x - y for x, y in zip(o_origin, n_origin)]
    along = sum(x * y for x, y in zip(d, axis))
    return math.sqrt(max(0.0, sum(x * x for x in d) - along * along)) <= _POINT_TOL_MM


def _param_ok(key, ov, nf) -> bool:
    nv = nf.params.get(key)
    if key.endswith("_points"):
        return _same_points(ov, nv)
    if key == "axis_origin_model":
        return _same_axis_origin(ov, nv, nf.params.get("axis_model"))
    return _close(ov, nv, 1e-3)


def provenance_for(src: str, cache: Path):
    key = hashlib.sha1(src.encode()).hexdigest()[:12]
    out = cache / f"{Path(src).stem}.{key}.json"
    if not out.exists():
        driver = Path(__file__).resolve().parents[2] / "extern" / "sldprt" / "chudware_driver.js"
        subprocess.run(["node", str(driver), src, str(out.with_suffix(".step")), "--provenance",
                        str(out)], capture_output=True, timeout=240, check=False)
        out.with_suffix(".step").unlink(missing_ok=True)
    return str(out) if out.exists() else None


def compare_part(oracle: dict, native) -> dict[str, list]:
    """{field: [(ok: bool, detail)]} for one part."""
    out: dict[str, list] = collections.defaultdict(list)
    o_feats = [f for f in oracle["ir"]["features"]]
    n_feats = {f.sw_name: f for f in native.features}
    n_unsup = {u.sw_name: u.reason for u in native.unsupported}
    out["feature_order"].append((
        [f["sw_name"] for f in o_feats if f["sw_name"] in n_feats]
        == [f.sw_name for f in native.features if f.sw_name in {x["sw_name"] for x in o_feats}],
        None))
    for of in o_feats:
        name = of["sw_name"]
        nf = n_feats.get(name)
        out["feature_found"].append((nf is not None, (name, of["kind"], n_unsup.get(name))))
        if nf is None:
            continue
        out["feature_kind"].append((nf.kind == of["kind"], (name, of["kind"], nf.kind)))
        if of["kind"] == "sketch":
            op, np_ = of.get("plane") or {}, nf.plane or {}
            if "rot" in op:
                out["sketch_plane"].append((
                    _close(op["rot"], np_.get("rot"), 2e-6)
                    and _close(op["trans_mm"], np_.get("trans_mm"), 2e-5),
                    (name, op, np_)))
            oe = [_ent_key(e) for e in of.get("entities", [])]
            ne = [_ent_key({"type": e.type, "construction": e.construction, **e.data})
                  for e in nf.entities]
            out["sketch_entities"].append((_close(oe, ne), (name, oe[:6], ne[:6])))
            oc = sorted(_norm_rel(c) for c in of.get("constraints", []))
            nc = sorted(_norm_rel({"type": c.type, "refs": c.refs}) for c in nf.constraints)
            out["sketch_relations"].append((oc == nc, (name, oc[:8], nc[:8])))
        else:
            for k, v in (of.get("params") or {}).items():
                if k in ("warnings", "seg_errors"):
                    continue
                out[f"{of['kind']}.{k}"].append((_param_ok(k, v, nf),
                                                 (name, v, nf.params.get(k))))
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--oracle-dir", required=True)
    ap.add_argument("--filter")
    ap.add_argument("--show", type=int, default=3)
    ap.add_argument("--field")
    ap.add_argument("--prov-dir")
    a = ap.parse_args()
    odir = Path(a.oracle_dir)
    index = json.loads((odir / "index.json").read_text())
    agg: dict[str, list] = collections.defaultdict(list)
    errors = []
    for src, e in index.items():
        if e["status"] != "ok" or (a.filter and a.filter.lower() not in src.lower()):
            continue
        oracle = json.loads((odir / e["json"]).read_text())
        try:
            prov = None
            if a.prov_dir:
                Path(a.prov_dir).mkdir(parents=True, exist_ok=True)
                prov = provenance_for(src, Path(a.prov_dir))
            native = sw_native.extract_part_native(src, prov)
        except Exception as exc:  # noqa: BLE001
            errors.append((src, repr(exc)))
            continue
        for k, v in compare_part(oracle, native).items():
            agg[k] += [(ok, os.path.basename(src), d) for ok, d in v]
    for k in sorted(agg):
        if a.field and a.field != k:
            continue
        v = agg[k]
        good = sum(1 for ok, *_ in v if ok)
        print(f"{k:28s} {good:5d}/{len(v):<5d} {100 * good / max(1, len(v)):6.1f}%")
        for ok, src, d in [x for x in v if not x[0]][:a.show]:
            print(f"     MISS {src}: {json.dumps(d, default=str)[:400]}")
    for src, err in errors[:10]:
        print("ERROR", src, err)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
