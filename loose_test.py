"""Runs the live loose-pin test itself and prints what each of its solves returned."""
import json, os, sys
sys.path.insert(0, os.environ["CHUDWARE_SOURCE_DIR"])
import services.mcp.test_fea_contact_live as L
from services.mcp.cad_tools import register_cad_tools
m = L._CaptureMCP(); register_cad_tools(m)
real, solve = L._contact_result, m.tools["run_fea_contact"]
def show(tools, out):
    o = real(tools, out); c = o.get("contact") or {}; r = c.get("resolution") or {}
    print("test", (o.get("summary") or {}).get("max_disp_mm"), {k: c.get(k) for k in ("active_pairs", "candidate_pairs", "contact_iterations")}, r.get("gap_mm"), r.get("gap_fallback_nodes"), (o.get("material") or {}).get("name") if isinstance(o.get("material"), dict) else o.get("material"), flush=True); return o
L._contact_result = show
def call(**k): print("args", {a: b for a, b in k.items() if a != "doc_id"}, flush=True); return solve(**k)
m.tools["run_fea_contact"] = call
try: L.test_a_loose_pin_moves_the_same_whatever_the_mesh(m.tools); print("TEST PASSED")
except AssertionError as e: print("TEST FAILED", str(e)[:300])
