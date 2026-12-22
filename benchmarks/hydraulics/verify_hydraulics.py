"""Check the hydraulic circuit solver against independent references.

    CHUDWARE_LIBCHUDWARE=core/build-occt-linux/bin/libchudware.so CHUDWARE_ENGINE_DAEMON=0 \\
        python benchmarks/hydraulics/verify_hydraulics.py

References: closed forms, scipy's Radau integrator on separately written equations of the same
circuits, and a method-of-characteristics line for water hammer. Takes under a minute; exits 1
when a case is outside its tolerance.
"""
from __future__ import annotations

import math
import sys
from pathlib import Path

import numpy as np
from scipy.integrate import solve_ivp
from scipy.optimize import brentq

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from services.mcp import core_bridge  # noqa: E402

RHO, NU, BETA, PATM, PI = 870.0, 32e-6, 1.5e9, 101325.0, math.pi
failures: list = []


class Circuit:
    def __init__(self):
        self.doc = {"schema": "aicad.hydraulic/1", "id": "x", "name": "t", "components": [],
                    "units": {"pressure": "bar", "flow": "L/min", "force": "kN", "position": "mm"},
                    "hoses": [], "annotations": []}

    def comp(self, cid, kind, **params):
        self.doc["components"].append({"id": cid, "type": kind, "name": kind, "position": [0, 0],
                                       "angle": 0, "ports": [], "params": params})

    def hose(self, hid, *ends, **size):
        self.doc["hoses"].append({"id": hid, "net_name": hid, **size, "connections": [
            dict(zip(("component_id", "port"), end.split("."))) for end in ends]})

    def run(self, **setup):
        result = core_bridge.call("hydraulic_simulate", {"doc": self.doc, **setup})
        if not result.get("ok"):
            raise RuntimeError(result)
        return result


def check(name, got, ref, tol, unit="", at_least=False):
    ok = got >= ref - tol * abs(ref) if at_least else abs(got - ref) <= tol * abs(ref)
    if not ok:
        failures.append(name)
    print(f"{'ok  ' if ok else 'FAIL'} {name:58s} {got:12.4f} {'>=' if at_least else '  '}"
          f"{ref:12.4f} {unit}")


def series(result, cid, key):
    return np.array(result["components"][cid]["series"][key])


def orifice(dp, cda):
    """Q = CdA sqrt(2 dp/rho), laminar below Re 100."""
    dh = math.sqrt(4 * cda / 0.7 / PI)
    v = 100 * NU / (0.7 * dh)
    transition = max(0.5 * RHO * v * v, 1.0)
    return cda * math.sqrt(2 / RHO) * dp / (dp * dp + transition ** 2) ** 0.25


def compliance(p, air):
    """1/bulk modulus of oil with entrained air (n = 1.4) and a vapour cavity below 0.01 bar."""
    air = max(air, 1e-6)
    pa = max(p + PATM, 100.0)
    r = (PATM / pa) ** (1 / 1.4)
    oil = ((1 - air) / BETA + air * r / (1.4 * pa)) / ((1 - air) + air * r)
    return oil + 1e-5 * math.exp(min((1000 - PATM - p) / 50, 60))


def oil_spring():
    a, b = PI / 4 * 0.05 ** 2, PI / 4 * (0.05 ** 2 - 0.028 ** 2)
    line = PI / 4 * 0.0127 ** 2 + 20e-6
    k = BETA * (a * a / (line + a * 0.2) + b * b / (line + b * 0.2))
    for mass in (100, 1000, 10000):
        f = math.sqrt(k / mass) / 2 / PI
        c = Circuit()
        c.comp("c1", "cylinder_linear", bore_mm=50, rod_mm=28, stroke_mm=400, dead_volume_ml=20,
               piston_mass_kg=1)
        c.comp("c2", "valve_directional", rated_flow_lpm=30, rated_dp_bar=5)
        c.comp("c3", "reservoir")
        c.comp("c4", "pump", flow_lpm=1)
        c.comp("c5", "valve_relief", set_pressure_bar=10)
        size = {"id_mm": 12.7, "length_mm": 1000}
        c.hose("h1", "c1.A", "c2.A", **size)
        c.hose("h2", "c1.B", "c2.B", **size)
        c.hose("h3", "c2.P", "c4.P", "c5.P")
        c.hose("h4", "c2.T", "c3.T", "c5.T")
        r = c.run(duration_s=20 / f, output_dt_s=1 / f / 200, fluid={"air_fraction": 0},
                  loads={"c1": {"mass_kg": mass - 1}},
                  initial={"c1": {"position_mm": 200}, "h1": {"pressure_bar": 100},
                           "h2": {"pressure_bar": (100e5 * a - 2000) / b / 1e5}})
        t, x = np.array(r["time_s"]), series(r, "c1", "position_mm") - 200
        middle = 2000 / k * 1e3
        up = [t[i - 1] + (middle - x[i - 1]) / (x[i] - x[i - 1]) * (t[i] - t[i - 1])
              for i in range(1, len(x)) if x[i - 1] < middle <= x[i]]
        check(f"oil spring, {mass} kg: frequency", (len(up) - 1) / (up[-1] - up[0]), f, 0.002, "Hz")
        last = x[t > 19 / f]
        check(f"oil spring, {mass} kg: 20th swing / exact", (last.max() - last.min()) / 2,
              middle, 0.01, "mm")


def closed_volume():
    for air, tol in ((0.0, 0.001), (0.002, 0.001), (0.02, 0.002)):
        c = Circuit()
        c.comp("c1", "pump", flow_lpm=10)
        c.comp("c2", "valve_relief", set_pressure_bar=3000)
        c.comp("c3", "reservoir")
        c.hose("h1", "c1.P", "c2.P", id_mm=20, length_mm=2000)
        c.hose("h2", "c2.T", "c3.T")
        r = c.run(duration_s=0.1, fluid={"air_fraction": air})
        volume, q = PI / 4 * 0.02 ** 2 * 2, 10 / 6e4
        ref = solve_ivp(lambda t, y: [q / 0.95 * (1 - 0.05 * math.tanh(max(y[0], 0) / 1e5)) /
                                      volume / compliance(y[0], air)],
                        (0, 0.1), [0.0], method="Radau", rtol=1e-10, atol=1e-3).y[0, -1] / 1e5
        check(f"pump into a closed line, {100 * air:g} % air", r["nodes"]["h1"]["pressure_bar"][-1],
              ref, tol, "bar")


def valve_closure(tr, mass, air, force=10000.0, friction=0.0, viscous=0.0, tol=0.01):
    """Pump, relief, 4/3 valve, loaded cylinder; the valve centres at 0.6 s."""
    c = Circuit()
    c.comp("c1", "pump", displacement_cc_rev=16, speed_rpm=1500, vol_efficiency=0.95)
    c.comp("c2", "valve_relief", set_pressure_bar=200, override_bar=10, rated_flow_lpm=60)
    c.comp("c3", "valve_directional", rated_flow_lpm=30, rated_dp_bar=5, response_ms=tr * 1e3)
    c.comp("c4", "cylinder_linear", bore_mm=50, rod_mm=28, stroke_mm=400, dead_volume_ml=20,
           piston_mass_kg=1)
    c.comp("c5", "reservoir")
    size = {"id_mm": 12.7, "length_mm": 1000}
    c.hose("h1", "c1.P", "c2.P", "c3.P", **size)
    c.hose("h2", "c3.A", "c4.A", **size)
    c.hose("h3", "c3.B", "c4.B", **size)
    c.hose("h4", "c3.T", "c2.T", "c5.T", **size)
    r = c.run(duration_s=0.9, fluid={"air_fraction": air},
              valve_schedule=[{"t_s": 0.05, "component_id": "c3", "position": "a"},
                              {"t_s": 0.6, "component_id": "c3", "position": "center"}],
              loads={"c4": {"force_n": force, "mass_kg": mass - 1, "friction_n": friction,
                            "viscous_ns_m": viscous}})
    a, b, line = PI / 4 * 0.05 ** 2, PI / 4 * (0.05 ** 2 - 0.028 ** 2), PI / 4 * 0.0127 ** 2
    cda, full = 30 / 6e4 / math.sqrt(2 * 5e5 / RHO), 60 / 6e4 / math.sqrt(2 * 210e5 / RHO)

    def rates(t, y):
        p, pa, pb, x, v = y
        s = min(max((t - 0.05) / tr, 0), 1) if t < 0.6 else min(max(1 - (t - 0.6) / tr, 0), 1)
        qa, qb = (orifice(p - pa, s * cda), orifice(pb, s * cda)) if s > 0 else (0.0, 0.0)
        relief = 60 / 6e4 / 10e5 * 2e4 * np.logaddexp(0, (p - 200e5) / 2e4)
        if p > 0:
            relief = min(relief, full * math.sqrt(2 * p / RHO))
        pump = 16e-6 * 25 * (1 - 0.05 * math.tanh(max(p, 0) / 1e5))
        damp = 1.4 * math.sqrt(1e10 * mass)
        stop = (max(-1e10 * x - damp * v, 0) if x < 0 else
                -max(1e10 * (x - 0.4) + damp * v, 0) if x > 0.4 else 0)
        return [(pump - qa - relief) / line / compliance(p, air),
                (qa - a * v) / (line + 20e-6 + a * x) / compliance(pa, air),
                (b * v - qb) / (line + 20e-6 + b * (0.4 - x)) / compliance(pb, air), v,
                (pa * a - pb * b - force - friction * math.tanh(v / 1e-4) - viscous * v + stop) / mass]

    y, t0, peak = np.zeros(5), 0.0, 0.0
    for t1 in (0.05, 0.05 + tr, 0.6, 0.6 + tr, 0.9):
        s = solve_ivp(rates, (t0, t1), y, method="Radau", rtol=1e-9, max_step=2e-3,
                      atol=[10, 10, 10, 1e-10, 1e-8])
        y, t0, peak = s.y[:, -1], t1, max(peak, s.y[2].max())
    name = f"valve closing in {tr * 1e3:g} ms, {mass} kg, {100 * air:g} % air, {force / 1e3:g} kN"
    check(name + ": spike", r["nodes"]["h3"]["peak_pressure_bar"], peak / 1e5, tol, "bar")
    check(name + ": travel", series(r, "c4", "position_mm")[-1], y[3] * 1e3, 1e-3, "mm")
    if abs(r["summary"]["energy_balance_error_pct"]) > 0.01:
        failures.append(name + ": energy")


def relief_lag():
    for ms in (5, 10, 25, 50):
        c = Circuit()
        c.comp("c1", "pump", flow_lpm=30, vol_efficiency=1.0)
        c.comp("c2", "valve_relief", set_pressure_bar=200, override_bar=20, rated_flow_lpm=60,
               response_ms=ms)
        c.comp("c3", "reservoir")
        c.hose("h1", "c1.P", "c2.P", id_mm=19, length_mm=3000)
        c.hose("h2", "c2.T", "c3.T", id_mm=20, length_mm=500)
        r = c.run(duration_s=0.3, fluid={"air_fraction": 0})
        volume, w, full = PI / 4 * 0.019 ** 2 * 3, 4e4, 60 / 6e4 / math.sqrt(2 * 220e5 / RHO)

        def rates(t, y):
            flow = full * math.sqrt(2 * max(y[0], 1.0) / RHO)
            target = min(60 / 6e4 / 20e5 * w * np.logaddexp(0, (y[0] - 200e5) / w) / flow, 1)
            return [(30 / 6e4 - y[1] * flow) * BETA / volume, (target - y[1]) / (ms / 3e3)]
        s = solve_ivp(rates, (0, 0.3), [0, 0], method="Radau", rtol=1e-9, atol=[1, 1e-9],
                      max_step=1e-4)
        check(f"relief valve opening in {ms} ms: overshoot",
              r["summary"]["peak_pressure_bar"], s.y[0].max() / 1e5, 0.003, "bar")


def water_hammer():
    """Lumped peak + surge bound against a frictionless characteristics solution."""
    wave, d, p0 = math.sqrt(BETA / RHO), 0.0127, 50e5
    area, cda, n = PI / 4 * d * d, 60 / 6e4 / math.sqrt(2 * 50e5 / RHO), 100
    z = RHO * wave / area
    for length in (1.0, 5.0, 20.0):
        for close in (0.0002, 0.002, 0.01, 0.05):
            duration = close + 6 * length / wave
            q = orifice(p0, cda)
            p_line, q_line, peak = np.full(n + 1, p0), np.full(n + 1, q), p0
            for i in range(int(duration * wave * n / length)):
                s = max(1 - (i + 1) * length / n / wave / close, 0)
                plus, minus = p_line[:-1] + z * q_line[:-1], p_line[1:] - z * q_line[1:]
                p2, q2 = p_line.copy(), q_line.copy()
                p2[1:-1] = (plus[:-1] + minus[1:]) / 2
                q2[1:-1] = (plus[:-1] - minus[1:]) / 2 / z
                p2[0], q2[0] = p0, (p0 - minus[0]) / z
                p2[-1] = plus[-1] if s == 0 else brentq(
                    lambda p: orifice(p, s * cda) - (plus[-1] - p) / z, -2e8, 5e8)
                q2[-1] = (plus[-1] - p2[-1]) / z
                p_line, q_line, peak = p2, q2, max(peak, p2.max())
            c = Circuit()
            c.comp("c1", "reservoir", pressure_bar=50)
            c.comp("c2", "valve_directional", ways=2, positions=2, initial_position="a",
                   rated_flow_lpm=60, rated_dp_bar=50, response_ms=close * 1e3)
            c.comp("c3", "reservoir")
            c.hose("h1", "c1.P", "c2.P", id_mm=12.7, length_mm=length * 1e3)
            c.hose("h2", "c2.A", "c3.T", id_mm=30, length_mm=100)
            r = c.run(duration_s=duration, output_dt_s=duration / 100, fluid={"air_fraction": 0},
                      valve_schedule=[{"t_s": 0.0, "component_id": "c2", "position": "b"}],
                      initial={"h1": {"pressure_bar": 50}})
            check(f"water hammer bound, {length:g} m shut in {close * 1e3:g} ms",
                  r["nodes"]["h1"]["peak_with_surge_bar"], peak / 1e5, 0.003, "bar", at_least=True)


if __name__ == "__main__":
    oil_spring()
    closed_volume()
    for case in ((0.03, 100, 0.002), (0.01, 1000, 0.0), (0.005, 3000, 0.002), (0.1, 300, 0.01),
                 (0.001, 3000, 0.02), (0.01, 1000, 0.002, 10000.0, 500.0, 2000.0)):
        valve_closure(*case)
    valve_closure(0.01, 1000, 0.002, tol=0.05)
    valve_closure(0.01, 1000, 0.002, -8000.0, 0.0, 500.0)
    relief_lag()
    water_hammer()
    print(f"{len(failures)} outside tolerance" if failures else "all within tolerance")
    sys.exit(1 if failures else 0)
