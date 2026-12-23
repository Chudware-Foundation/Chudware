"""Error of each machine-element calculator against published examples and independent statics.

Run from the repository root with a built engine:
    CHUDWARE_LIBCHUDWARE=core/build-occt-linux/bin/libchudware.so CHUDWARE_ENGINE_DAEMON=0 \
        python benchmarks/machine_elements/references.py
Exits with 1 when an error is larger than the size written beside its case.
"""
import math
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from services.mcp import core_bridge as cb  # noqa: E402

IN, LBF, KSI = 25.4, 4.4482216, 6.894757


def calc(name, inputs):
    return cb.call("design_calc", {"calc": name, "inputs": inputs})


def res(r, key):
    return next(x["value"] for x in r["results"] if x["key"] == key)


def step(r, title):
    return next(x["value"] for x in r["steps"] if x["title"] == title)


def check(r, key, field="safety_factor"):
    return next(x[field] for x in r["checks"] if x["key"] == key)


def weld_line(points, shear, pull, moment, twist):
    """Peak line force of a weld by adding up short pieces: (sliding, pull) in N/mm."""
    length = sum(p[2] for p in points)
    inertia = sum(p[1] ** 2 * p[2] for p in points)
    polar = sum((p[0] ** 2 + p[1] ** 2) * p[2] for p in points)
    slide = shear / length + twist * max(math.hypot(p[0], p[1]) for p in points) / polar
    return math.hypot(slide, pull / length + moment * max(abs(p[1]) for p in points) / inertia)


def cases():
    """(calculator, case, source, expected, got, allowed error in %)"""
    # Gears
    g = dict(Wt=744.67, module=2.5, face_width=38.1, pitch_diameter=42.5, J=.30, I=.121, Kv=1.377, Ks=1.4708, Km=1.22,
             allowable_bending_stress=216.22 * .977 / .85, allowable_contact_stress=732.8 * .948 / .85)
    r = cb.call("gear_check", g)
    src = "Shigley 10th SI, Ex. 14-4"
    yield "gear_check", "pinion bending stress, MPa", src, 64.44, r["sigma_bending_MPa"], .5
    yield "gear_check", "pinion contact stress, MPa", src, 585.3, r["sigma_contact_MPa"], .5
    yield "gear_check", "pinion safety, bending", src, 3.856, r["SF_bending"], .5
    yield "gear_check", "pinion safety, contact", src, 1.397, r["SF_contact"], .5
    r = cb.call("gear_check", {**g, "J": .40, "Ks": 1.4829, "allowable_bending_stress": 194.9 * .996 / .85,
                               "allowable_contact_stress": 644 * .973 * 1.005 / .85})
    yield "gear_check", "gear safety, bending", src, 4.688, r["SF_bending"], .5
    yield "gear_check", "gear safety, contact", src, 1.261, r["SF_contact"], .5
    r = calc("gear_pair", {"module_mm": IN / 8, "pinion_teeth": 16, "gear_teeth": 48, "face_width_mm": 1.5 * IN,
                           "speed_rpm": 1200, "torque_nm": "365 lbf-in"})
    yield "gear_pair", "tooth bending stress, MPa", "Shigley Ex. 14-1", 10 * KSI, step(r, "Tooth bending, pinion"), 1
    soft = {"yield_mpa": 206, "ultimate_mpa": 379}
    r = calc("gear_pair", {"module_mm": 4, "pinion_teeth": 16, "gear_teeth": 48, "face_width_mm": 44, "speed_rpm": 1500,
                           "torque_nm": 40, "pinion_material": soft, "gear_material": soft})
    yield "gear_pair", "tooth endurance strength / Kf, MPa", "Shigley 10th SI, Ex. 14-2", 273.3 / 1.42, step(r, "Endurance strength, pinion"), 2
    # Bearings
    r = cb.call("bearing_life", dict(C=50900, C0=24000, Fr=3500, Fa=1000, n_rpm=800))
    yield "bearing_life", "6308 equivalent load, N", "JTEKT examples 1-3", 3780, r["P_equiv_N"], 1.5
    yield "bearing_life", "6308 life, h", "JTEKT examples 1-3", 50900, r["L10h_hours"], 4
    r = cb.call("bearing_life", dict(C=58700, C0=29500, Fr=4000, Fa=2400, n_rpm=1000))
    yield "bearing_life", "6309 equivalent load, N", "JTEKT example 6", 5936, r["P_equiv_N"], 1.5
    # Bolts
    r = calc("bolted_joint", {"size": "M12", "count": 6, "top_thickness_mm": 10, "bottom_thickness_mm": 10,
                              "pattern": "rectangle", "spacing_x_mm": 120, "spacing_y_mm": 80, "twist_nm": 900, "shear_n": 6000})
    pts = [(x, y) for x in (-60, 0, 60) for y in (-40, 40)]
    polar = sum(x * x + y * y for x, y in pts)
    worst = max(math.hypot(1000 * math.cos(a) - 900e3 * y / polar, 1000 * math.sin(a) + 900e3 * x / polar)
                for x, y in pts for a in (k * math.pi / 720 for k in range(1440)))
    yield "bolted_joint", "eccentric group, worst side load, N", "statics, every direction", worst, step(r, "Sideways load on the worst bolt"), .1
    # Shafts, screws, springs
    r = calc("shaft", {"material": {"name": "1050 CD", "yield_mpa": 82 * KSI, "ultimate_mpa": 105 * KSI}, "diameter_mm": 1.1 * IN,
                       "bending_nm": "1260 lbf-in", "torque_nm": "1100 lbf-in", "kf": 1.58, "kfs": 1.37, "reliability": "99"})
    yield "shaft", "fatigue safety", "Shigley Ex. 7-1", 1.62, check(r, "fatigue"), 3
    yield "shaft", "yield safety", "Shigley Ex. 7-1", 4.50, check(r, "yield"), 3
    r = calc("power_screw", {"force_n": 6400, "diameter_mm": 32, "pitch_mm": 4, "starts": 2, "thread": "square", "friction": .08,
                             "collar_friction": .08, "collar_diameter_mm": 40})
    yield "power_screw", "torque to raise, N.m", "Shigley Ex. 8-1", 26.18, res(r, "raise_torque_nm"), .2
    yield "power_screw", "torque to lower, N.m", "Shigley Ex. 8-1", 9.77, res(r, "lower_torque_nm"), .2
    r = calc("compression_spring", {"wire": "stainless_302", "wire_diameter_mm": 8, "outside_diameter_mm": 64, "active_coils": 8, "force_n": 500})
    yield "compression_spring", "302 wire strength at 8 mm, MPa", "ASTM A313/A313M-03 Table 5", 1070, check(r, "stress", "capacity") / .35, .1
    # Welds: the closed-form line properties against a weld cut into short pieces
    n = 4000
    side = [(x, 80 * ((k + .5) / n - .5), 80 / n) for x in (-30, 30) for k in range(n)]
    flat = [(60 * ((k + .5) / n - .5), y, 60 / n) for y in (-40, 40) for k in range(n)]
    ring = [(30 * math.cos(2 * math.pi * k / n), 30 * math.sin(2 * math.pi * k / n), 60 * math.pi / n) for k in range(n)]
    for pattern, pts, w, d in (("two_sides", side, 60, 80), ("top_bottom", flat, 60, 80), ("all_around", side + flat, 60, 80),
                               ("circle", ring, 60, 60)):
        r = calc("fillet_weld", {"pattern": pattern, "width_mm": w, "depth_mm": d, "leg_mm": 6, "thickness_mm": 10, "shear_n": 8000,
                                 "tension_n": 5000, "bending_nm": 300, "twist_nm": 200})
        yield ("fillet_weld", f"{pattern}, throat stress, MPa", "weld summed in short pieces",
               weld_line(pts, 8000, 5000, 300e3, 200e3) / (.707 * 6), res(r, "throat_stress_mpa"), 1)
    # Press fit: thick-wall cylinders solved from their two boundary conditions
    r = calc("press_fit", {"shaft_diameter_mm": 40, "hub_diameter_mm": 80, "shaft_bore_mm": 20, "length_mm": 30, "interference_mm": .03,
                           "hub_material": {"yield_mpa": 300, "ultimate_mpa": 400, "E_mpa": 100000, "nu": .34},
                           "shaft_material": {"yield_mpa": 500, "ultimate_mpa": 700, "E_mpa": 205000, "nu": .29}})
    yield "press_fit", "bronze-like hub on a hollow steel shaft, MPa", "Lame equations solved here", lame(), res(r, "pressure_mpa"), .5


def lame():
    """Interface pressure for u_hub(a) - u_shaft(a) = delta / 2 with u = r/E (hoop - nu radial)."""
    def move(a, b, radius, inner, outer, E, nu):  # pressure on the inside and the outside of a ring
        k = (inner * a * a - outer * b * b) / (b * b - a * a)
        c = (inner - outer) * a * a * b * b / (b * b - a * a)
        return radius / E * ((k + c / radius ** 2) - nu * (k - c / radius ** 2))
    unit = move(20, 40, 20, 1, 0, 100000, .34) - move(10, 20, 20, 0, 1, 205000, .29)
    return .015 / unit


def main():
    bad = 0
    print("| Calculator | Case | Reference | Expected | Got | Error % |\n|---|---|---|---|---|---|")
    for name, case, source, want, got, allowed in cases():
        error = 100 * (got / want - 1)
        bad += abs(error) > allowed
        print(f"| {name} | {case} | {source} | {want:.5g} | {got:.5g} | {error:+.2f}{' TOO LARGE' if abs(error) > allowed else ''} |")
    return bad


if __name__ == "__main__":
    sys.exit(1 if main() else 0)
