#!/usr/bin/env python3
"""Check the pipe-network, gas, pump, duct, B31.3 and VIII-1 tools against references that do
not use their code.

    cmake --build core/build-occt-linux --target rpc_cli
    python benchmarks/piping/network_verification.py [section ...]

CHUDWARE_PIPING_CLI selects another rpc_cli, for example one built from an older commit.
Needs numpy and scipy. References:
  LJW  Larock, Jeppson, Watters, Hydraulics of Pipeline Systems (CRC 2000), and other books, as
       quoted in the Pipe Flow Expert results-verification documents (pipeflow.com)
  UW   University of Washington CEE handout on the Hardy Cross method (Darcy-Weisbach example)
  NIST NIST Chemistry WebBook, fluid.cgi
  own  the solutions written below: a loop-flow network solver (the tool solves nodal heads) and
       a numerical integration of the gas momentum equation along the pipe
"""
from __future__ import annotations

import json
import math
import os
import subprocess
import sys
import uuid
from pathlib import Path

import numpy as np
from scipy.integrate import solve_ivp
from scipy.optimize import brentq, root

ROOT = Path(__file__).resolve().parents[2]
CLI = os.environ.get("CHUDWARE_PIPING_CLI", str(ROOT / "core/build-occt-linux/bin/rpc_cli"))
G, R = 9.80665, 8.314462618
IN, FT, PSI, LB = 0.0254, 0.3048, 6894.757, 0.45359237


def call(method, **params):
    p = subprocess.run([CLI], input=json.dumps({"method": method, "params": params}) + "\n",
                       capture_output=True, text=True, check=False)
    return json.loads(p.stdout.splitlines()[-1])


def doc(runs, fittings=(), material="A106-B"):
    return {"schema": "aicad.piping/1", "id": str(uuid.uuid4()), "name": "t",
            "units": {"system": "MMGS"}, "material": material, "runs": runs,
            "fittings": list(fittings)}


def run(i, path, bore_mm, rough_mm=None, nps=2):
    out = {"id": f"r{i}", "name": "r", "path": path, "nps": nps, "schedule": "40",
           "bore_mm": bore_mm}
    if rough_mm is not None:
        out["roughness_mm"] = rough_mm
    return out


def fit(i, kind, at, params=None, nps=2, **extra):
    return {"id": f"ft{i}", "type": kind, "name": "f", "origin": at, "orient": [0, 0, 0],
            "nps": nps, "nps2": None, "schedule": "40", "params": params or {}, **extra}


def row(case, ref, got, unit=""):
    err = (got - ref) / abs(ref) * 100 if ref else float("nan")
    print(f"  {case:58s} ref {ref:12.5g}  got {got:12.5g} {unit:6s} {err:+8.3f} %")
    return err


def colebrook(re, ed):
    x = 8.0
    for _ in range(200):
        x = -2 * math.log10(ed / 3.7 + 2.51 * x / re)
    return x**-2


def friction(re, ed):
    """64/Re, Colebrook, and the tool's documented straight line in between."""
    if re < 2100:
        return 64 / max(re, 1e-9)
    if re >= 4000:
        return colebrook(re, ed)
    w = (re - 2100) / 1900
    return (1 - w) * 64 / 2100 + w * colebrook(4000, ed)


# ── independent network solver: unknowns are the loop corrections, not the nodal heads ──
def loop_solve(edges, heads, demands, rho, mu, pumps=None, checks=()):
    """edges [(a, b, L, D, eps)], heads {node: H}, demands {node: q out}. Returns edge flows."""
    pumps = pumps or {}
    nodes = sorted({n for e in edges for n in e[:2]})
    fixed = sorted(heads)
    free = [n for n in nodes if n not in heads]
    A = np.zeros((len(free), len(edges)))
    for j, (a, b, *_unused) in enumerate(edges):
        if a in free:
            A[free.index(a), j] -= 1
        if b in free:
            A[free.index(b), j] += 1
    d = np.array([demands.get(n, 0.0) for n in free])
    q0 = np.linalg.lstsq(A, d, rcond=None)[0]
    _u, s, vt = np.linalg.svd(A)
    null = vt[int((s > 1e-10).sum()):].T        # independent loops and fixed-head paths
    head = np.array([heads.get(a, 0.0) - heads.get(b, 0.0) for a, b, *_ in edges])

    def loss(j, q):
        _a, _b, length, dia, eps = edges[j]
        area = math.pi * dia * dia / 4
        re = rho * abs(q) / area * dia / mu
        h = friction(re, eps / dia) * length / dia * q * abs(q) / area**2 / (2 * G)
        if j in pumps:
            qs, hs = pumps[j]
            x = q * 3600
            i = min(max(int(np.searchsorted(qs, x)) - 1, 0), len(qs) - 2)
            h -= hs[0] if x < qs[0] else hs[i] + (x - qs[i]) * (hs[i+1] - hs[i]) / (qs[i+1] - qs[i])
        return h

    scale = max(1e-4, abs(q0).max())

    def f(c):
        q = q0 + null @ (c * scale)
        return null.T @ (np.array([loss(j, v) for j, v in enumerate(q)]) - head)

    if null.shape[1] == 0:
        return q0
    rng = np.random.default_rng(0)
    for k in range(30):
        sol = root(f, rng.normal(0, 0.3 * (k + 1) ** 0.5, null.shape[1]), method="hybr", tol=1e-13)
        if np.abs(f(sol.x)).max() < 1e-7:
            return q0 + null @ (sol.x * scale)
    raise RuntimeError("reference solver failed")


def sec_friction():
    """Friction factor against Colebrook iterated to convergence, over bore, wall and Re."""
    worst = 0.0
    for eps in (0.0015, 0.015, 0.046, 0.25):
        for bore in (2.0, 50.0, 1000.0):
            for re in (4000, 1e4, 1e5, 1e6, 1e7, 1e8):
                if eps / bore > 0.05:
                    continue
                d = bore / 1e3
                q = re * 1e-6 * math.pi * d / 4
                r = call("piping_solve", doc=doc([run(1, [[0, 0, 0], [1000, 0, 0]], bore, eps)]),
                         boundary=[{"node": "n0", "head": 0.0}, {"node": "n1", "demand": q * 3600}],
                         fluid={"rho": 1000, "mu": 1e-3})
                worst = max(worst, abs(r["links"][0]["friction_factor"] / friction(re, eps / bore) - 1))
    print(f"  worst difference from iterated Colebrook, Re 4e3-1e8: {100 * worst:.3f} % (5-digit output)")


def sec_networks():
    """Published networks and random looped networks against the loop solver."""
    def dw(name, pipes, xyz, bc, rough, published, unit=1.0):
        runs = [run(i + 1, [xyz[a], xyz[b]], d, rough) for i, (a, b, d) in enumerate(pipes)]
        r = call("piping_solve", doc=doc(runs), boundary=bc, fluid={"rho": 999.7, "mu": 1.306e-3})
        if not r.get("ok"):
            print("  ", name, "FAILED", r.get("reason"))
            return
        for i, ref in published.items():
            row(f"{name}: pipe {i}", ref, r["links"][i - 1]["flow_m3h"] / 3600 / unit, "m3/s")
    # LJW example 2.7: reservoirs 100/85/60 m, junction demand 0.06, eps 0.5 mm.
    dw("LJW 2.7 three reservoirs", [("A", "J", 300), ("B", "J", 250), ("J", "C", 250)],
       {"J": [0, 0, 0], "A": [2e6, 0, 0], "B": [0, 1.5e6, 0], "C": [0, 0, 3e6]},
       [{"at": [2e6, 0, 0], "head": 100}, {"at": [0, 1.5e6, 0], "head": 85},
        {"at": [0, 0, 3e6], "head": 60}, {"at": [0, 0, 0], "demand": 216}], 0.5,
       {1: 0.1023, 2: 0.0200, 3: 0.0622})
    # UW handout: three loops, eps 0.25 mm. Runs get the right lengths by a detour vertex, whose
    # bend loss is negligible against 100 m of pipe.
    pos = {"a": (0, 1), "b": (0, 0), "e": (1, 0), "d": (1, 1), "c": (0, 2), "g": (2, 1), "f": (1, 2),
           "h": (2, 0)}
    pipes = [("a", "b", 300, 250), ("b", "e", 100, 100), ("e", "d", 200, 125), ("c", "d", 200, 125),
             ("a", "c", 200, 100), ("d", "g", 150, 100), ("g", "f", 250, 125), ("f", "c", 150, 100),
             ("e", "h", 100, 100), ("h", "g", 250, 125)]
    ref = [0.0098, 0.0098, 0.0065, 0.0317, 0.0502, 0.0082, -0.0035, -0.0185, 0.0033, -0.0117]
    runs = []
    for i, (a, b, d, length) in enumerate(pipes):
        p, q = np.array([*pos[a], 0.0]) * 5e4, np.array([*pos[b], 0.0]) * 5e4
        half = np.linalg.norm(p - q) / 2
        mid = (p + q) / 2 + np.array([0, 0, math.sqrt((length * 500) ** 2 - half**2)])
        runs.append({**run(i + 1, [p.tolist(), mid.tolist(), q.tolist()], d, 0.25), "bend_radius": 5000})
    at = lambda n: [pos[n][0] * 5e4, pos[n][1] * 5e4, 0]
    r = call("piping_solve", doc=doc(runs), fluid={"rho": 999.7, "mu": 1.12e-3}, boundary=[
        {"at": at("a"), "head": 40}, {"at": at("d"), "demand": 108}, {"at": at("f"), "demand": 54},
        {"at": at("h"), "demand": 54}])
    if r.get("ok"):
        worst = max(abs(l["flow_m3h"] / 3600 - x) for l, x in zip(r["links"], ref))
        print(f"  UW three-loop example, 10 pipes: worst flow difference {worst:.5f} m3/s of 0.060 fed in"
              " (the handout stops at iterations changing 1-4 %)")
    else:
        print("  UW three-loop FAILED", r.get("reason"))
    rng = np.random.default_rng(7)
    worst, failed, count = 0.0, 0, 200
    worst_rel = {"pump": 0.0, "plain": 0.0}
    late = 0
    for case in range(count):
        n = int(rng.integers(4, 12))
        xyz = rng.uniform(-40e3, 40e3, (n, 3)) * np.array([1, 1, 0.2])
        pairs = [(int(rng.integers(0, k)), k) for k in range(1, n)]
        for _ in range(int(rng.integers(1, n))):
            a, b = sorted(rng.choice(n, 2, replace=False).tolist())
            if (a, b) not in pairs:
                pairs.append((a, b))
        pairs = [p if rng.random() < 0.5 else p[::-1] for p in pairs]
        size = 10 ** rng.uniform(-3, 0)          # capillary tubing to 1 m mains
        dia = size * rng.uniform(0.4, 1.0, len(pairs))
        mu = 10 ** rng.uniform(-3.3, -0.5) if case % 3 == 0 else 1e-3
        rho = 900.0
        edges = [(a, b, float(np.linalg.norm(xyz[a] - xyz[b])) / 1e3, float(d), 4.6e-5)
                 for (a, b), d in zip(pairs, dia)]
        fixed = {0: 80.0, n - 1: 60.0} if case % 2 else {0: 80.0}
        q = 1.0 * math.pi * size**2 / 4 / n
        dem = {k: float(rng.uniform(-0.3, 1.0)) * q for k in range(n) if k not in fixed}
        curve = [[0, 40.0], [q * n * 3600, 35.0], [2.5 * q * n * 3600, 15.0]]
        pumps, spec = {}, None
        if case % 4 == 1:
            pumps = {0: tuple(np.array(curve).T)}
            spec = [{"run": "r1", "curve": {"ok": True, "points": curve, "speed_ratio": 1.0},
                     "direction": "a_to_b"}]
        ref_q = loop_solve(edges, fixed, dem, rho, mu, pumps)
        r = call("piping_solve",
                 doc=doc([run(i + 1, [xyz[a].tolist(), xyz[b].tolist()], d * 1e3, 0.046)
                          for i, ((a, b), d) in enumerate(zip(pairs, dia))]),
                 boundary=[{"at": xyz[k].tolist(), "head": h} for k, h in fixed.items()] +
                          [{"at": xyz[k].tolist(), "demand": v * 3600} for k, v in dem.items()],
                 fluid={"rho": rho, "mu": mu}, pumps=spec)
        if not r.get("ok"):
            failed += 1
            continue
        got = np.array([l["flow_m3h"] / 3600 for l in r["links"]])
        rel = np.abs(got - ref_q).max() / np.abs(ref_q).max()
        kind = "pump" if pumps else "plain"
        worst_rel[kind] = max(worst_rel[kind], rel)
        late += rel > 1e-3
        worst = max(worst, abs(r["max_imbalance_m3h"]) / 3600 / np.abs(ref_q).max())
    print(f"  {count} random networks (4-11 nodes, loops, pumps, laminar to rough, 0.4 mm-1 m bore): "
          f"{failed} refused, worst flow difference {100 * worst_rel['plain']:.4f} % of the largest flow "
          f"({100 * worst_rel['pump']:.4f} % with a pump), {late} off by over 0.1 %, "
          f"worst mass imbalance {100 * worst:.5f} %")


def sec_tees():
    """Tee loss against Crane TP-410 (2009) examples 7-35 and 7-36 and the opposed-jet momentum
    balance, read back from the solved heads."""
    def tee(q_run, q_branch, nps=4, combining=True):
        L = 500.0
        runs = [{**run(1, [[-L, 0, 0], [0, 0, 0]], None, nps=nps)}, {**run(2, [[0, 0, 0], [L, 0, 0]], None, nps=nps)},
                {**run(3, [[0, 0, 0], [0, L, 0]], None, nps=nps)}]
        t = fit(1, "tee", [0, 0, 0], {"run_ids": ["r1", "r2"], "branch_run": "r3"}, nps, run_id="r1")
        sign = -1 if combining else 1
        out = [L, 0, 0]
        r = call("piping_solve", doc=doc(runs, [t]), boundary=[
            {"at": out, "head": 50}, {"at": [-L, 0, 0], "demand": sign * q_run * 3600},
            {"at": [0, L, 0], "demand": sign * q_branch * 3600}])
        h = {n["id"]: n["head_m"] for n in r["nodes"]}
        d = r["links"][0]["id_mm"] / 1000
        vc = (q_run + q_branch) / (math.pi * d * d / 4)
        k = []
        for l in (r["links"][0], r["links"][2]):
            v = abs(l["flow_m3h"]) / 3600 / (math.pi * d * d / 4)
            fric = l["friction_factor"] * 0.5 / d * v * v
            loss = (h[l["from"]] - h[l["to"]]) * (
                1 if l["flow_m3h"] > 0 else -1)
            k.append((loss * 2 * G - fric) / vc**2)
        return k
    for name, args, refs in (("Crane 7-35, 1135 + 380 L/min into DN100", (0.018917, 0.00633), (0.3258, -0.0404)),):
        k_run, k_branch = tee(*args)
        print(f"  {name}: run K {k_run:.3f} (Crane {refs[0]}), branch K {k_branch:.3f} (Crane {refs[1]})")
    for y in (0.1, 0.25, 0.5, 0.75, 0.9):
        k = tee(0.02 * (1 - y), 0.02 * y, combining=False)
        print(f"  dividing, branch share {y:4.2f}: run K {k[0]:+.3f}  branch K {k[1]:+.3f} on the main's velocity")


def gas_ode(p1, m, d, length, f, k, M, T, dz=0.0, z=1.0):
    """Outlet pressure from the momentum equation dP/dx, integrated along the pipe."""
    a = math.pi * d * d / 4
    rt = z * R * T / M
    gg = (m / a) ** 2 * rt

    def dp(_x, y):
        p = y[0]
        return [-(gg / p * (f / d + k / length) / 2 + G * dz / length * p / rt) / (1 - gg / p**2)]
    s = solve_ivp(dp, (0, length), [p1], rtol=1e-10, atol=1e-3)
    return s.y[0, -1] if s.success else float("nan")


def gas_pipe(d_mm, length, rough, fluid, p1, p2=None, m=None, dz=0.0):
    x = math.sqrt(length**2 - dz**2)
    bc = [{"node": "n0", "pressure_abs": p1 / 1e3}]
    bc.append({"node": "n1", "pressure_abs": p2 / 1e3} if m is None else
              {"node": "n1", "mass_demand": m * 3600})
    return call("piping_solve", network_type="gas", fluid=fluid, boundary=bc,
                doc=doc([run(1, [[0, 0, 0], [x * 1e3, 0, dz * 1e3]], d_mm, rough)]))


def custom(M, T, mu):
    return {"name": "g", "rho": 1.0, "mu": mu, "phase": "gas", "molar_mass": M, "T_K": T}


def sec_gas():
    """Isothermal gas: published examples, direct integration, choking and Z."""
    air = 0.0289647
    r = gas_pipe(6 * IN * 1e3, 550 * FT, 0.0, custom(air, 291.48, 1.81e-5), 82 * PSI, 65 * PSI)
    row("Giles/Evett/Liu 11.1 air 82 to 65 psia, lb/s", 14.5, r["links"][0]["mass_flow_kgh"] / 3600 / LB)
    r = gas_pipe(300, 200, 0.0, custom(air, 291.15, 1.81e-5), 550e3, m=45.887)
    if r["ok"]:
        row("Giles/Evett/Liu 11.2 outlet pressure, kPa abs", 233, r["nodes"][1]["pressure_abs_kpa"])
    else:
        print("   Giles 11.2 refused:", r["reason"])
    v, p1 = 50 * FT, 114.7 * PSI
    d = 2 * IN
    m = v * math.pi * d * d / 4 * p1 * air / (R * 299.82)
    r = gas_pipe(d * 1e3, 1000 * FT, 0.001853 * 25.4, custom(air, 299.82, 1.85e-5), p1, m=m)
    row("Menon 5.8 air outlet pressure, psia", 94.18, r["nodes"][1]["pressure_abs_kpa"] * 1e3 / PSI)
    r = gas_pipe(6 * IN * 1e3, 120 * FT, 0.002 * FT * 1e3, custom(0.0440095, 310.93, 1.55e-5),
                 174.7 * PSI, 164.7 * PSI)
    row("Evett/Liu 16.78 CO2 160 to 150 psig, lb/s", 25.3, r["links"][0]["mass_flow_kgh"] / 3600 / LB)
    # Menon, Gas Pipeline Hydraulics ch. 3 ex. 1: 100 MMSCFD, G 0.6, 50 miles, 15.5 in, 870 psig out
    mdot = 100e6 / 86400 * FT**3 * 14.696 * PSI * 0.6 * air / (R * 288.706)
    for dz, ref in ((0.0, 985.66), (350 * FT, 993.64)):
        r = gas_pipe(15.5 * 25.4, 50 * 1609.344, 0.0007 * 25.4, {"name": "natural_gas", "T": 288.706, "P": 6.5e6},
                     (ref + 14.696) * PSI, m=mdot, dz=dz)
        row(f"Menon ch.3 ex.1, 50 miles, rise {dz:.0f} m: outlet psig", 870,
            r["nodes"][1]["pressure_abs_kpa"] * 1e3 / PSI - 14.696)
    # own integration, over pressure ratio, length and height
    worst = 0.0
    for d, length, ratio, dz in ((0.05, 5, 0.9, 0), (0.05, 5, 0.6, 0), (0.1, 100, 0.5, 0), (0.1, 100, 0.95, 90),
                                 (0.1, 100, 0.95, -90), (0.3, 5000, 0.7, 1500), (0.02, 1, 0.7, 0)):
        p1 = 1e6
        r = gas_pipe(d * 1e3, length, 0.046, custom(air, 300, 1.85e-5), p1, ratio * p1, dz=dz)
        l = r["links"][0]
        m = l["mass_flow_kgh"] / 3600
        a = math.pi * d * d / 4
        f = friction(m * d / a / 1.85e-5, 4.6e-5 / d)
        p2 = gas_ode(p1, m, d, length, f, 0.0, air, 300, dz)
        e = (p2 - ratio * p1) / (p1 * (1 - ratio)) * 100
        worst = max(worst, abs(e))
        print(f"  integration: d {d} m, L {length} m, P2/P1 {ratio}, rise {dz} m, Mach {l['outlet_mach']:.2f}: "
              f"pressure drop off by {e:+.3f} %")
    print(f"  worst {worst:.3f} % of the pressure drop")
    # Choking: 10 mm x 1 m, f = 0.03, 1 MPa, 300 K. Textbook problem: 0.1116 kg/s, 0.417 MPa.
    a = math.pi * 0.01**2 / 4
    rough = brentq(lambda e: colebrook(0.1116 * 0.01 / a / 1.846e-5, e / 10) - 0.03, 1e-5, 0.5)
    r = gas_pipe(10, 1, rough, custom(air, 300, 1.846e-5), 1e6, 1e5)
    l = r["links"][0]
    print("  choked pipe:", {k: l.get(k) for k in ("mass_flow_kgh", "outlet_mach", "exit_pressure_abs_kpa")})
    row("choked flow, isothermal limit, kg/s", 0.1116, l["mass_flow_kgh"] / 3600)
    r = gas_pipe(10, 1, rough, custom(air, 300, 1.846e-5), 1e6, m=0.13)
    print("  0.13 kg/s asked of that pipe:", r["ok"], "|", r.get("reason"))
    # adiabatic (Fanno) against isothermal choked flow for the same K
    for K in (1.0, 3.0, 10.0, 100.0):
        g = 1.4
        fanno = lambda M, g=g, K=K: (1 - M * M) / (g * M * M) + (g + 1) / (2 * g) * math.log(
            (g + 1) * M * M / (2 + (g - 1) * M * M)) - K
        M1 = brentq(fanno, 1e-3, 0.9999)
        x = brentq(lambda x, K=K: x * x * (K - 2 * math.log(x) + 1) - 1, 1e-6, 1)
        print(f"  K {K:5.0f}: insulated pipe chokes at {100 * (M1 * math.sqrt(g) / x - 1):+.1f} % of the isothermal flow "
              "(static inlet pressure and temperature the same)")


def sec_properties():
    """NIST WebBook tables (P MPa, rho, mu uPa s)."""
    nist = {("methane", 288.15): [(0.1, 0.67093, 10.75), (1, 6.8292, 10.879), (4, 29.0, 11.475), (7, 53.795, 12.379), (10, 80.856, 13.644)],
            ("nitrogen", 293.15): [(0.1, 1.1496, 17.573), (5.1, 58.97, 18.461), (10.1, 115.96, 19.757), (20.1, 219.48, 23.137)],
            ("co2", 293.15): [(0.1, 1.8152, 14.675), (1.2, 23.2, 14.802), (3.4, 77.781, 15.369), (5.6, 181.38, 17.479)],
            ("co2", 350.0): [(1, 15.581, 17.487), (5, 89.619, 18.48), (9, 194.64, 20.932), (13, 355.71, 27.566)],
            ("water", 298.15): [(0.1, 997.05, 890.02)], ("water", 453.15): [(1.1, 887.06, 150.41), (21.1, 899.79, 155.31)]}
    for (name, T), pts in nist.items():
        for p, rho, mu in pts:
            r = call("piping_fluid", name=name, T=T, P=p * 1e6)
            if r["ok"]:
                print(f"  {name} {T} K {p} MPa: rho {100 * (r['rho'] / rho - 1):+.2f} %, mu {100 * (r['mu'] / mu * 1e6 - 1):+.2f} %")
            else:
                print(f"  {name} {T} K {p} MPa: refused, {r['reason'][:80]}")
    w = [0.0, 0.0, 0.0]
    for T, ps, rho, mu in ((275, .00069845, 999.89, 1682.1), (295, .0026212, 997.76, 957.83), (315, .0081451, 991.46, 630.64),
                           (355, .051080, 970.61, 346.02), (395, .21060, 941.61, 228.26), (455, 1.0462, 885.01, 148.76),
                           (515, 3.4571, 810.74, 110.15), (575, 8.8140, 708.30, 85.158), (615, 14.943, 604.55, 69.535)):
        r = call("piping_fluid", name="water", T=T, P=max(ps * 1e6 * 1.0001, 1.0))
        if r["ok"]:
            w = [max(w[0], abs(r["rho"] / rho - 1)), max(w[1], abs(r["mu"] / mu * 1e6 - 1)), max(w[2], abs(r["pvap"] / ps / 1e6 - 1))]
    print(f"  saturated water 275-615 K, worst: rho {100*w[0]:.3f} %, mu {100*w[1]:.3f} %, vapour pressure {100*w[2]:.3f} %")
    for name, T, P in (("water", 363.15, 2e4), ("co2", 293.15, 8e6), ("air", 50, 1e5)):
        r = call("piping_fluid", name=name, T=T, P=P)
        print(f"  {name} {T} K {P:g} Pa ->", "answered" if r["ok"] else r["reason"][:110])


def sec_pumps():
    """Pump duty in the network and in the operating-point tool; speed, series, parallel, siphon."""
    csv = "flow,head\n0,50\n20,45\n40,30\n"
    d = doc([run(1, [[0, 0, 0], [300e3, 0, 0]], 60)])
    ends = [{"node": "n0", "pressure": 0}, {"node": "n1", "pressure": 0}]
    r = call("piping_solve", doc=d, boundary=ends, pumps=[{"run": "r1", "curve": csv}])
    q = r["links"][0]["flow_m3h"]
    a = math.pi * 0.06**2 / 4
    bal = lambda x: np.interp(x, [0, 20, 40], [50, 45, 30]) - friction(998.21 * x / 3600 / a * .06 / 1.0016e-3, 4.6e-5 / .06) * 300 / .06 * (x / 3600 / a) ** 2 / 2 / G
    row("pump on 300 m of pipe, m3/h", brentq(bal, 0.1, 60), q)
    o = call("piping_operating_point", pump_curve=csv, doc=d,
             boundary=[ends[0], {"node": "n1", "demand": 5, "terminal_pressure_kpa": 0}])
    row("same duty from piping_operating_point", brentq(bal, 0.1, 60), o["duty_point"]["flow_m3h"])
    obj = {"ok": True, "points": [[0, 50], [20, 45], [40, 30]], "speed_ratio": 1.0}
    o = call("piping_operating_point", pump_curve=obj, system={"static_head_m": 0, "k": 0.05}, speed_ratio=0.8)
    row("curve object at speed 0.8: shutoff head", 50 * 0.64, o["pump"]["shutoff_head_m"])
    r = call("piping_solve", doc=doc([run(1, [[0, 0, 0], [5e3, 0, 0]], 150)]), boundary=ends, pumps=[{"run": "r1", "curve": csv}])
    print("  runout:", r["links"][0]["flow_m3h"], "m3/h |", [w for w in r["warnings"] if "pump" in w][:1])
    r = call("piping_solve", doc=d, boundary=[{"node": "n0", "head": 0}, {"node": "n1", "head": 80}],
             pumps=[{"run": "r1", "curve": csv}])
    print("  80 m against a 50 m pump:", r["links"][0]["flow_m3h"], "m3/h |", [w for w in r["warnings"] if "pump" in w][:1])
    r = call("piping_solve", doc=doc([run(1, [[0, 0, 0], [0, 0, 11e3], [5e3, 0, 11e3], [5e3, 0, -5e3]], 50)]),
             boundary=[{"node": "n0", "pressure": 0}, {"node": "n1", "pressure": 0}])
    print("  siphon 11 m up:", r["ok"], [w[:150] for w in r["warnings"]])
    v = fit(1, "valve", [50e3, 0, 0], {"valve_type": "check_swing", "flow_direction": "a_to_b"}, run_id="r1")
    r = call("piping_solve", doc=doc([run(1, [[0, 0, 0], [100e3, 0, 0]], 60)], [v]),
             boundary=[{"node": "n0", "head": 0}, {"node": "n1", "head": 20}])
    print("  check valve against 20 m:", r.get("links", [{}])[0].get("flow_m3h", r.get("errors")), "m3/h")


def sec_ducts():
    """Equal-friction ducts: Huebscher size against the hydraulic-diameter method."""
    for w, h in ((400, 200), (800, 200), (300, 300)):
        de = 1.30 * (w * h) ** 0.625 / (w + h) ** 0.25
        q = 6 * w * h * 1e-6
        dh, v = 2 * w * h / (w + h) / 1e3, 6.0
        f = lambda d, vel: colebrook(1.204 * vel * d / 1.82e-5, 9e-5 / d) / d * 0.602 * vel * vel
        row(f"{w} x {h}: gradient by De against by Dh", f(dh, v), f(de / 1e3, q / (math.pi * (de / 1e3) ** 2 / 4)), "Pa/m")
    r = call("duct_size", segments=[{"id": "a", "airflow_m3s": 1.0, "length_m": 10, "k_fittings": 1.0}], friction_pa_per_m=1.0)
    s = r["segments"][0]
    d = s["diameter_mm"] / 1e3
    v = 1 / (math.pi * d * d / 4)
    rho = 101325 * 0.0289647 / R / 293.15
    row("round duct 1 m3/s, total loss of 10 m + K 1", colebrook(rho * v * d / 1.813e-5, 9e-5 / d) * 10 / d * rho * v * v / 2 + rho * v * v / 2, s["dp_total_pa"], "Pa")


def sec_code():
    """B31.3 wall and VIII-1 thickness against the code equations worked by hand here."""
    d = lambda mat, nps, sch: doc([{**run(1, [[0, 0, 0], [6000, 0, 0]], None, nps=nps), "schedule": sch}], material=mat)
    for mat, nps, sch, p in (("A106-B", 6, "40", 4500), ("A53-B", 6, "40", 9500), ("A312-304", 4, "10S", 6500)):
        r = call("piping_spec_check", piping=d(mat, nps, sch), design_pressure_kpa=p, design_temp_c=100, corrosion_allowance_mm=0)
        x = r["runs"][0]
        print(f"  {mat} NPS {nps} Sch {sch} {p} kPa: E {x.get('joint_factor', 1.0)}, needs {x['t_required_mm']} of {x['t_nominal_mm']} mm, MAWP {x['mawp_kpa']} kPa, pass {x['pass']}")
    r = call("piping_spec_check", piping=d("A106-B", 4, "80"), design_pressure_kpa=1200 * PSI / 1e3, design_temp_c=260,
             corrosion_allowance_mm=3)
    row("whatispiping.com B31.3 example, wall needed", 7.45, r["runs"][0]["t_required_mm"], "mm")
    r = call("vessel_size", inner_diameter_mm=46 * 25.4, tan_tan_length_mm=2000, design_pressure_kpa=275 * PSI / 1e3,
             corrosion_allowance_mm=0.125 * 25.4, joint_efficiency=0.85, fluid_density_kgm3=0)
    row("Hexagon CodeCalc example, UG-27 shell, in", 0.3777, r["shell"]["t_pressure_mm"] / 25.4, "in")
    r = call("piping_spec_check", piping=d("A106-B", 1, "160"), design_pressure_kpa=60000, corrosion_allowance_mm=0)
    print("  P/SE > 0.385 on NPS 1 Sch 160 at 60 MPa: pass", r["runs"][0]["pass"])
    r = call("vessel_size", inner_diameter_mm=3000, tan_tan_length_mm=6000, design_pressure_kpa=200, corrosion_allowance_mm=0, joint_efficiency=1, fluid_density_kgm3=0)
    h = r["heads"]
    print(f"  VIII-1 3 m vessel, 2 bar: head {h['t_nominal_mm']} mm, t/L {h['t_nominal_mm'] / 2700:.5f} (Appendix 1-4(f) below 0.002)", r["warnings"][:1])


def sec_civil():
    """The site water solver on random looped Hazen-Williams networks: node and loop balances."""
    sys.path.insert(0, str(ROOT))
    from services.civil import water
    rng, worst = np.random.default_rng(3), 0.0
    for _ in range(100):
        n = int(rng.integers(4, 14))
        pairs = [(int(rng.integers(0, k)), k) for k in range(1, n)]
        pairs += [tuple(sorted(rng.choice(n, 2, replace=False).tolist())) for _ in range(int(rng.integers(1, n)))]
        size = [(float(rng.uniform(50, 2000)), float(rng.uniform(0.08, 0.6)), float(rng.uniform(80, 150)))
                for _ in pairs]
        dem = {k: float(rng.uniform(-0.002, 0.01)) for k in range(1, n - 1)}
        res = water.solve({
            "id": "n", "name": "n", "headloss": "H-W", "tanks": [], "pumps": [], "valves": [], "patterns": {},
            "junctions": [{"id": str(k), "elevation": 0.0, "demand_m3s": q} for k, q in dem.items()],
            "reservoirs": [{"id": "0", "head": 80.0}, {"id": str(n - 1), "head": 78.0}],
            "pipes": [{"id": f"P{i}", "from": str(a), "to": str(b), "length": s[0], "diameter": s[1],
                       "roughness": s[2], "minor_loss": 0, "status": "open"} for i, ((a, b), s) in enumerate(zip(pairs, size))],
            "options": {"accuracy": 1e-9}})
        got = np.array([res["timesteps"][0]["links"][f"P{i}"]["flow_m3s"] for i in range(len(pairs))])
        # The published SI form, h = 10.67 L Q^1.852 / (C^1.852 D^4.8704).
        nodes = list(dem)
        A = np.array([[(b == k) - (a == k) for a, b in pairs] for k in nodes], float)
        loss = np.array([10.667 * s[0] / s[2]**1.852 / s[1]**4.871 for s in size]) * np.sign(got) * abs(got)**1.852
        end = np.array([{0: 80.0, n - 1: 78.0}.get(a, 0.0) - {0: 80.0, n - 1: 78.0}.get(b, 0.0) for a, b in pairs])
        _u, sv, vt = np.linalg.svd(A)
        loops = vt[int((sv > 1e-10).sum()):]
        worst = max(worst, abs(A @ got - np.array(list(dem.values()))).max() / 0.01,
                    abs(loops @ (loss - end)).max() / 80)
    print(f"  100 networks: worst node or loop residual {worst:.2e} of the inflow or head")


def _f_tool(re, eps_over_d, d=0.1):
    q = re * 1e-6 * math.pi * d / 4
    r = call("piping_solve", doc=doc([run(1, [[0, 0, 0], [1000, 0, 0]], d * 1e3, eps_over_d * d * 1e3)]),
             boundary=[{"node": "n0", "head": 0.0}, {"node": "n1", "demand": q * 3600}],
             fluid={"rho": 1000, "mu": 1e-3})
    return r["links"][0]["friction_factor"]


# Measured Darcy friction factors.
SUPERPIPE = {3.1577e4: .023239, 9.8811e4: .018018, 3.0950e5: .014509, 1.0238e6: .011828,
             3.0981e6: .0099587, 1.0249e7: .0083500, 3.5259e7: .0071917}
USBR_STEEL = {  # new steel pipe, curves 39, 40, 41: inside diameter in inches, {Re: f}
    5.90: {5.024e4: .0214, 6.212e4: .0205, 8.109e4: .0194, 1.059e5: .0182, 1.322e5: .0175, 1.719e5: .0167,
           2.300e5: .0159, 2.714e5: .0155, 3.236e5: .0150, 3.663e5: .0147, 4.145e5: .0144, 4.648e5: .0142,
           5.128e5: .0140},
    9.84: {8.720e4: .0196, 1.219e5: .0184, 1.521e5: .0174, 2.167e5: .0166, 3.026e5: .0155, 3.903e5: .0148,
           4.828e5: .0143, 6.064e5: .0136, 7.533e5: .0132, 9.042e5: .0128, 1.130e6: .0125, 1.335e6: .0119},
    13.78: {1.779e5: .0163, 2.130e5: .0159, 2.736e5: .0153, 3.856e5: .0143, 5.305e5: .0136, 7.182e5: .0131,
            9.960e5: .0123, 1.242e6: .0119}}


# Nikuradse's sand-roughened pipe, r/k = 507 (NACA TM 1292 table 2): {Re = U d / nu: log(100 f)}.
NIKURADSE_507 = {1.260e5: .262, 2.005e5: .250, 2.377e5: .255, 6.816e5: .283, 8.717e5: .286}


def sec_measured_friction():
    """Friction against measurements: Princeton superpipe (smooth) and new steel pipe (USBR EM 7)."""
    for re, f in SUPERPIPE.items():
        row(f"superpipe smooth, Re {re:.3g}", f, _f_tool(re, 0.0))
    for d, data in USBR_STEEL.items():
        for eps in (0.046, 0.030, 0.015):
            e = [_f_tool(re, eps / (d * 25.4)) / f - 1 for re, f in data.items()]
            print(f"  new steel {d:5.2f} in, {len(e)} points, wall {eps} mm: tool {100*min(e):+.1f} to {100*max(e):+.1f} %,"
                  f" mean {100*sum(e)/len(e):+.1f} %")


    for re, y in NIKURADSE_507.items():
        row(f"Nikuradse sand grain k/d 1/1014, Re {re:.3g}", 10**y / 100, _f_tool(re, 1 / 1014))


def sec_fittings():
    """Loss coefficients beside sources other than Crane (fluids library), 4 in pipe at Re 3e5."""
    import warnings
    warnings.filterwarnings("ignore")
    from fluids import fittings as f
    from fluids.flow_meter import C_Reader_Harris_Gallagher, discharge_coefficient_to_K
    D, re, rr = 0.10226, 3e5, 4.6e-5
    fd = colebrook(re, rr / D)

    def show(name, kind, params, refs, nps=4, **kw):
        r = call("piping_fitting_k", fitting={"type": kind, "params": params, **kw}, nps=nps, reynolds=re)
        k, refs = r.get("K"), {a: b for a, b in refs.items() if b is not None}
        if k is None:
            print("  ", name, r)
            return
        lo, hi = min(refs.values()), max(refs.values())
        print(f"  {name:28s} tool {k:7.3f} | " + "  ".join(f"{a} {b:.3f}" for a, b in refs.items())
              + f" | others {100*(lo/k-1):+.0f} to {100*(hi/k-1):+.0f} %")

    def bend(ang, rd):
        o = {}
        for m in ("Rennels", "Miller", "Ito", "Swamee"):
            try:
                o[m] = f.bend_rounded(D, ang, fd=fd, bend_diameters=rd, Re=re, roughness=rr, method=m)
            except Exception:  # noqa: BLE001 - outside that source's range
                pass
        return o
    for ang in (45, 90):
        for rd in (1.0, 1.5, 3.0, 5.0):
            refs = bend(ang, rd)
            if ang == 90 and rd in (1.0, 1.5):
                key = "Elbow, 90°, Standard (R/D = 1), Flanged/welded" if rd == 1 else "Elbow, 90°, Long-radius (R/D = 1.5), All types"
                refs["Hooper"] = f.Hooper2K(D / .0254, re, name=key)
            show(f"bend {ang} deg r/D {rd}", "elbow", {"angle": ang, "radius_mm": rd * D * 1e3}, refs)
    hoop = {"gate": "Valve, Gate, Full line size, Beta = 1", "globe": "Valve, Globe, Standard",
            "angle": "Valve, Globe, Angle or Y-type", "butterfly": "Valve, Butterfly,",
            "check_swing": "Valve, Check, Swing", "check_lift": "Valve, Check, Lift",
            "ball": None, "plug": None}
    darby = {"gate": "Valve, Gate valve, standard, β = 1", "globe": "Valve, Globe valve, standard, β = 1",
             "angle": "Valve, Angle valve, 90°, full line size, β = 1", "ball": "Valve, Ball valve, standard, β = 1",
             "plug": "Valve, Plug valve, straight through", "check_swing": "Valve, Swing check",
             "check_lift": "Valve, Lift check", "butterfly": None}
    for v in hoop:
        refs = {"Hooper": f.Hooper2K(D / .0254, re, name=hoop[v]) if hoop[v] else None,
                "Darby": f.Darby3K(4, re, name=darby[v]) if darby[v] else None}
        show(f"valve {v}", "valve", {"valve_type": v}, refs)
    for n2, d2 in ((3, 0.07793), (2, 0.0525)):
        refs = {m: (D / d2)**4 * f.contraction_conical(D, d2, fd=colebrook(re, rr / d2), l=0.102, Re=re, roughness=rr, method=m)   # on the 4 in velocity
                for m in ("Rennels", "Idelchik", "Miller", "Hooper", "Blevins", "Swamee")}
        show(f"reducer 4x{n2} contracting", "reducer", {}, refs, nps2=n2)
    print(f"  sharp entrance K 0.5: Rennels {f.entrance_sharp('Rennels'):.3f}, Miller {f.entrance_sharp('Miller'):.3f}, "
          f"Swamee {f.entrance_sharp('Swamee'):.3f}, Blevins {f.entrance_sharp('Blevins'):.3f}; exit K 1.0: Rennels {f.exit_normal():.2f}")
    for b in (0.4, 0.6, 0.75):
        Do = b * D
        m = re * 1e-3 * math.pi * D / 4
        C = C_Reader_Harris_Gallagher(D, Do, 1000.0, 1e-3, m, taps="corner")
        show(f"orifice beta {b}", "orifice", {"beta": b, "bore_mm": Do * 1e3},
             {"ISO 5167-2": discharge_coefficient_to_K(D, Do, C)})


def sec_tee_sources():
    """Tee losses beside Gardel (1957) and Ito-Imai (1973), as printed in OSTI 5354448, eqs 22-30."""
    def gardel_div(q, a=1.0, r=0.0, c=0.0):   # 90 degrees: cos 0, cot 45 = 1
        return (0.95*(1-q)**2 + q*q*((1.3 - .3 + (.4 - .1*a)/a**2)*(1 - .9*math.sqrt(r/a))) + .4*q*(1-q)*(1+1/a),
                0.03*(1-q)**2 + .35*q*q - .2*q*(1-q))

    def gardel_com(q, a=1.0, r=0.0):
        return (-.92*(1-q)**2 - q*q*((1.2 - math.sqrt(r))*(-1) + .8*(1 - 1/a**2)) + (2-a)*q*(1-q),
                .03*(1-q)**2 - q*q*(1 - (1.62 - math.sqrt(r)) - .38*(1-a)) + (2-a)*q*(1-q))

    def ito_div(q):
        return .99 - .82*q + 1.02*q*q, 1.55*(.22-q)**2 - .03 if q < .22 else .65*(q-.22)**2 - .03

    def ito_com(q):
        return 1.09 - .53*(1-q) - 1.48*(1-q)**2, .045 + 1.38*q - .90*q*q
    r = call("piping_fitting_k", fitting={"type": "tee", "params": {"run_ids": ["r1", "r2"], "branch_run": "r3"}}, nps=4)
    if "by_flow_split" not in r:
        print("  no split-dependent tee loss in this build")
        return
    print("  branch share | branch: tool Gardel Ito-Imai | run: tool Gardel Ito-Imai")
    for t in r["by_flow_split"]["table"]:
        q = t["branch_share"]
        for name, g, i in (("dividing", gardel_div(q), ito_div(q)), ("combining", gardel_com(q), ito_com(q))):
            print(f"  {q:4.2f} {name:9s} | {t[name+'_branch']:+.2f} {g[0]:+.2f} {i[0]:+.2f} | "
                  f"{t[name+'_run']:+.2f} {g[1]:+.2f} {i[1]:+.2f}")


def sec_pump_duty():
    """NPSH worked examples, a textbook duty point, pumps in series and parallel, viscous liquid."""
    curve = {"ok": True, "points": [[0, 50], [1000, 45], [2000, 30]], "speed_ratio": 1.0}
    sys_ = {"static_head_m": 0, "k": 3e-5}

    def npsh(q=100.0, fluid=None, **suction):
        r = call("piping_operating_point", pump_curve=curve, system=sys_, suction=suction, fluid=fluid or "water")
        return (r.get("npsh") or {}).get("npsha_m", float("nan"))
    # Purdue ME 30800 pump_13: 0.284 m3/s in 0.20 m bore, 10 m, f .01458, K .5, 1 m above.
    v = 0.284 / (math.pi * .01)
    row("Purdue ME 30800, NPSH available, m", 5.95, npsh(fluid={"rho": 1000, "mu": 1e-3}, atm_kpa=101, pvap_kpa=2.3, elevation_m=1.0,
        friction_m=(.01458 * 10 / .2 + .5) * v * v / 2 / 9.81))
    row("engineersuniverse.com, 60 C at 1500 m, m", 7.10, npsh(fluid={"rho": 983.2, "mu": 4.7e-4}, atm_kpa=84.6, pvap_kpa=19.94, elevation_m=1.2, friction_m=0.8))
    row("engineersuniverse.com, 80 C at 1500 m, m", 4.30, npsh(fluid={"rho": 971.8, "mu": 3.5e-4}, atm_kpa=84.6, pvap_kpa=47.39, elevation_m=1.2, friction_m=0.8))
    qs = np.linspace(.02, .5, 101)   # the fitted curve rises slightly below 0.02 m3/s
    pts = [[q * 3600, -32.5 * q * q + 1.23 * q + 27.8] for q in qs]
    d = doc([run(1, [[0, 0, 0], [20e3, 0, 0]], 200, 0.045)],
            [fit(1, "custom", [10e3, 0, 0], {"k_model": {"kind": "constant", "K": 3.0}}, run_id="r1")])
    r = call("piping_solve", doc=d, fluid={"rho": 1000, "mu": 1e-3},
             boundary=[{"node": "n0", "head": 0}, {"node": "n1", "head": 7}],
             pumps=[{"run": "r1", "curve": {"ok": True, "points": pts, "speed_ratio": 1.0}}])
    row("Purdue ME 30800, duty flow, m3/s", 0.284, r.get("links", [{}])[0].get("flow_m3h", float("nan")) / 3600)

    c1, c2 = ([0, 20, 40], [50, 45, 30]), ([0, 15, 40], [40, 34, 12])
    obj = lambda c: {"ok": True, "points": [list(p) for p in zip(*c)], "speed_ratio": 1.0}
    rho, mu, eps = 998.0, 1e-3, 4.6e-5
    fl = {"rho": rho, "mu": mu}
    # Two pumps in series on one line, 200 m of 60 mm bore against 60 m.
    d = doc([run(1, [[0, 0, 0], [100e3, 0, 0]], 60), run(2, [[100e3, 0, 0], [200e3, 0, 0]], 60)])
    r = call("piping_solve", doc=d, fluid=fl, boundary=[{"at": [0, 0, 0], "head": 0}, {"at": [200e3, 0, 0], "head": 60}],
             pumps=[{"run": "r1", "curve": obj(c1)}, {"run": "r2", "curve": obj(c2)}])
    q = loop_solve([("a", "b", 100, .06, eps), ("b", "c", 100, .06, eps)], {"a": 0, "c": 60}, {}, rho, mu, {0: c1, 1: c2})
    row("two pumps in series, m3/h", q[0] * 3600, r["links"][0]["flow_m3h"])
    # Two pumps, then three, on parallel branches into one main against 25 m.
    for n in (2, 3):
        cs = [c1, c2, c1][:n]
        starts = [[0, 0, 0], [20e3, 30e3, 0], [20e3, -40e3, 0]][:n]
        runs = [run(i + 1, [p, [20e3, 0, 0]], 60) for i, p in enumerate(starts)]
        runs.append(run(9, [[20e3, 0, 0], [120e3, 0, 0]], 80))
        r = call("piping_solve", doc=doc(runs), fluid=fl, boundary=[{"at": p, "head": 0} for p in starts] + [{"at": [120e3, 0, 0], "head": 25}],
                 pumps=[{"run": f"r{i+1}", "curve": obj(c)} for i, c in enumerate(cs)])
        edges = [(f"a{i}", "b", 20 + 10 * i, .06, eps) for i in range(n)] + [("b", "c", 100, .08, eps)]
        q = loop_solve(edges, {**{f"a{i}": 0 for i in range(n)}, "c": 25}, {}, rho, mu, dict(enumerate(cs)))
        for j, l in enumerate(r.get("links", [])):
            row(f"{n} pumps in parallel, link {j+1}, m3/h", q[j] * 3600, l["flow_m3h"])
    bep = {"flow_m3h": 1000 * .2271247, "head_m": 300 * FT, "speed_rpm": 1800}
    r = call("piping_operating_point", pump_curve={"ok": True, "points": [[0, 110], [227, 91.44], [300, 80]], "speed_ratio": 1.0},
             system={"static_head_m": 0, "k": 0.0018}, fluid={"rho": 900, "mu": 900 * 500e-6}, bep=bep)
    c = (r.get("pump") or {}).get("viscosity_correction")
    print("  500 cSt pump:", c or "no correction in this build")
    if c:
        row("midstreamcalculator.com HI 9.6.7 example, B", 9.77, c["B"])


def sec_vessel_examples():
    """Published UG-28 and UG-37 worked examples through vessel_size."""
    psi, inch = PSI / 1e3, 25.4
    plates = [3, 4, 5, 6, 8, 10, 12, 14, 16, 18, 20, 22, 25, 28, 30, 32]

    def cylinder(do, t, length, e_msi, sy_ksi, chart):
        nom = next(p for p in plates if p >= t * inch)
        lo, hi = 0.5, 20000.0
        for _ in range(40):
            pe = math.sqrt(lo * hi)
            r = call("vessel_size", inner_diameter_mm=do * inch - 2 * nom, tan_tan_length_mm=length * inch,
                     stiffener_spacing_mm=length * inch, external_pressure_kpa=pe, design_pressure_kpa=0.0,
                     corrosion_allowance_mm=nom - t * inch, material="SA-516-70", design_temp_c=38,
                     yield_mpa=sy_ksi * psi, elastic_modulus_mpa=e_msi * 1e3 * psi, head_type="hemispherical",
                     factor_b_chart=[[a, b * psi / 1e3] for a, b in chart])
            tn = r["external"]["shell"]["t_nominal_mm"] if r.get("ok") else 1e9
            if tn == nom:
                return r["external"]["shell"]
            lo, hi = (pe, hi) if tn < nom else (lo, pe)
        raise KeyError(r.get("reason", "plate not reached"))
    # A and B as each example reads them; the chart is held flat round that point.
    for name, geo, a_ref, b_ref, pa in (
            ("API-510 class example 1 (Do/t taken as 20)", (10, .500, 120, 27, 38), .0028, 12000, 800),
            ("API-510 class example 2", (40, 1.25, 70, 27, 38), .0045, 13000, 541.66),
            ("API-510 class example 3", (54, 1.123, 98, 28, 30), .0022, 15000, 416.66),
            ("thepipingtalk.com NPS 6 Sch 5S", (6.625, .095, 330, 23.8, 25), .00025, 2750, 52.6),
            ("thepipingtalk.com NPS 6 Sch 40", (6.625, .245, 330, 23.8, 25), .0018, 6000, 295.8)):
        s = cylinder(*geo, [[a_ref * .2, b_ref * .999], [a_ref * 5, b_ref]])
        row(name + ": A", a_ref, s["factor_a"])
        row("   Pa, psi", pa, s["allowable_kpa"] / psi)
    # Four times the size of model 32, which is under UG-16(b). Windenburg and Trilling's collapsed at 107 psi; UG-28 gives 44.4 psi (OSTI 1897867).
    s = cylinder(64, .204, 24, 28, 31, [[.0008, 11200], [.002, 14000]])
    row("model 32, collapse 107 psi measured: UG-28 Pa", 44.4, s["allowable_kpa"] / psi, "psi")
    row("   VIII-2 4.4 / Code Case 2286 Pa", 47.5, s["division_2_4_4_allowable_kpa"] / psi, "psi")
    r = call("vessel_size", inner_diameter_mm=1450, design_pressure_kpa=8500 * 137.9 / 175, tan_tan_length_mm=4000,
             material="SA-516-70", corrosion_allowance_mm=3.2, joint_efficiency=1.0, fluid_density_kgm3=1e-6,
             nozzles=[{"outside_diameter_mm": 273.1, "wall_mm": 21.44, "nozzle_weld_leg_mm": 16}])
    n = r["nozzles"][0]
    for k, ref, got in (("tr, mm", 36.43, n["tr_mm"]), ("trn, mm", 5.92, n["trn_mm"]), ("A, mm2", 8620.1, n["area_required_mm2"]),
                        ("UG-45 neck, mm", 11.31, n["neck"]["t_required_ug45_mm"])):
        row("scrubber nozzle N1 " + k, ref, got)
    r = call("vessel_size", inner_diameter_mm=41.75 * inch, design_pressure_kpa=700 * psi, tan_tan_length_mm=2000,
             design_temp_c=204.4, material="SA-516-70", corrosion_allowance_mm=0, joint_efficiency=1.0, fluid_density_kgm3=1e-6,
             nozzles=[{"location": "head", "outside_diameter_mm": 10.25 * inch, "wall_mm": 1.125 * inch}])
    n = r["nozzles"][0]
    row("Farr-Jawad 5.1 head wall, in", 0.733, r["heads"]["t_pressure_mm"] / inch)
    row("   tr (book formula worked out; it prints 0.625)", 700 * 37.575 / 39860, n["tr_mm"] / inch)
    row("   trn, in", 0.143, n["trn_mm"] / inch)


def sec_altitude():
    """Duct pressure and density at altitude against the ISA table (ISO 2533)."""
    for h, p in ((1000, 89.875), (1500, 84.556), (3000, 70.109)):
        r = call("duct_size", altitude_m=h, segments=[{"id": "a", "airflow_m3s": 1.0, "length_m": 10}])
        a = r.get("air", {})
        row(f"air pressure at {h} m, kPa", p, a.get("pressure_kpa", 101.325))
        row(f"   density at 20 C, kg/m3", p * 1e3 * .0289647 / R / 293.15, a["density_kgm3"])


SECTIONS = {k[4:]: v for k, v in list(globals().items()) if k.startswith("sec_")}
if __name__ == "__main__":
    for name in sys.argv[1:] or SECTIONS:
        print(f"== {name}: {SECTIONS[name].__doc__.strip().splitlines()[0]}")
        try:
            SECTIONS[name]()
        except (KeyError, TypeError) as exc:
            print("   section stopped, reply lacks", repr(exc))
