"""Tests for ISO 286 fit calculator.

Run: python -m pytest services/research/test_fits.py -v

Spot-check requirements:
- 20H7 = +0.021/0
- 20g6 = -0.007/-0.020
- 50H7/p6 is a press fit (interference)
"""
from __future__ import annotations

import math
import pytest

from ..research.fits import (
    FitError,
    fit_calc,
    tolerance_band,
    recommend_fit,
    iso273_clearance_hole,
    _find_range,
    _fit_recs,
)


# ──────────────────────────────────────────────────── range lookup tests ──────

class TestFindRange:
    def test_20mm_in_18_30_range(self):
        row = _find_range(20.0)
        assert row["over_mm"] == 18 and row["up_to_mm"] == 30

    def test_50mm_in_30_50_range(self):
        """ISO convention: 50 is 'up to and including 50', so it falls in 30-50."""
        row = _find_range(50.0)
        assert row["over_mm"] == 30 and row["up_to_mm"] == 50

    def test_1mm_in_1_3_range(self):
        row = _find_range(1.0)
        assert row["over_mm"] == 1 and row["up_to_mm"] == 3

    def test_500mm_in_400_500_range(self):
        row = _find_range(500.0)
        assert row["over_mm"] == 400 and row["up_to_mm"] == 500

    def test_out_of_range_low(self):
        with pytest.raises(FitError) as exc_info:
            _find_range(0.5)
        assert exc_info.value.reason == "out_of_range"

    def test_out_of_range_high(self):
        with pytest.raises(FitError) as exc_info:
            _find_range(501.0)
        assert exc_info.value.reason == "out_of_range"

    def test_3mm_in_3_6_range(self):
        """3mm: over 1 up to 3? No — it's over 3 up to 6? Check convention.
        ISO: 'over 1 up to and including 3' — so 3mm IS in the 1-3 range.
        But 'over 3 up to 6' starts at >3. So exactly 3.0 is in 1-3."""
        row = _find_range(3.0)
        assert row["over_mm"] == 1 and row["up_to_mm"] == 3

    def test_3_001mm_in_3_6_range(self):
        row = _find_range(3.001)
        assert row["over_mm"] == 3 and row["up_to_mm"] == 6


# ──────────────────────────────────────────────────── tolerance_band tests ────

class TestToleranceBand:
    """Core spot-check: 20H7 = +0.021/0, 20g6 = -0.007/-0.020."""

    def test_20H7_upper(self):
        """20H7: ES = +0.021 mm, EI = 0."""
        result = tolerance_band(20.0, "7", "H", basis="hole")
        assert result["ok"] is True
        ans = result["answer"]
        assert ans["lower_mm"] == pytest.approx(0.0, abs=1e-9)
        assert ans["upper_mm"] == pytest.approx(0.021, abs=1e-6), \
            f"20H7 ES should be +0.021, got {ans['upper_mm']}"

    def test_20g6_deviations(self):
        """20g6: es = -0.007 mm, ei = -0.020 mm."""
        result = tolerance_band(20.0, "6", "g", basis="shaft")
        assert result["ok"] is True
        ans = result["answer"]
        assert ans["upper_mm"] == pytest.approx(-0.007, abs=1e-6), \
            f"20g6 es should be -0.007, got {ans['upper_mm']}"
        assert ans["lower_mm"] == pytest.approx(-0.020, abs=1e-6), \
            f"20g6 ei should be -0.020, got {ans['lower_mm']}"

    def test_H7_source_is_table(self):
        """H7 band width is the tabulated IT7 value."""
        result = tolerance_band(20.0, "7", "H")
        assert result["source"]["kind"] == "table"

    def test_g6_source_is_table(self):
        """g6 band width is the tabulated IT6 value."""
        result = tolerance_band(20.0, "6", "g")
        assert result["source"]["kind"] == "table"

    def test_p6_source_is_table(self):
        """p shaft deviation is tabulated."""
        result = tolerance_band(50.0, "6", "p", basis="shaft")
        assert result["ok"] is True
        assert result["source"]["kind"] == "table"

    def test_50H7_band(self):
        """50H7: IT7 in 30-50 range = 25 µm. EI=0, ES=+0.025."""
        result = tolerance_band(50.0, "7", "H")
        assert result["ok"] is True
        ans = result["answer"]
        assert ans["lower_mm"] == pytest.approx(0.0, abs=1e-9)
        assert ans["upper_mm"] == pytest.approx(0.025, abs=1e-6), \
            f"50H7 ES should be +0.025, got {ans['upper_mm']}"

    def test_50p6_band(self):
        """50p6: es=+42µm, IT6=16µm, ei=+26µm. Abs: 50.026-50.042."""
        result = tolerance_band(50.0, "6", "p")
        assert result["ok"] is True
        ans = result["answer"]
        # es = +42 µm = +0.042 mm
        assert ans["upper_mm"] == pytest.approx(0.042, abs=1e-6), \
            f"50p6 es should be +0.042, got {ans['upper_mm']}"
        # ei = +26 µm = +0.026 mm
        assert ans["lower_mm"] == pytest.approx(0.026, abs=1e-6), \
            f"50p6 ei should be +0.026, got {ans['lower_mm']}"

    def test_h6_es_zero(self):
        """h shaft: fundamental deviation es=0."""
        result = tolerance_band(20.0, "6", "h")
        assert result["ok"] is True
        ans = result["answer"]
        assert ans["upper_mm"] == pytest.approx(0.0, abs=1e-9)
        # ei = -IT6 = -0.013
        assert ans["lower_mm"] == pytest.approx(-0.013, abs=1e-6)

    def test_js_symmetric(self):
        """An odd tolerance remains symmetric, including half micrometres."""
        result = tolerance_band(20.0, "7", "js")
        assert result["ok"] is True
        ans = result["answer"]
        assert ans["upper_mm"] == pytest.approx(0.0105)
        assert ans["lower_mm"] == pytest.approx(-0.0105)

    def test_unsupported_hole_degrades(self):
        result = tolerance_band(20.0, "7", "W")
        assert result["ok"] is False
        assert result["reason"] == "unsupported_hole"

    @pytest.mark.parametrize("nominal,letter,grade,lower,upper", [
        (20, "A", "7", .300, .321),
        (20, "CD", "7", .085, .106),
        (20, "EF", "7", .028, .049),
        (20, "FG", "7", .012, .033),
        (20, "D", "7", .065, .086),
        (20, "E", "7", .040, .061),
        (20, "F", "7", .020, .041),
        (20, "G", "7", .007, .028),
        (20, "J", "7", -.009, .012),
        (20, "K", "6", -.011, .002),
        (20, "K", "7", -.015, .006),
        (20, "K", "8", -.023, .010),
        (20, "K", "9", -.052, 0),
        (20, "M", "6", -.017, -.004),
        (20, "M", "7", -.021, 0),
        (20, "M", "8", -.029, .004),
        (20, "N", "6", -.024, -.011),
        (20, "N", "7", -.028, -.007),
        (20, "N", "8", -.036, -.003),
        (20, "N", "9", -.052, 0),
        (20, "P", "6", -.031, -.018),
        (20, "P", "7", -.035, -.014),
        (20, "P", "8", -.055, -.022),
        (65, "R", "7", -.060, -.030),
        (65.01, "R", "7", -.062, -.032),
        (80, "S", "7", -.078, -.048),
        (40, "U", "6", -.071, -.055),
        (20, "ZC", "7", -.201, -.180),
        (300, "M", "6", -.041, -.009),
        (3, "N", "7", -.014, -.004),
    ])
    def test_published_hole_deviations(self, nominal, letter, grade, lower, upper):
        # ISO 286 hole-limit table:
        # https://roymech.org/Useful_Tables/ISO_Tolerances/ISO_286_2H.html
        result = tolerance_band(nominal, grade, letter)
        assert result["ok"], result
        assert result["answer"]["lower_mm"] == pytest.approx(lower)
        assert result["answer"]["upper_mm"] == pytest.approx(upper)

    @pytest.mark.parametrize("nominal,letter,grade,lower,upper", [
        (20, "d", "6", -.078, -.065),
        (20, "k", "6", .002, .015),
        (20, "k", "8", 0, .033),
        (20, "m", "7", .008, .029),
        (20, "n", "6", .015, .028),
        (20, "p", "6", .022, .035),
        (65, "r", "6", .041, .060),
        (65.01, "r", "6", .043, .062),
        (80, "s", "6", .059, .078),
        (40, "u", "6", .060, .076),
    ])
    def test_published_shaft_deviations(self, nominal, letter, grade, lower, upper):
        # https://roymech.org/Useful_Tables/ISO_Tolerances/ISO_286_2s.html
        answer = tolerance_band(nominal, grade, letter)["answer"]
        assert answer["lower_mm"] == pytest.approx(lower)
        assert answer["upper_mm"] == pytest.approx(upper)

    def test_special_rule_uses_it4_and_refuses_missing_it3(self):
        assert tolerance_band(20, "5", "K")["answer"] == {
            "lower_mm": -.008, "upper_mm": .001}
        assert tolerance_band(20, "4", "K")["reason"] == "unsupported_grade"

    def test_standard_exclusions_and_missing_rows_refuse(self):
        assert not tolerance_band(1, "7", "A")["ok"]
        assert not tolerance_band(1, "9", "N")["ok"]
        assert not tolerance_band(4, "7", "T")["ok"]
        assert not tolerance_band(51, "7", "CD")["ok"]

    def test_combined_shaft_basis(self):
        result = fit_calc(20, "P7/h6")
        assert result["answer"]["hole"] == pytest.approx([-.035, -.014])
        assert result["answer"]["fit_character"] == "press"

    @pytest.mark.parametrize("series,diameter", [("fine", 8.4), ("normal", 9), ("coarse", 10)])
    def test_iso273_series(self, series, diameter):
        result = iso273_clearance_hole(8, series)
        assert result["ok"] and result["diameter_mm"] == diameter
        assert "ISO 273" in result["citation"]

    def test_iso273_refuses_unknown_sizes_and_series(self):
        assert not iso273_clearance_hole(8.1)["ok"]
        assert not iso273_clearance_hole(8, "invented")["ok"]

    def test_schema_citation(self):
        result = tolerance_band(20.0, "7", "H")
        assert result["schema"] == "aicad.calc/1"
        assert "ISO 286" in result["source"]["citation"]


# ──────────────────────────────────────────────────── fit_calc tests ─────────

class TestFitCalc:
    """Combined fit analysis tests including the three mandatory spot checks."""

    def test_20H7_g6_clearance_range(self):
        """Key spot check: 20H7/g6 is a sliding clearance fit.
        Hole [0, +0.021], shaft [-0.020, -0.007].
        Min clearance = 0 - (-0.007) = 0.007 mm.
        Max clearance = 0.021 - (-0.020) = 0.041 mm.
        """
        result = fit_calc(20.0, "H7/g6")
        assert result["ok"] is True
        ans = result["answer"]

        # Hole band
        assert ans["hole"][0] == pytest.approx(0.0, abs=1e-9)
        assert ans["hole"][1] == pytest.approx(0.021, abs=1e-6)

        # Shaft band
        assert ans["shaft"][0] == pytest.approx(-0.020, abs=1e-6)
        assert ans["shaft"][1] == pytest.approx(-0.007, abs=1e-6)

        # Clearance range
        assert ans["clearance"][0] == pytest.approx(0.007, abs=1e-6), \
            f"Min clearance should be 0.007, got {ans['clearance'][0]}"
        assert ans["clearance"][1] == pytest.approx(0.041, abs=1e-6), \
            f"Max clearance should be 0.041, got {ans['clearance'][1]}"

        # Fit character
        assert ans["fit_character"] == "clearance"

    def test_20H7_g6_absolute_sizes(self):
        result = fit_calc(20.0, "H7/g6")
        ans = result["answer"]
        assert ans["hole_absolute"][0] == pytest.approx(20.000, abs=1e-6)
        assert ans["hole_absolute"][1] == pytest.approx(20.021, abs=1e-6)
        assert ans["shaft_absolute"][0] == pytest.approx(19.980, abs=1e-6)
        assert ans["shaft_absolute"][1] == pytest.approx(19.993, abs=1e-6)

    def test_50H7_p6_is_press_fit(self):
        """50H7/p6: hole [0, +0.025], shaft [+0.026, +0.042].
        Min interference = 0.026 - 0.025 = 0.001 mm.
        Max interference = 0.042 - 0.000 = 0.042 mm.
        fit_character = 'press'.
        """
        result = fit_calc(50.0, "H7/p6")
        assert result["ok"] is True
        ans = result["answer"]

        # Hole band: H7 on 30-50 range = IT7=25µm
        assert ans["hole"][0] == pytest.approx(0.0, abs=1e-9)
        assert ans["hole"][1] == pytest.approx(0.025, abs=1e-6)

        # Shaft band: p6 on 30-50 range, es=+42µm, IT6=16µm, ei=+26µm
        assert ans["shaft"][0] == pytest.approx(0.026, abs=1e-6)
        assert ans["shaft"][1] == pytest.approx(0.042, abs=1e-6)

        # Clearance (negative = interference)
        # min_clr = hole_min - shaft_max = 0.000 - 0.042 = -0.042
        # max_clr = hole_max - shaft_min = 0.025 - 0.026 = -0.001
        assert ans["clearance"][0] == pytest.approx(-0.042, abs=1e-6)
        assert ans["clearance"][1] == pytest.approx(-0.001, abs=1e-6)

        # Press fit
        assert ans["fit_character"] == "press", \
            f"50H7/p6 should be press fit, got {ans['fit_character']!r}"

    def test_H7_k6_transition_fit(self):
        """H7/k6 at 20mm should be transition (some clearance, some interference possible)."""
        result = fit_calc(20.0, "H7/k6")
        assert result["ok"] is True
        ans = result["answer"]
        assert ans["fit_character"] == "transition"

    def test_H7_m6_recommended_transition_fit(self):
        result = fit_calc(20.0, "H7/m6")
        assert result["ok"] is True
        assert result["answer"]["shaft"] == pytest.approx([0.008, 0.021])
        assert result["answer"]["fit_character"] == "transition"

    def test_shaft_only_input(self):
        result = fit_calc(20.0, "g6")
        assert result["ok"] is True
        ans = result["answer"]
        assert ans["hole"] is None
        assert ans["shaft"] is not None
        assert ans["shaft"][1] == pytest.approx(-0.007, abs=1e-6)
        assert ans["clearance"] is None

    def test_hole_only_input(self):
        result = fit_calc(20.0, "H7")
        assert result["ok"] is True
        ans = result["answer"]
        assert ans["shaft"] is None
        assert ans["hole"][1] == pytest.approx(0.021, abs=1e-6)
        assert ans["clearance"] is None

    def test_envelope_schema(self):
        result = fit_calc(20.0, "H7/g6")
        assert result["schema"] == "aicad.calc/1"
        assert result["calc"] == "fit_calc"
        assert "ISO 286" in result["source"]["citation"]
        assert result["units"] == "mm"

    def test_prefilled_recorded(self):
        pf = {"nominal": "doc_eval_measure F7"}
        result = fit_calc(20.0, "H7/g6", prefilled=pf)
        assert result["ok"] is True
        assert result["inputs"]["prefilled"] == pf

    def test_bad_fit_string(self):
        result = fit_calc(20.0, "JUNK")
        assert result["ok"] is False
        assert result["reason"] == "bad_fit"

    def test_out_of_range_nominal(self):
        result = fit_calc(600.0, "H7/g6")
        assert result["ok"] is False
        assert "out_of_range" in result["reason"]

    def test_backslash_separator(self):
        """Accept backslash as fit separator."""
        result = fit_calc(20.0, r"H7\g6")
        assert result["ok"] is True

    def test_source_kind_table_for_p_shaft(self):
        """p shaft uses tabulated data -> source.kind=table."""
        result = fit_calc(50.0, "H7/p6")
        assert result["source"]["kind"] == "table"

    def test_source_kind_table_for_g_shaft(self):
        result = fit_calc(20.0, "H7/g6")
        assert result["source"]["kind"] == "table"


# ──────────────────────────────────── every size and letter against the standard ─────

# Read by eye from the scanned pages of ISO 286-1:1988 (Tables 1, 2 and 3), published as IS 919-1:1993 at
# https://law.resource.org/pub/in/bis/S01/is.919.1.1993.pdf . Not copied from fits.py. In micrometres.
_STD_GRADES = """
3 3 4 6 10 14 25 40 60 100 | 6 4 5 8 12 18 30 48 75 120 | 10 4 6 9 15 22 36 58 90 150
18 5 8 11 18 27 43 70 110 180 | 30 6 9 13 21 33 52 84 130 210 | 50 7 11 16 25 39 62 100 160 250
80 8 13 19 30 46 74 120 190 300 | 120 10 15 22 35 54 87 140 220 350 | 180 12 18 25 40 63 100 160 250 400
250 14 20 29 46 72 115 185 290 460 | 315 16 23 32 52 81 130 210 320 520 | 400 18 25 36 57 89 140 230 360 570
500 20 27 40 63 97 155 250 400 630"""
# Upper size limit, then upper deviation of shafts d e f g and lower deviation of j5/j6, j7, k4-k7, m, n, p.
_STD_MAIN = """
3 20 14 6 2 -2 -4 0 2 4 6 | 6 30 20 10 4 -2 -4 1 4 8 12 | 10 40 25 13 5 -2 -5 1 6 10 15
18 50 32 16 6 -3 -6 1 7 12 18 | 30 65 40 20 7 -4 -8 2 8 15 22 | 50 80 50 25 9 -5 -10 2 9 17 26
80 100 60 30 10 -7 -12 2 11 20 32 | 120 120 72 36 12 -9 -15 3 13 23 37 | 180 145 85 43 14 -11 -18 3 15 27 43
250 170 100 50 15 -13 -21 4 17 31 50 | 315 190 110 56 17 -16 -26 4 20 34 56
400 210 125 62 18 -18 -28 4 21 37 62 | 500 230 135 68 20 -20 -32 5 23 40 68"""
# Upper size limit, then a b c (upper) and r s t u v x y z za zb zc (lower) of shafts; "." is an empty cell.
_STD_FINE = """
3 270 140 60 10 14 . 18 . 20 . 26 32 40 60 | 6 270 140 70 15 19 . 23 . 28 . 35 42 50 80
10 280 150 80 19 23 . 28 . 34 . 42 52 67 97 | 14 290 150 95 23 28 . 33 . 40 . 50 64 90 130
18 290 150 95 23 28 . 33 39 45 . 60 77 108 150 | 24 300 160 110 28 35 . 41 47 54 63 73 98 136 188
30 300 160 110 28 35 41 48 55 64 75 88 118 160 218 | 40 310 170 120 34 43 48 60 68 80 94 112 148 200 274
50 320 180 130 34 43 54 70 81 97 114 136 180 242 325 | 65 340 190 140 41 53 66 87 102 122 144 172 226 300 405
80 360 200 150 43 59 75 102 120 146 174 210 274 360 480 | 100 380 220 170 51 71 91 124 146 178 214 258 335 445 585
120 410 240 180 54 79 104 144 172 210 254 310 400 525 690 | 140 460 260 200 63 92 122 170 202 248 300 365 470 620 800
160 520 280 210 65 100 134 190 228 280 340 415 535 700 900 | 180 580 310 230 68 108 146 210 252 310 380 465 600 780 1000
200 660 340 240 77 122 166 236 284 350 425 520 670 880 1150 | 225 740 380 260 80 130 180 258 310 385 470 575 740 960 1250
250 820 420 280 84 140 196 284 340 425 520 640 820 1050 1350 | 280 920 480 300 94 158 218 315 385 475 580 710 920 1200 1550
315 1050 540 330 98 170 240 350 425 525 650 790 1000 1300 1700 | 355 1200 600 360 108 190 268 390 475 590 730 900 1150 1500 1900
400 1350 680 400 114 208 294 435 530 660 820 1000 1300 1650 2100
450 1500 760 440 126 232 330 490 595 740 920 1100 1450 1850 2400
500 1650 840 480 132 252 360 540 660 820 1000 1250 1600 2100 2600"""
# Upper size limit, J6 J7 J8 (upper deviation), then the correction for grades 5 to 8 (IT5 up to IT8).
_STD_HOLES = """
3 2 4 6 0 0 0 0 | 6 5 6 10 1 3 4 6 | 10 5 8 12 2 3 6 7 | 18 6 10 15 3 3 7 9 | 30 8 12 20 3 4 8 12
50 10 14 24 4 5 9 14 | 80 13 18 28 5 6 11 16 | 120 16 22 34 5 7 13 19 | 180 18 26 41 6 7 15 23
250 22 30 47 6 9 17 26 | 315 25 36 55 7 9 20 29 | 400 29 39 60 7 11 21 32 | 500 33 43 66 7 13 23 34"""


def _std(text):
    rows = [r.split() for line in text.strip().splitlines() for r in line.split("|")]
    return {int(r[0]): [None if v == "." else int(v) for v in r[1:]] for r in rows}


class TestAgainstTheStandard:
    """Both limits of every letter and grade 5 to 12, at the top and just above the bottom of each size step."""

    def _check(self, size, grade, letter, lower, upper):
        got = tolerance_band(size, str(grade), letter, "hole" if letter[0].isupper() else "shaft")
        assert got["ok"], (size, letter, grade, got)
        assert [got["answer"]["lower_mm"], got["answer"]["upper_mm"]] == pytest.approx(
            [lower / 1000, upper / 1000], abs=1e-9), (size, letter, grade)

    def test_shafts_and_holes(self):
        grades, main, fine, holes = map(_std, (_STD_GRADES, _STD_MAIN, _STD_FINE, _STD_HOLES))
        previous = 1.0
        for top, steps in fine.items():
            wide = next(t for t in grades if top <= t)
            for size in (previous + 0.01, float(top)):
                for grade in range(5, 13):
                    it = grades[wide][grade - 4]
                    fixed = dict(zip("defg", main[wide][:4])) | dict(zip("abc", steps[:3])) | {"h": 0}
                    for letter, gap in fixed.items():
                        self._check(size, grade, letter, -gap - it, -gap)
                        self._check(size, grade, letter.upper(), gap, gap + it)
                    k, m, n, p = main[wide][6:]
                    tight = {"m": m, "n": n, "p": p} | dict(zip(
                        ("r", "s", "t", "u", "v", "x", "y", "z", "za", "zb", "zc"), steps[3:]))
                    tight["k"] = k if grade <= 7 else 0
                    for letter, low in tight.items():
                        if low is None:
                            continue
                        self._check(size, grade, letter, low, low + it)
                        # Table 3: K, M, N up to grade 8 and P to ZC up to grade 7 get the correction;
                        # above that K is 0 and N is 0 except in the smallest step.
                        if letter in ("k", "m", "n"):
                            top_dev = -(k if letter == "k" else low)
                            if grade <= 8:
                                top_dev += holes[wide][3 + grade - 5]
                            elif letter == "k" or (letter == "n" and top > 3):
                                top_dev = 0
                        else:
                            top_dev = -low + (holes[wide][3 + grade - 5] if grade <= 7 else 0)
                        if letter == "m" and grade == 6 and wide == 315:
                            top_dev = -9  # footnote 4
                        self._check(size, grade, letter.upper(), top_dev - it, top_dev)
                    if grade in (5, 6, 7):
                        low = main[wide][5 if grade == 7 else 4]
                        self._check(size, grade, "j", low, low + it)
                    if grade in (6, 7, 8):
                        up = holes[wide][grade - 6]
                        self._check(size, grade, "J", up - it, up)
            previous = top


class TestAgentSheets:
    """The fit tables the copilot reads must be the ones fit_calc gives."""

    def test_clearance_tables(self):
        import re
        from pathlib import Path
        agent = Path(__file__).parents[1] / "agent"
        seen = 0
        for name, sizes in (("prompts/shared/cheatsheets/fits.md", (5, 8, 15, 25, 35)),
                            ("advisor/context_packs/tolerance_fits.md", (20,))):
            for line in (agent / name).read_text(encoding="utf-8").splitlines():
                fit = re.search(r"\| (H\d+/[a-z]\d+) ", line)
                ranges = re.findall(r"([+−]?[\d.]+?)(?:…|\.\.)([+−]?[\d.]+)", line)
                if not fit or len(ranges) != len(sizes):
                    continue
                for size, pair in zip(sizes, ranges):
                    want = [float(v.replace("−", "-")) for v in pair]
                    assert fit_calc(size, fit[1])["answer"]["clearance"] == pytest.approx(want, abs=1e-9), (name, line)
                    seen += 1
        assert seen == 36

    def test_clearance_holes(self):
        import re
        from pathlib import Path
        text = (Path(__file__).parents[1] / "agent/advisor/context_packs/fastener_pattern.md").read_text(encoding="utf-8")
        rows = re.findall(r"- M(\d+): +clearance ([\d.]+) mm", text)
        assert len(rows) == 7
        for size, hole in rows:
            assert iso273_clearance_hole(int(size))["diameter_mm"] == float(hole)


# ──────────────────────────────────────────────────── recommend_fit tests ─────

class TestRecommendFit:
    def test_sliding_gives_H7g6(self):
        result = recommend_fit("sliding")
        assert result["ok"] is True
        classes = result["answer"][0]["recommended_classes"]
        assert "H7/g6" in classes

    def test_press_fit_character(self):
        result = recommend_fit("press fit")
        assert result["ok"] is True
        assert result["answer"][0]["character"] == "press"

    def test_bearing_journal_returns_clearance(self):
        result = recommend_fit("bearing")
        assert result["ok"] is True
        # any bearing recommendation should include clearance or transition
        characters = [r["character"] for r in result["answer"]]
        assert any(c in ("clearance", "transition_to_press") for c in characters)

    def test_bearing_seats_name_one_part_only(self):
        # A bearing ring is not an H7 hole or an h6 shaft, so a pair would give the wrong fit.
        for text in ("bearing inner ring", "bearing outer ring"):
            classes = recommend_fit(text)["answer"][0]["recommended_classes"]
            assert not any("/" in c for c in classes)
        assert recommend_fit("bearing outer ring")["answer"][0]["recommended_classes"][0] == "H7"

    def test_quoted_clearance_is_fit_calc_at_a_named_size(self):
        assert recommend_fit("sliding")["answer"][0]["clearance_mm_at_25_mm"] == {"H7/g6": [0.007, 0.041]}

    def test_unknown_keyword_degrades(self):
        result = recommend_fit("xyzzy_nonexistent")
        assert result["ok"] is False
        assert result["reason"] == "not_found"

    def test_envelope_schema(self):
        result = recommend_fit("run")
        assert result["schema"] == "aicad.calc/1"
        assert result["calc"] == "recommend_fit"
        assert result["source"]["kind"] == "table"

    def test_empty_function_degrades(self):
        result = recommend_fit("")
        assert result["ok"] is False

    def test_dowel_recommendation(self):
        result = recommend_fit("dowel pin")
        assert result["ok"] is True
        # Should recommend p6 or n6
        all_classes = [c for r in result["answer"] for c in r["recommended_classes"]]
        assert any("p6" in c or "n6" in c for c in all_classes)

    def test_every_recommended_class_is_computable(self):
        failures = []
        for row in _fit_recs():
            for fit_class in row["recommended_classes"]:
                result = fit_calc(20.0, fit_class)
                if not result.get("ok"):
                    failures.append((row["id"], fit_class, result.get("reason")))
        assert failures == []


# ──────────────────────────────────────────────────── envelope conformance ────

class TestCalc1Conformance:
    """Verify aicad.calc/1 shape has all required keys."""

    REQUIRED_KEYS = {"schema", "ok", "calc", "answer", "units",
                     "equation", "inputs", "source", "notes"}
    SOURCE_KEYS = {"kind", "citation"}

    def _check(self, result: dict) -> None:
        missing = self.REQUIRED_KEYS - set(result)
        assert not missing, f"Missing keys: {missing}"
        assert set(result["source"]) >= self.SOURCE_KEYS
        assert result["schema"] == "aicad.calc/1"
        assert isinstance(result["notes"], list)

    def test_fit_calc_conformance(self):
        self._check(fit_calc(20.0, "H7/g6"))

    def test_tolerance_band_conformance(self):
        self._check(tolerance_band(20.0, "7", "H"))

    def test_recommend_fit_conformance(self):
        self._check(recommend_fit("sliding"))
