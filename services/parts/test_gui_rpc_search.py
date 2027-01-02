"""Parts Library GUI search routing in a desktop build without CEF."""
from __future__ import annotations

import json
import threading
import time
from types import SimpleNamespace

import pytest

from services.parts import gui_rpc


def test_servo_routes_to_public_cad_while_cef_vendors_are_skipped(monkeypatch):
    from services import parts

    servo = {
        "part_id": "mech_family:hobby_servo:MG90S", "domain": "mech_family",
        "title": "Micro hobby servo MG90S", "designation": "MG90S",
        "params": {"family": "hobby_servo", "size": "MG90S"},
        "geometry_ref": {"kind": "core_family", "family": "hobby_servo", "size": "MG90S"},
        "source": "local", "sourcing": [],
    }
    searched = []
    entered = threading.Event()
    release = threading.Event()
    owner = ("pytest", f"gui-search-{id(servo):x}")
    caller = threading.current_thread()
    real_owner_key = gui_rpc.owner_key
    monkeypatch.setattr(gui_rpc, "owner_key",
                        lambda: owner if threading.current_thread() is caller else real_owner_key())

    def local_search(query, *, domain=None, limit=20, include_live=True, **kwargs):
        searched.append((query, include_live))
        assert not include_live  # instant layer must not start a blocking browser fan-out
        return [dict(servo)]

    monkeypatch.setattr(parts, "search", local_search)
    monkeypatch.setattr(gui_rpc, "_family_size_options", lambda records: None)
    monkeypatch.setattr(gui_rpc, "_index_status", lambda: {"building": False, "count": 1})
    monkeypatch.setattr(gui_rpc, "_cef_unavailable", lambda: True)
    monkeypatch.setattr(gui_rpc, "_vendor_cache_get", lambda *args: None)
    monkeypatch.setattr(gui_rpc, "_vendor_cache_put", lambda *args: None)
    fetched = []

    def public_models(site, query):
        entered.set()
        release.wait()
        fetched.append((site, query))
        return [{"part_id": "catalog:printables::https://www.printables.com/model/123-servo",
                 "domain": "catalog", "title": "MG90S servo CAD",
                 "params": {"site": "printables"}, "source": "live",
                 "license": "CC BY 4.0"}]

    monkeypatch.setattr(gui_rpc, "_community_records", public_models)
    query = {"query": "MG90S", "limit": 50, "live": False}
    local = gui_rpc._parts_search(query, lambda *_: None)
    assert local["ok"] and local["results"][0]["id"] == servo["part_id"]
    assert local["results"][0]["placeable"] and local["results"][0]["score"] == 100
    assert searched == [("MG90S", False)]

    try:
        started = gui_rpc._parts_search_live_start(query, lambda *_: None)
        assert started["ok"] and started["sites"] == ["printables"]
        assert len(started["notices"]) == 1
        assert started["notices"][0]["reason"] == "cef_unavailable"
        deadline = time.monotonic() + 2.0
        assert entered.wait(max(0.0, deadline - time.monotonic())), \
            "public CAD worker did not start"
        with gui_rpc._live_lock:
            threads = [t for t, stored_owner in gui_rpc._live_threads.items()
                       if stored_owner == owner]
        assert len(threads) == 1
        pending = gui_rpc._parts_search_live_poll({"token": started["token"]}, lambda *_: None)
        assert pending["done"] is False
        release.set()
        threads[0].join(timeout=max(0.0, deadline - time.monotonic()))
        assert not threads[0].is_alive(), "public CAD worker did not finish in time"
        polled = gui_rpc._parts_search_live_poll({"token": started["token"]}, lambda *_: None)
        assert polled["done"] and fetched == [("printables", "MG90S")]
        assert len(polled["results"]) == 1
        assert polled["results"][0]["license"] == "CC BY 4.0"
        assert polled["results"][0]["source"] == "live"
        assert polled["notices"] == started["notices"]
    finally:
        release.set()
        with gui_rpc._live_lock:
            threads = [t for t, stored_owner in gui_rpc._live_threads.items()
                       if stored_owner == owner]
        for thread in threads:
            thread.join()


def test_public_cad_result_prefers_model_identity_and_displays_selected_file(monkeypatch):
    from services.browser import adapters
    from services.browser.adapters import printables

    hits = [
        {"url": f"https://www.printables.com/model/{number}-{slug}", "title": title,
         "license": "CC BY 4.0"}
        for number, slug, title in (
            (10, "micro-servo-mg90s", "Micro Servo MG90S"),
            (20, "mg90s-servo-motor-model", "MG90S Servo Motor Model"),
            (30, "mg90s-servo-pulley", "MG90S Servo Pulley"),
            (40, "mg90s-servo-gears", "MG90S Servo Gears"),
        )
    ]
    monkeypatch.setattr(adapters, "get_adapter",
                        lambda site: SimpleNamespace(key=site, search=lambda query: hits))

    def details(query, variables):
        assert "p0:print(" in query and "p3:print(" in query
        return {"data": {
            "p0": {"stls": [{"name": "MG90S-body.stl"},
                            {"name": "MicroServoMG90S.step"}]},
            "p1": {"stls": [{"name": "MG90S Servo Motor.stl"}]},
            "p2": {"stls": [{"name": "MG90S_Pulley.stl"},
                            {"name": "Servo Finger v1.step"}]},
            "p3": {"stls": [{"name": "MG90S_gears.step"}]},
        }}

    monkeypatch.setattr(printables, "_query", details)
    records = gui_rpc._community_records("printables", "MG90S")
    items = [gui_rpc._record_to_item({**rec, "score": gui_rpc._search_score(rec, "MG90S")})
             for rec in records]
    by_title = {item["name"]: item for item in items}
    assert by_title["Micro Servo MG90S"]["file_name"] == "MicroServoMG90S.step"
    assert by_title["MG90S Servo Pulley"]["file_name"] == "Servo Finger v1.step"
    assert by_title["MG90S Servo Pulley"]["part_number"] == "Servo Finger v1.step"
    assert (by_title["Micro Servo MG90S"]["score"] >
            by_title["MG90S Servo Motor Model"]["score"] >
            by_title["MG90S Servo Gears"]["score"] >
            by_title["MG90S Servo Pulley"]["score"])

    monkeypatch.setattr(gui_rpc, "_cef_unavailable", lambda: True)
    monkeypatch.setattr(gui_rpc, "_index_status", lambda: {"building": False, "count": 0})
    monkeypatch.setattr(gui_rpc, "_family_size_options", lambda records: None)
    monkeypatch.setattr("services.parts.search", lambda *args, **kwargs: [])
    combined = gui_rpc._parts_search({"query": "MG90S", "live": True}, None)
    assert combined["ok"]
    assert [item["name"] for item in combined["results"][:2]] == [
        "Micro Servo MG90S", "MG90S Servo Motor Model"]


def test_manifest_record_download_and_insert_use_shared_acquisition(monkeypatch, tmp_path):
    from services import parts
    from services.mcp import core_bridge
    from services.parts import parts_library

    part_id = "bearing:bundle:6205"
    pending = {"part_id": part_id, "title": "6205 bearing", "domain": "bearing",
               "artifact": {"path": "objects/6205.step"}, "geometry_ref": None}
    item = gui_rpc._record_to_item(pending)
    assert not item["downloaded"] and not item["placeable"] and item["downloadable"]
    path = tmp_path / "6205.step"
    path.write_bytes(b"model")
    acquired = {**pending, "geometry_ref": {"kind": "import_file", "path": str(path)}}
    calls = []
    monkeypatch.setattr(parts_library, "acquire_part", lambda pid, **kw:
                        calls.append((pid, kw)) or acquired)
    monkeypatch.setattr(parts, "get", lambda pid, **kw:
                        calls.append((pid, kw)) or acquired)
    monkeypatch.setattr(core_bridge, "call", lambda method, params:
                        calls.append((method, params)) or {"ok": True, "doc_id": "doc1"})
    result = gui_rpc._parts_download({"item_id": part_id, "include_live": False}, lambda *_: None)
    assert result["ok"] and result["downloaded"]
    assert calls[-1] == (part_id, {"offline": True})
    item = gui_rpc._record_to_item(acquired)
    assert item["downloaded"] and item["placeable"] and not item["downloadable"]
    result = gui_rpc._parts_insert_into_doc({"item_id": part_id, "include_live": False}, lambda *_: None)
    assert result["ok"]
    assert calls[-2] == (part_id, {"include_live": False, "acquire": True})
    assert calls[-1][1]["record"] == acquired


def test_solid_models_rank_before_meshes_but_after_the_librarys_own_part():
    from services.parts.search_relevance import score_record, sort_key

    def live(title, formats=()):
        return {"part_id": f"catalog:x::{title}", "title": title, "domain": "catalog", "source": "live",
                "params": {"site": "x", "kind": "model", "model_formats": list(formats)}}

    mesh, solid = live("SG90 Servo Valve Control"), live("SG90 - Micro Servo", ["STEP or IGES"])
    assert sorted([mesh, solid], key=lambda rec: sort_key(rec, "sg90 servo"))[0] is solid
    plain, gadget = live("SG90 Servo", ["step"]), live("SG90 Servo Motor Module for Arduino", ["step"])
    assert sorted([gadget, plain], key=lambda rec: sort_key(rec, "sg90 servo"))[0] is plain
    own = {"part_id": "bearing:608", "title": "Deep-Groove Ball Bearing 608", "designation": "608",
           "domain": "bearing", "params": {}}
    assert score_record(own, "608 bearing") > score_record(live("608 Bearing", ["step"]), "608 bearing")


def test_a_data_sheet_ranks_behind_the_part_unless_asked_for():
    from services.parts.search_relevance import score_record
    sheet = {"part_id": "catalog:x::sheet", "title": "SG90", "domain": "catalog", "source": "live",
             "params": {"site": "x", "kind": "document", "mpn": "SG90"}}
    servo = {**sheet, "title": "SG90 - Micro Servo", "params": {"site": "x", "kind": "model"}}
    assert score_record(sheet, "sg90 servo") < score_record(servo, "sg90 servo")
    assert score_record(sheet, "sg90 datasheet") >= 90


def test_grabcad_is_asked_before_the_shops():
    from services.parts.gui_rpc import _compute_routing
    assert _compute_routing({"query": "xt60 connector"})["route_sites"][0] == "grabcad"


@pytest.mark.parametrize("query", ["sg90 servo", "NEMA 17 stepper motor 60mm"])
def test_a_guessed_category_does_not_hide_the_users_own_parts(monkeypatch, query):
    from services import parts
    from services.parts.gui_rpc import _compute_routing, _local_records
    asked = []
    monkeypatch.setattr(parts, "search", lambda q, *, domain=None, **_: asked.append(domain) or [])
    routing = _compute_routing({"query": query})
    assert routing["inferred"] and "library" not in routing["domain"]
    _local_records(routing, 5)
    assert "library" in asked[0] and set(routing["domain"]) < set(asked[0])


def test_offline_gui_search_never_starts_live_provider(monkeypatch):
    from services import parts
    calls = []
    monkeypatch.setattr(parts, "search", lambda query, **kw: calls.append(kw) or [])
    monkeypatch.setattr(gui_rpc, "_family_size_options", lambda records: None)
    monkeypatch.setattr(gui_rpc, "_index_status", lambda: {})
    result = gui_rpc._parts_search({"query": "bearing", "live": True, "include_live": False},
                                   lambda *_: None)
    assert result["ok"]
    # The inferred category first, then the whole library since it held nothing.
    assert [call["domain"] for call in calls] == [["bearing", "library"], None]
    assert not any(call["include_live"] for call in calls)
    started = gui_rpc._parts_search_live_start({"query": "bearing", "include_live": False},
                                               lambda *_: None)
    assert started["ok"] and started["done"] and started["sites"] == []


@pytest.mark.parametrize("files, missing", [
    ({"chudware": b"\x7fELF...--cef-daemon\0..."}, False),
    ({"chudware": b"\x7fELF...this build has no CEF backend\0"}, True),
    ({"chudware": b"\x7fELF... says nothing about a browser"}, False),
    ({"chudware": b""}, False),
    ({"chudware.exe": b"MZ... a launcher", "chudware.dll": b"MZ...--cef-daemon\0..."}, False),
    ({"chudware.exe": b"MZ...this build has no CEF backend\0"}, True),
], ids=["linux", "linux-no-cef", "unsure", "empty", "windows-launcher", "windows-no-cef"])
def test_an_installed_build_finds_its_own_browser(monkeypatch, tmp_path, files, missing):
    """An installed app has no CMakeCache.txt beside it, so the program itself is read.
    Only its own words that it has no browser may stop the search."""
    from services.browser import cef_client, driver
    folder = tmp_path / "usr" / "bin"
    folder.mkdir(parents=True)
    for name, image in files.items():
        (folder / name).write_bytes(image)
    binary = folder / next(iter(files))
    monkeypatch.setattr(driver, "headless_backend", lambda: "cef")
    monkeypatch.setattr(cef_client, "resolve_cef_bin", lambda: binary)
    assert gui_rpc._cef_unavailable() is missing


def test_windows_searches_with_the_installed_browser(monkeypatch):
    """Edge or Chrome does the searching there, so the program is never inspected."""
    from services.browser import cef_client, driver
    monkeypatch.delenv(driver.ENV_PW_BACKEND, raising=False)
    monkeypatch.setattr(cef_client, "resolve_cef_bin", lambda: pytest.fail("looked for CEF"))
    monkeypatch.setattr(driver.sys, "platform", "win32")
    assert gui_rpc._cef_unavailable() is False


def test_browsing_a_category_asks_vendors_for_one_thing():
    from services.parts import taxonomy

    def walk(node):
        yield node
        for child in node.get("children") or []:
            yield from walk(child)

    hints = {str(h).strip() for root in taxonomy.load_taxonomy()["categories"] for n in walk(root)
             for h in [*(n.get("query_terms") or []), n.get("browse_term", "")]}
    for root in taxonomy.load_taxonomy()["categories"]:
        for node in walk(root):
            routing = gui_rpc._compute_routing({"query": "", "category_id": node["id"]})
            assert routing["vendor_query"] in hints | {""}, node["id"]
            typed = gui_rpc._compute_routing({"query": "608 bearing", "category_id": node["id"]})
            assert typed["vendor_query"] == "608 bearing"


def test_broad_categories_ask_for_something_people_buy():
    assert gui_rpc._browse_query("structural_stock") == "bar stock"
    assert gui_rpc._browse_query("tools.cutting_tools") == "end mill"
    assert gui_rpc._browse_query("tools.cutting_tools.reamers") == "reamer"


def test_finding_a_model_uses_the_same_browser_check(monkeypatch):
    from services.browser import driver
    from services.parts import model_matcher
    monkeypatch.setattr(driver, "backend_available", lambda name: True)
    monkeypatch.setattr(gui_rpc, "_cef_unavailable", lambda: False)
    assert len(model_matcher._cad_adapters()) > 1
    monkeypatch.setattr(gui_rpc, "_cef_unavailable", lambda: True)
    assert [a.key for a in model_matcher._cad_adapters()] == ["printables"]


def test_a_vendor_without_a_browse_term_asks_for_a_search(monkeypatch):
    monkeypatch.setattr(gui_rpc, "_cef_unavailable", lambda: False)
    started = gui_rpc._parts_search_live_start({"query": "", "category_id": "vendors.industrial_supply.mcmaster"}, lambda *_: None)
    assert started["ok"] and started["done"] and started["sites"] == []
    assert [n["reason"] for n in started["notices"]] == ["query_required"]


def test_a_vendor_entry_searches_that_vendor_only():
    routing = gui_rpc._compute_routing(
        {"query": "608 bearing", "category_id": "vendors.industrial_supply.mcmaster"})
    assert routing["route_sites"] == ["mcmaster"]


def test_a_new_search_waits_for_a_vendor_still_answering_the_last_one():
    site = "pytest-busy-vendor"
    first = gui_rpc._wait_for_turn(site, {})
    got = []
    waiting = threading.Thread(target=lambda: got.append(gui_rpc._wait_for_turn(site, {})))
    replaced = threading.Thread(target=lambda: got.append(gui_rpc._wait_for_turn(site, {"cancelled": True})))
    replaced.start()
    replaced.join(5)
    assert got == [None]  # a replaced search gives up its place
    waiting.start()
    waiting.join(0.3)
    assert waiting.is_alive()
    first.release()
    waiting.join(5)
    assert got == [None, first]
    first.release()


@pytest.mark.parametrize(("category_id", "kept", "dropped"), [
    ("fasteners.bolts_screws.socket_head", ["Steel Socket Head Screws"], ["Steel Button Head Screws", "Hex Nut"]),
    ("fasteners.nuts.lock", ["Top-Lock Distorted-Thread Locknuts"], ["Wing Nuts"]),
    ("structural_stock.metal_tube.round", ["6061 Aluminum Round Tube"], ["PVC Square Tube"]),
    ("structural_stock.metal_sheet_plate", ['0.008" Carbon Steel Tin Coated Sheet'], ["Polyester Type A Sheet"]),
    ("structural_stock", ["Tool Steel Rectangle Bar O1", "Acetal Sheet"], ["Plastic Supply Boston"]),
    ("hardware_misc.pins_clips_retaining.circlips", ["External Retaining Rings"], ["Key Rings"]),
])
def test_a_category_keeps_the_parts_its_vendors_sell_under_other_names(category_id, kept, dropped):
    routing = gui_rpc._compute_routing({"query": "", "category_id": category_id})
    assert [title for title in [*kept, *dropped]
            if gui_rpc._matches_category({"title": title, "domain": "catalog"}, routing)] == kept


@pytest.mark.parametrize(("site", "page"), [
    ("homedepot", "https://www.homedepot.com/s/608%20bearing"),
    ("lowes", "https://www.lowes.com/search?searchTerm=608+bearing"),
    ("amazon", "https://www.amazon.com/s?k=608+bearing"),
    ("mcmaster", "https://www.mcmaster.com/608%20bearing/"),
    ("makerworld", "https://makerworld.com/en/search/models?keyword=608+bearing"),
    ("printables", "https://www.printables.com/search/models?q=608+bearing"),
    ("freecadlibrary", ""),  # a file index, not a page to read
    ("no_such_vendor", ""),
])
def test_a_search_can_be_opened_on_the_vendors_own_site(site, page):
    assert gui_rpc._own_search_page(site, "608 bearing") == page


def test_a_series_that_cannot_be_read_offers_its_own_page():
    assert gui_rpc._own_search_page("misumi", _SERIES) == _SERIES
    assert gui_rpc._own_search_page("mcmaster", _SERIES) == ""


def test_a_vendor_that_refuses_offers_its_own_search_page(monkeypatch):
    from services import parts

    refusal = {"ok": False, "site": "homedepot", "reason": "captcha",
               "url": "https://www.homedepot.com/are-you-human"}
    monkeypatch.setattr(parts, "search", lambda *_, **__: [refusal])
    monkeypatch.setattr(gui_rpc, "_vendor_cache_get", lambda *args: None)
    job = {"results": [], "notices": [], "seen_ids": set(), "seen_notices": set(), "pending": 1,
           "done": False, "cancelled": False, "vendors": {}}
    gui_rpc._run_live_site_inner(
        "homedepot", {"query": "608 bearing", "vendor_query": "608 bearing", "facet_defs": []}, 10, {}, job)
    notice, = job["notices"]
    assert notice["reason"] == "captcha"
    assert notice["search_url"] == "https://www.homedepot.com/s/608%20bearing"  # not the check page


_SERIES = "https://us.misumi-ec.com/vona2/selector/linear-shafts/"


@pytest.mark.parametrize(("address", "sites"), [
    (_SERIES, ["misumi"]),
    ("https://www.mcmaster.com/products/screws/", ["mcmaster"]),
    ("https://www.pololu.com/product/2993", []),  # no adapter there opens an address
    ("https://example.com/part", []),
])
def test_an_address_is_only_sent_to_its_own_vendor(address, sites):
    from services.parts.gui_rpc import _compute_routing

    routing = _compute_routing({"query": address, "category_id": "bearings_motion"})
    assert (routing["route_sites"], routing["domain"]) == (sites, "catalog")


def test_a_series_address_lists_its_parts_in_the_order_of_the_page(monkeypatch):
    """The address has no word in common with its parts, which the relevance filter must not mind."""
    from services import parts
    from services.mcp import parts_tools, result_serving

    def row(name, **params):
        url = _SERIES + name + "/"
        return {"part_id": f"catalog:misumi::{url}", "domain": "catalog", "title": name, "source": "live",
                "params": {"site": "misumi", "url": url, **params}, "sourcing": []}

    rows = [row("Tapped"), row("Round", kind="series", lists_parts=True)]
    monkeypatch.setattr(gui_rpc, "_local_records", lambda *a, **k: [])
    monkeypatch.setattr(parts, "search", lambda query, **kw: [dict(r) for r in rows]
                        if (query, kw["sites"]) == (_SERIES, ["misumi"]) else [])
    found = parts_tools.search_parts_v2(_SERIES)
    assert [r["title"] for r in found["results"]] == ["Tapped", "Round"]
    assert "unmatched_terms" not in found and "address" not in found["results"][0]
    assert (found["results"][1]["kind"], found["results"][1]["address"]) == ("series", _SERIES + "Round/")
    assert gui_rpc._record_to_item(rows[1])["lists_parts"] is True


def test_an_article_that_names_the_part_ranks_behind_it():
    """THK answers "SSR15" with two questions from its FAQ first."""
    from services.parts.search_relevance import score_record
    faq = {"part_id": "catalog:thk::faq", "title": "What does SSR15 mean?", "domain": "catalog", "source": "live",
           "params": {"site": "thk", "kind": "page"}}
    rail = {**faq, "title": "Model SSR15", "params": {"site": "thk", "kind": "series"}}
    assert score_record(faq, "ssr15") < score_record(rail, "ssr15")


def test_a_vendor_result_shows_its_description_and_part_number_only():
    """The details used to list "site=… url=…" and call "08y403d-lw4.html" the part number."""
    url = "https://www.anaheimautomation.com/08y403d-lw4.html"
    rec = {"part_id": "catalog:anaheimautomation::" + url, "title": "Stepper Motor", "domain": "catalog",
           "source": "live", "params": {"site": "anaheimautomation", "url": url, "kind": "product",
                                        "description": "NEMA 08, 1.8°"}}
    item = gui_rpc._record_to_item(rec)
    assert item["part_number"] == "08y403d-lw4"
    assert "NEMA 08" in json.dumps(item, ensure_ascii=False) and "site=" not in json.dumps(item)
    rec["params"]["sku"] = "08Y403D-LW4"
    assert gui_rpc._record_to_item(rec)["part_number"] == "08Y403D-LW4"
    assert gui_rpc._site_label("anaheimautomation") == "Anaheim Automation"


@pytest.mark.parametrize("title, shown", [
    ("\U0001F528 Full-Size Hammer (3-piece) ⚡️", "Full-Size Hammer (3-piece)"),
    ("Schraube M8 × 25 mm, Ø 8 ±0.1°", "Schraube M8 × 25 mm, Ø 8 ±0.1°"),
    ("\U0001F528", "\U0001F528"),
])
def test_titles_are_shown_without_emoji(title, shown):
    """The app's font draws an emoji as a question mark."""
    assert gui_rpc._record_to_item({"part_id": "catalog:x::1", "domain": "catalog", "title": title})["name"] == shown
