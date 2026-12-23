"""The 0.2 mm loose pin at several interface sizes: movement against 0.333 mm by hand."""
import json, os, sys, time
sys.path.insert(0, os.environ["CHUDWARE_SOURCE_DIR"])
from services.mcp.test_fea_contact_live import _CaptureMCP, _contact_result
from services.mcp.cad_tools import register_cad_tools
m = _CaptureMCP(); register_cad_tools(m); T = m.tools
doc = json.loads(T["new_part"](name="loose"))["doc_id"]
def f(kind, name, p, at=(0, 0, 0), **k): return {"op": "add_feature", "feature": {"type": kind, "name": name, "at": list(at), "params": p, **k}}
assert json.loads(T["add_features"](doc_id=doc, ops=[f("box", "Block", {"length": 30, "width": 30, "height": 20}, centered=True),
    f("cylinder", "Bore", {"radius": 5.2, "height": float(os.environ.get("CUT", 40))}, mode="cut", centered=True), f("cylinder", "Pin", {"radius": 5, "height": 20}, (0, 0, -5), centered=False)])).get("ok")
for h in map(float, sys.argv[1:]):
    t = time.time()
    o = _contact_result(T, json.loads(T["run_fea_contact"](fixtures=["bottom"], load={"face": "top", "force": [float(os.environ.get("PUSH", 400)), 0, 0]}, material="steel", max_gap_mm=0.4,
        max_iterations=100, mesh_size_mm=4.0, min_size_mm=min(0.5, h), interface_size_mm=h, doc_id=doc)))
    c = o.get("contact") or {}; r = c.get("resolution") or {}
    print(h, o.get("ok"), "%ds" % (time.time() - t), (o.get("summary") or {}).get("max_disp_mm"), {k: c.get(k) for k in ("active_pairs", "candidate_pairs", "contact_iterations", "converged")},
          {k: r.get(k) for k in ("gap_mm", "gap_facet_mm", "gap_fallback_nodes", "initial_penetration_max_mm", "h_interface_mm", "gap_source")}, "" if o.get("ok") else str(o.get("error"))[:300], flush=True)
