"""As administrator: import IGES from folders with different access lists."""
import json, os, subprocess, sys, tempfile
from pathlib import Path
sys.path.insert(0, str(Path(__file__).parent))
import smoke_sidecars as s
payload = Path(sys.argv[1]).resolve()
home = Path.home(); tmp = Path(tempfile.mkdtemp()).resolve(); (tmp/"data").mkdir()
places = {"tempfile (0700)": tmp, "Documents": home/"Documents"/"cw", "Downloads": home/"Downloads"/"cw", "plain temp": Path(tempfile.gettempdir())/"cwplain", "C root": Path("C:/cwplain"), "D root": Path("D:/cwplain")}
env = {k: v for k, v in os.environ.items() if not k.startswith("CHUDWARE_")}
env.update(APPDATA=str(tmp/"data"), CHUDWARE_ENGINE_DAEMON="0", CHUDWARE_OMP_BIN=str(tmp/"no"))
print("python", sys.version)
for name, folder in places.items():
    try: folder.mkdir(parents=True, exist_ok=True)
    except OSError as e: print(name, e); continue
    env["CHUDWARE_FS_ROOT"] = str(folder)
    m = s.Sidecar(s.sidecar_program(payload, "chudware-mcp"), "mcp", env, tmp/"log"); s.check_initialize(m, tmp)
    part = json.loads(s.tool(m, "new_part", {"name": "X"}))["doc_id"]
    s.tool(m, "add_features", {"doc_id": part, "ops": [{"op": "add_feature", "feature": {"type": "box", "params": {"length": 40, "width": 30, "height": 20}}}]})
    for f in ("iges", "step", "brep"):
        p = str(folder/f"part.{f}"); s.tool(m, "export_part", {"path": p, "doc_id": part})
        got = json.loads(s.tool(m, "import_part", {"path": p}))
        print(f"RESULT {name} {f}: ok={got.get('ok')} {str(got.get('error'))[:400]}")
    print("ACL", subprocess.run(["icacls", str(folder/"part.iges")], capture_output=True, text=True).stdout.replace("\n", " | "), flush=True)
    m.proc.kill()
