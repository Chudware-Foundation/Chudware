"""Structural analysis MCP tools — member forces, deflections, D/C ratios.

  struct_analyze(doc_path, load_combo)          -> member forces, deflections, reactions
  struct_check(doc_path, load_combo)            -> member verdicts + what was not checked
  struct_estimate(doc_path, rates_path="")      -> completeness-aware cost estimate

All three are dispatched to the C++ core (libchudware ``struct_*`` RPCs, ``core/structural/``)
via ``core_bridge`` — the legacy Python oracle (``engine_oracle/structural/``) is no longer
imported here. The RPC params take ``doc`` (inline aicad.structure/1 object) or ``doc_path``;
results mirror these handlers' payloads minus the transport ``ok`` wrapper.

Soft solver/schema failures ride in-band at rc 0 as ``{code, message, detail}`` (see
``core/structural/structural_rpc.cpp``) and are surfaced as the normal ``{ok:False, ...}``
error envelope. A missing engine / stale lib without the ``struct_*`` dispatch raises
``CoreError`` — reported as ``solver_unavailable`` (the analogue of the old
PyNite-absent path).
"""
from __future__ import annotations

from mcp.server.fastmcp import FastMCP

from . import core_bridge as cb
from .core_bridge import CoreError

from services.mcp.cad_tools import _dumps, _err


def _struct_rpc(method: str, params: dict) -> str:
    """One ``struct_*`` RPC wrapped in the MCP ``ok`` envelope.

    The C++ result IS the handler payload minus ``ok``; an in-band
    ``{code, message, detail}`` result is a soft failure, a ``CoreError`` means the
    engine itself is unavailable (not staged / stale lib without the dispatch).
    """
    try:
        r = cb.call(method, params)
    except CoreError as e:
        return _dumps({
            "ok": False,
            "error": f"structural solver unavailable ({e})",
            "code": "solver_unavailable",
            "detail": getattr(e, "detail", None),
        })
    except Exception as e:  # noqa: BLE001 - surface as a fixable result, not a transport crash
        return _err(e)
    if isinstance(r, dict) and r.get("code") and r.get("message"):
        return _dumps({
            "ok": False,
            "error": r["message"],
            "code": r["code"],
            "detail": r.get("detail"),
        })
    if not isinstance(r, dict):
        return _dumps({"ok": False, "error": f"{method} returned a non-object payload"})
    if method in ("struct_check", "struct_estimate"):
        # ``complete`` is the core's authoritative coverage verdict.  Keep every
        # partial row/total and its reason, but do not let a transport-level wrapper
        # turn unavailable checks or a partial estimate into a successful result.
        return _dumps({**r, "ok": r.get("complete") is True})
    return _dumps({"ok": True, **r})


def register_structural_tools(mcp: FastMCP) -> None:
    @mcp.tool()
    def struct_analyze(doc_path: str, load_combo: str = "DEAD_LIVE",
                       second_order: bool = False) -> str:
        """Run member-force and deflection analysis on a structural document.

        Args:
            doc_path: Path to a JSON ``aicad.structure/1`` document. A load case takes
                ``kind`` (dead/live/wind/snow), ``gravity`` (direction), ``distributed``,
                ``point``, ``self_weight: true`` and ``element_ids`` (default: every member).
            load_combo: Strength: ``DEAD_ONLY`` (1.4D), ``DEAD_LIVE`` (1.2D+1.6L),
                ``DEAD_LIVE_SNOW``, ``DEAD_SNOW_LIVE``, ``DEAD_SNOW_WIND``,
                ``DEAD_WIND_LIVE_SNOW``, ``UPLIFT_WIND`` (0.9D+1.0W). Allowable stress:
                ``ASD_DEAD``, ``ASD_DEAD_LIVE``, ``ASD_DEAD_SNOW``, ``ASD_DEAD_WIND``,
                ``ASD_DEAD_LIVE_SNOW``, ``ASD_DEAD_LIVE_WIND_SNOW``, ``ASD_UPLIFT_WIND``.
            second_order: Include P-Delta (equilibrium on the displaced joints). Split a
                slender member into several elements to capture its own bowing as well. A frame
                that buckles returns an error with the load factor at which it does.

        Returns JSON ``{ok, load_combo, units, results:[...], reactions:[...]}`` with
        legacy governing force/deflection channels plus additive local-axis components
        and support reactions. Forces are N, moments N·mm, and deflections mm.
        Elastic. ``self_weight_included`` says whether a load case asked for self weight, and
        ``loads_not_included`` names any load whose kind is in no requested combination.
        ``dc_ratio``/``pass`` stay null here.
        """
        return _struct_rpc("struct_analyze", {"doc_path": doc_path, "load_combo": load_combo,
                                              "second_order": second_order})

    @mcp.tool()
    def struct_check(doc_path: str, load_combo: str = "DEAD_LIVE") -> str:
        """Check steel and wood members against AISC 360-16 and the 2018 NDS; preliminary only.

        Steel (LRFD, A36 and A992): tension yield, column buckling with slender walls (E3, E7),
        lateral-torsional and local buckling in bending (F2, F3, F6, F7, F8), shear (G2, G4, G5,
        G6), combined loads (H1-1), with second-order forces by the direct analysis method.
        Rolled W and S shapes, RHS/HSS and CHS/pipe.
        Wood (ASD): df_no2, spf_no2, cedar_no2 in solid rectangles, dry and at normal
        temperature: column and beam stability, tension, bending, shear, combined loads.
        Both: total-load deflection against L/240.

        A joint shortens a column only in a direction in which a support or the rest of the
        structure holds it with the stiffness AISC Appendix 6 asks for, and braces a beam
        flange only through a support or a held member framing in sideways. The lengths used are
        in each row. Set ``unbraced_length_mm`` when something not modelled, such as a deck,
        holds the flange. L/240 uses each element's own length, so a span drawn in several
        pieces is judged more strictly.

        Not checked, and named in ``missing_checks``: torsion; bending of channels, solid bars
        and built-up I shapes; deep RHS that could twist; other grades; wood columns that can
        sway. Never checked: connections, bolt holes, bearing, foundations, seismic loads.

        Every ASCE 7-16 dead, live, snow and wind combination that the loads call for is checked
        as well as ``load_combo``. Wind acts only in the direction given: run each direction.

        Each row has ``status``: "evaluated" (``passed`` is a real verdict), "not_checked"
        (``missing_checks`` and ``reason`` say what is missing; ``dc_ratio`` is null and
        ``partial_dc_ratio`` covers only what was checked) or "unavailable".

        Args:
            doc_path: Path to a JSON ``aicad.structure/1`` document.
            load_combo: An extra combination, named as in ``struct_analyze``.

        Returns JSON ``{ok, load_combo, load_combos_checked, units, complete, passed, reason,
        method, self_weight_included, loads_not_included, limitations, disclaimer,
        results:[...]}``. ``complete`` is false, and therefore ``ok`` is false, when any member
        is not fully checked. ``passed`` is true only when every member is fully checked and
        none fails.
        """
        return _struct_rpc("struct_check", {"doc_path": doc_path, "load_combo": load_combo})

    @mcp.tool()
    def struct_estimate(doc_path: str, rates_path: str = "") -> str:
        """Estimate structural material and installation costs from a table of approximate rates.

        Quantities are board-feet for lumber, net-section weight for steel, concrete
        volume for footings, and explicit fastener assumptions. The rates are unverified US
        approximations, not vendor prices; all lumber uses the cedar rate (``rate_note``), and a
        stud wall is not priced.

        Args:
            doc_path: Path to a JSON ``aicad.structure/1`` document.
            rates_path: Optional JSON rate-table override. Unreadable, malformed,
                negative, or non-finite overrides fail rather than silently falling back.

        Returns JSON ``{ok, complete, total_is_partial, unestimated_element_ids,
        line_items, fastener_line, total_material_cost, total_labor_cost, total_cost,
        currency, rate_table_date, disclaimer}``. Common ``ok`` follows ``complete``;
        incomplete estimates retain useful partial line items, totals, and reasons.
        """
        return _struct_rpc("struct_estimate", {"doc_path": doc_path, "rates_path": rates_path})
