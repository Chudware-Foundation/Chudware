"""A search that names a vendor asks that vendor, first and without its own name."""
from __future__ import annotations

import pytest

from services.parts import gui_rpc
from services.parts.search_relevance import live_relevant, score_record, unmatched_words
from services.parts.vendor_names import named_vendors, without_vendor


@pytest.mark.parametrize(("query", "vendors", "rest"), [
    ("LRS-50 mean well", ["meanwell"], "LRS-50"),
    ("Mean-Well LRS-50", ["meanwell"], "LRS-50"),
    ("M8 socket head screw from McMaster-Carr", ["mcmaster"], "M8 socket head screw"),
    ("mcmaster hex nut", ["mcmaster"], "hex nut"),
    ("hammer at lowe's", ["lowes"], "hammer"),
    ("Rexroth ball rail", ["boschrexroth"], "ball rail"),
    ("80/20 corner bracket", ["8020"], "corner bracket"),
    ("misumi or igus linear shaft", ["misumi", "igus"], "or igus linear shaft"),
])
def test_a_named_vendor_is_recognised(query, vendors, rest):
    assert named_vendors(query) == vendors
    assert without_vendor(query, vendors[0]) == rest


@pytest.mark.parametrize("query", ["8020 fan", "M8 socket head screw", "mcmaster", "hose 180/20", "parkerized bolt",
                                   "https://www.mcmaster.com/products/screws/", ""])
def test_nothing_else_is_taken_for_a_vendor(query):
    assert named_vendors(query) == []


def test_the_named_vendor_is_asked_first_by_the_app_and_the_ai():
    sites = gui_rpc._compute_routing({"query": "LRS-50 mean well"})["route_sites"]
    assert sites[0] == "meanwell" and "grabcad" in sites
    assert "meanwell" not in gui_rpc._compute_routing({"query": "LRS-50"})["route_sites"]


def test_the_vendor_gets_the_query_without_its_name(monkeypatch):
    from services.parts.hub import PartsHub
    asked = {}

    class Vendor:
        domain = "catalog"

        def __init__(self, site):
            self.site = self.provider_id = site

        def count(self):
            return 0

        def search(self, query, **_):
            asked[self.site] = query
            return []

    hub = PartsHub.__new__(PartsHub)
    hub._registry = type("R", (), {"providers": lambda self: [Vendor("meanwell"), Vendor("printables")]})()
    monkeypatch.setattr("services.parts.hub._is_live_only", lambda _provider: True)
    hub._search_live("LRS-50 mean well", domain="catalog", filters=None, limit=5, sites=["meanwell", "printables"])
    assert asked == {"meanwell": "LRS-50", "printables": "LRS-50 mean well"}


def test_its_own_part_ranks_above_a_case_for_it():
    def rec(site, title, **params):
        return {"part_id": f"catalog:{site}::x", "title": title, "source": "live", "domain": "catalog",
                "params": {"site": site, **params}}
    own = rec("meanwell", "LRS-50", sku="LRS-50")
    case = rec("printables", "Mean Well LRS-50-X power supply enclosure", kind="model", model_formats=["step"])
    query = "LRS-50 mean well"
    assert live_relevant(own, query) and score_record(own, query) > score_record(case, query)
    assert unmatched_words([own], query) == []


def test_a_search_page_address_is_not_a_part_number():
    item = gui_rpc._record_to_item({"part_id": "catalog:meanwell::https://www.meanwell.com/webapp/product/search.aspx?prod=LRS-50",
                                    "title": "LRS-50", "source": "live", "domain": "catalog", "params": {"site": "meanwell"}})
    assert item["part_number"] == "LRS-50"


def test_a_vendor_shown_by_itself_gets_more_time_than_a_search_that_waits_for_all(monkeypatch):
    from services.parts import hub
    monkeypatch.delenv("CHUDWARE_PARTS_LIVE_BUDGET_S", raising=False)
    together = hub._live_budget_s()
    token = hub._live_slot_held.set(True)
    try:
        assert hub._live_budget_s() >= 2 * together
    finally:
        hub._live_slot_held.reset(token)
