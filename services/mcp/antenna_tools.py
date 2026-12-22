"""PCB antenna design + EM-analysis MCP tools.

Thin FastMCP wrappers over :mod:`services.ecad.antenna` and
:mod:`services.sim.em.antenna_bridge`. Registration is deferred behind
:func:`register_antenna_tools` so ``server.py`` wires us in with a one-line call.

Tools return compact JSON envelopes ``{ok, warnings, hint, next_actions, ...}``
matching :mod:`services.mcp.em_tools`. openEMS-absent full-wave analysis is an
honest skip (never a traceback / never fabricated S11).
"""
from __future__ import annotations

from copy import deepcopy
import math
from typing import Any

from services.ecad import antenna as antenna_mod  # STAYS: no C++ counterpart
from services.mcp._envelopes import analysis_envelope
from services.sim.em import antenna_bridge as bridge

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
            meander_turns, inset_frac, velocity_factor, array_count, spacing_mm, steer_deg):
    if not 0 <= meander_turns <= 64 or not 0 <= (inset_frac or 0) < 0.5:
        raise ValueError("meander_turns must be 0..64 and inset_frac in [0,0.5)")
    if not all(math.isfinite(v) and v > 0 for v in (
            freq_hz, substrate_er, substrate_h_mm, copper_t_mm, feed_z0)) or substrate_er < 1:
        raise ValueError("frequency, substrate, copper and impedance must be positive and finite, er >= 1")
    design = antenna_mod.design_antenna(
        kind, freq_hz, substrate_er=substrate_er, substrate_h_mm=substrate_h_mm,
        copper_t_mm=copper_t_mm, feed_kind=feed_kind, feed_z0=feed_z0,
        meander_turns=meander_turns, inset_frac=inset_frac,
        velocity_factor=velocity_factor or None,
    )
    return design, antenna_mod.linear_array(design, array_count, spacing_mm, steer_deg)


def _warnings(design, array):
    warnings = []
    feed = design["dimensions"]["feed"]
    if abs(feed["z0"] - feed["target_z0"]) > 0.25:
        warnings.append("Feed impedance target is outside the available width range.")
    if feed["kind"] != "microstrip":
        warnings.append("Add the coplanar side grounds and verify the gap before routing.")
    if design["kind"] in ("ifa", "pifa"):
        warnings.append("The intentional feed-to-ground short requires a net tie and DRC review.")
    if design["kind"] == "patch":
        warnings.append("A patch is narrow-band: 1 % of error in the real er moves it 0.5 %. "
                        "Leave copper to trim.")
    else:
        warnings.append("Join the antenna's ground to the board's. The length assumes a ground about "
                        "a third of a wavelength on a side and can be "
                        f"{antenna_mod.RESONANCE_TOLERANCE_PCT[design['kind']]:g} % off: leave room "
                        "for a matching network and trim against a measurement.")
    if array:
        warnings.append("Drive each feed separately. The ideal array factor excludes element coupling.")
        if array["grating_lobes_deg"]:
            warnings.append(f"Visible grating lobes at {array['grating_lobes_deg']} degrees.")
    return warnings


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
        ``velocity_factor``: monopole or ifa path over a free-space quarter wave (0 = fitted value).
        After measuring, retune by multiplying it by measured / wanted frequency; for an ifa or
        pifa by the square root of that, because they shift about twice as fast as they lengthen.
        ``inset_frac``: patch feed depth over its length (omit to match ``feed_z0``).
        """
        try:
            design, array = _design(kind, freq_hz, substrate_er, substrate_h_mm, copper_t_mm,
                                    feed_kind, feed_z0, meander_turns, inset_frac, velocity_factor,
                                    array_count, spacing_mm, steer_deg)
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
        warnings = _warnings(design, array)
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
        n_freq: int = 41,
        max_timesteps: int = 40_000,
        detail: bool = False,
        array_count: int = 1,
        spacing_mm: float = 0.0,
        steer_deg: float = 0.0,
        inset_frac: float | None = None,
    ) -> str:
        """Antenna resonance / return-loss analysis.

        Always returns the resonance the design equations give for the design's own sizes. That is
        close to the target by construction, not an independent check; analytic.tolerance_pct is
        its error in independent wave simulations. When
        ``want_fullwave`` is True and openEMS is installed, also runs a real
        FDTD S11 sweep on a simplified single element (that model is unverified). For array_count=2..64
        use spacing_mm (0 = half free-space wavelength) and steer_deg off broadside.
        Arrays return the ideal normalized array factor and isolated element resonance.
        Coupled array S11 and installed board radiation are outside this model.
        When openEMS is absent the full-wave block is an honest
        ``{skipped:true, reason}`` (never fabricated).
        """
        try:
            design, array = _design(kind, freq_hz, substrate_er, substrate_h_mm, copper_t_mm,
                                    feed_kind, feed_z0, meander_turns, inset_frac, velocity_factor,
                                    array_count, spacing_mm, steer_deg)
            result = bridge.analyze_antenna(
                design,
                want_fullwave=bool(want_fullwave and not array),
                n_freq=int(n_freq),
                max_timesteps=int(max_timesteps),
            )
        except Exception as exc:  # noqa: BLE001
            return _err(
                f"{type(exc).__name__}: {exc}",
                hint="Check kind/freq/substrate; try want_fullwave=False for analytic only.",
                next_actions=[
                    "ecad_antenna_design(kind='patch', freq_hz=2.4e9)",
                    "ecad_antenna_analyze(kind='patch', freq_hz=2.4e9, want_fullwave=False)",
                ],
            )

        warnings = _warnings(design, array)
        fw = result.get("fullwave") or {}
        if array and want_fullwave:
            fw = {"ok": False, "skipped": True,
                  "reason": "Coupled array S11 is unavailable. Resonance refers to one isolated element."}
            result["fullwave_skipped"] = True
        if want_fullwave and (fw.get("skipped") or not fw.get("ok")):
            warnings.append(str(fw.get("reason") or "full-wave skipped"))

        # Compact: drop full S11 arrays unless detail.
        compact = {
            "tool": "ecad_antenna_analyze",
            "kind": result.get("kind"),
            "source": result.get("source"),
            "f_res_hz": result.get("f_res_hz"),
            "f_res_ghz": result.get("f_res_ghz"),
            "s11_min_db": result.get("s11_min_db"),
            "analytic": result.get("analytic"),
        }
        if array:
            compact["array"] = array
        compact["scope"] = "Simplified isolated element. No installed-board or coupled array S11."
        if want_fullwave:
            if detail:
                compact["fullwave"] = fw
            else:
                compact["fullwave"] = {
                    "ok": fw.get("ok"),
                    "skipped": fw.get("skipped"),
                    "reason": fw.get("reason"),
                    "solver": fw.get("solver"),
                    "f_res_ghz": fw.get("f_res_ghz"),
                    "s11_min_db": fw.get("s11_min_db"),
                    "bandwidth_mhz_s11_m10db": fw.get("bandwidth_mhz_s11_m10db"),
                    "n_freq": fw.get("n_freq"),
                }
                if result.get("fullwave_skipped"):
                    compact["fullwave_skipped"] = True

        hint = (f"analytic f_res={result.get('f_res_ghz')} GHz "
                f"(source={result.get('source')})")
        if fw.get("ok") and not fw.get("skipped"):
            hint = (f"full-wave S11 min {fw.get('s11_min_db')} dB @ "
                    f"{fw.get('f_res_ghz')} GHz; analytic "
                    f"{result['analytic'].get('f_res_ghz')} GHz")
        return _ok(
            compact,
            hint=hint,
            warnings=warnings,
            next_actions=[
                "ecad_antenna_design(kind=..., freq_hz=...)",
                "Inspect grating_lobes_deg and apply phases_deg at the feed pads." if array else
                "ecad_antenna_analyze(..., detail=True)  # S11 samples if simulated",
            ],
        )
