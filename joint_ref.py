"""Joint figures of one engine build, for comparing two builds.
joint_ref.py run <out.json> [part of a case name]   |   joint_ref.py diff <a.json> <b.json>"""
import json, os, sys, time
def flat(v, p=""):
    if isinstance(v, dict): return {k: x for n in v for k, x in flat(v[n], p + "/" + str(n)).items()}
    if isinstance(v, list): return {k: x for i, e in enumerate(v) for k, x in flat(e, "%s/%d" % (p, i)).items()}
    return {p: v}
if sys.argv[1] == "diff":
    a, b = (json.load(open(f)) for f in sys.argv[2:4])
    for case in sorted(set(a) | set(b)):
        x, y = flat(a.get(case, {})), flat(b.get(case, {})); print("==", case, "" if x and y else "ONLY IN ONE FILE"); n = 0
        for k in sorted(set(x) | set(y)):
            if k.endswith("seconds"): continue
            u, v = x.get(k), y.get(k)
            num = all(isinstance(t, (int, float)) and not isinstance(t, bool) for t in (u, v))
            if num and abs(u - v) <= 1e-3 * max(abs(u), abs(v), 1e-9): continue
            if u != v: n += 1; print("  ", k, u, "->", v, "(%+.2f %%)" % (100 * (v - u) / u) if num and u else "")
        print("   %d of %d figures differ by more than 0.1 %%" % (n, len(set(x) | set(y))))
    sys.exit()
W = os.environ["CHUDWARE_SOURCE_DIR"]; sys.path.insert(0, W)
from services.mcp.test_fea_contact_live import _CaptureMCP, _contact_result
from services.mcp.cad_tools import register_cad_tools
from services.mcp import core_bridge as cb
m = _CaptureMCP(); register_cad_tools(m); T = m.tools
def add(kind, name, params, at=(0, 0, 0), **k): return {"op": "add_feature", "feature": {"type": kind, "name": name, "at": list(at), "params": params, **k}}
def box(n, l, w, h, z, **k): return add("box", n, {"length": l, "width": w, "height": h}, (0, 0, z), centered=True, **k)
def drill(n, x, r=4.5): return add("cylinder", n, {"radius": r, "height": 80}, (x, 0, 0), mode="cut", centered=True)
def part(name, ops):
    doc = json.loads(T["new_part"](name=name))["doc_id"]; b = json.loads(T["add_features"](doc_id=doc, ops=ops)); assert b.get("ok"), b; return doc
def face(doc, ok):
    f = [f for f in cb.call("doc_query", {"doc_id": doc, "query": {"of": "face", "surf": "plane"}})["matches"] if f["area_or_len"] > 200 and ok(*f["centroid"])]
    assert len(f) == 1, f; return f[0]
def plates(name, extra=()):
    return part(name, [box("Lower", 110, 80, 12, 6), drill("a", -30), drill("b", 30), *([drill("e0", 0, 5)] if extra else []), box("Upper", 110, 40, 10, 17, merge=False), drill("c", -30), drill("d", 30), *extra])
M8 = [{"head": [x, 0, 22], "nut": [x, 0, 0], "size": "M8", "grade": "8.8"} for x in (-30, 30)]
def bolted(name, force, extra=(), **kw):
    doc = plates(name, extra); fx = [face(doc, lambda x, y, z: abs(y - 40) < 1e-6), face(doc, lambda x, y, z: abs(y + 40) < 1e-6)]
    load = {"load": {"face": face(doc, lambda x, y, z: abs(z - 22) < 1e-6), "force": force}} if force else {}
    return dict(doc_id=doc, fixtures=fx, bolts=M8, material="steel", mesh_size_mm=4.0, mesh_order=1, **load, **kw)
def pin(name, bore):
    doc = part(name, [box("Block", 30, 30, 20, 0), drill("Bore", 0, bore), add("cylinder", "Pin", {"radius": 5, "height": 20}, (0, 0, -5), centered=False, **({"merge": False} if bore == 5 else {}))])
    return dict(doc_id=doc, fixtures=["bottom"], load={"face": "top", "force": [400.0, 0, 0]}, material="steel", max_gap_mm=0.4, max_iterations=100, mesh_size_mm=4.0, interface_size_mm=0.7, min_size_mm=0.5)
dowel = [drill("e", 0, 5), add("cylinder", "Dowel", {"radius": 5, "height": 22}, centered=False, merge=False)]
cases = {
    "bolts, pull 5000 N": lambda: bolted("r_pull", [0, 0, 5000.0]),
    "bolts, side load 4000 N": lambda: bolted("r_side", [4000.0, 0, 0]),
    "bolts, pull 10 N": lambda: bolted("r_tiny", [0, 0, 10.0]),
    "bolts, tightening only": lambda: bolted("r_tight", None),
    "pin that fills its hole": lambda: pin("r_pin", 5),
    "pin with 0.2 mm clearance": lambda: pin("r_loose", 5.2),
    "bolts and a dowel in a hole, side load 4000 N": lambda: bolted("r_dowel", [4000.0, 0, 0], dowel, interface_size_mm=1.5, min_size_mm=0.5, max_iterations=100),
}
out = {}
for name, make in cases.items():
    if len(sys.argv) > 3 and sys.argv[3] not in name: continue
    t = time.time()
    try: o = _contact_result(T, json.loads(T["run_fea_contact"](**make())))
    except Exception as e: o = {"ok": False, "error": "script: %r" % e}
    s, c = o.get("summary") or {}, o.get("contact") or {}
    r = {"ok": o.get("ok"), "seconds": round(time.time() - t), "error": None if o.get("ok") else str(o.get("error") or o)[:500],
         "summary": {k: s.get(k) for k in ("max_von_mises_mpa", "max_von_mises_raw_mpa", "max_disp_mm", "min_fos")}, "n_elems": o.get("n_elems"),
         "contact": {k: c.get(k) for k in ("converged", "active_pairs", "candidate_pairs", "contact_iterations", "tangential_force_fraction")},
         "pairs": [{k: p.get(k) for k in ("bodies", "contact_force_n", "contact_area_mm2", "max_contact_pressure_mpa", "force_vector_n")} for p in c.get("pairs") or []],
         "load_path": c.get("load_path"), "warnings": [str(w)[:160] for w in o.get("warnings") or []]}
    b = o.get("bolts")
    if b: r["bolts"] = {"verdict": b["verdict"], "headline": b["headline"], "bolts": [{k: x.get(k) for k in ("bolt_force_n", "added_by_load_n", "side_force_n", "proof_used", "head_pressure_mpa", "load_share")} for x in b["bolts"]],
                        "faces": [{k: x.get(k) for k in ("clamp_in_service_n", "clamp_kept", "friction_needed_n", "slip_safety_factor")} for x in b["clamped_faces"]]}
    out[name] = r; json.dump(out, open(sys.argv[2], "w"), indent=1)
    print(name, "|", r["ok"], "%d s" % r["seconds"], r["error"] or "", r["summary"], (r.get("bolts") or {}).get("headline", ""), flush=True)
print("REF DONE")
