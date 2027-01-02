"""Standalone, printable simulation reports built only from a supplied run snapshot."""
from __future__ import annotations

from datetime import datetime, timezone
from html import escape
import json
import math

from services.deliverables import review_record
from services.sim import loose_elements, part_movement

_STYLE = """
*{box-sizing:border-box}
body{margin:0 auto;padding:2rem;max-width:970px;font:15px/1.5 system-ui,sans-serif;color:#152c43}
header{border-top:5px solid #087770;padding:1.2rem 0 .4rem}
h1{font-size:2rem;line-height:1.15;margin:.4rem 0}
h2{font-size:1.2rem;border-bottom:2px solid #29475c;padding-bottom:.25rem;margin:1.6rem 0 .5rem}
h1,h2,h3{break-after:avoid}
h3,figcaption{font-size:1rem;margin:.7rem 0 .3rem;font-weight:650;color:#087770}
small,footer{color:#476178}
strong{letter-spacing:.06em;color:#087770}
aside{border-left:4px solid #ba7416;background:#fff7ec;padding:.6rem 1rem;margin:.8rem 0}
table{border-collapse:collapse;width:100%;font-variant-numeric:tabular-nums}
th,td{text-align:left;padding:.36rem .55rem;border-bottom:1px solid #d4dfe5;vertical-align:top}
th{background:#edf4f6;font-weight:600}
tbody th{width:45%}
tr,figure{break-inside:avoid}
body{overflow-wrap:anywhere}
figure{margin:.9rem 0}
svg{display:block;width:100%;max-height:290px;font:12px system-ui;fill:#28495d}
footer{border-top:1px solid #a5bac8;margin-top:2rem;padding-top:.75rem}
@media print{@page{margin:16mm}body{padding:0;font-size:10pt}svg{max-height:60mm}}
"""

_LABELS = {
    "max_von_mises_mpa": "Peak von Mises stress (MPa)",
    "max_von_mises_masked_mpa": "Peak away from fixtures (MPa)",
    "max_von_mises_raw_mpa": "Unfiltered peak including fixtures (MPa)",
    "max_disp_mm": "Maximum displacement (mm)",
    "max_tresca_mpa": "Tresca stress intensity (MPa)",
    "max_shear_mpa": "Maximum shear stress (MPa)",
    "draft": "Not for design",
    "peak_stress_mesh_error_percent": "Mesh error of the peak stress, about (%)",
    "min_fos": "Minimum von Mises factor of safety",
    "max_disp_large_movement_mm": "Maximum displacement with large movement (mm)",
    "max_von_mises_large_movement_mpa": "Peak von Mises stress with large movement (MPa)",
    "min_fos_large_movement": "Minimum factor of safety with large movement",
    "endurance_fos": "Endless-life factor", "endurance_fos_raw": "Unfiltered endless-life factor",
    "peak_stress_hz": "Frequency of the peak stress (Hz)", "peak_disp_hz": "Frequency of the largest movement (Hz)",
    "peak_at_mm": "Peak stress is near (mm)", "rms_von_mises_mpa": "Root mean square of the stress (MPa)",
    "min_fos_masked": "Minimum factor of safety away from fixtures",
    "min_fos_raw": "Unfiltered minimum factor of safety",
    "directional_fos": "Factor of safety of cores, plies and thin facings",
    "directional_fos_raw": "The same with the elements beside fixtures",
    "fixed_face_at_mm": "Peak stress is at the fixed face near (mm)",
    "min_fos_tresca": "Minimum Tresca factor of safety",
    "min_fos_rankine": "Minimum Rankine factor of safety",
    "mesh_order": "Element order", "fr_dir": "Excitation axis", "excitation_dir": "Excitation direction [X, Y, Z]",
    "scatter": "Inputs may be off by (%)",
    "response_at": "Accelerometers at [X, Y, Z] (mm)",
    "therm_fix_temp_c": "Fixed temperature (°C)", "therm_t_init_c": "Initial temperature (°C)",
    "therm_t_end_s": "End time (s)", "therm_dt_s": "Time step (s)",
    "n_nodes": "Nodes", "n_elems": "Elements", "n_dof": "Degrees of freedom",
    "fr_zeta": "Modal damping ratio", "fr_base_g": "Base acceleration (g)",
    "sine_levels": "Sine levels [Hz, g]", "levels": "Sine levels [Hz, g]",
    "damping_levels": "Damping ratio by frequency [Hz, ratio]",
    "shock_levels": "Shock spectrum [Hz, g]", "shock_q": "Q of the shock spectrum",
    "likely_von_mises_mpa": "Likely peak stress [MPa]", "max_accel_g": "Largest acceleration [g]",
    "psd_breakpoints": "Random vibration [Hz, g²/Hz]", "duration_s": "Time of the random vibration (s)",
    "life_s": "Cracks after (s)", "life_factor": "Life over the time it shakes",
    "sweep_oct_min": "Sweep rate (octaves a minute)", "sweeps": "Number of sweeps", "life_sweeps": "Cracks after (sweeps)",
    "therm_k": "Conductivity (W/m·K)", "therm_cp": "Specific heat (J/kg·K)",
    "speed": "Speed (m/s)", "aoa": "Angle of attack (°)", "sideslip": "Sideslip (°)",
    "viscosity": "Kinematic viscosity (m²/s)", "density": "Density (kg/m³)",
    "solid_kappa": "Solid conductivity (W/m·K)", "h_w_m2k": "Convection (W/m²·K)",
    "cd": "Drag coefficient", "cl": "Lift coefficient", "cp_max": "Maximum Cp",
    "cp_min": "Minimum Cp", "vmax_mps": "Maximum speed (m/s)",
    "proof_used": "Pull of proof load", "used_with_bending": "Used with bending", "clamp_kept": "Clamp kept",
    "slip_safety_factor": "Safety against sliding", "force_per_length_n_mm": "Force per length (N/mm)",
    "haz_yield_mpa": "Yield beside the weld (MPa)", "beside_stress_mpa": "Stress beside the weld (MPa)",
    "beside_safety_factor": "Safety beside the weld", "haz_basis": "Where the yield beside the weld comes from",
    "gravity_g": "Weight and acceleration, pull [X, Y, Z] (g)", "rpm": "Speed (rpm)",
    "alpha_rad_s2": "Change of speed [X, Y, Z] (rad/s²)",
    "axis": "Axis [X, Y, Z]", "attached_g": "Attached mass (g)",
    "uniform_c": "Temperature of the part (°C)", "reference_c": "Free of stress at (°C)",
    "alpha_per_k": "Expansion per degree (1/K)", "min_c": "Coldest point (°C)", "max_c": "Hottest point (°C)",
    "at_s": "At the time (s)",
    **{f"E{i}_mpa": f"Stiffness along direction {i} (MPa)" for i in (1, 2, 3)},
    **{f"G{i}_mpa": f"Shear stiffness {i[0]}-{i[1]} (MPa)" for i in ("12", "23", "13")},
    **{f"nu{i}": f"Poisson's ratio {i[0]}-{i[1]}" for i in ("12", "13", "23")},
    "strength_mpa": "Strength (MPa)",
    "axis1": "Direction 1 [X, Y, Z]", "axis3": "Direction 3 [X, Y, Z]",
    "nu": "Poisson's ratio", "density_g_cm3": "Density (g/cm³)", "engine_build_id": "Build of the solver",
    "mesh_error_percent": "Mesh error, about (%)",
    "preload_n": "Tightening force (N)", "torque_nm": "Torque (N·m)",
}
_UNITS = {"mpa": "MPa", "mm2": "mm²", "mm": "mm", "hz": "Hz", "n": "N", "nm": "N·m",
          "c": "°C", "w": "W", "wm2": "W/m²", "s": "s", "pa": "Pa", "kg": "kg",
          "bar": "bar", "m3h": "m³/h", "lpm": "L/min", "ghz": "GHz", "db": "dB", "v": "V",
    "deg": "°", "pct": "%", "um": "µm", "g": "g", "mps": "m/s"}
# Omit transport state, paths, large field data and panel-only fields from the printed report.
_SKIP = {"driver_samples", *loose_elements.BLOCKS, "reduction_masked_keys", "reduction_unmasked_keys",
         "max_von_mises_reduction", "reynolds_note", "overlay_aicm", "lines_aicm", "ok", "result_summary", "artifacts", "runs", "last_job", "overlay", "fields",
         "frames", "trajectory", "passes", "modes", "freqs_hz", "drag_trace", "sweep_hz",
         "accel_g", "scalar_fields", "mesh", "advisor", "solver_notes", "warnings", "banner",
         "result_version"}


def _label(key):
    if key in _LABELS:
        return _LABELS[key]
    name, _, suffix = key.rpartition("_")
    unit = _UNITS.get(suffix) if name else None
    text = (name if unit else key).replace("_", " ")
    return text[:1].upper() + text[1:] + (f" ({unit})" if unit else "")


def _number(value):
    return type(value) in (int, float) and math.isfinite(value)


def _value(value):
    if value is None:
        return "—"
    if isinstance(value, bool):
        return "Yes" if value else "No"
    if isinstance(value, float):
        return f"{value:.6g}" if math.isfinite(value) else "Unavailable"
    if isinstance(value, list):
        return ", ".join(_value(v) for v in value)
    if isinstance(value, dict):
        return json.dumps(value, ensure_ascii=False, separators=(", ", ": "))
    return str(value)


def _table(rows, headers=()):
    head = "".join(f"<th>{escape(h)}</th>" for h in headers)
    body = []
    for row in rows:
        cells = []
        for i, value in enumerate(row):
            tag = "td" if headers or i else "th"
            cells.append(f"<{tag}>{escape(_value(value))}</{tag}>")
        body.append("<tr>" + "".join(cells) + "</tr>")
    if not body:
        return ""
    head = f"<thead><tr>{head}</tr></thead>" if head else ""
    return f"<table>{head}<tbody>{''.join(body)}</tbody></table>"


def _rows(data, prefix="", depth=0):
    no_fos = part_movement.no_safety_factor(data)
    for key, value in data.items():
        if no_fos and key.startswith("min_fos"):
            yield prefix + _label(key), no_fos
            continue
        if key in _SKIP or (no_fos and key == "fos_note") or (key not in _LABELS and key.endswith(("_path", "_dir"))) or value is None or value == "":
            continue
        name = prefix + _label(key)
        marked = loose_elements.note(data, key)
        if marked:
            shown = "15 or more" if key.startswith("min_fos") and value == 15 else _value(value)
            yield name, f"{shown}. {marked}"
            continue
        if key.endswith("_note") and loose_elements.affected(data, key.removesuffix("_note")):
            continue
        if isinstance(value, dict):
            if depth < 3:
                yield from _rows(value, name + " / ", depth + 1)
        elif isinstance(value, list):
            if value and len(value) <= 12 and all(not isinstance(v, (list, dict)) for v in value):
                yield name, value
            elif key in _LABELS and value and len(value) <= 60 and all(isinstance(v, list) and all(map(_number, v)) for v in value):
                yield name, "; ".join(map(_value, value))  # a table the user entered: a spectrum, points
        else:
            if key.startswith(("min_fos", "endurance_fos", "factor_of_safety")) and _number(value) and value == 15:
                value = "15 or more"
            yield name, value


def _choices(data, key, choices):
    index = data.get(key)
    if type(index) is int and 0 <= index < len(choices):
        data[key] = choices[index]


def _records(title, records, keys):
    if not isinstance(records, list):
        return ""
    rows = [r for r in records if isinstance(r, dict)]
    keys = [k for k in keys if any(k in row for row in rows)]
    if not keys:
        return ""
    return f"<h3>{title}</h3>" + _table(([row.get(k) for k in keys] for row in rows),
                                       [_label(k) for k in keys])


def _joints(result):
    """Results of preloaded bolts and welds: the verdict, then one row for each."""
    out = ""
    for key, title in (("bolts", "Bolts"), ("welds", "Welds")):
        joint = result.get(key)
        if not isinstance(joint, dict):
            continue
        out += f"<h2>{title}</h2><p><strong>{escape(_value(joint.get('headline')))}</strong></p>"
        if joint.get("not_checked"):
            out += f"<p>Not checked: {escape(', '.join(joint['not_checked']))}.</p>"
        if key == "bolts":
            out += _records("Each bolt", joint.get("bolts"),
                            ("name", "size", "grade", "preload_n", "bolt_force_n", "bolt_stress_mpa", "proof_used",
                             "bending_stress_mpa", "used_with_bending", "head_pressure_mpa"))
            out += _records("Clamped faces", joint.get("clamped_faces"),
                            ("group", "clamp_tightened_n", "clamp_in_service_n", "clamp_kept",
                             "friction_needed_n", "friction_available_n", "slip_safety_factor"))
        else:
            out += _records("Each weld", joint.get("welds"),
                            ("name", "type", "leg_mm", "depth_mm", "length_mm", "weld_stress_mpa",
                             "weld_allowed_mpa", "used", "leg_needed_mm"))
            out += _records("Life of each weld", joint.get("welds"),
                            ("name", "crack", "stress_range_mpa", "fatigue_class_mpa", "cycles", "note"))
            out += _records("Metal beside the welds", joint.get("welds"),
                            ("name", "haz_yield_mpa", "beside_stress_mpa", "beside_safety_factor", "haz_basis"))
        for note in [*(joint.get("warnings") or []), *(joint.get("assumptions") or [])]:
            out += f"<p>{escape(_value(note))}</p>"
    return out


def _setup(study, kind, *, contact_proxy):
    data = dict(study)
    for key in ("type", "name", "id"):
        data.pop(key, None)
    flow = kind in {"flow", "thermal"}
    if not flow:
        data.pop("flow", None)
    elif isinstance(data.get("flow"), dict):
        cfg = data["flow"] = dict(data["flow"])
        _choices(cfg, "dir", ("+X", "-X", "+Y", "-Y", "+Z", "-Z"))
        _choices(cfg, "fluid", ("Air", "Water", "Custom"))
        _choices(cfg, "solver", ("LBM", "OpenFOAM"))
        _choices(cfg, "preset", ("Coarse", "Medium", "Fine", "Extra fine"))
        cfg.pop("roughness", None)
        if cfg.get("direction"):
            cfg.pop("dir", None)
        if not cfg.get("thermal"):
            for key in list(cfg):
                if key.startswith(("thermal", "wall_", "inlet_temp", "solid_", "power_")):
                    cfg.pop(key)
        elif cfg.get("thermal_type") == 1:
            for key in list(cfg):
                if key.startswith("wall_"):
                    cfg.pop(key)
        elif "wall_mode" in cfg:
            fields = ("wall_temp_c", "wall_flux_wm2", "wall_power_w")
            index = cfg.pop("wall_mode")
            for i, key in enumerate(fields):
                if i != index:
                    cfg.pop(key, None)
            cfg.pop("power_w", None)
            cfg.pop("solid_kappa", None)
        _choices(cfg, "thermal_type", ("Fluid", "Conjugate"))
    _choices(data, "criterion", ("von Mises", "Tresca", "Maximum normal stress"))
    if kind != "motion":
        data.pop("motion", None)
    if kind != "fatigue":
        data.pop("fatigue", None)
    if kind not in {"modal", "buckling", "freq_response"}:
        data.pop("n_modes", None)
    if not data.get("adapt_enabled"):
        for key in ("adapt_max_passes", "adapt_eta_target"):
            data.pop(key, None)
    if kind not in {"static", "contact"}:
        data.pop("criterion", None)
    if flow or kind == "motion" or contact_proxy:
        for key in list(data):
            if key.startswith(("mesh_", "advisor_", "adapt_")) or key in {"material", "learned_advisor"}:
                data.pop(key)
    if isinstance(data.get("adv"), dict):
        prefix = {"thermal_fea": "therm_", "freq_response": "fr_"}.get(kind)
        advanced = data.pop("adv")
        if prefix:
            data.update({k: v for k, v in advanced.items() if k.startswith(prefix)})
    _choices(data, "fr_dir", ("X", "Y", "Z", "X, then Y, then Z"))
    if data.get("excitation_dir"):
        data.pop("fr_dir", None)
    if any(isinstance(load, dict) and load.get("swings") for load in data.get("loads") or []):  # the supports rest
        for key in ("fr_dir", "fr_base_g", "excitation_dir", "base_accel_g"):
            data.pop(key, None)
    if not data.get("therm_transient"):
        for key in ("therm_cp", "therm_t_init_c", "therm_t_end_s", "therm_dt_s"):
            data.pop(key, None)
    for key in ("mesh_target_mm", "mesh_min_mm", "advisor_max_dof"):
        if data.get(key) == 0:
            data[key] = "Automatic"
    fixtures, loads = data.pop("fixtures", []), data.pop("loads", [])
    data.pop("joint_results", None)
    masses = data.pop("masses", None)
    out = _table(_rows(data)) + _records("Attached masses", masses, ("mass_g", "at", "size_mm"))
    if kind in {"static", "contact"} and not contact_proxy:
        out += _records("Bolts", data.get("bolts"),
                        ("size", "grade", "preload_n", "torque_nm", "tapped", "engagement_mm", "head", "nut"))
        out += _records("Welds", data.get("welds"),
                        ("type", "leg_mm", "depth_mm", "thickness_mm", "process", "filler_mpa", "haz_yield_mpa", "path"))
    if kind == "motion":
        out += _records("Drivers", data.get("motion", {}).get("drivers"),
                        ("mate_id", "start", "end", "unit"))
    if kind == "piping_network":
        out += _records("Pipe runs", data.get("network", {}).get("runs"),
                        ("id", "name", "length_mm", "id_mm", "roughness_mm"))
    if not flow and kind != "motion" and not contact_proxy:
        if fixtures:
            out += "<h3>Fixtures</h3>" + _table(enumerate(fixtures, 1), ("#", "Selection"))
        for index, load in enumerate(loads, 1):
            if not isinstance(load, dict):
                continue
            row = dict(load)
            faces = row.pop("faces", [])
            thermal = kind == "thermal_fea"
            if thermal:
                if "thermal_kind" in row:
                    row["type"] = "convection" if row.pop("thermal_kind") == 1 else "flux"
                for key in ("force", "vec", "vector", "pressure"):
                    row.pop(key, None)
                if row.get("type") == "convection":
                    row.pop("flux_w_m2", None)
                    row.pop("magnitude", None)
                else:
                    for key in ("t_amb_c", "h_w_m2k"):
                        row.pop(key, None)
                    if "magnitude" in row:
                        row["Flux (W/m²)"] = row.pop("magnitude")
            else:
                for key in ("thermal_kind", "flux_w_m2", "h_w_m2k", "t_amb_c"):
                    row.pop(key, None)
                for key in ("vec", "vector", "force"):
                    if key in row:
                        row["Force [X, Y, Z] (N)"] = row.pop(key)
                if row.get("type") == "pressure":
                    for key in ("magnitude", "pressure"):
                        if key in row:
                            row["Pressure (MPa)"] = row.pop(key)
            out += f"<h3>Load {index}</h3>" + _table(_rows(row))
            if faces:
                out += _table(enumerate(faces, 1), ("#", "Face selection"))
    return out or "<p>Setup parameters were not included in this snapshot.</p>"


def _accelerometers(result):
    """What each accelerometer reads, along each axis of the study."""
    sine, random = (result.get(k) if isinstance(result.get(k), dict) else {} for k in ("harmonic", "random"))
    shaking = result.get("shaking") if isinstance(result.get("shaking"), dict) else {}
    noise = random.get("axes") or [random]
    for i, place in enumerate(shaking.get("response_at") or []):
        for k, axis in enumerate(sine.get("axes") or [sine]):
            peak = (axis.get("at") or [])[i:i + 1] or [{}]
            level = (noise[k].get("at") or [])[i:i + 1] if k < len(noise) else []
            along = f", along {axis['name']}" if "name" in axis else ""
            yield (f"{i + 1}{along}", place.get("at_mm"), peak[0].get("peak_accel_g"), peak[0].get("peak_freq_hz"),
                   (level or [{}])[0].get("grms"))


def _ranges(ranges):
    """How far each number moves when the inputs are off as far as the user said."""
    if not isinstance(ranges, dict) or not ranges.get("results"):
        return ""
    entered = [f"{_label(k).lower()} {v:g} %" for k, v in (ranges.get("scatter_percent") or {}).items()]
    entered += [f"{d['name']} {d['tolerance']:g} mm" for d in ranges.get("dimensions") or []]
    rows, worst = [], ranges.get("together") or {}
    for r in ranges["results"]:
        name = r["label"] + (f" ({r['unit']})" if r.get("unit") else "")
        moves = ", ".join(f"{k} {low:+g} / {high:+g}" for k, (low, high) in r.get("percent_at_low_and_high", {}).items())
        numbers = [r["value"], *r["range"]]
        if "endless_above" in r:  # a life: it follows from the factor above it
            numbers = [f"Over {r['endless_above']:,.0f}" if v is None else v for v in numbers]
            moves = "Follows from the endless-life factor"
        rows.append((name, *numbers, moves, r.get("mesh_error_percent")))
    out = (f"<h2>How far the results can move</h2><p>With these inputs off by as much, up or down: {escape(', '.join(entered))}.</p>"
           + _table(rows, ("Result", "As entered", "Lowest", "Highest", "Moved by each input, low / high end (%)", "Mesh error (%)")))
    for r in ranges["results"]:
        both = r.get("percent_together")
        if both and r["result"] == worst.get("worst_for"):
            off = ", ".join(f"{k} {v:+g} %" for k, v in worst["inputs_percent"].items())
            out += (f"<p>Checked with all of them off at once ({escape(off)}): {escape(r['label'])} moves by {both['solved']:g} %. "
                    f"Adding up the single effects gives {both['added']:g} %.</p>")
    return out + f"<p>{escape(ranges['how'])}</p><p>Not varied: {escape(ranges['not_varied'])}</p>"


def _chart(plot):
    xs, ys = plot["x"], plot["y"]
    if (not isinstance(xs, list) or not isinstance(ys, list) or not xs or len(xs) != len(ys)
            or not all(_number(v) for values in (xs, ys) for v in values)):
        raise ValueError("Chart samples must be paired, finite numbers.")
    counts = plot["x_label"] == "Mode"  # nothing lies between two modes, so no line joins them
    a, b, c, d = min(xs), max(xs), 0 if counts else min(ys), max(ys)
    if not math.isfinite(b - a) or not math.isfinite(d - c):
        raise ValueError("Chart range too large.")
    coords = []
    for x, y in zip(xs, ys):
        px = 90 + 562 * ((x - a) / (b - a) if b > a else .5)
        py = 185 - 150 * ((y - c) / (d - c) if d > c else .5)
        coords.append((px, py))
    title, xl, yl = (escape(plot[k]) for k in ("title", "x_label", "y_label"))
    out = [f'<figure><figcaption>{title}</figcaption><svg viewBox="0 0 704 240" '
           f'role="img" aria-label="{title}"><text x="90" y="16">{yl}</text>']
    if counts:
        out.extend(f'<text x="{px:.1f}" y="205" text-anchor="middle">{x}</text>'
                   for i, (x, (px, _)) in enumerate(zip(xs, coords)) if i % (len(xs) // 13 + 1) == 0)
    for i in range(5):
        y = 185 - i * 37.5
        x = 90 + i * 140.5
        out.append(f'<path d="M90 {y}H652" stroke="#d6e0e5"/>')
        if d > c or i == 2:
            out.append(f'<text x="83" y="{y+4}" text-anchor="end">{c+(d-c)*i/4:.4g}</text>')
        if not counts and (b > a or i == 2):
            out.append(f'<text x="{x}" y="205" text-anchor="middle">{a+(b-a)*i/4:.4g}</text>')
    for line in ([[(x, 185), (x, y)] for x, y in coords] if counts else [coords]):
        points = " ".join(f"{x:.2f},{y:.2f}" for x, y in line)
        out.append(f'<polyline fill="none" stroke="#087770" stroke-width="2" points="{points}"/>')
    if len(coords) <= 60:
        out.extend(f'<circle cx="{x:.2f}" cy="{y:.2f}" r="3" fill="#087770"/>' for x, y in coords)
    out.append(f'<text x="371" y="231" text-anchor="middle">{xl}</text></svg></figure>')
    return "".join(out)


def result_plots(result):
    def plot(title, xl, yl, xs, ys):
        return dict(title=title, x_label=xl, y_label=yl, x=xs, y=ys)
    if result.get("freqs_hz"):
        freq = result["freqs_hz"]
        yield plot("Natural frequencies", "Mode", "Frequency (Hz)", list(range(1, len(freq) + 1)), freq)
    harmonic = result.get("harmonic", {})
    if isinstance(harmonic, dict) and harmonic.get("sweep_hz") and harmonic.get("accel_g"):
        yield plot("Harmonic response", "Frequency (Hz)", "Acceleration (g)",
                   harmonic["sweep_hz"], harmonic["accel_g"])
        for i, place in enumerate(harmonic.get("at") or [], 1):
            if place.get("accel_g"):
                yield plot(f"Accelerometer {i}", "Frequency (Hz)", "Acceleration (g)", harmonic["sweep_hz"], place["accel_g"])
    if result.get("drag_trace"):
        ys = result["drag_trace"]
        yield plot("Drag history", "Solver sample", "Drag (N)",
                   [1 + i * result.get("drag_stride", 1) for i in range(len(ys))], ys)
    driver = result.get("driver_samples")
    if driver:
        yield plot("Motion driver", "Sample", f"Position ({result.get('driver_unit', '')})",
                   list(range(1, len(driver) + 1)), driver)
    for key in ("s11_db", "s21_db"):
        if result.get("freq_ghz") and result.get(key):
            yield plot("Waveguide response", "Frequency (GHz)", _label(key),
                       result["freq_ghz"], result[key])
    for key in ("port1_v", "port2_v"):
        if result.get("t_ns") and result.get("ports", {}).get(key):
            yield plot("Port voltage", "Time (ns)", _label(key), result["t_ns"], result["ports"][key])
    history = result.get("history", {})
    if isinstance(history, dict) and history.get("iteration"):
        for key in ("objective_scaled", "volume_fraction", "max_constraint"):
            values = history.get(key)
            if values and all(_number(v) for v in values):
                yield plot("Optimization history", "Iteration", _label(key), history["iteration"], values)
    nodes = result.get("nodes")
    if isinstance(nodes, dict) and result.get("time_s"):
        for node, data in nodes.items():
            if isinstance(data, dict) and data.get("pressure_bar"):
                yield plot("Node " + node, "Time (s)", "Pressure (bar)",
                           result["time_s"], data["pressure_bar"])
    frames = result.get("frames")
    if isinstance(frames, list) and frames and all(isinstance(f, dict) and "t_s" in f for f in frames):
        peaks = [f.get("max_temp_c") if "max_temp_c" in f else max(f.get("temperature") or [None])
                 for f in frames]
        if all(_number(v) for v in peaks):
            yield plot("Temperature history", "Time (s)", "Maximum temperature (°C)",
                       [f["t_s"] for f in frames], peaks)
    adapt = result.get("adapt", {})
    for rows, x, y, title, xl in (
        (adapt.get("passes", []) if isinstance(adapt, dict) else [], "pass", "max_von_mises_mpa",
         "Stress by mesh pass", "Pass"),
        (result.get("modes"), "", "fc_ghz", "Waveguide modes", "Mode"),
        (result.get("modes"), "", "load_factor", "Buckling modes", "Mode"),
    ):
        if rows and all(isinstance(r, dict) and y in r and (not x or x in r) for r in rows):
            yield plot(title, xl, _label(y), [r[x] if x else i for i, r in enumerate(rows, 1)],
                       [r[y] for r in rows])


def validate_result(result):
    if not result or result.get("ok") is False or result.get("diverged") or result.get("converged") is False:
        raise ValueError("The solver reported a failed or unconverged run.")
    if (any(result.get(key) for key in ("partial", "stale", "error", "cancelled", "canceled"))
            or any(str(result.get(key, "")).lower() in {
                "failed", "cancelled", "canceled", "running", "queued", "pending", "stale", "partial"
            } for key in ("state", "status"))
            or not set(result).difference({"ok", "state", "status", "job_id", "study_id", "converged",
                                           "partial", "progress", "elapsed_s", "kind"})):
        raise ValueError("Supply a completed simulation result.")


def _review(study, result, kind, review):
    """What the result leaves out, and the review record when the caller wants one."""
    parts = []
    if kind in review_record.STRUCTURAL:
        parts.append("<h2>What is not known</h2><ul>")
        parts.extend(f"<li>{escape(line)}</li>" for line in review_record.not_known(study, result))
        parts.append("</ul>")
    if review is None:
        return "".join(parts)
    record, inputs, levels = review_record.rows(review_record.check(review))
    parts.append("<h2>Review record</h2>")
    parts.append("<p>For the reporting that NASA-STD-7009B asks for. Filled in by the people named here and not checked by "
                 "Chudware.</p>")
    build = (result.get("provenance") or {}).get("engine_build_id") if isinstance(result.get("provenance"), dict) else None
    parts.append(_table([*record, ("Build of the solver", build or "The saved result does not name it")]))
    if inputs:
        parts.append("<h3>Where the inputs come from</h3>" + _table(inputs, ("Input", "Value", "Source", "Scatter")))
    if levels:
        parts.append("<h3>Credibility, 0 to 4</h3>" + _table(levels, ("Factor", "Reached", "Needed", "Gap", "Reason")))
    return "".join(parts)


def _directions(layers, along=""):
    """The stress in cores and plies along their own directions and in facings that can wrinkle, beside what each takes."""
    if not layers:
        return ""
    says = layers.get("headline", "No strength was given, so it is not judged.")
    left = layers.get("not_checked")
    return (f"<h3>Cores, plies and facings{along}</h3><p>{escape(says)}</p>"
            + _records("Highest stress of each", layers.get("stresses"),
                       ("name", "stress_mpa", "strength_mpa", "fos", "at_mm"))
            + (f"<p>Not checked: {escape('; '.join(left))}.</p>" if left else ""))


def _build(params):
    study, result = params["study"], params["result"]
    if not isinstance(study, dict) or not isinstance(result, dict) or not result:
        raise ValueError("Supply a study and its solver result.")
    validate_result(result)
    if study.get("id") and result.get("study_id") and result["study_id"] != study["id"]:
        raise ValueError("The solver result belongs to a different study.")
    kind = {"fea_thermal": "thermal_fea", "fea_thermal_transient": "thermal_fea",
            "fea_frequency_response": "freq_response", "fea_adaptive": "static",
            "cfd_flow": "flow", "cfd_openfoam": "flow"}.get(study["type"],
                                                            study["type"].removeprefix("fea_"))
    name = escape(study.get("name") or _label(kind))
    stamp = datetime.now(timezone.utc).strftime("%Y-%m-%d %H:%M UTC")
    parts = [f'<!doctype html><html lang="en"><head><meta charset="utf-8">'
             '<meta name="viewport" content="width=device-width, initial-scale=1">'
             f'<title>{name} — Simulation report</title><style>{_STYLE}</style></head><body>',
             f'<header><strong>CHUDWARE &nbsp; / &nbsp; SIMULATION REPORT</strong><h1>{name}</h1>'
             f'<small>{escape(_label(kind))} &nbsp; · &nbsp; {escape(str(study.get("id", "")))}'
             f' &nbsp; · &nbsp; Generated {stamp}</small></header>']
    for key in ("banner", "reynolds_note", "warnings", "solver_notes"):
        if result.get(key):
            parts.append(f"<aside>{escape(_value(result[key]))}</aside>")
    # Only the two-block CalculiX run produces this paired reaction audit.
    # Geometry-based contact studies use the same study type and retain their actual loads.
    contact_proxy = kind == "contact" and {"applied_load_n", "base_reaction_n"} <= result.keys()
    if contact_proxy:
        parts.append("<aside>This contact study uses the two-block proxy model.</aside>")
    data = {k: v for k, v in result.items() if k not in {"bolts", "welds", "directional"}}
    summary = data.pop("summary", {})
    ranges = _ranges(data.pop("ranges", None))
    shaking = data.pop("shaking", None) or {}
    parts.append("<h2>Results</h2>")
    # Along several axes each has its own tables. A block without axes is that of the one direction.
    for axis, key, title in [(axis, key, title) for axis in (shaking.get("axes") or [shaking]) for key, title in (
            ("sine", "Steady vibration"), ("random", "Random vibration, three times the root mean square"),
            ("shock", "Shock, every mode at its peak at the same moment"))]:
        if axis.get(key):
            names = {"accel_g": "fr_base_g", **({"levels": "shock_levels", "q": "shock_q"} if key == "shock" else {})}
            block = {names.get(k, k): v for k, v in axis[key].items()}
            if key == "sine" and "life_s" in block:
                block["Cracks after, at the worst frequency (s)"] = block.pop("life_s")
            along = f", along {escape(str(axis['name']))}" if "name" in axis else ""
            layers = block.pop("directional", None)
            parts.append(f"<h3>{title}{along}</h3>" + _table(_rows(block)) + _directions(layers, along))
    readings = list(_accelerometers(result))
    if readings:
        parts.append("<h3>Accelerometers</h3>" + _table(readings, (
            "Place", "At [X, Y, Z] (mm)", "Peak (g)", "Frequency of the peak (Hz)", "Random, root mean square (g)")))
    if shaking.get("life"):
        life = shaking["life"]
        rows = {"Life over all of it": life.get("life_factor"), "Share of the life it takes": life.get("used"),
                **{f"Share of the {name}": share for name, share in life.get("used_by", {}).items()},
                **{f"Share along {axis['name']}": share for axis, share in zip(shaking.get("axes") or [], life.get("used_by_axis") or [])},
                **({"Share of other tests": life["used_before"]} if "used_before" in life else {}),
                "Weakest": life.get("of"), "Near [X, Y, Z] (mm)": life.get("at_mm")}
        parts.append("<h3>All shaking together</h3>" + _table(_rows(rows)))
    if any(shaking.get(k) for k in ("sine", "random", "shock")):
        loaded = any("peak_parts_mpa" in (shaking.get(k) or {}) for k in ("sine", "random", "shock"))
        counted = ("alone, without the part's own weight and the pull of bolts" if not loaded
                   else "together with that of the steady load" if not result.get("bolts")
                   else "together with that of the tightened bolts and any steady load. What a bolt presses together under "
                        "its head and nut is left out")
        parts.append(f"<p>Stress while the supports shake, {counted}. Movement is that of the shaking, "
                     "relative to the supports. The endless-life factor is for a machined surface. Below 1 the part cracks "
                     "after some time.</p>")
    if isinstance(summary, dict):
        parts.append(_table(_rows(summary)))
        scope = summary or result
        reduction = str(scope.get("max_von_mises_reduction"))
        if (reduction == "node_averaged_excluding_fixture_ring2"
                or scope.get("summary_nodes_excluded", 0) > 0):
            welds = " and the strip under each weld bead" if "weld" in reduction else ""
            at_fixture = (" The stress at the fixed face is read from the field outside those rings."
                          if reduction.endswith("_plus_fixed_face") else "")
            parts.append(f"<p>The reported peak excludes two element rings beside ideal fixtures{welds}."
                         f"{at_fixture} The unfiltered peak includes those nodes and can be mesh-sensitive.</p>")
    elif summary:
        parts.append(f"<p>{escape(_value(summary))}</p>")
    parts.append(_directions(result.get("directional")))
    if "temperature" in (data.get("scalar_fields") or []):
        for key in ("min", "max"):
            if "cp_" + key in data:
                data[key + "_surface_temp_c"] = data.pop("cp_" + key)
    listed = {"mesh_error_percent"} if isinstance(data.get("mesh_error_percent"), list) else set()  # beside each mode
    joint = data.get("joint") if isinstance(data.get("joint"), dict) else {}
    joined = joint.get("joined_hz")
    if joined:
        data = {**data, "joint": {k: v for k, v in joint.items() if k != "joined_hz"}}
    parts.append(_table(_rows({k: v for k, v in data.items() if k not in listed})))
    parts.append(_records("Nodal peaks", result.get("hot_spots"),
                          ("node", "location_mm", "von_mises_mpa", "factor_of_safety", "included_in_summary")))
    parts.append(_records("Modes", result.get("modes"), ("mode", "load_factor", "fc_ghz", "kc_per_m")))
    parts.append(_records("Network links", result.get("links"),
                          ("id", "flow_m3h", "mass_flow_kg_s", "velocity_mps", "dp_pa", "reynolds")))
    parts.append(_records("Components", result.get("components"),
                          ("ref", "refdes", "name", "power_w", "temp_c", "temperature_c")))
    if isinstance(result.get("adapt"), dict):
        parts.append(_records("Mesh refinement", result["adapt"].get("passes"),
                              ("pass", "n_elems", "max_von_mises_mpa", "max_disp_mm", "global_eta",
                               "note")))
    if result.get("freqs_hz"):
        errors = result.get("mesh_error_percent")
        errors = errors if isinstance(errors, list) and len(errors) == len(result["freqs_hz"]) else None
        parts.append("<h3>Frequencies</h3>")
        joined = joined if isinstance(joined, list) and len(joined) == len(result["freqs_hz"]) else None
        columns = [c for c in (errors, joined) if c]
        parts.append(_table(([i, hz, *(c[i - 1] for c in columns)] for i, hz in enumerate(result["freqs_hz"], 1)),
                            ("Mode", "Frequency (Hz)", *(["Too high by about (%)"] if errors else []),
                             *(["With the bolted faces joined all over (Hz)"] if joined else []))))
        if joined:
            parts.append("<p>The bolts press flat faces together only around them. Real faces also touch elsewhere, so the "
                         "frequencies of the real joint lie between the two.</p>")
    parts.append(_joints(result))
    probes = params.get("probes") or []
    if probes:
        keys = list(dict.fromkeys(k for p in probes for k in p.keys()))
        parts.append("<h2>Probe readings</h2>")
        parts.append(_table(([p.get(k) for k in keys] for p in probes), keys))
    plots = [*result_plots(result), *(params.get("plots") or [])]
    if plots:
        parts.append("<h2>Plots</h2>")
        parts.extend(_chart(plot) for plot in plots)
    parts.append("<h2>Study setup</h2>")
    parts.append(_setup(study, kind, contact_proxy=contact_proxy))
    parts.append(ranges)
    parts.append(_review(study, result, kind, params.get("review")))
    parts.append("<footer>Review geometry, loads, constraints, model assumptions and convergence "
                 "before using these results for design decisions.</footer></body></html>")
    return "".join(parts)


def render(params: dict) -> dict:
    """Format a snapshot for the desktop or a headless caller. Never open a supplied path."""
    try:
        return {"ok": True, "html": _build(params)}
    except (KeyError, TypeError, ValueError, AttributeError, OverflowError) as exc:
        return {"ok": False, "error": f"Invalid simulation report data ({exc})."}

