"""PCB antenna design + EM-analysis MCP tools.

Thin FastMCP wrappers over :mod:`services.ecad.antenna` and
:mod:`services.sim.em.antenna_bridge`. Registration is deferred behind
:func:`register_antenna_tools` so ``server.py`` wires us in with a one-line call.

Tools return compact JSON envelopes ``{ok, warnings, hint, next_actions, ...}``
matching :mod:`services.mcp.em_tools`. Without openEMS the full-wave block says so
and holds no figures.
"""
from __future__ import annotations

from copy import deepcopy
import math
from typing import Any

from services.ecad import antenna as antenna_mod  # STAYS: no C++ counterpart
from services.mcp._envelopes import analysis_envelope
from services.sim.em import antenna_bridge as bridge
from services.sim.em import openems

# Antenna payloads can carry bound bridge callables; render them as a marker.
_dumps, _err, _ok = analysis_envelope(mark_callables=True)


def _compact_geometry(geom: dict) -> dict:
    """Include counts and copper primitives, omitting placed footprint records."""
    tracks = geom.get("tracks") or []
    zones = geom.get("zones") or []
    pads = geom.get("pads") or []
    vias = geom.get("vias") or []
    return {
        "kind": geom.get("kind"),
        "origin": geom.get("origin"),
        "layer": geom.get("layer"),
        "ground_layer": geom.get("ground_layer"),
        "net": geom.get("net"),
        "feed_nets": geom["feed_nets"],
        "gnd_net": geom.get("gnd_net"),
        "bbox_mm": geom.get("bbox_mm"),
        "n_tracks": len(tracks),
        "n_zones": len(zones),
        "n_pads": len(pads),
        "n_vias": len(vias),
        "tracks": tracks,
        "zones": zones,
        "pads": pads,
        "vias": vias,
    }


def _design(kind, freq_hz, substrate_er, substrate_h_mm, copper_t_mm, feed_kind, feed_z0,
            meander_turns, inset_frac, velocity_factor, array_count, spacing_mm, steer_deg,
            loss_tangent=0.02):
    if not 0 <= meander_turns <= 64 or not 0 <= (inset_frac or 0) < 0.5:
        raise ValueError("meander_turns must be 0..64 and inset_frac in [0,0.5)")
    if not all(math.isfinite(v) and v > 0 for v in (
            freq_hz, substrate_er, substrate_h_mm, copper_t_mm, feed_z0)) or substrate_er < 1:
        raise ValueError("frequency, substrate, copper and impedance must be positive and finite, er >= 1")
    if not 0 <= loss_tangent <= 1:
        raise ValueError("loss_tangent must be in [0, 1]")
    design = antenna_mod.design_antenna(
        kind, freq_hz, substrate_er=substrate_er, substrate_h_mm=substrate_h_mm,
        copper_t_mm=copper_t_mm, feed_kind=feed_kind, feed_z0=feed_z0,
        meander_turns=meander_turns, inset_frac=inset_frac,
        velocity_factor=velocity_factor or None, loss_tangent=loss_tangent,
    )
    return design, antenna_mod.linear_array(design, array_count, spacing_mm, steer_deg)


def _unmeasured(kind):
    """What stands behind the numbers for a kind whose simulations no measurement has confirmed."""
    name, gap = ("monopole", 19) if kind == "monopole" else ("inverted-F", 10)
    return (f"Uncertain: no {name} of ours has been compared with a measured board, and a second wave solver "
            f"puts its resonance up to {gap} % lower than openEMS does. Build and measure one before relying on it.")


def _warnings(design, array):
    warnings = []
    feed = design["dimensions"]["feed"]
    if abs(feed["z0"] - feed["target_z0"]) > 0.25:
        warnings.append("Feed impedance target is outside the available width range.")
    if feed["kind"] != "microstrip":
        warnings.append("Add the coplanar side grounds and verify the gap before routing.")
    if design["kind"] in ("ifa", "pifa"):
        warnings.append("The intentional feed-to-ground short requires a net tie and DRC review.")
    d = design["dimensions"]
    thick = d["substrate_h_mm"] * d["freq_hz"] / antenna_mod.C0_MM_S
    tolerance = antenna_mod.resonance_tolerance_pct(d)
    off = (f"can be {tolerance:g} % off" if tolerance else
           f"has not been checked on laminate {thick:.3f} wavelengths thick")
    if design["kind"] == "patch":
        warnings.append("A patch is narrow-band: 1 % of error in the real er moves it 0.5 %. "
                        "Leave copper to trim.")
        if thick > antenna_mod.THIN_LAMINATE:
            warnings.append(f"The laminate is {thick:.3f} wavelengths thick. Past {antenna_mod.THIN_LAMINATE} the feed "
                            "adds reactance that this design ignores: simulated designs matched up to 8 % above the target, "
                            "one with only -2.4 dB there. Use a thinner laminate, or simulate and retune.")
    else:
        warnings.append(_unmeasured(design["kind"]))
        warnings.append("Join the antenna's ground to the board's. The length assumes a ground a "
                        f"fifth to a half of a wavelength on a side and {off}: leave room "
                        "for a matching network and trim against a measurement.")
        if thick > antenna_mod.THIN_LAMINATE:
            warnings.append(f"The laminate is {thick:.3f} wavelengths thick. Past {antenna_mod.THIN_LAMINATE} these lengths miss "
                            "by up to 31 %, most on low permittivity. Use a thinner laminate, or simulate and retune.")
    if array:
        warnings.append("Drive each feed separately. array.pattern_db is the ideal array factor, which excludes "
                        "element coupling; only the full-wave result includes it.")
        if array["grating_lobes_deg"]:
            warnings.append(f"Visible grating lobes at {array['grating_lobes_deg']} degrees.")
    return warnings


def _fullwave(design, array, ground_w_mm, ground_l_mm, refine, detail, report) -> dict:
    """Simulate the design. A run that outlasts the call's budget goes on as a job."""
    from services.mcp.cad_common import _solve_sync_or_handoff

    ground = (ground_w_mm, ground_l_mm) if ground_w_mm or ground_l_mm else None
    if ground and not all(math.isfinite(v) and v > 0 for v in ground):
        raise ValueError("give both ground_w_mm and ground_l_mm, or neither")
    if not 0.5 <= refine <= 3:
        raise ValueError("refine must be in [0.5, 3]")

    progress: dict = {}

    def solve() -> dict:
        with openems.cancellable(progress):
            out = bridge.fullwave(design, array, ground_mm=ground, refine=refine)
        return out if detail else {k: v for k, v in out.items() if k not in ("freq_ghz", "s11_db")}

    out = _solve_sync_or_handoff("antenna_fullwave", solve, progress)
    if out.get("job_id"):
        return {"ok": False, "skipped": False, "solver": "openems", "status": "running", "job_id": out["job_id"],
                "reason": f"still simulating: wait_job('{out['job_id']}') returns this block, sim_cancel stops it"}
    if out.get("ok"):
        report += _verdict(design, array, out)
    elif out.get("reason"):
        report.append(str(out["reason"]))
    return out


def _verdict(design, array, out) -> list[str]:
    """What the simulation says about the design, in words."""
    said = [out["warning"]] if out.get("warning") else []
    if array:
        worst = max(out["active_s11_at_target_db"])
        if worst > -10:
            said.append(f"With all feeds driven, one of them reflects at {worst} dB: coupling detunes the array.")
        return said
    if out["s11_at_target_db"] > -10:
        key, value = next(iter(out["retune"].items()))
        said.append(f"The match at the target is {out['s11_at_target_db']} dB; the best is {out['off_target_pct']:+} % away. "
                    f"Design again with {key}={value} and simulate again, or add a matching network.")
    if out["radiation_efficiency"] < 0.5:
        said.append(f"Only {out['radiation_efficiency']:.0%} of the accepted power is radiated; the rest heats the "
                    "laminate and copper. A thicker or lower-loss laminate helps.")
    return said


def _place(doc_id, base_revision, geometry):
    from services.mcp.ecad_common import _ECAD_OPERATION_LOCK, _get_pcb, ecad_session

    if not doc_id:
        raise ValueError("place=True requires the board doc_id")
    with _ECAD_OPERATION_LOCK:
        session = _get_pcb(doc_id)
        revision = session.revision
        if base_revision is not None and base_revision != revision:
            raise ValueError(f"Board changed: expected revision {base_revision}, got {revision}")
        board = deepcopy(session.doc)
        if int(board.get("stackup", {}).get("copper_layers", 2)) < 2:
            raise ValueError("Antenna placement needs front and back copper layers")
        if (board.get("outline") or {}).get("closed"):
            from services.ecad.board_render import board_bounds

            left, bottom, right, top = board_bounds(board)
            x0, y0, x1, y1 = geometry["bbox_mm"]
            if x0 < left or y0 < bottom or x1 > right or y1 > top:
                raise ValueError("copper exceeds board bounds; adjust origin or array size")
        occupied = {tuple(fp["pos"]) for fp in board.get("footprints", [])}
        if any(tuple(pad["pos"]) in occupied for pad in geometry["pads"]):
            raise ValueError("A footprint already occupies a proposed feed position")
        antenna_mod.place_geometry(board, geometry)
        ecad_session.swap_doc(session, board, base_revision=revision)
        return {"doc_id": session.doc_id, "revision": session.revision,
                "refs": [fp["ref"] for fp in geometry["footprints"]],
                "nets": geometry["feed_nets"] + [geometry["gnd_net"]]}


def register_antenna_tools(mcp) -> None:
    """Register ecad_antenna_design / ecad_antenna_analyze on ``mcp``."""

    @mcp.tool()
    def ecad_antenna_design(
        kind: str = "patch",
        freq_hz: float = 2.45e9,
        substrate_er: float = 4.4,
        substrate_h_mm: float = 1.6,
        copper_t_mm: float = 0.035,
        feed_kind: str = "microstrip",
        feed_z0: float = 50.0,
        meander_turns: int = 3,
        velocity_factor: float = 0.0,
        inset_frac: float | None = None,
        origin_x: float = 0.0,
        origin_y: float = 0.0,
        include_geometry: bool = True,
        detail: bool = False,
        array_count: int = 1,
        spacing_mm: float = 0.0,
        steer_deg: float = 0.0,
        net: str = "ANT",
        gnd_net: str = "GND",
        place: bool = False,
        doc_id: str = "",
        base_revision: int | None = None,
        loss_tangent: float = 0.02,
        verify: bool = False,
        ground_w_mm: float = 0.0,
        ground_l_mm: float = 0.0,
    ) -> str:
        """Parametric PCB antenna design (patch / monopole / ifa / pifa).

        Returns dimensions (mm) plus
        board copper geometry (tracks/zones/pads) placeable on an aicad.pcb/1
        document. Preview by default. Set place=True and doc_id to add the copper as one
        undoable edit. Supply base_revision to reject stale placements. Check fit and
        clearance, fill zones and run DRC after placement. For a uniform +X array use
        array_count=2..64, spacing_mm=0 for half free-space wavelength, steer_deg off
        broadside toward +X. The origin locates element one. Feed nets use net with
        1-based suffixes, e.g. ANT1. No feed network is synthesized.
        Sizes are a starting point for trimming, not a finished design: read the warnings.

        ``kind``: 'patch' | 'monopole' | 'ifa' | 'pifa'.
        ``velocity_factor``: monopole or ifa path over a free-space quarter wave, for a patch over a half
        wave (0 = the design rule's value).
        After measuring, retune by multiplying it by measured / wanted frequency; for an ifa or
        pifa by the square root of that, because they shift about twice as fast as they lengthen. A monopole on
        a small board can shift only half as fast, so repeat the step.
        ``inset_frac``: patch feed depth over its length (omit to match ``feed_z0``).
        ``verify=True``: simulate the copper with openEMS and return match, band, gain and efficiency as
        ``fullwave``, like ecad_antenna_analyze. Give the board's real ground as ``ground_w_mm`` across
        the antenna and ``ground_l_mm``; monopoles and inverted Fs depend on it.
        """
        try:
            design, array = _design(kind, freq_hz, substrate_er, substrate_h_mm, copper_t_mm,
                                    feed_kind, feed_z0, meander_turns, inset_frac, velocity_factor,
                                    array_count, spacing_mm, steer_deg, loss_tangent)
            simulated: list[str] = []
            fullwave = (_fullwave(design, array, ground_w_mm, ground_l_mm, 1.0, detail, simulated)
                        if verify else None)
            geom = antenna_mod.design_geometry(design, array, (origin_x, origin_y), net, gnd_net)
            placement = _place(doc_id, base_revision, geom) if place else None
        except Exception as exc:  # noqa: BLE001
            return _err(
                f"{type(exc).__name__}: {exc}",
                hint="Check geometry, array spacing, feed nets and board revision.",
                detail=getattr(exc, "detail", {}),
                next_actions=[
                    "ecad_antenna_design(kind='patch', freq_hz=2.4e9, substrate_er=4.4, substrate_h_mm=1.6)",
                    "ecad_antenna_design(kind='monopole', freq_hz=2.45e9)",
                    "ecad_antenna_design(kind='ifa', freq_hz=2.45e9, meander_turns=3)",
                ],
            )

        dims = design["dimensions"]
        payload: dict[str, Any] = {
            "tool": "ecad_antenna_design",
            "kind": design["kind"],
            "dimensions": dims,
        }
        warnings = _warnings(design, array) + simulated
        if fullwave:
            payload["fullwave"] = fullwave
        if array:
            payload["array"] = array
        if placement:
            from services.mcp.ecad_common import _attach_board_ascii_readback

            payload["placement"] = placement
            warnings.append("Fill zones, check return paths, board edges and clearance, then run DRC.")
            _attach_board_ascii_readback(payload, placement["doc_id"])
        if include_geometry:
            if detail:
                payload["geometry"] = geom
            else:
                payload["geometry"] = _compact_geometry(geom)
        return _ok(
            payload,
            warnings=warnings,
            hint=(f"{design['kind']} @ {dims.get('freq_ghz')} GHz: "
                  f"see dimensions; feed Z0≈{dims.get('feed', {}).get('z0')} Ω."),
            next_actions=[
                "ecad_antenna_analyze(kind=..., freq_hz=..., ...)",
                "ecad_fill_zones() then ecad_run_drc()" if place else
                "After checking fit, repeat with place=True and doc_id=<board>.",
            ],
        )

    @mcp.tool()
    def ecad_antenna_analyze(
        kind: str = "patch",
        freq_hz: float = 2.45e9,
        substrate_er: float = 4.4,
        substrate_h_mm: float = 1.6,
        copper_t_mm: float = 0.035,
        feed_kind: str = "microstrip",
        feed_z0: float = 50.0,
        meander_turns: int = 3,
        velocity_factor: float = 0.0,
        want_fullwave: bool = True,
        detail: bool = False,
        array_count: int = 1,
        spacing_mm: float = 0.0,
        steer_deg: float = 0.0,
        inset_frac: float | None = None,
        loss_tangent: float = 0.02,
        ground_w_mm: float = 0.0,
        ground_l_mm: float = 0.0,
        refine: float = 1.0,
    ) -> str:
        """Antenna match, band, gain and efficiency by full-wave simulation.

        ``fullwave`` simulates the design's own copper on its laminate with openEMS: best match and band,
        S11 and impedance at the target, directivity, gain and radiation efficiency, and ``retune``, the
        argument that moves the match onto the target. Arrays are driven with all feeds at their listed
        phases, so ``active_s11_at_target_db`` and the beam include coupling; that part is unchecked. ``note``
        says what the model was compared with. A run takes from half a minute
        to several; one that outlasts the call goes on as a job: wait_job(fullwave.job_id).
        ``ground_w_mm`` (across the antenna) and ``ground_l_mm`` are the board's ground, which sets where a
        monopole or inverted F resonates; 0 assumes a third of a wavelength square. ``refine=1.5`` repeats
        the run on a finer mesh: trust the figures that stay put. The model is the bare board, without
        enclosure, parts, solder mask or copper roughness. ``detail=True`` adds the S11 curve.

        ``analytic`` is the resonance the design equations give for the design's own sizes. That is close to
        the target by construction, not a check. Without openEMS ``fullwave`` is ``{skipped: true, reason}``.
        """
        try:
            design, array = _design(kind, freq_hz, substrate_er, substrate_h_mm, copper_t_mm,
                                    feed_kind, feed_z0, meander_turns, inset_frac, velocity_factor,
                                    array_count, spacing_mm, steer_deg, loss_tangent)
            result = bridge.analytic_resonance(design)
            simulated: list[str] = []
            fw = (_fullwave(design, array, ground_w_mm, ground_l_mm, refine, detail, simulated)
                  if want_fullwave else None)
        except Exception as exc:  # noqa: BLE001
            return _err(
                f"{type(exc).__name__}: {exc}",
                hint="Check kind/freq/substrate; try want_fullwave=False for the design equations only.",
                next_actions=[
                    "ecad_antenna_design(kind='patch', freq_hz=2.4e9)",
                    "ecad_antenna_analyze(kind='patch', freq_hz=2.4e9, want_fullwave=False)",
                ],
            )

        done = bool(fw and fw.get("ok"))
        single = fw if done and not array else {}
        compact = {
            "tool": "ecad_antenna_analyze",
            "kind": design["kind"],
            "source": "fullwave-openems" if done else "analytic",
            "f_res_hz": single.get("f_res_hz", result["f_res_hz"]),
            "f_res_ghz": single.get("f_res_ghz", result["f_res_ghz"]),
            "s11_min_db": single.get("s11_min_db"),
            "analytic": result,
        }
        if array:
            compact["array"] = array
        hint = f"The design equations give {result['f_res_ghz']} GHz; nothing was simulated."
        if fw:
            compact["fullwave"] = fw
            if single:
                hint = (f"Best match {fw['s11_min_db']} dB at {fw['f_res_ghz']} GHz, {fw['s11_at_target_db']} dB at the target; "
                        f"gain {fw['gain_dbi']} dBi, efficiency {fw['radiation_efficiency']:.0%}.")
            elif done:
                hint = (f"Beam at theta {fw['beam_theta_deg']} deg, phi {fw['beam_phi_deg']} deg, gain {fw['gain_dbi']} dBi; "
                        f"active S11 {fw['active_s11_at_target_db']} dB.")
            elif fw.get("job_id"):
                hint = fw["reason"]
        return _ok(
            compact,
            hint=hint,
            warnings=_warnings(design, array) + simulated,
            next_actions=[
                "ecad_antenna_design(kind=..., freq_hz=...)",
                "Inspect grating_lobes_deg and apply phases_deg at the feed pads." if array else
                "ecad_antenna_analyze(..., refine=1.5)  # does the result hold on a finer mesh?",
            ],
        )
