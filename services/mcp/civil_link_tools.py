"""Civil buried/support checks and evidence handoffs persisted in ``civil_site`` studies.

Input geometry is civil SI metres, except native ``aicad.piping/1`` polylines
which remain in mm. Material and geotechnical design properties are caller inputs;
these screening calculations do not invent a code allowable or soil capacity.
"""
from __future__ import annotations

import copy
import math
from typing import Optional, Union

from services.civil import buried, piping_link, planning, schema, supports, terrain
from services.civil.checks import withhold
from services.civil.errors import CivilError
from services.mcp import civil_common as cc, core_bridge as cb

_JSON = Union[str, dict, None]
_G = 9.80665


def _object(value, label):
    obj = cc.as_obj(value)
    if not isinstance(obj, dict):
        raise CivilError("bad_argument", f"{label} must be a JSON object")
    return obj


def _required(obj, key):
    if obj.get(key) is None:
        raise CivilError("missing_input", f"Supply {key}", field=key)
    return obj[key]


def _number(value, label, *, positive=False):
    if (isinstance(value, bool) or not isinstance(value, (int, float))
            or not math.isfinite(value) or (positive and value <= 0)):
        raise CivilError("invalid_input", f"{label} must be a finite {'positive ' if positive else ''}number")
    return float(value)


def _saved(entry, key, result, target, next_actions):
    cc.store_result(entry, key, result)
    return {**result, **cc.persist(target, entry), "next_actions": next_actions}


def _combined(method, parts, **fields):
    return {"ok": True, **fields,
            "checks": [row for result in parts.values() for row in result.get("checks", [])],
            "warnings": list(dict.fromkeys(w for r in parts.values() for w in r.get("warnings", []))),
            "assumptions": list(dict.fromkeys(a for r in parts.values() for a in r.get("assumptions", []))),
            "method": {"name": method, "components": {k: v["method"] for k, v in parts.items()}},
            **parts}


_BURIED_INPUTS = {
    "cover_m", "od_m", "diameter_m", "station_fraction", "gamma_kn_m3", "trench_width_m", "ku_prime", "marston_load",
    "wheel_load_kn", "contact_w_m", "contact_l_m", "impact_factor", "distribution", "lldf",
    "ring_stiffness_kpa", "ring_ei_kn_m", "e_prime_kpa", "soil_class", "compaction", "saturated", "method",
    "deflection_lag_factor", "bedding_constant", "time_lag_factor", "design_factor", "material", "criteria",
    "gw_depth_m", "hw_m", "vacuum_kpa", "applied_pressure_kpa", "gamma_water_kn_m3", "buckling_fs",
    "wall_m", "modulus_gpa", "wall_area_mm2_per_mm", "allowable_wall_stress_mpa", "allowable_strain_pct",
    "internal_pressure_kpa", "laying_condition",
    "empty_weight_kn_m", "gamma_dry_kn_m3", "gamma_sat_kn_m3", "fs_required"}
_RESTRAINED = {"od_m", "cover_m", "gamma_kn_m3", "pipe_weight_kn_m", "contents_weight_kn_m", "cohesion_kpa",
               "friction_angle_rad", "adhesion_factor", "friction_angle_factor", "bearing_reduction_factor", "fs",
               "polyethylene_encased"}
_AXLE_GAUGE_M = 1.829  # AASHTO design truck: 6 ft between the wheel lines of one axle.


def _ring_agreement(stiffness, ei, diameter):
    """ring_stiffness_kpa is EI/r3; the pipe-stiffness test value F/dy is 6.7 times that."""
    implied = _number(ei, "ring_ei_kn_m", positive=True)/(_number(diameter, "diameter_m", positive=True)/2)**3
    if not 0.75 <= _number(stiffness, "ring_stiffness_kpa")/implied <= 1.33:
        raise CivilError("inconsistent_ring_stiffness",
                         f"ring_stiffness_kpa is EI/r^3, and ring_ei_kn_m with this diameter gives {implied:.4g} kPa. "
                         "A parallel-plate pipe stiffness (F/dy, e.g. PS 46 psi) is 6.7 times EI/r^3: divide it by 6.7.",
                         ring_stiffness_kpa=stiffness, implied_ring_stiffness_kpa=implied)


def _cover_range(sampler, points, lengths, total, z1, z2, crown_offset):
    """Smallest and largest cover over the plan length, sampled every metre or 1/500 of the reach."""
    step = max(1.0, total/500)
    rows, missing, travelled = [], False, 0.0
    for a, b, length in zip(points, points[1:], lengths):
        count = max(1, math.ceil(length/step))
        for i in range(count+1):
            f = i/count
            fraction = (travelled+f*length)/total
            ground = sampler(a[0]+f*(b[0]-a[0]), a[1]+f*(b[1]-a[1]))
            if ground is None:
                missing = True
            else:
                rows.append((ground-(z1+fraction*(z2-z1)+crown_offset), fraction))
        travelled += length
    low, high = min(rows), max(rows)
    return {"cover_min_m": low[0], "cover_min_station_fraction": low[1], "cover_max_m": high[0],
            "cover_max_station_fraction": high[1], "reach_fully_sampled": not missing}


def _governing(results):
    """One row per check: a failure first, then not checked, then the pass closest to its limit."""
    def severity(item):
        row = item[0]
        if row["pass"] is not True:
            return (0 if row["pass"] is False else 1, 0.0)
        if row["value"] is None or not row["limit"]:
            return (3, 0.0)
        ratio = row["value"]/row["limit"]
        return (2, ratio if row["check"] == "flotation" else -ratio)
    rows = {}
    for result, label in results:
        for row in result["checks"]:
            rows.setdefault(row["check"], []).append(({**row, "cover_m": result["cover_m"], "location": label}, label))
    return [min(group, key=severity)[0] for group in rows.values()]


def _conduit_cover(model, inputs, conduit_id, network_id, surface_id):
    if not all((conduit_id, network_id, surface_id)):
        raise CivilError("cover_references_required", "Supply conduit_id, network_id and surface_id together")
    net = schema.find(model, "gravity_networks", network_id)
    conduit = next((p for p in net["conduits"] if p["id"] == conduit_id), None)
    if conduit is None:
        raise CivilError("not_found", collection="conduits", id=conduit_id)
    if conduit.get("shape") != "circular":
        raise CivilError("unsupported_conduit_shape", "Buried ring checks require a circular conduit")
    nodes = {n["id"]: n for n in net["nodes"]}
    start, end = nodes[conduit["from"]], nodes[conduit["to"]]
    points = [[start["x"], start["y"]], *conduit.get("vertices", []), [end["x"], end["y"]]]
    lengths = [math.dist(a, b) for a, b in zip(points, points[1:])]
    total = sum(lengths)
    if total <= 0:
        raise CivilError("invalid_input", "Conduit plan length must be positive")
    fraction = _number(0.5 if inputs.get("station_fraction") is None else inputs["station_fraction"], "station_fraction")
    if not 0 <= fraction <= 1:
        raise CivilError("invalid_input", "station_fraction must be in [0,1]")
    remaining = fraction * total
    for a, b, length in zip(points, points[1:], lengths):
        if length > 0 and remaining <= length:
            xy = [x + (y-x)*remaining/length for x, y in zip(a, b)]
            break
        remaining -= length
    else:
        xy = points[-1]
    z1 = conduit.get("inlet_invert")
    z2 = conduit.get("outlet_invert")
    z1 = _number(start.get("invert") if z1 is None else z1, "inlet_invert")
    z2 = _number(end.get("invert") if z2 is None else z2, "outlet_invert")
    invert = z1 + fraction*(z2-z1)
    diameter = conduit["diameter"]
    od = inputs.get("od_m")
    if od is None:
        od = conduit.get("outer_diameter_m")
    if od is None:
        raise CivilError("outside_diameter_required", "Supply inputs.od_m or the conduit's outer_diameter_m; "
                         "the model diameter is the inside diameter", conduit_id=conduit_id, inside_diameter_m=diameter)
    od = _number(od, "od_m", positive=True)
    if od <= diameter:
        raise CivilError("invalid_input", "od_m must exceed the conduit's inside diameter", od_m=od, inside_diameter_m=diameter)
    sampler = terrain.surface_sampler(schema.find(model, "surfaces", surface_id))
    ground = sampler(*xy)
    if ground is None:
        raise CivilError("outside_surface", "Conduit sample is outside the surface TIN", xy=xy)
    crown = invert + (diameter+od)/2  # outside top: inside diameter plus one wall
    inputs["cover_m"] = ground-crown
    inputs["od_m"] = od
    return {"surface_id": surface_id, "network_id": network_id, "conduit_id": conduit_id,
            "station_fraction": fraction, "xy_m": xy, "ground_elevation_m": ground,
            "invert_elevation_m": invert, "crown_elevation_m": crown, "cover_m": ground-crown,
            **_cover_range(sampler, points, lengths, total, z1, z2, (diameter+od)/2)}


def _piping_doc(piping, network=None, target=None):
    # The resolver only reads the piping session: civil analysis must not change
    # the active plant network or its saved results.
    from services.mcp.piping_tools import _resolve_piping
    doc, name, refusal = _resolve_piping(piping, network)
    if refusal and target and refusal.get("reason") in {"no_piping", "unknown_network"}:
        wanted = network or (piping.strip() if isinstance(piping, str) else None)
        records = [s for s in cc.studies(target) if s.get("type") == "piping_network"
                   and isinstance((s.get("params") or {}).get("piping"), dict)]
        matches = [s for s in records if s.get("name") == wanted] if wanted else records
        if not matches:
            raise CivilError("network_not_found" if wanted and records else "no_piping_network",
                             "No matching saved piping network", networks=[s.get("name") for s in records])
        if len(matches) != 1:
            raise CivilError("network_ambiguous", "Select a saved piping network by name",
                             networks=[s.get("name") for s in matches])
        return matches[0]["params"]["piping"], matches[0].get("name")
    if refusal:
        raise CivilError(refusal["reason"], refusal.get("hint"),
                         **{k: v for k, v in refusal.items() if k not in {"ok", "reason", "hint"}})
    return doc, name


def _water_node(entry, network_id, node_id):
    result = entry.get("results", {}).get("water")
    if not isinstance(result, dict):
        raise CivilError("no_water_result", "Run civil_water_solve before deriving thrust pressure")
    network_id = network_id or result.get("network_id")
    if network_id is None:
        networks = entry["model"]["water_networks"]
        if len(networks) != 1:
            raise CivilError("network_id_required", "Select the water network")
        network_id = networks[0]["id"]
    if result.get("network_id", network_id) != network_id:
        raise CivilError("water_result_network_mismatch", "Stored water result belongs to another network")
    if result.get("converged") is not True:
        raise CivilError("civil_solver_failed", "Thrust pressure requires a converged water result")
    network = schema.find(entry["model"], "water_networks", network_id)
    node = next((n for n in network["junctions"] if n["id"] == node_id), None)
    if node is None:
        raise CivilError("not_found", collection="junctions", id=node_id)
    steps = result.get("timesteps") or []
    heads = [((step.get("nodes") or {}).get(node_id) or {}).get("head_m") for step in steps]
    if not heads or any(head is None for head in heads):
        raise CivilError("water_node_not_found", "Node is absent from the stored water result", node_id=node_id)
    rho = _number(result.get("density_kgm3", 1000.0), "density_kgm3", positive=True)
    head = max(_number(value, "head_m") for value in heads)
    timestep, elevation = heads.index(head), _number(node.get("elevation"), "elevation")
    return rho*_G*(head-elevation)/1000, network, {
        "network_id": network_id, "node_id": node_id, "timestep": timestep, "t_s": steps[timestep].get("t_s"),
        "head_m": head, "elevation_m": elevation, "density_kgm3": rho}


def _check_rows(result):
    if not isinstance(result, dict):
        return []
    if result.get("converged") is False:
        return withhold(_check_rows({k: v for k, v in result.items() if k != "converged"}),
                        "Not checked: the analysis did not converge.")
    if isinstance(result.get("checks"), list):
        return result["checks"]
    rows = []
    for key, value in result.items():
        if key == "simhandoff":
            continue  # Cross-solver agreement checks are not civil criterion rows.
        if isinstance(value, dict):
            rows.extend(_check_rows(value))
        elif isinstance(value, list):
            for item in value:
                rows.extend(_check_rows(item))
    return rows


def register_civil_link_tools(mcp) -> None:
    """Register civil structural screening and cross-domain evidence tools."""

    @mcp.tool()
    def civil_buried_pipe_check(inputs: Union[str, dict], conduit_id: Optional[str] = None,
                                network_id: Optional[str] = None, surface_id: Optional[str] = None,
                                site: _JSON = None, doc_id: Optional[str] = None) -> str:
        """Check buried pipe earth/live loads, Iowa deflection, buckling and flotation.

        UNITS: SI m, kPa, kN/m, kN/m3; inputs is an object with cover_m, od_m,
        gamma_kn_m3, wheel_load_kn, contact_w_m, contact_l_m, impact_factor,
        ring_stiffness_kpa, ring_ei_kn_m, e_prime_kpa (or soil_class/compaction),
        empty_weight_kn_m, gamma_dry_kn_m3, gamma_sat_kn_m3, fs_required (flotation).
        gw_depth_m (or hw_m, water height above the crown): without either, groundwater is
        assumed at the ground surface. Buckling is checked against the earth, groundwater and
        wheel pressure computed here plus optional vacuum_kpa and applied_pressure_kpa
        (any FURTHER external pressure; do not repeat the soil load in it).
        Optional diameter_m, trench_width_m/ku_prime/marston_load (flexible default),
        distribution/lldf, buckling_fs (2.5, or 3.0 when cover <= 2 OD),
        and Iowa factors/method/material/criteria use the buried engine's names.
        Without material+criteria the deflection row has pass null (not checked).
        ring_stiffness_kpa is EI/r^3 (r = diameter_m/2), NOT the parallel-plate pipe stiffness;
        it must agree with ring_ei_kn_m. One wheel is assumed: heed the overlap warning.
        Wall stress and strain need wall_m, modulus_gpa and allowable_wall_stress_mpa /
        allowable_strain_pct (optional internal_pressure_kpa, wall_area_mm2_per_mm for profile
        walls); ductile iron takes laying_condition 1-5 and wall_m net of service allowance and
        casting tolerance. Without them those rows have pass null.
        With conduit/network/surface IDs, od_m or the conduit's outer_diameter_m is required.
        The whole reach is checked, at its least and greatest cover: checks holds the worst row
        of each kind with its cover_m, other_cover the second set. station_fraction (0-1 of plan
        length) checks one station instead.
        Returns component calculations, check rows and selected crown pressure;
        persists results.buried in civil_site when doc_id is supplied.
        Refuses missing_input, unknown_input, inconsistent_ring_stiffness, outside_surface, invalid_input and engine-named
        incompatible soil/load-basis cases; no implicit truck or soil allowable.
        next_actions: civil_fea_handoff, civil_requirement_evidence.
        """
        def work():
            target = cc.target_doc(doc_id)
            entry = cc.resolve_site(site, target)
            data = copy.deepcopy(_object(inputs, "inputs"))
            schema.refuse_unknown(data, _BURIED_INPUTS, "inputs")
            cover_source = None
            if any((conduit_id, network_id, surface_id)):
                cover_source = _conduit_cover(entry["model"], data, conduit_id, network_id, surface_id)
                if data.get("station_fraction") is None:
                    if not cover_source["reach_fully_sampled"]:
                        raise CivilError("outside_surface", "Part of this conduit is outside the surface, so its cover cannot be checked; "
                                         "supply station_fraction to check one station", conduit_id=conduit_id)
                    low, high = cover_source["cover_min_m"], cover_source["cover_max_m"]
                    if low <= 0:
                        raise CivilError("pipe_above_ground", f"The pipe crown is {-low:.3f} m above the surface at station fraction "
                                         f"{cover_source['cover_min_station_fraction']:.3f}", **cover_source)
                    results = [(check({**data, "cover_m": low}, cover_source, entry), "least cover on the reach"),
                               (check({**data, "cover_m": high}, cover_source, entry), "greatest cover on the reach")]
                    (first, _), (second, _) = results
                    heavier, other = (first, second) if first["pressure_kpa"] >= second["pressure_kpa"] else (second, first)
                    result = {**heavier, "checks": _governing(results),
                              "warnings": list(dict.fromkeys(first["warnings"]+second["warnings"])),
                              "other_cover": {k: other[k] for k in ("cover_m", "pressure_kpa", "checks", "earth", "live", "deflection",
                                                                    "external_pressure", "buckling", "wall", "flotation")}}
                    result["assumptions"].append(f"Checked at the least ({low:.3f} m) and greatest ({high:.3f} m) cover on the reach, sampled every "
                                                 "metre or 1/500 of its length. pressure_kpa is the larger crown pressure of the two.")
                    return _saved(entry, "buried", result, target, next_actions)
            return _saved(entry, "buried", check(data, cover_source, entry), target, next_actions)

        next_actions = ["civil_fea_handoff(source='buried')", "civil_requirement_evidence(source_key='buried', requirement_ids_by_check=...)"]

        def check(data, cover_source, entry):
            cover, od = _required(data, "cover_m"), _required(data, "od_m")
            gamma = _required(data, "gamma_kn_m3")
            basis = "marston" if data.get("trench_width_m") is not None else "prism"
            if basis == "marston":
                earth = buried.marston_trench_load(gamma, cover, data["trench_width_m"], od,
                                                   data.get("ku_prime", 0.13))
                selection = data.get("marston_load", "flexible")
                if selection not in {"flexible", "rigid"}:
                    raise CivilError("invalid_input", "marston_load must be flexible or rigid")
                earth_pressure = earth[f"{selection}_pressure_kpa"]
            else:
                earth = buried.prism_load(gamma, cover, od)
                earth_pressure = earth["pressure_kpa"]
                selection = "prism"
            live = buried.live_load_pressure(
                _required(data, "wheel_load_kn"), _required(data, "contact_w_m"),
                _required(data, "contact_l_m"), cover, _required(data, "impact_factor"),
                data.get("distribution", "aashto_lldf_1.15"), lldf=data.get("lldf", 1.15))
            iowa_keys = ("e_prime_kpa", "soil_class", "compaction", "saturated", "deflection_lag_factor",
                         "bedding_constant", "time_lag_factor", "design_factor", "material", "criteria")
            iowa_args = {k: data[k] for k in iowa_keys if k in data}
            if "criteria" in iowa_args:
                iowa_args["criteria"] = cc.as_obj(iowa_args["criteria"])
            diameter = data.get("diameter_m", od)
            _ring_agreement(_required(data, "ring_stiffness_kpa"), _required(data, "ring_ei_kn_m"), diameter)
            deflection = buried.iowa_deflection(
                earth_pressure, live["pressure_kpa"], _required(data, "ring_stiffness_kpa"), diameter,
                method=data.get("method", "modified_iowa"), earth_load_basis=basis, **iowa_args)
            gw, hw, notes = data.get("gw_depth_m"), data.get("hw_m"), []
            width = data["contact_w_m"]+data.get("lldf", 1.15)*cover
            if live["pressure_kpa"] and width > _AXLE_GAUGE_M:
                ratio = 2*width/(width+_AXLE_GAUGE_M)
                notes.append(f"One wheel only. At {cover:.2f} m cover the loads of the two wheels of a truck axle, 1.83 m apart, overlap: "
                             f"the axle gives about {ratio:.2f} times this wheel pressure. For the axle, double wheel_load_kn "
                             "and add 1.83 m to contact_w_m; axles closer than the load spread add up in the same way.")
            if data.get("method", "modified_iowa") == "modified_iowa" and "deflection_lag_factor" not in data:
                notes.append("Deflection uses a lag factor of 1.0, so no growth with time is added"
                             + ("; that is too low for a Marston trench load, which needs an explicit deflection_lag_factor." if basis == "marston" else
                                ", which relies on the full prism load being used."))
            if gw is None:
                gw = 0.0 if hw is None else max(0.0, cover-_number(hw, "hw_m"))
                if hw is None:
                    notes.append("No groundwater depth was given: groundwater is assumed at the ground surface.")
            above_crown = max(0.0, cover-_number(gw, "gw_depth_m"))
            hw = above_crown if hw is None else _number(hw, "hw_m")
            if hw < above_crown-1e-9:
                notes.append(f"hw_m={hw:g} m is less than gw_depth_m implies; {above_crown:g} m is used.")
                hw = above_crown
            external = buried.buckling_pressure(
                earth_pressure, live["pressure_kpa"], cover, hw,
                vacuum_kpa=data.get("vacuum_kpa", 0.0), additional_kpa=data.get("applied_pressure_kpa", 0.0),
                gamma_water_kn_m3=data.get("gamma_water_kn_m3", _G))
            usual_fs = buried.default_buckling_fs(od, cover)
            buckling_fs = data.get("buckling_fs", usual_fs)
            buckling = buried.ring_buckling(diameter, _required(data, "ring_ei_kn_m"),
                                            deflection["e_prime_kpa"], cover, hw,
                                            external["total_kpa"], fs=buckling_fs,
                                            deflection_pct=deflection["deflection_pct"])
            wall = buried.wall_stress(
                external["total_kpa"], od, deflection["deflection_pct"], wall_m=data.get("wall_m"),
                modulus_gpa=data.get("modulus_gpa"), wall_area_mm2_per_mm=data.get("wall_area_mm2_per_mm"),
                allowable_stress_mpa=data.get("allowable_wall_stress_mpa"), allowable_strain_pct=data.get("allowable_strain_pct"),
                internal_pressure_kpa=data.get("internal_pressure_kpa", 0.0), laying_condition=data.get("laying_condition"))
            if buckling_fs < usual_fs:
                buckling["warnings"].append(f"buckling_fs {buckling_fs:g} is below the usual {usual_fs:g} for this cover (NEH 636 chapter 52).")
            flotation = buried.flotation(od, _required(data, "empty_weight_kn_m"), cover, gw,
                                         _required(data, "gamma_dry_kn_m3"), _required(data, "gamma_sat_kn_m3"),
                                         _required(data, "fs_required"),
                                         gamma_water_kn_m3=data.get("gamma_water_kn_m3", _G))
            result = _combined("Buried pipe screening", {"earth": earth, "live": live,
                               "deflection": deflection, "external_pressure": external,
                               "buckling": buckling, "wall": wall, "flotation": flotation},
                               inputs=data, cover_m=cover, cover_source=cover_source,
                               earth_load_basis=basis, selected_earth_load=selection,
                               pressure_kpa=earth_pressure+live["pressure_kpa"])
            result["warnings"] += notes
            result["warnings"].append("Not checked: joints, longitudinal bending, internal pressure rating and handling loads.")
            result["assumptions"].append("FEA crown pressure is selected earth plus live pressure; buckling uses external_pressure.total_kpa, which adds groundwater, vacuum and any further applied pressure.")
            if cover_source and data.get("station_fraction") is not None:
                result["warnings"].append(f"Checked at one station only. Cover on this reach runs from {cover_source['cover_min_m']:.2f} to "
                                          f"{cover_source['cover_max_m']:.2f} m; leave out station_fraction to check both ends of that range.")
            return result
        return cc.run_tool(work)

    @mcp.tool()
    def civil_thrust_restraint(pressure_kpa: Optional[float] = None,
                               fitting: Union[str, dict] = "bend", angle_deg: Optional[float] = None,
                               diameter_m: Optional[float] = None, network_id: Optional[str] = None,
                               node_id: Optional[str] = None, bearing_kpa: Optional[float] = None,
                               restrained: _JSON = None, site: _JSON = None,
                               doc_id: Optional[str] = None,
                               outside_diameter_m: Optional[float] = None) -> str:
        """Compute hydrostatic fitting thrust, optional bearing block and restrained legs.

        UNITS: m, kPa, kN; angle_deg is degrees; restrained friction_angle_rad is radians.
        Omitted pressure uses the highest stored converged water head at node_id over all timesteps:
        p=rho*g*(head-elevation)/1000 kPa (freshwater rho=1000 unless stored).
        Thrust acts over the pipe's OUTSIDE diameter (DIPRA Table 2): give outside_diameter_m
        (tee: the branch), restrained.od_m, or one outer_diameter_m on the pipes at node_id.
        diameter_m is the bore, kept for the record only; it never sets the thrust area.
        fitting is bend|tee|dead_end|reducer, or {kind, direction:[unit global XYZ],
        area2_m2/outside_diameter2_m (reducer), block:{depth_m,height_max_m,fs,od_m}}. Direction
        is REQUIRED for a later thrust FEA handoff; scalar angles cannot imply it.
        bearing_kpa requires fitting.block geometry; no soil capacity is invented.
        restrained supplies DIPRA inputs: od_m, cover_m, gamma_kn_m3,
        pipe_weight_kn_m, contents_weight_kn_m, cohesion_kpa, friction_angle_rad,
        adhesion_factor, friction_angle_factor, bearing_reduction_factor, optional
        fs/polyethylene_encased; applies only to horizontal bends.
        Returns thrust_kn, optional force_vector_n/block/restraint; persists
        results.thrust in civil_site with doc_id. Refuses no_water_result,
        civil_solver_failed, unknown_input, outside_diameter_required, block_geometry_required and engine reasons.
        next_actions: civil_fea_handoff (then run_fea_static).
        """
        def work():
            target = cc.target_doc(doc_id)
            entry = cc.resolve_site(site, target)
            spec = {"kind": fitting} if isinstance(fitting, str) and not fitting.strip().startswith("{") else _object(fitting, "fitting")
            schema.refuse_unknown(spec, {"kind", "direction", "area2_m2", "outside_diameter2_m", "diameter2_m", "block"}, "fitting")
            block = None if spec.get("block") is None else _object(spec["block"], "fitting.block")
            if block is not None:
                schema.refuse_unknown(block, {"depth_m", "height_max_m", "fs", "od_m"}, "fitting.block")
            kind = spec.get("kind", "bend")
            pressure, network, source = pressure_kpa, None, None
            if pressure is None:
                pressure, network, source = _water_node(entry, network_id, node_id)
            elif network_id:
                network = schema.find(entry["model"], "water_networks", network_id)
            legs = None if restrained is None else _object(restrained, "restrained")
            if legs is not None:
                schema.refuse_unknown(legs, _RESTRAINED, "restrained")
            incident = [p for p in network["pipes"] if node_id in (p["from"], p["to"])] if network is not None and node_id else []
            bore = None if diameter_m is None else _number(diameter_m, "diameter_m", positive=True)
            if bore is None and len({p["diameter"] for p in incident}) == 1:
                bore = incident[0]["diameter"]
            od = outside_diameter_m
            if od is None and legs:
                od = legs.get("od_m")
            if od is None and incident:
                known = {p.get("outer_diameter_m") for p in incident}
                if len(known) == 1:
                    od = known.pop()
            if od is None:
                raise CivilError("outside_diameter_required", "Supply outside_diameter_m: pressure acts over the pipe's outside "
                                 "diameter, and the bore would understate the thrust", bore_m=bore)
            od = _number(od, "outside_diameter_m", positive=True)
            if bore is not None and od <= bore:
                raise CivilError("invalid_input", "The outside diameter must exceed the bore", outside_diameter_m=od, bore_m=bore)
            if legs and legs.get("od_m") is not None and not math.isclose(_number(legs["od_m"], "restrained.od_m"), od, rel_tol=1e-6):
                raise CivilError("conflicting_outside_diameter", "restrained.od_m differs from outside_diameter_m",
                                 outside_diameter_m=od, restrained_od_m=legs["od_m"])
            area = math.pi*od**2/4
            angle = math.radians(_number(angle_deg, "angle_deg")) if angle_deg is not None else None
            a2 = spec.get("area2_m2")
            if spec.get("diameter2_m") is not None:
                raise CivilError("outside_diameter_required", "Use fitting.outside_diameter2_m, the second pipe's outside diameter")
            if spec.get("outside_diameter2_m") is not None:
                if a2 is not None:
                    raise CivilError("bad_argument", "Supply area2_m2 or outside_diameter2_m, not both")
                a2 = math.pi*_number(spec["outside_diameter2_m"], "outside_diameter2_m", positive=True)**2/4
            force = buried.thrust_force(pressure, area, kind, angle, a2, direction=spec.get("direction"))
            parts = {"force": force}
            if bearing_kpa is not None:
                if block is None or block.get("depth_m") is None or block.get("height_max_m") is None:
                    raise CivilError("block_geometry_required", "Supply fitting.block.depth_m and height_max_m for bearing face sizing")
                parts["block"] = buried.thrust_block(force["thrust_kn"], bearing_kpa, block.get("fs", 1.5),
                                                     depth=block["depth_m"], height_max=block["height_max_m"], od_m=block.get("od_m"))
            if legs is not None:
                if kind != "bend":
                    raise CivilError("unsupported_fitting", "Restrained length applies only to horizontal bends")
                parts["restraint"] = buried.restrained_length(pressure, area, angle, **{**legs, "od_m": od})
            result = _combined("Hydrostatic thrust and restraint", parts,
                               thrust_kn=force["thrust_kn"], fitting=kind, design_pressure_kpa=pressure,
                               outside_diameter_m=od, bore_m=bore, area_m2=area, pressure_source=source)
            if "restraint" in parts or "block" in parts:
                result["warnings"].append("Groundwater is not applied: below the water table use the buoyant unit weight for gamma_kn_m3 and the saturated soil strengths, or the restraint is overstated.")
            if "force_vector_n" in force:
                result["force_vector_n"] = force["force_vector_n"]
            if source:
                result["assumptions"].append("Pressure is the highest of the stored water timesteps, with rho*g*(head-elevation); freshwater rho=1000 kg/m3 unless the result supplies density_kgm3. Surge/test pressure is not added.")
            return _saved(entry, "thrust", result, target, ["civil_fea_handoff(source='thrust', target_doc_id=..., face_selector=...)"])
        return cc.run_tool(work)

    @mcp.tool()
    def civil_pipe_supports(piping: _JSON = None, network: Optional[str] = None,
                             material: _JSON = None, elastic_modulus_gpa: Optional[float] = None,
                             allowable_stress_mpa: Optional[float] = None,
                             pipe_density_kg_m3: Optional[float] = None,
                             fluid_density_kg_m3: float = 1000.0, insulation_kg_m: float = 0.0,
                             allowable_sag_mm: float = 2.5, condition: str = "simply_supported",
                             run_properties: _JSON = None, fitting_weights_n: _JSON = None,
                             fitting_tolerance_mm: float = 1.0, friction_coefficient: Optional[float] = None,
                             beam_assignments: _JSON = None, site: _JSON = None,
                             doc_id: Optional[str] = None) -> str:
        """Plan pipe supports at bends, branches and fittings and fill span-limited gaps.

        UNITS: native piping paths mm, result positions m/mm, reactions N;
        material properties GPa, MPa, kg/m3; allowable_sag_mm is mm.
        piping accepts inline aicad.piping/1, JSON/path, session name or None.
        network selects a session network, else a saved piping_network in doc_id;
        resolving it does not change the active piping session.
        material is {elastic_modulus_gpa,allowable_stress_mpa,pipe_density_kg_m3},
        or supply those keyword arguments; no allowable is inferred from a name.
        allowable_stress_mpa is AVAILABLE bending budget at operating temperature.
        Optional run_properties overrides these by run; fitting_weights_n maps ID
        to N. friction_coefficient optionally adds rack_loads by beam_assignments.
        Returns supports, spacing and total weight/reactions; persists
        results.supports in civil_site with doc_id. Refuses missing_input,
        no_piping_network/network_ambiguous, unknown sizes and engine reasons.
        next_actions: run_fea_static for support/rack structural verification.
        """
        def work():
            target = cc.target_doc(doc_id)
            entry = cc.resolve_site(site, target)
            doc, name = _piping_doc(piping, network, target)
            props = {} if material is None else _object(material, "material")
            schema.refuse_unknown(props, {"elastic_modulus_gpa", "allowable_stress_mpa", "pipe_density_kg_m3"}, "material")
            for key, value in (("elastic_modulus_gpa", elastic_modulus_gpa),
                               ("allowable_stress_mpa", allowable_stress_mpa),
                               ("pipe_density_kg_m3", pipe_density_kg_m3)):
                if value is not None:
                    props[key] = value
            result = supports.supports_for_piping(
                doc, elastic_modulus_gpa=_required(props, "elastic_modulus_gpa"),
                allowable_stress_mpa=_required(props, "allowable_stress_mpa"),
                pipe_density_kg_m3=_required(props, "pipe_density_kg_m3"),
                fluid_density_kg_m3=fluid_density_kg_m3, insulation_kg_m=insulation_kg_m,
                allowable_sag_mm=allowable_sag_mm, condition=condition,
                run_properties=cc.as_obj(run_properties), fitting_weights_n=cc.as_obj(fitting_weights_n),
                fitting_tolerance_mm=fitting_tolerance_mm)
            result["network"] = name
            if friction_coefficient is not None:
                rack = supports.rack_loads(result["supports"], friction_coefficient=friction_coefficient,
                                           beam_assignments=cc.as_obj(beam_assignments))
                result["rack"] = rack
                result["warnings"] += rack.get("warnings", [])
            return _saved(entry, "supports", result, target, ["run_fea_static(...) for support/rack loads; tributary reactions are not a structural code acceptance"])
        return cc.run_tool(work)

    @mcp.tool()
    def civil_piping_couple(network_id: str, piping: Union[str, dict],
                            boundary: Union[str, dict, list, None] = None, fluid: _JSON = None,
                            tie_in_ids: Union[str, list, None] = None, tol_rel: float = 0.01,
                            max_iter: int = 30, site: _JSON = None,
                            doc_id: Optional[str] = None) -> str:
        """Couple civil water supply with a real native plant piping solve to convergence.

        UNITS: civil m/m3/s, plant geometry mm, native pressure kPa and flow m3/h.
        piping is inline/session piping, {doc,boundary,fluid}, or a piping_doc_id
        keyed map of those inputs for multiple plants; optional tie_in_ids selects
        model interfaces. boundary is native run/end conditions; fluid supplies
        rho kg/m3 and mu Pa*s (omitted means explicitly disclosed freshwater).
        Calls core piping_solve each iteration, never a synthetic plant fallback.
        Requires steady DDA civil network and incompressible liquid plants.
        Returns converged flag, head/flow agreement, iteration history and validated
        aicad.simhandoff/1 envelopes; persists results.tie_ins in civil_site.
        Refuses piping_solver_failed (with solver_reason), missing/ambiguous tie-ins,
        conflicting_tie_in_boundary and unsupported coupling modes. Nonconvergence
        is reported honestly with warnings and failed agreement, not a success claim.
        next_actions: civil_requirement_evidence, piping_report.
        """
        def work():
            target = cc.target_doc(doc_id)
            entry = cc.resolve_site(site, target)
            value = piping
            if isinstance(value, str) and (value.strip().startswith("{") or value.strip().endswith(".json")):
                value = cc.as_obj(value)
            if isinstance(value, dict) and value.get("schema") is None and "piping" not in value:
                inputs = copy.deepcopy(value)
                if "doc" not in inputs and any(v is not None for v in (boundary, fluid)):
                    raise CivilError("bad_argument", "For multiple plants supply boundary/fluid inside each piping_doc_id entry")
                if "doc" in inputs:
                    if boundary is not None:
                        inputs["boundary"] = cc.as_obj(boundary)
                    if fluid is not None:
                        inputs["fluid"] = cc.as_obj(fluid)
            else:
                doc, _ = _piping_doc(value, target=target)
                inputs = {"doc": doc, "boundary": cc.as_obj(boundary) if boundary is not None else [],
                          "fluid": cc.as_obj(fluid)}
            if tie_in_ids is not None:
                inputs["tie_in_ids"] = cc.as_obj(tie_in_ids)

            def solver(doc, bc, resolved_fluid):
                return cb.call("piping_solve", {"doc": doc, "boundary": bc, "fluid": resolved_fluid})

            result = piping_link.couple(entry["model"], network_id, solver, piping_inputs=inputs,
                                        tol_rel=tol_rel, max_iter=max_iter)
            return _saved(entry, "tie_ins", result, target,
                          ["civil_requirement_evidence(source_key='tie_ins', requirement_ids_by_check=...)", "piping_report(...) after a standalone piping_solve if a plant report is needed"])
        return cc.run_tool(work)

    @mcp.tool()
    def civil_fea_handoff(source: str = "thrust", target_doc_id: Optional[str] = None,
                           face_selector: Optional[str] = None, site: _JSON = None) -> str:
        """Translate stored thrust/buried loads into a validated static FEA handoff.

        UNITS: stored kN/kPa translate to global force N/crown pressure Pa.
        Does not execute FEA or persist a second study; source remains in civil_site.
        Requires a stored successful source; thrust additionally requires an explicit
        global fitting.direction from civil_thrust_restraint. Face selection binds
        the load; omitted selector is honestly reported as an unbound-load warning.
        Returns an aicad.simhandoff/1 civil_to_fea envelope. Refuses no_thrust_result,
        no_buried_result, force_direction_required or load_selection_required.
        next_actions: run_fea_static with the selected face and transferred loads.
        """
        def work():
            if source not in {"thrust", "buried"}:
                raise CivilError("unsupported_source", "source must be thrust or buried")
            entry = cc.resolve_site(site)
            result = entry.get("results", {}).get(source)
            if not isinstance(result, dict):
                raise CivilError(f"no_{source}_result", f"Run civil_{'thrust_restraint' if source == 'thrust' else 'buried_pipe_check'} first")
            cc.require_current(result, source)
            envelope = piping_link.civil_to_fea_handoff({**result, "ok": True},
                                                       target_doc_id=target_doc_id, face_selector=face_selector)
            return {**envelope, "next_actions": ["run_fea_static(...): apply the handoff conditions to face_selector; FEA has not been executed"]}
        return cc.run_tool(work)

    @mcp.tool()
    def civil_requirement_evidence(requirement_ids_by_check: Union[str, dict],
                                    source_key: str = "gravity", site: _JSON = None) -> str:
        """Map stored civil check rows to requirement evidence without inventing a pass.

        UNITS: each row retains its original value/limit/units/reference unchanged.
        requirement_ids_by_check maps check name to one requirement ID or an ID list.
        source_key selects an existing stored result (water, gravity, buried, etc.).
        Rows with pass null were not checked (or did not converge) and are never evidence of a pass.
        No requirement or civil study is edited; returns evidence_by_requirement and
        unmapped rows for explicit req_update use. Failing checks remain failing.
        Refuses no_<source_key>_result, no_check_rows or invalid_check_row; a coupling
        agreement envelope is not a civil criterion row and is not silently recast.
        next_actions: req_update with the returned evidence for each requirement.
        """
        def work():
            if source_key not in cc.RESULT_KEYS:
                raise CivilError("unknown_result_key", f"Unknown civil source {source_key!r}")
            entry = cc.resolve_site(site)
            result = entry.get("results", {}).get(source_key)
            if not isinstance(result, dict):
                raise CivilError(f"no_{source_key}_result", f"Run the {source_key} analysis first")
            cc.require_current(result, source_key)
            rows = _check_rows(result)
            if not rows:
                raise CivilError("no_check_rows", "Stored analysis has no civil criterion check rows", source_key=source_key)
            result = planning.requirement_evidence(rows, _object(requirement_ids_by_check, "requirement_ids_by_check"))
            return {**result, "source_key": source_key,
                    "next_actions": ["req_update(..., evidence=...) for each evidence_by_requirement entry; do not infer requirement approval from a single check"]}
        return cc.run_tool(work)
