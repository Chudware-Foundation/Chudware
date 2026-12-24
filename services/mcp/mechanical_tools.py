"""Mechanical engineering MCP tools — design calculators, laminates, gear teeth, bearing life.

  bolt_select(...)  -> which bolts, how many, how long, and the torque
  machine_calc(...) -> any calculator of core/mechanical/design_calc.h, by name
  gear_check(...)   -> AGMA bending + contact stress, safety factors, disclaimer
  bearing_life(...) -> ISO 281 L10 life from load + speed + dynamic load rating (C)

These tools expose deterministic engineering checks without a document.
Dynamic load rating C is a required explicit input: the parts catalog (bearing:ISO 15:*)
carries geometry (bore/od/width) only, not C. Supply C from the bearing's own datasheet.
"""

from __future__ import annotations

from typing import Optional, Union

from mcp.server.fastmcp import FastMCP
from services.mcp import core_bridge as cb
from services.mcp.cad_tools import _dumps, _err


def _calc(calc: str, inputs: dict) -> str:
    try:
        return _dumps(cb.call("design_calc", {"calc": calc, "inputs": inputs}))
    except Exception as e:
        return _err(e)


def register_mechanical_tools(mcp: FastMCP) -> None:

    @mcp.tool()
    def bolt_select(
        top_thickness_mm: float,
        bottom_thickness_mm: float,
        tension_n: float = 0.0,
        shear_n: float = 0.0,
        top_material: Union[str, dict] = "steel",
        bottom_material: Union[str, dict] = "steel",
        fastening: str = "nut",
        more: Optional[dict] = None,
    ) -> str:
        """Which bolts to buy, how many, how long, and the torque to tighten them to.

        Give the loads on the WHOLE joint: tension_n pulls the parts apart along the
        bolts, shear_n slides one over the other. A weight of 1 kg is about 10 N.
        fastening is "nut" (through bolt) or "tapped" (threads cut in the bottom part).
        Materials are registry names or {"yield_mpa":..., "E_mpa":...}.

        more adds any other input, for example {"tilt_nm": 200, "pattern": "circle",
        "circle_diameter_mm": 90}, {"load_type": "repeated"}, {"service": "permanent"},
        {"series": "inch"}, {"count": 4} or {"max_size_mm": 10}.
        machine_calc("bolt_select") lists them all with their choices.

        Read verdict and headline first, then checks (each has a safety_factor, what it
        means and how to fix it), data.options (the ranked alternatives),
        data.shopping_list and steps (every equation with its numbers and source).
        Tell the user the assumptions and warnings. To check a joint that already exists
        use machine_calc("bolted_joint", {...}); for real part shapes, add each
        bolt's head and nut points to data.fea_bolt and pass them to run_fea_contact(bolts=[...]).
        """
        return _calc("bolt_select", {
            "top_thickness_mm": top_thickness_mm, "bottom_thickness_mm": bottom_thickness_mm,
            "tension_n": tension_n, "shear_n": shear_n, "top_material": top_material,
            "bottom_material": bottom_material, "fastening": fastening, **(more or {})})

    @mcp.tool()
    def machine_calc(calc: Optional[str] = None, inputs: Optional[dict] = None) -> str:
        """Machine-design calculators with every equation shown: bolts, welds, shafts, gears, springs.

        machine_calc() lists the calculators. machine_calc("shaft") lists that one's
        inputs with units, choices, defaults and plain-language help.
        machine_calc("shaft", {"torque_nm": 40, "bending_nm": 25}) runs it.

        Bolts: bolt_select, bolted_joint, bolt_torque, tapped_hole.
        Welds: fillet_weld, butt_weld, weld_haz (strength lost beside a weld), weld_fatigue.
        Joints: pin_joint, press_fit. Structure: beam, column.
        Rotating parts: shaft, shaft_key, bearing_select, gear_pair, power_screw.
        Springs: compression_spring. Strength: fatigue, combined_stress, safety_factor.

        A number may carry a unit as text ("1/2 in", "30 ft-lb", "2 kN"). The result has
        verdict (pass, marginal, fail or info), headline, results, checks with safety
        factors and fixes, steps with equation, numbers and textbook source, assumptions,
        warnings and advice. Report the assumptions; a value the user did not give is a
        default, shown in inputs.
        """
        if calc is None:
            try:
                listing = cb.call("design_calc_list", {})
                return _dumps({"ok": True, "calculators": [
                    {k: c[k] for k in ("id", "group", "title", "summary")} for c in listing["calcs"]]})
            except Exception as e:
                return _err(e)
        if inputs is None:
            try:
                return _dumps(cb.call("design_calc_list", {"calc": calc}))
            except Exception as e:
                return _err(e)
        return _calc(calc, inputs)

    @mcp.tool()
    def composite_layup(
        plies: list[dict],
        membrane_n_per_mm: Optional[list[float]] = None,
        moment_n: Optional[list[float]] = None,
        delta_t_c: float = 0.0,
        stress_free_c: Optional[float] = None,
        service_c: Optional[float] = None,
        panel: Optional[dict] = None,
        custom_cards: Optional[dict] = None,
    ) -> str:
        """Screen a flat laminate and optionally plan its vacuum-bag layup and tooling.

        List plies tool side first, each with material, angle_deg and cured thickness_mm.
        Use ud_carbon_epoxy_55, ud_eglass_epoxy_55 or ud_aramid_epoxy_55 for comparison
        only. Supply custom_cards for tested systems. Loads are [x,y,xy] resultants
        per width (N/mm, N mm/mm). Give stress_free_c (near the cure temperature)
        and service_c to include cure stress, or delta_t_c, the uniform change from the stress-free state.
        Returns ABD, effective moduli, local face stresses and failure.safety_factor, the lowest of
        maximum stress, Tsai-Hill and Tsai-Wu. Report not_checked too: a laminate below these limits
        can still delaminate, buckle or fail at a hole. A panel adds stock, supplies, part_search inputs and tool
        sizing. See cad_guide('composites') for the panel and custom card formats.
        """
        params = {"plies": plies, "delta_t_c": delta_t_c or None, "stress_free_c": stress_free_c,
                  "service_c": service_c, "membrane_n_per_mm": membrane_n_per_mm,
                  "moment_n": moment_n, "panel": panel, "custom_cards": custom_cards}
        try:
            return _dumps(cb.call("composite_layup", {k: v for k, v in params.items() if v is not None}))
        except Exception as e:
            return _err(e)

    @mcp.tool()
    def gear_check(
        Wt: float,
        module: float,
        face_width: float,
        pitch_diameter: float,
        J: float,
        I: float,
        Ko: Optional[float] = None,
        Kv: Optional[float] = None,
        Ks: Optional[float] = None,
        Km: Optional[float] = None,
        KB: Optional[float] = None,
        Cf: Optional[float] = None,
        Cp: float = 191.0,
        allowable_bending_stress: Optional[float] = None,
        allowable_contact_stress: Optional[float] = None,
        mate_teeth: Optional[int] = None,
    ) -> str:
        """AGMA spur-gear tooth bending and contact (pitting) stress check.

        Implements AGMA 2001 bending (Eq. 14-15 Shigley's) and contact (Eq. 14-16) stress
        equations. Safety factors reported when allowable stresses are supplied.

        Args:
            Wt: Tangential (transmitted) load at pitch cylinder, N.
            module: Transverse module (= pitch diameter / number of teeth), mm.
            face_width: Gear face width, mm.
            pitch_diameter: Pitch diameter of the pinion, mm.
            J: Bending-strength geometry factor (AGMA 908; supply from charts or textbook).
            I: Contact-strength geometry factor (AGMA 908; supply from charts or textbook).
            Ko, Kv, Ks, Km, KB, Cf: load factors. One left out counts as 1.0, the best case, and
                is named in notes; give at least Kv and Km for a real pair.
            Ko: Overload factor (>=1.0; 1.0 = smooth power source).
            Kv: Dynamic factor (>=1.0; accounts for pitch-line velocity error).
            Ks: Size factor (enter from AGMA table for large gears).
            Km: Load-distribution factor (>=1.0; 1.0 only for narrow, well-aligned gears).
            KB: Rim-thickness factor (>=1.0, bending equation only; 1.0 = solid gear).
            Cf: Surface condition factor (contact equation only; 1.0 normal finish).
            Cp: Elastic coefficient, MPa^0.5 (default 191.0 = steel/steel, Shigley's Table 14-8).
            allowable_bending_stress: S_t (MPa) -- optional. Required for SF_bending.
            allowable_contact_stress: S_c (MPa) -- optional. Required for SF_contact.
            mate_teeth: Teeth of the larger gear -- optional. Adds contact_ratio and
                min_pinion_teeth (fewer and the teeth interfere) for standard 20 degree
                full-depth teeth; without it notes say the mesh is not checked.

        Returns JSON {ok, sigma_bending_MPa, sigma_contact_MPa, SF_bending, SF_contact,
        SF_contact_load, contact_ratio, min_pinion_teeth, notes, disclaimer}. Read notes: they
        name interference and what is not checked (scuffing, lubricant film). SF values are null when allowable stresses are not
        supplied. SF_contact compares stresses; SF_contact_load, its square, is the margin on load
        and is the one to compare with SF_bending.

        Reference: Budynas & Nisbett, Shigley's Mechanical Engineering Design, 10th ed., Ch. 14.
        AGMA 2001-D04 (formulas are publicly described in open textbooks; this is a clean-room
        implementation from those published equations -- not a copy of the standard).

        Preliminary estimate only -- see disclaimer in response.
        """
        # The C++ core (core/mechanical/mechanical.cpp) returns the full
        # {ok, sigma_*, SF_*, disclaimer} envelope — same shape the Python wrapper emitted.
        try:
            return _dumps(cb.call("gear_check", {
                "Wt": Wt, "module": module, "face_width": face_width,
                "pitch_diameter": pitch_diameter, "J": J, "I": I,
                "Ko": Ko, "Kv": Kv, "Ks": Ks, "Km": Km, "KB": KB, "Cf": Cf, "Cp": Cp,
                "allowable_bending_stress": allowable_bending_stress,
                "allowable_contact_stress": allowable_contact_stress,
                "mate_teeth": mate_teeth,
            }))
        except Exception as e:
            return _err(e)

    @mcp.tool()
    def bearing_life(
        C: float,
        Fr: float,
        Fa: float = 0.0,
        n_rpm: float = 1000.0,
        bearing_type: str = "ball",
        X: Optional[float] = None,
        Y: Optional[float] = None,
        bearing_designation: str = "",
        C0: Optional[float] = None,
    ) -> str:
        """ISO 281 rolling-element bearing L10 fatigue life estimate.

        Computes L10 life from dynamic load rating, applied load, and shaft speed.

        Args:
            C: Dynamic load rating, N. REQUIRED. Supply from bearing manufacturer datasheet
               or catalog specification. The parts catalog (bearing:ISO 15:*) carries
               geometry (bore/od/width) only -- it does NOT carry C. Do not fabricate a rating.
            Fr: Radial load, N.
            Fa: Axial load, N (default 0). With an axial load, give X and Y, or C0 for a
                deep-groove ball bearing; without them no life is returned.
            n_rpm: Shaft speed, rpm.
            bearing_type: "ball" (p=3, default) or "roller" (p=10/3).
            X: Radial load factor from the datasheet (not needed when Fa is 0).
            Y: Axial load factor from the datasheet (not needed when Fa is 0).
            bearing_designation: Optional bearing designation (e.g. "6205") for reference only.
                                  Geometry is looked up for context, but C is NOT taken from
                                  the catalog -- always pass C explicitly.
            C0: Static load rating, N, from the datasheet. For a deep-groove ball bearing X and
                Y are then computed from Fa/C0 (ISO 281).

        Returns JSON {ok, L10_million_rev, L10h_hours, P_equiv_N, X, Y, load_basis, p_exponent,
                      bearing_designation, static_safety_factor, notes, disclaimer}. load_basis
        says how the axial load was counted; P_equiv_N is never less than Fr. static_safety_factor
        (C0 over the static load) is null without C0; notes say what was not checked.

        Reference: ISO 281:2007 (life equation); Shigley's Mechanical Engineering Design,
        10th ed., Ch. 11 (Budynas & Nisbett). Formula is published in open textbooks;
        this is a clean-room implementation.

        Preliminary estimate only -- see disclaimer in response.
        """
        # The C++ core (core/mechanical/mechanical.cpp) returns the full
        # {ok, L10_*, P_equiv_N, disclaimer} envelope — same shape as the Python wrapper.
        try:
            return _dumps(cb.call("bearing_life", {
                "C": C, "Fr": Fr, "Fa": Fa, "n_rpm": n_rpm,
                "bearing_type": bearing_type, "X": X, "Y": Y, "C0": C0,
                "bearing_designation": bearing_designation,
            }))
        except Exception as e:
            return _err(e)
