"""Exercise desktop quote RPCs with generated samples only. Requires explicit opt-in."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys
import tempfile
import time
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))


def plate(width=100, height=50):
    data = "0\nSECTION\n2\nHEADER\n9\n$ACADVER\n1\nAC1015\n9\n$INSUNITS\n70\n4\n0\nENDSEC\n0\nSECTION\n2\nENTITIES\n"
    corners = [(0, 0), (width, 0), (width, height), (0, height), (0, 0)]
    for (x, y), (u, v) in zip(corners, corners[1:]):
        data += f"0\nLINE\n8\n0\n10\n{x}\n20\n{y}\n11\n{u}\n21\n{v}\n"
    for x in (10, width - 10):
        for y in (10, height - 10):
            data += f"0\nCIRCLE\n8\n0\n10\n{x}\n20\n{y}\n40\n3\n"
    return (data + "0\nENDSEC\n0\nEOF\n").encode("ascii")


def board(path):
    # Rectangular 50.8 x 25.4 mm test coupon, straight trace and two plated pads.
    header = "%FSLAX46Y46*%\n%MOMM*%\n"
    line = "%ADD10C,0.300*%\nD10*\nX5080000Y12700000D02*\nX45720000Y12700000D01*\n"
    pads = "%ADD11C,2.000*%\nD11*\nX5080000Y12700000D03*\nX45720000Y12700000D03*\n"
    edge = "%ADD10C,0.100*%\nD10*\nX0Y0D02*\nX50800000Y0D01*\nX50800000Y25400000D01*\nX0Y25400000D01*\nX0Y0D01*\n"
    with zipfile.ZipFile(path, "w") as z:
        for ext, shapes in (("gtl", line + pads), ("gbl", pads), ("gts", pads), ("gbs", pads), ("gko", edge)):
            z.writestr("coupon." + ext, header + shapes + "M02*\n")
        z.writestr("coupon.drl", "M48\nMETRIC,TZ\nT1C0.800\n%\nT1\nX5.08Y12.70\nX45.72Y12.70\nM30\n")


def check(kind, suppliers, quantity, **params):
    from services.parts.worker_rpc import WORKER_METHODS as rpc
    packet = rpc["parts_quote_prepare"]({
        "category_id": "custom_fab." + kind, "quantity": quantity, **params}, None)
    if not packet.get("live_token"):
        raise RuntimeError(packet.get("reason", "No instant calculator available"))
    print(packet["live_consent"], flush=True)
    poll = rpc["parts_quote_status"]
    request = {"token": packet["live_token"]}
    result = poll({**request, "approved": True}, None)
    deadline = time.monotonic() + 200
    while result.get("running") and time.monotonic() < deadline:
        time.sleep(1)
        result = poll(request, None)
    print(json.dumps(result, indent=2), flush=True)
    rows = result.get("rows", [])
    return (result.get("ok") and not result["running"] and not result["error"]
            and {row["supplier"] for row in rows} == suppliers
            and all(row.get("quantity") == quantity and row["subtotal"] > 0 for row in rows))


def block(metal):
    from services.agent.agent_turn import _bind_tool
    from services.mcp import core_bridge
    doc = core_bridge.call("doc_new", {"name": "Quote test block"})["doc_id"]
    try:
        ops = [{"type": "box", "params": {"length": 30, "width": 20, "height": 10}}]
        result = json.loads(_bind_tool("add_features")(doc_id=doc, ops=ops))
        if not result.get("ok"):
            raise RuntimeError("Could not generate the test block")
        if metal:
            return check("metal_printing", {"Calloy"}, 5, doc_id=doc)
        return check("cnc_machining", {"MonteMachining", "Calloy"}, 5, doc_id=doc)
    finally:
        core_bridge.call("doc_close", {"doc_id": doc})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--live-samples", required=True, nargs="+", choices=("laser", "pcb", "cnc", "metal"),
                        help="Send generated DXF to Conroe and FoxFab, board dimensions to PCBWay "
                             "and JLCPCB, CNC STEP/STL to MonteMachining and Calloy, "
                             "or metal STL to Calloy.")
    selected = parser.parse_args().live_samples
    with tempfile.TemporaryDirectory() as temp:
        results = []
        if "laser" in selected:
            path = Path(temp) / "plate.dxf"
            path.write_bytes(plate())
            results.append(check("laser_waterjet", {"Conroe Laser Solutions", "FoxFab"}, 10,
                                 path=str(path)))
        if "pcb" in selected:
            path = Path(temp) / "coupon.zip"
            board(path)
            results.append(check("pcb", {"JLCPCB", "PCBWay"}, 10, path=str(path),
                                 width_mm=50.8, height_mm=25.4, layers=2))
        if "cnc" in selected:
            results.append(block(False))
        if "metal" in selected:
            results.append(block(True))
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
