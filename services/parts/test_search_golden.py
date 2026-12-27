"""Plain-language searches must put the right catalog part first (no network, no engine)."""
import pytest

from services.parts.gui_rpc import _compute_routing, _local_records
from services.parts.search_relevance import sort_key, unmatched_words


def _search(query: str) -> list[dict]:
    # Without the ECAD parts, which depend on whether this machine has KiCad.
    rows = [rec for rec in _local_records(_compute_routing({"query": query}), 100)
            if rec.get("domain") != "ecad"]
    return sorted(rows, key=lambda rec: sort_key(rec, query))


@pytest.mark.parametrize("query,part_id", [
    ("M8 socket head cap screw", "fastener:ISO 4762:M8"),
    ("M5 allen bolt", "fastener:ISO 4762:M5"),
    ("M6 cap screws", "fastener:ISO 4762:M6"),
    ("M10 hex cap screw", "fastener:ISO 4017:M10"),
    ("M10 hex bolt", "fastener:ISO 4017:M10"),
    ("M6 nuts", "fastener:ISO 4032:M6"),
    ("M8 washer", "fastener:ISO 7089:M8"),
    ("6mm dowel pin", "mech_family:dowel_pin:6 mm"),
    ("M3 heat set insert", "mech_family:heat_set_insert:M3"),
    ("608 bearing", "bearing:ISO 15:608"),
    ("608-2RS", "bearing:ISO 15:608"),
    ("bearing for 8mm shaft", "bearing:ISO 15:608"),
    ("bearing 25mm bore 52mm od", "bearing:ISO 15:6205"),
    ("1/2 inch pipe elbow", "fitting:elbow:NPS0.5"),
    ("2040 extrusion", "section:T-SLOT:2040"),
    ("W8x31 beam", "section:AISC360:W8x31"),
    ("shaft coupling 5mm to 8mm", "motion:coupler:COUPLER-setscrew-5mmx8mm"),
])
def test_first_result(query, part_id):
    rows = _search(query)
    assert rows and rows[0]["part_id"] == part_id, [rec["part_id"] for rec in rows[:5]]


@pytest.mark.parametrize("query,key,size", [
    ("O-ring 10mm", "id_mm", 10.0), ("25mm aluminum round tube", "od_mm", 25.0)])
def test_first_result_is_the_nearest_size(query, key, size):
    assert _search(query)[0]["params"][key] == pytest.approx(size, rel=0.05)


@pytest.mark.parametrize("query,word", [
    ("needle bearing", "needle"), ("nylock nut M5", "nylock"), ("compression spring", "compression")])
def test_a_part_the_library_lacks_is_reported(query, word):
    assert word in unmatched_words(_search(query), query)


def test_repeated_query_matches_each_records_words_independently():
    query = "needle bearings"
    assert unmatched_words([{"title": "Needle bearing"}], query) == []
    assert unmatched_words([{"title": "Needle bearing2"}], query) == ["bearings"]
    assert unmatched_words([{"title": "Ball bearings"}], query) == ["needle"]
