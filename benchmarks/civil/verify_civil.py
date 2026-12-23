"""Check the civil calculators against independent references.

    python benchmarks/civil/verify_civil.py

Extended-period water runs on 396 networks (every timestep must converge and match a steady run
of that hour started from scratch), SCS runoff peaks against the TR-55 graphical method, and TIN
volumes against random sampling. Takes under a minute; exits 1 when a case is outside its limit.
"""
from __future__ import annotations

import math
import random
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from services.civil import hydrology, terrain, water  # noqa: E402

failures: list = []


def report(name, value, passed):
    print(f"{name:62} {value:>22} {'ok' if passed else 'FAIL'}", flush=True)
    if not passed:
        failures.append(name)


def network(junctions, pipes, head, pattern, headloss="H-W"):
    return {"id": "w", "headloss": headloss, "junctions": junctions, "pipes": pipes,
            "reservoirs": [{"id": "r", "head": head, "x": 0, "y": 0}], "patterns": {"p": pattern},
            "options": {"duration_s": 3600*(len(pattern)-1), "hydraulic_step_s": 3600, "pattern_step_s": 3600}}


def single(headloss, roughness, diameter, velocity, change):
    demand = velocity*math.pi*diameter**2/4
    return network([{"id": "j", "elevation": 0, "demand_m3s": demand, "pattern": "p"}],
                   [{"id": "P", "from": "r", "to": "j", "length": 1000, "diameter": diameter, "roughness": roughness}],
                   60, [1.0, change], headloss)


def grid(seed, length):
    rng, size = random.Random(seed), 5
    junctions = [{"id": f"{i}_{k}", "elevation": rng.uniform(0, 20), "demand_m3s": rng.uniform(0, .01), "pattern": "p"}
                 for i in range(size) for k in range(size)]
    pipes = [{"id": "s", "from": "r", "to": "0_0", "length": length, "diameter": .4, "roughness": 120}]
    for i in range(size):
        for k in range(size):
            for a, b in ((i+1, k), (i, k+1)):
                if a < size and b < size:
                    pipes.append({"id": f"{i}_{k}-{a}_{b}", "from": f"{i}_{k}", "to": f"{a}_{b}", "length": length,
                                  "diameter": rng.choice([.1, .15, .2, .3]), "roughness": rng.choice([90, 120, 140])})
    return network(junctions, pipes, 90, [1, .3, 0, 2, .5, 1.5])


def water_runs():
    groups = {"single pipes": [single(h, r, d, v, m) for h, r in (("D-W", 0.0), ("D-W", 1e-4), ("H-W", 130))
                               for d in (.01, .025, .05, .1, .3) for v in (.3, 1, 3, 6) for m in (0.0, .001, .01, .1, .5, 2.0)],
              "looped networks": [grid(seed, length) for seed in range(12) for length in (100, 1000, 5000)]}
    for name, nets in groups.items():
        solved, worst = 0, 0.0
        for net in nets:
            result = water.solve(net)
            solved += result["converged"]
            for step, multiplier in zip(result["timesteps"], net["patterns"]["p"]):
                fresh = water.solve({**net, "patterns": {"p": [multiplier]}, "options": {}})
                if step["converged"] and fresh["converged"]:
                    worst = max(worst, max(abs(step["nodes"][k]["head_m"]-v["head_m"])/max(1, abs(v["head_m"]))
                                           for k, v in fresh["timesteps"][0]["nodes"].items()))
        report(f"water, {name}: extended periods converged", f"{solved} of {len(nets)}", solved == len(nets))
        report(f"water, {name}: largest head difference from a fresh run", f"{worst:.1e}", worst < 1e-5)


# TR-55 (1986) Table F-1: C0, C1, C2 of the unit peak discharge by Ia/P.
TABLE_F1 = {"i": {.1: (2.30550, -.51429, -.11750), .3: (2.10624, -.45695, -.02835), .5: (1.67889, -.06930, 0)},
            "ia": {.1: (2.03250, -.31583, -.13748), .3: (1.72657, -.19826, .02633), .5: (1.63417, -.09100, 0)},
            "ii": {.1: (2.55323, -.61512, -.16403), .3: (2.46532, -.62257, -.11657), .5: (2.20282, -.51599, -.01259)},
            "iii": {.1: (2.47317, -.51848, -.17083), .3: (2.39628, -.51202, -.13245), .5: (2.17772, -.36803, -.09525)}}


# Largest shortfall and excess per initial loss for Tc under 0.2 h, 0.2 to 1 h and 1 to 10 h.
PEAK_BANDS = {.1: ((8, 12), (4, 15), (8, 7)), .3: ((8, 12), (4, 15), (8, 7)), .5: ((7, 40), (5, 25), (6, 35))}


def storm_peaks():
    for ratio, bands in PEAK_BANDS.items():
        for hours, (low, high) in zip(((.1, .12, .15, .19), (.2, .25, .3, .4, .5, .7, .99), (1, 1.5, 2, 3, 5, 7, 10)), bands):
            found = []
            for kind, rows in TABLE_F1.items():
                c0, c1, c2 = rows[ratio]
                for step in (60, 180, 300, 360):
                    storm = hydrology.design_storm(f"scs_type_{kind}", 152.4, 86400, step)
                    for tc in hours:
                        run = hydrology.runoff_hydrograph({"area_m2": 250*4046.8564224, "cn": 25400/(ratio*152.4/.2+254), "tc_s": tc*3600}, storm, step)
                        x = math.log10(tc)
                        published = 10**(c0+c1*x+c2*x*x)*250/640*run["runoff_depth_mm"]/25.4*.028316846592
                        found.append(100*run["peak_m3s"]/published-100)
            report(f"SCS peak against TR-55 graphical, Ia/P {ratio}, Tc {hours[0]}-{hours[-1]} h",
                   f"{min(found):+.1f} to {max(found):+.1f} %", -low <= min(found) and max(found) <= high)


def tin_volumes():
    rng = np.random.default_rng(1)

    def surface(name, height, count):
        plan = np.vstack([[[0, 0], [100, 0], [100, 60], [0, 60]], rng.uniform([0, 0], [100, 60], (count, 2))])
        built = terrain.build_tin([[x, y, height(x, y)] for x, y in plan], id=name, name=name)
        return built.get("surface", built)
    top = surface("a", lambda x, y: 5+math.sin(x/9)+.03*y, 120)
    bottom = surface("b", lambda x, y: 5+.8*math.cos(y/7), 90)
    volume = terrain.volume_between(top, bottom)
    z_top, z_bottom = terrain.surface_sampler(top), terrain.surface_sampler(bottom)
    depth = np.array([z_top(*p)-z_bottom(*p) for p in rng.uniform([0, 0], [100, 60], (60000, 2))])
    for key, part in (("fill_m3", np.maximum(depth, 0)), ("cut_m3", np.maximum(-depth, 0))):
        sampled, error = part.mean()*6000, 4*part.std()/math.sqrt(len(part))*6000
        report(f"TIN {key} against random sampling ({sampled:.0f} +/- {error:.0f})", f"{volume[key]:.1f}", abs(volume[key]-sampled) <= error)


if __name__ == "__main__":
    water_runs()
    storm_peaks()
    tin_volumes()
    print(f"{len(failures)} outside their limits")
    sys.exit(bool(failures))
