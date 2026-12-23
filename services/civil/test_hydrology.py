"""Deterministic hand-equation and conservation V&V; no external engine daemon.

Numerical sources are cited beside each independent expectation. These tests
compare units, physical invariants and named refusals, not just result wiring.
"""
import json
import math
import re
from pathlib import Path

import numpy as np
import pytest

from services.civil.errors import CivilError
from services.civil import hydrology as h


def refused(reason, function, *args, **kwargs):
    with pytest.raises(CivilError) as error:
        function(*args, **kwargs)
    assert error.value.reason == reason


def test_rational_ten_hectare_si_conversion():
    # HDS-2 §5.3, Q=C i A: 10 ha=100000 m², mm/h→m/s divides by 3.6e6.
    result = h.rational_peak(0.5, 50, 100000)
    assert result["flow_m3s"] == pytest.approx(0.6944444444444444, rel=1e-12)
    assert h.rational_peak(0, 50, 100000)["flow_m3s"] == 0
    refused("invalid_runoff_coefficient", h.rational_peak, 1.01, 50, 100000)
    refused("invalid_parameter", h.rational_peak, 0.5, float("nan"), 100000)


def test_area_weighted_composites_not_unweighted_means():
    assert h.composite_c([{"area_m2": 100, "c": 0.2}, {"area_m2": 300, "c": 0.8}])["c"] == pytest.approx(0.65)
    assert h.composite_cn([{"area_m2": 100, "cn": 50}, {"area_m2": 300, "cn": 90}])["cn"] == 80
    refused("invalid_composite", h.composite_cn, [{"area_m2": 1, "cn": 0}])
    refused("invalid_composite", h.composite_c, [])


def test_cn_closed_form_initial_abstraction_and_impervious_boundary():
    # TR-55 chapter 2 eqs. 2-1/2-2. The assignment's ≈69.6 mm is a typo;
    # P=125,CN=80,Ia/S=.2 actually gives 71.73657565415243 mm.
    storage = 25400 / 80 - 254
    expected = (125 - 0.2 * storage) ** 2 / (125 + 0.8 * storage)
    result = h.scs_runoff_depth(125, 80)
    assert result["storage_mm"] == 63.5
    assert result["runoff_mm"] == pytest.approx(expected, rel=1e-12)
    assert result["runoff_mm"] == pytest.approx(71.73657565415243)
    assert h.scs_runoff_depth(12.7, 80)["runoff_mm"] == 0
    assert h.scs_runoff_depth(0, 100)["runoff_mm"] == 0
    assert h.scs_runoff_depth(125, 100)["runoff_mm"] == 125
    alternate = h.scs_runoff_depth(125, 80, ia_ratio=0.05)
    assert alternate["runoff_mm"] == pytest.approx((125 - 0.05 * storage) ** 2 / (125 + 0.95 * storage))
    assert alternate["runoff_mm"] > expected
    refused("invalid_curve_number", h.scs_runoff_depth, 125, 101)
    refused("invalid_parameter", h.scs_runoff_depth, 125, 0)


def test_idf_two_dimensional_log_interpolation_and_no_extrapolation():
    table = {"durations_s": [300, 1200], "return_periods_yr": [2, 8],
             "intensities_mm_h": [[100, 200], [50, 100]]}
    # Both coordinates are geometric midpoints; intensity geometric mean=100.
    assert h.idf_intensity(table, 600, 4)["intensity_mm_h"] == pytest.approx(100)
    assert h.idf_intensity(table, 300, 2)["intensity_mm_h"] == pytest.approx(100)
    assert h.idf_intensity(table, 1200, 8)["intensity_mm_h"] == pytest.approx(100)
    refused("outside_idf_table", h.idf_intensity, table, 299, 4)
    refused("outside_idf_table", h.idf_intensity, table, 600, 8.1)
    refused("invalid_idf_table", h.idf_intensity, {**table, "durations_s": [1200, 300]}, 600, 4)


def test_noaa_pfds_csv_depth_intensity_and_si_provenance():
    # NOAA Atlas 14 vol.2 v3, PDS, 38.90°N 77.04°W: 5-min estimates
    # .355/.425 inch at ARI1/2; official CSV endpoint provenance and original
    # format are recorded in hydrology_noaa_pfds_reference.json.
    # 60-day row from the same NOAA response: 11.0/13.0 inch.
    text = "NOAA Atlas 14 Volume 2 Version 3\nPrecipitation frequency estimates (inches)\nAverage recurrence interval (years)\nDuration,1,2\n5-min,0.355,0.425\n60-day,11.0,13.0\n\nUpper confidence limits\n5-min,0.390,0.467\n"
    table = h.idf_from_csv(text)
    assert table["durations_s"] == [300, 5184000]
    assert table["return_periods_yr"] == [1, 2]
    assert table["intensities_mm_h"][0][0] == pytest.approx(0.355 * 25.4 * 12)
    assert table["intensities_mm_h"][1][1] == pytest.approx(13 * 25.4 / (60 * 24))
    assert table["provenance"]["units_in"] == "inches"
    intensity = h.idf_from_csv("Precipitation intensity (inches/hour)\nDuration,2,10\n5-min,1.0,2.0\n1-hr,0.5,1.0\n")
    assert intensity["intensities_mm_h"] == [[25.4, 50.8], [12.7, 25.4]]
    metric = h.idf_from_csv("Precipitation depth (mm)\nDuration,2,10\n5-min,10,20\n1-hr,30,60\n")
    assert metric["intensities_mm_h"] == [[120, 240], [30, 60]]
    refused("idf_units_unknown", h.idf_from_csv, "Duration,2,10\n5-min,10,20")
    refused("invalid_idf_csv", h.idf_from_csv, "Depth in mm\nDuration,2,10\n5-min,10")
    refused("unsupported_idf_frequency", h.idf_from_csv, "Depth in mm\nAnnual exceedance probability\nDuration,2,10\n5-min,10,20")


def test_original_noaa_csv_header_duration_colons_and_rounded_intensities():
    fixture = json.loads(Path(__file__).with_name("data").joinpath("hydrology_noaa_pfds_reference.json").read_text())
    depth = h.idf_from_csv(fixture["depth_csv"])
    assert depth["durations_s"] == [300, 600, 900, 1800, 3600, 7200, 10800, 21600, 43200, 86400,
                                     172800, 259200, 345600, 604800, 864000, 1728000, 2592000, 3888000, 5184000]
    assert depth["return_periods_yr"] == [1, 2, 5, 10, 25, 50, 100, 200, 500, 1000]
    assert h.idf_intensity(depth, 86400, 100)["intensity_mm_h"] == pytest.approx(8.32 * 25.4 / 24)
    assert h.idf_intensity(depth, 5184000, 1000)["intensity_mm_h"] == pytest.approx(25.6 * 25.4 / 1440)
    intensity = h.idf_from_csv(fixture["intensity_csv"])
    assert intensity["intensities_mm_h"][0] == [108, 130, 154, 172, 195, 212, 229, 245, 265, 282]
    assert intensity["intensities_mm_h"][-1] == [0] * 10
    assert "rounded_zero_intensities_require_depth_export_for_log_interpolation" in intensity["warnings"]
    # Positive short-duration values remain usable even when an unrelated
    # long-duration cell is rounded to zero. Never invent a nonzero replacement.
    assert h.idf_intensity(intensity, 300, 2)["intensity_mm_h"] == pytest.approx(130)
    refused("nonpositive_idf_intensity", h.idf_intensity, intensity, 5184000, 2)


def test_tr55_travel_times_consistent_us_to_si_conversion():
    # TR-55 eq.3-3 in customary units; 100ft, n=.15, P2=3in, slope=.01.
    expected_sheet = 0.007 * (0.15 * 100) ** 0.8 / (3 ** 0.5 * 0.01 ** 0.4) * 3600
    sheet = h.sheet_flow_time(30.48, 0.01, 0.15, 76.2)
    assert sheet["travel_time_s"] == pytest.approx(expected_sheet)
    assert sheet["warnings"] == []
    assert h.sheet_flow_time(30.4801, 0.01, 0.15, 76.2)["warnings"] == ["sheet_flow_length_exceeds_100_ft"]
    paved = h.shallow_flow_time(30.48, 0.01, paved=True)
    unpaved = h.shallow_flow_time(30.48, 0.01, paved=False)
    assert paved["travel_time_s"] == pytest.approx(100 / (20.3282 * 0.1))
    assert unpaved["travel_time_s"] == pytest.approx(100 / (16.1345 * 0.1))
    # SI Manning, R=1m,n=.02,S=.01 -> V=5m/s, L=100m ->20s.
    channel = h.channel_flow_time(100, 0.01, 0.02, 2, 2)
    assert channel["velocity_ms"] == 5
    assert channel["travel_time_s"] == 20
    segments = [{"type": "sheet", "length": 30.48, "slope": 0.01, "n": 0.15, "p2_mm": 76.2},
                {"type": "shallow", "length_m": 30.48, "slope": 0.01, "paved": True},
                {"type": "channel", "length_m": 100, "slope": 0.01, "n": 0.02, "area_m2": 2, "wetted_perimeter_m": 2}]
    assert h.time_of_concentration(segments)["tc_s"] == pytest.approx(expected_sheet + paved["travel_time_s"] + 20)
    refused("invalid_parameter", h.sheet_flow_time, 20, 0, 0.15, 76.2)
    refused("unsupported_tc_segment", h.time_of_concentration, [{"type": "magic"}])


@pytest.mark.parametrize("prf", [100, 300, 484, 600])
def test_unit_hydrograph_unit_volume_and_full_tail(prf):
    result = h.nrcs_unit_hydrograph(1e6, 3600, 60, peak_rate_factor=prf)
    # One millimeter over 1km² is 1000m³, independently integrated.
    volume = float(np.trapezoid(result["q_m3s"], result["t_s"]))
    assert volume == pytest.approx(1000, rel=0.005)
    assert result["q_m3s"][0] == result["q_m3s"][-1] == 0
    assert min(result["q_m3s"]) >= 0
    assert result["lag_s"] == 2160
    assert result["time_to_peak_s"] == 2190
    # NEH 16A: qp=PRF A_mi² depth_in / Tp_hr, converted to m³/s.
    expected_peak = prf * (1e6 / 2589988.110336) / 25.4 / (2190 / 3600) * 0.028316846592
    assert result["peak_m3s"] == pytest.approx(expected_peak, rel=0.01)
    assert json.loads(json.dumps(result))["volume_m3"] == pytest.approx(1000)


def test_unit_hydrograph_has_published_484_shape_not_a_triangle():
    # Choose Tc=570s,dt=36s -> Tp=360s, so all Table16-1 tenths land on knots.
    result = h.nrcs_unit_hydrograph(10000, 570, 36)
    q = result["q_m3s"]
    assert q[5] / q[10] == pytest.approx(0.47)
    assert q[17] / q[10] == pytest.approx(0.46)
    assert q[30] / q[10] == pytest.approx(0.055)
    assert q[45] / q[10] == pytest.approx(0.005)
    refused("unsupported_peak_rate_factor", h.nrcs_unit_hydrograph, 10000, 3600, 60, 700)


@pytest.mark.parametrize("kind,half_fraction", [("scs_type_i", 0.684), ("scs_type_ia", 0.664),
                                                   ("scs_type_ii", 0.663), ("scs_type_iii", 0.5)])
def test_design_storm_published_midpoint_and_total(kind, half_fraction):
    # SCS table transcriptions with provenance in hydrology_nrcs_tables.json.
    storm = h.design_storm(kind, 125, 86400, 1800)
    assert storm["cumulative_mm"][24] == pytest.approx(125 * half_fraction)
    assert sum(storm["depth_mm"]) == pytest.approx(125)
    assert min(storm["depth_mm"]) >= 0
    assert storm["t_s"][-1] == 86400
    refused("unsupported_scs_duration", h.design_storm, kind, 125, 43200, 1800)


@pytest.mark.parametrize("kind,printed", [
    # WSDOT Highway Runoff Manual (2014), Appendix 4C, Tables 4C-3 and 4C-4, read in the document.
    ("scs_type_ia", {7.5: .310, 7.6: .331, 7.8: .379, 8.0: .425, 12.0: .664, 12.7: .690, 18.0: .860, 20.5: .925}),
    ("scs_type_ii", {6.0: .08, 10.0: .181, 11.0: .235, 11.5: .283, 11.7: .354, 11.8: .431, 11.9: .568, 12.0: .663, 12.1: .682, 12.5: .735, 18.0: .921}),
    # City of Victoria, Texas, Drainage Criteria Manual (2007), Table 4-2, read in the document.
    ("scs_type_iii", {4.0: .043, 8.0: .114, 10.5: .217, 11.5: .298, 11.7: .339, 11.9: .416, 12.0: .5, 12.1: .584, 12.5: .702, 17.5: .919})])
def test_six_minute_tables_match_printed_government_tables(kind, printed):
    storm = h.design_storm(kind, 1, 86400, 360)
    for hour, value in printed.items():
        assert storm["cumulative_mm"][round(10 * hour)] == pytest.approx(value, abs=0.00051), hour


def test_storm_tables_rise_from_zero_to_one_and_name_their_source():
    data = h._tables()
    for kind in ("scs_type_i", "scs_type_ia", "scs_type_ii", "scs_type_iii"):
        table = data["storms"][kind]
        assert len(table) == 241 and table[0] == 0 and table[-1] == 1 and min(np.diff(table)) > 0
    assert [f["file"] for f in data["provenance"]["storms_files"]] == ["WinTR-20.exe", "WinTR55.exe"]
    assert "WinTR-20 1.11.11" in h.design_storm("scs_type_i", 100)["method"]["reference"]


def test_scs_storm_with_a_step_that_hides_the_burst_is_refused():
    catchment = {"area_m2": 1e5, "cn": 80, "tc_s": 900}
    storm = {step: h.design_storm("scs_type_iii", 100, 86400, step) for step in (360, 600, 1800)}
    assert storm[360]["warnings"] == [] and "too low" in storm[600]["warnings"][0]
    refused("storm_step_too_coarse", h.runoff_hydrograph, catchment, storm[600], 600)
    # Up to a quarter of Tc a longer step is allowed, with the wider band.
    result = h.runoff_hydrograph({**catchment, "tc_s": 7200}, storm[1800], 1800)
    assert any("14 % below" in w for w in result["warnings"])


def test_rainfall_that_is_not_the_storm_it_names_is_refused():
    # A hyetograph made with the old half-hour tables would otherwise get the new, narrower band.
    storm = h.design_storm("scs_type_ii", 100, 86400, 300)
    edited = {**storm, "depth_mm": np.repeat(np.reshape(storm["depth_mm"], (-1, 6)).mean(axis=1), 6).tolist()}
    catchment = {"area_m2": 1e5, "cn": 80, "tc_s": 1800}
    refused("storm_table_mismatch", h.runoff_hydrograph, catchment, edited, 300)
    assert h.runoff_hydrograph(catchment, {k: edited[k] for k in ("t_s", "depth_mm")}, 300)["ok"]


def test_alternating_blocks_preserve_idf_incremental_depths():
    # DDF sqrt(duration) curve: 10,20,30,40mm at 300,600,900,1200s.
    # Constant increments here cannot detect block ordering, so use 10,16,20,22.
    depths = [10, 16, 20, 22]
    durations = [300, 600, 900, 1200]
    table = {"durations_s": durations, "return_periods_yr": [10],
             "intensities_mm_h": [[d * 3600 / t] for d, t in zip(depths, durations)]}
    storm = h.design_storm("idf_alternating_block", 22, 1200, 300,
                           idf={"table": table, "return_period_yr": 10})
    assert storm["depth_mm"] == pytest.approx([4, 10, 6, 2])
    assert storm["total_depth_mm"] == pytest.approx(22)
    bad = {**table, "intensities_mm_h": [[120], [30], [20], [15]]}
    refused("nonmonotonic_idf_depth", h.design_storm, "idf_alternating_block", 10, 1200, 300,
            idf={"table": bad, "return_period_yr": 10})


def test_cn_runoff_convolution_conserves_volume_and_counts_ia_once():
    area = 100000
    storm = h.design_storm("scs_type_ii", 125, 86400, 300)
    result = h.runoff_hydrograph({"area_m2": area, "cn": 80, "tc_s": 3600}, storm, 300)
    expected_depth = (125 - 12.7) ** 2 / (125 - 12.7 + 63.5)
    expected_volume = area * expected_depth / 1000
    assert sum(result["excess_depth_mm"]) == pytest.approx(expected_depth)
    assert np.trapezoid(result["q_m3s"], result["t_s"]) == pytest.approx(expected_volume, rel=0.005)
    assert abs(result["mass_balance_error_pct"]) < 0.5
    assert result["t_s"][-1] > 86400  # Must include runoff recession after storm.
    assert result["q_m3s"][0] == result["q_m3s"][-1] == 0
    dry = h.runoff_hydrograph({"area_m2": area, "cn": 80, "tc_s": 3600}, h.design_storm("scs_type_i", 1, 86400, 300), 300)
    assert dry["volume_m3"] == dry["peak_m3s"] == 0
    refused("time_grid_mismatch", h.runoff_hydrograph, {"area_m2": area, "cn": 80, "tc_s": 3600}, storm, 600)


def test_modified_puls_linear_reservoir_against_exponential_decay():
    # dS/dt=-kS -> S=S0 exp(-kt). S=1000*stage, Q=kS, k=.0002/s.
    # Exact supplied linear rating permits independent analytic V&V, not a mock.
    k, initial_storage, duration = 0.0002, 1000, 3600
    rating = {"type": "rating_curve", "stage_discharge": [[0, 0], [10, k * 10000]]}
    result = h.modified_puls({"t_s": [0, duration], "q_m3s": [0, 0]}, [[0, 0], [10, 10000]], [rating], 1, 60)
    expected = initial_storage * math.exp(-k * duration)
    assert result["final_storage_m3"] == pytest.approx(expected, rel=0.0001)
    assert result["outflow_hydrograph"]["q_m3s"][-1] == pytest.approx(k * expected, rel=0.0001)
    assert result["outflow_volume_m3"] + result["final_storage_m3"] == pytest.approx(initial_storage, abs=1e-7)
    assert abs(result["mass_balance_error_pct"]) < 0.5


def test_modified_puls_attenuates_peak_and_delays_it_to_falling_limb():
    inflow = {"t_s": [0, 600, 1200, 1800, 7200], "q_m3s": [0, 1, 2, 1, 0]}
    # Linear reservoir k=.001/s, storage=1000stage. Analytical linear-system
    # convolution guarantees attenuation for zero initial storage and one peak.
    rating = {"type": "rating_curve", "stage_discharge": [[0, 0], [20, 20]]}
    result = h.modified_puls(inflow, [[0, 0], [20, 20000]], [rating], 0, 60)
    assert result["peak_outflow_m3s"] < result["peak_inflow_m3s"]
    assert result["peak_outflow_time_s"] > result["peak_inflow_time_s"]
    assert result["peak_attenuation_pct"] > 0
    assert abs(result["mass_balance_error_pct"]) < 0.5
    assert result["inflow_volume_m3"] == pytest.approx(np.trapezoid(inflow["q_m3s"], inflow["t_s"]))
    assert result["initial_storage_m3"] + result["inflow_volume_m3"] == pytest.approx(result["outflow_volume_m3"] + result["final_storage_m3"], abs=1e-7)


def test_puls_retains_irregular_inflow_knots_and_refuses_overflow():
    inflow = {"t_s": [0, 137, 467, 1000], "q_m3s": [0, 1, 0.5, 0]}
    result = h.modified_puls(inflow, [[0, 0], [10, 10000]], [], 0, 60)
    expected = np.trapezoid(inflow["q_m3s"], inflow["t_s"])
    assert result["final_storage_m3"] == pytest.approx(expected)
    assert result["inflow_volume_m3"] == pytest.approx(expected)
    assert 137 in result["outflow_hydrograph"]["t_s"]
    assert result["peak_outflow_m3s"] == 0
    refused("stage_storage_exceeded", h.modified_puls, inflow, [[0, 0], [1, 10]], [], 0, 60)
    fast_rating = {"type": "rating_curve", "stage_discharge": [[0, 0], [10, 1000]]}
    refused("routing_timestep_too_large", h.modified_puls, {"t_s": [0, 100], "q_m3s": [0, 0]},
            [[0, 0], [10, 10000]], [fast_rating], 1, 100)


def test_outlet_weirs_riser_and_submerged_orifice_closed_forms():
    g, cd = 9.80665, 0.62
    # Sharp-crested free-flow equations from HEC-22 outlet-structure methods.
    rectangular = {"type": "weir", "crest_m": 0, "width_m": 2, "cd": cd}
    assert h.outlet_flow(rectangular, 0.5)["flow_m3s"] == pytest.approx((2 / 3) * cd * math.sqrt(2 * g) * 2 * 0.5 ** 1.5)
    notch = {"type": "weir", "shape": "v_notch", "crest_m": 0, "angle_deg": 90, "cd": cd}
    assert h.outlet_flow(notch, 0.5)["flow_m3s"] == pytest.approx((8 / 15) * cd * math.sqrt(2 * g) * 0.5 ** 2.5)
    # Entire aperture submerged on both sides: Δhead is constant, so integral
    # must equal exact Cd*A*sqrt(2gΔhead), not a free-discharge approximation.
    orifice = {"type": "orifice", "invert_m": 0, "diameter_m": 1, "cd": cd, "tailwater_m": 1}
    assert h.outlet_flow(orifice, 1.5)["flow_m3s"] == pytest.approx(cd * math.pi / 4 * math.sqrt(2 * g * 0.5), rel=1e-8)
    riser = {"type": "riser", "crest_m": 0, "diameter_m": 1, "cd": cd, "orifice_cd": 0.6}
    for head in [0.001, 0.1, 1, 2]:
        expected = min((2 / 3) * cd * math.sqrt(2 * g) * math.pi * head ** 1.5,
                       0.6 * math.pi / 4 * math.sqrt(2 * g * head))
        assert h.outlet_flow(riser, head)["flow_m3s"] == pytest.approx(expected)
    refused("submerged_weir_unsupported", h.outlet_flow, {**rectangular, "tailwater_m": 0.1}, 0.5)
    refused("reverse_outlet_flow_unsupported", h.outlet_flow, orifice, 0.5)


def test_partial_orifice_flow_is_continuous_at_midpoint_and_crown():
    orifice = {"type": "orifice", "invert_m": 0, "diameter_m": 1, "cd": 0.62}
    assert h.outlet_flow(orifice, -0.01)["flow_m3s"] == 0
    previous = 0
    for head in [0.001, 0.1, 0.25, 0.5, 0.75, 1, 2]:
        q = h.outlet_flow(orifice, head)["flow_m3s"]
        assert q > previous
        previous = q
    for boundary in [0.5, 1]:
        below = h.outlet_flow(orifice, boundary - 1e-6)["flow_m3s"]
        above = h.outlet_flow(orifice, boundary + 1e-6)["flow_m3s"]
        assert above == pytest.approx(below, rel=2e-5)


def test_tr55_worked_examples_runoff_and_time_of_concentration():
    # TR-55 (June 1986) example 2-1: P = 6.0 in, CN 70 -> Q = 2.81 in (table interpolation).
    assert h.scs_runoff_depth(6.0 * 25.4, 70)["runoff_mm"] / 25.4 == pytest.approx(2.81, abs=0.01)
    # Example 3-1: 0.30 h sheet + 0.24 h shallow + 0.99 h channel = 1.53 h.
    ft = 0.3048
    result = h.time_of_concentration([
        {"type": "sheet", "length_m": 100 * ft, "slope": 0.01, "n": 0.24, "p2_mm": 3.6 * 25.4},
        {"type": "shallow", "length_m": 1400 * ft, "slope": 0.01},
        {"type": "channel", "length_m": 7300 * ft, "slope": 0.005, "n": 0.05,
         "area_m2": 27 * ft ** 2, "wetted_perimeter_m": 28.2 * ft}])
    assert [s["travel_time_s"] / 3600 for s in result["segments"]] == pytest.approx(
        [0.30, 0.24, 0.99], abs=0.006)
    assert result["tc_s"] / 3600 == pytest.approx(1.53, abs=0.005)


def test_neh630_example_16_1_composite_flood_hydrograph():
    # NRCS NEH Part 630 chapter 16 (March 2007), example 16-1: 4.6 mi2, Tc 2.3 h, CN 85, 6 h
    # gauged storm in 0.3 h steps -> peak 2,356 ft3/s at 6.3 h, volume 10,022.7 ft3/s h.
    accumulated = [0, .37, .87, 1.40, 1.89, 2.24, 2.48, 2.63, 2.70, 2.70, 2.70, 2.71, 2.77, 2.91,
                   3.20, 3.62, 4.08, 4.43, 4.70, 4.90, 5.00]
    dt = 0.3 * 3600
    storm = {"t_s": [i * dt for i in range(21)], "depth_mm": (np.diff(accumulated) * 25.4).tolist()}
    result = h.runoff_hydrograph({"area_m2": 4.6 * 2589988.110336, "cn": 85, "tc_s": 2.3 * 3600},
                                 storm, dt)
    q = np.array(result["q_m3s"]) / 0.028316846592
    assert result["runoff_depth_mm"] / 25.4 == pytest.approx(3.37, abs=0.005)
    assert q[2:12] == pytest.approx([17, 90, 275, 590, 978, 1334, 1566, 1629, 1528, 1310], abs=8)
    assert q.max() == pytest.approx(2356, rel=0.005)
    assert result["peak_time_s"] == pytest.approx(6.3 * 3600)
    assert np.trapezoid(q, result["t_s"]) / 3600 == pytest.approx(10022.7, rel=0.005)


# TR-55 (1986) Table F-1, unit peak discharge coefficients at Ia/P = 0.10, read in the document.
_TR55_PEAK = {"scs_type_i": (2.30550, -0.51429, -0.11750), "scs_type_ia": (2.03250, -0.31583, -0.13748),
              "scs_type_ii": (2.55323, -0.61512, -0.16403), "scs_type_iii": (2.47317, -0.51848, -0.17083)}
_CFS = 0.028316846592
_ACRE = 4046.8564224


def _peak_over_tr55(kind, ratio, tc_h, dt=300):
    # A separate route to the same peak: log qu = C0 + C1 log Tc + C2 (log Tc)^2, peak = qu*Am*Q.
    # CN is chosen so that the initial loss is exactly ``ratio`` of the rain.
    result = h.runoff_hydrograph({"area_m2": 250 * _ACRE, "cn": 25400 / (ratio * 152.4 / 0.2 + 254), "tc_s": tc_h * 3600},
                                 h.design_storm(kind, 152.4, 86400, dt), dt)
    c0, c1, c2 = _TR55_PEAK[kind] if ratio <= 0.1 else _TR55_PEAK_DRY[kind, ratio]
    log_tc = math.log10(tc_h)
    published = 10 ** (c0 + c1 * log_tc + c2 * log_tc ** 2) * (250 / 640) * result["runoff_depth_mm"] / 25.4
    (low, high), = [map(int, re.search(r"(\d+) % below to (\d+) % above", w).groups()) for w in result["warnings"] if "% below" in w]
    assert abs(result["mass_balance_error_pct"]) < 0.6  # a step as long as Tc samples the returned ordinates thinly
    return result["peak_m3s"] / _CFS / published, 1 - low / 100, 1 + high / 100


@pytest.mark.parametrize("kind", sorted(_TR55_PEAK))
@pytest.mark.parametrize("tc_h", [0.1, 0.15, 0.2, 0.3, 0.5, 0.75, 0.99, 1.0, 1.5, 2.0, 3.0, 5.0, 10.0])
def test_scs_peaks_agree_with_the_tr55_graphical_method(kind, tc_h):
    for dt in (60, 300, 360):
        ratio, low, high = _peak_over_tr55(kind, 0.1, tc_h, dt)
        assert low <= ratio <= high, dt
        assert 0.92 <= ratio <= 1.11, dt


def test_tr55_example_4_1_peak():
    # TR-55 (1986) Example 4-1, read in the document: 250 acres, CN 75, Tc 1.53 h, Type II, 6.0 in -> 345 cfs.
    result = h.runoff_hydrograph({"area_m2": 250 * _ACRE, "cn": 75, "tc_s": 1.53 * 3600},
                                 h.design_storm("scs_type_ii", 152.4, 86400, 300), 300)
    assert result["runoff_depth_mm"] / 25.4 == pytest.approx(3.28, abs=0.005)
    assert result["peak_m3s"] / _CFS == pytest.approx(345, rel=0.05)


def test_coarse_rainfall_for_a_short_tc_is_called_out():
    catchment = {"area_m2": 1e5, "cn": 80, "tc_s": 900}
    coarse = {"t_s": [0, 1800, 3600, 5400], "depth_mm": [10, 40, 10]}
    fine = {"t_s": [225 * i for i in range(25)], "depth_mm": [d / 8 for d in (10, 40, 10) for _ in range(8)]}
    assert any("too long for a time of concentration" in w for w in h.runoff_hydrograph(catchment, coarse, 1800)["warnings"])
    assert h.runoff_hydrograph(catchment, fine, 225)["warnings"] == []
    # The same rain gives the same peak at any reporting step: the convolution step follows Tc.
    peaks = [h.runoff_hydrograph(catchment, s, dt)["peak_m3s"] for s, dt in ((coarse, 1800), (fine, 225))]
    assert peaks[0] == pytest.approx(peaks[1], rel=0.01)


# TR-55 (1986) Table F-1 at Ia/P = 0.30 and 0.50, read in the document.
_TR55_PEAK_DRY = {
    ("scs_type_i", 0.3): (2.10624, -0.45695, -0.02835), ("scs_type_i", 0.5): (1.67889, -0.06930, 0.0),
    ("scs_type_ia", 0.3): (1.72657, -0.19826, 0.02633), ("scs_type_ia", 0.5): (1.63417, -0.09100, 0.0),
    ("scs_type_ii", 0.3): (2.46532, -0.62257, -0.11657), ("scs_type_ii", 0.5): (2.20282, -0.51599, -0.01259),
    ("scs_type_iii", 0.3): (2.39628, -0.51202, -0.13245), ("scs_type_iii", 0.5): (2.17772, -0.36803, -0.09525)}


@pytest.mark.parametrize("kind,ratio", sorted(_TR55_PEAK_DRY))
def test_stated_peak_band_also_holds_for_drier_catchments(kind, ratio):
    for tc_h in (0.1, 0.2, 0.3, 0.5, 1.0, 1.5, 2.0, 3.0, 5.0, 10.0):
        found, low, high = _peak_over_tr55(kind, ratio, tc_h)
        assert low <= found <= high, tc_h


@pytest.mark.parametrize("ratio", [0.001, 0.03])
def test_stated_peak_band_also_holds_for_nearly_paved_ground(ratio):
    # TR-55 (1986) chapter 4: below the tabulated Ia/P the limiting value, 0.1, applies.
    for kind in _TR55_PEAK:
        for tc_h in (0.1, 0.2, 0.5, 0.99, 2.0, 5.0):
            found, low, high = _peak_over_tr55(kind, ratio, tc_h, 360)
            assert low <= found <= high, (kind, tc_h)


def test_scs_peaks_outside_the_tr55_method_say_they_are_unchecked():
    storm = h.design_storm("scs_type_ii", 100, 86400, 300)
    for change in ({"tc_s": 300}, {"tc_s": 40000}, {"cn": 40}, {"peak_rate_factor": 300}):
        result = h.runoff_hydrograph({"area_m2": 1e5, "cn": 80, "tc_s": 3600, **change}, storm, 300)
        assert any("no check behind it" in w for w in result["warnings"]), change


def test_curve_number_limits_of_tr55_are_called_out():
    # TR-55 (1986) p. 2-11, read in the document: less accurate below 0.5 in of runoff; not for CN under 40.
    assert any("below 40" in w for w in h.scs_runoff_depth(300, 39)["warnings"])
    assert any("0.5 in" in w for w in h.scs_runoff_depth(40, 70)["warnings"])
    assert h.scs_runoff_depth(150, 75)["warnings"] == []


def test_routing_says_when_the_step_or_the_hydrograph_is_too_short():
    pond, outlet = [[0, 0], [3, 3000]], [{"type": "orifice", "cd": .6, "diameter_m": .5, "invert_m": 0}]
    inflow = {"t_s": [0, 600, 1200], "q_m3s": [0, 2, 0]}
    good = h.modified_puls({"t_s": [0, 600, 1200, 7200], "q_m3s": [0, 2, 0, 0]}, pond, outlet, 0, 60)
    assert good["warnings"] == []
    coarse = h.modified_puls({"t_s": [0, 3600, 7200], "q_m3s": [0, .8, 0]}, pond, outlet, 0, 3600)
    assert any("depend on the time step" in w for w in coarse["warnings"])
    cut = h.modified_puls({"t_s": [0, 600], "q_m3s": [0, 2]}, pond, outlet, 0, 60)
    assert any("still rising" in w for w in cut["warnings"])
    assert h.modified_puls(inflow, pond, outlet, 0, 60)["peak_outflow_m3s"] == pytest.approx(good["peak_outflow_m3s"], rel=.01)


@pytest.mark.parametrize("call", [
    lambda: h.runoff_hydrograph({"area_m2": 1e5, "cn": 80, "tc_s": 900, "ia": .05}, {"t_s": [0, 60], "depth_mm": [1]}, 60),
    lambda: h.time_of_concentration([{"type": "shallow", "length_m": 100, "slope": .01, "is_paved": True}]),
    lambda: h.outlet_flow({"type": "weir", "cd": .6, "crest_m": 0, "width_m": 2, "end_contractions": 2}, 1),
])
def test_unknown_hydrology_inputs_are_refused_by_name(call):
    with pytest.raises(CivilError) as error:
        call()
    assert error.value.reason == "unknown_input"


def test_paving_of_a_pervious_curve_number_is_counted():
    # TR-55 (1986) p. 2-9, read in the document: pervious CN 61 with 20 % connected paving gives CN 68.
    assert h.composite_curve_number({"cn": 61, "imperv_pct": 20, "cn_basis": "pervious"})[0] == pytest.approx(68, abs=.5)
    storm = {"t_s": [0, 300, 600], "depth_mm": [60, 60]}
    catchment = {"area_m2": 1e5, "cn": 61, "imperv_pct": 80, "tc_s": 1200}
    silent = h.runoff_hydrograph(catchment, storm, 300)
    paved = h.runoff_hydrograph({**catchment, "cn_basis": "pervious"}, storm, 300)
    assert paved["runoff_depth_mm"] == pytest.approx(h.scs_runoff_depth(120, 61+.8*37)["runoff_mm"])
    assert paved["runoff_depth_mm"] > 2.5*silent["runoff_depth_mm"]
    assert any("imperv_pct is not used" in w for w in silent["warnings"])
    stated = h.runoff_hydrograph({**catchment, "cn_basis": "composite"}, storm, 300)
    assert not any("imperv_pct" in w for w in stated["warnings"])
