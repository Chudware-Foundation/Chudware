"""Parts saved by hand: links, CAD files, ZIPs, edits and removal. No network, no engine."""
from __future__ import annotations

import json
import zipfile
from pathlib import Path

import pytest

from services.parts import parts_library, saved_parts, vendor_parts
from services.parts.gui_rpc import _parts_search, _record_to_item
from services.parts.saved_parts import describe, records

STEP = "ISO-10303-21;\nHEADER;\nFILE_NAME('x');\nENDSEC;\nDATA;\nENDSEC;\nEND-ISO-10303-21;\n"
HAMMER = "https://www.harborfreight.com/16-oz-claw-hammer-61262.html"


@pytest.fixture(autouse=True)
def library(tmp_path, monkeypatch):
    root = tmp_path / "vendor"
    monkeypatch.setattr(vendor_parts.paths, "VENDOR_PARTS", root)
    monkeypatch.setattr(vendor_parts, "INDEX", root / "index.json")
    monkeypatch.setattr(vendor_parts, "_rebuild_parts_index", lambda: None)
    return root


@pytest.fixture
def step(tmp_path):
    path = tmp_path / "Downloads" / "91251A542.step"
    path.parent.mkdir()
    path.write_text(STEP)
    return path


def save(**params):
    return saved_parts._parts_saved_save(params, lambda _e: None)


def remove(part_id):
    return saved_parts._parts_saved_remove({"id": part_id}, lambda _e: None)


@pytest.mark.parametrize("url, supplier, name, number", [
    (HAMMER, "Harbor Freight", "16 oz claw hammer", "61262"),
    ("https://www.homedepot.com/p/Everbilt-Zinc-Hex-Bolt-800056/204273383",
     "Home Depot", "Everbilt Zinc Hex Bolt 800056", "204273383"),
    ("https://www.mcmaster.com/91251A542/", "McMaster-Carr", "", "91251A542"),
    ("https://www.amazon.com/Ball-Bearing-Pack/dp/B07XYZ1234/ref=sr_1_1?keywords=bearing",
     "Amazon Business", "Ball Bearing Pack", "B07XYZ1234"),
    ("https://www.grainger.com/product/DAYTON-Ball-Bearing-1ZGH8", "Grainger", "DAYTON Ball Bearing", "1ZGH8"),
    ("https://www.digikey.com/en/products/detail/texas-instruments/NE555P/277057",
     "DigiKey", "texas instruments", "NE555P"),
    ("https://shop.example.com/item?sku=AB-12", "shop.example.com", "", "AB-12"),
    ("www.example.com/", "example.com", "", ""),
])
def test_a_link_says_who_sells_it_and_what_it_is(url, supplier, name, number):
    got = describe(url)
    assert (got["supplier"], got["name"], got["part_number"]) == (supplier, name, number)


def test_tracking_is_dropped_from_a_link():
    assert (describe("https://a.com/p/1?utm_source=x&size=M3&gclid=9#top")["product_url"]
            == "https://a.com/p/1?size=M3")


@pytest.mark.parametrize("url", ["hammer", "file:///etc/passwd", "javascript:alert(1)", "https://user:pw@a.com/x",
                                 "https://a.com/a b", "http://[bad/", "https://localhost/x"])
def test_only_web_addresses_are_links(url):
    assert save(product_url=url, name="x")["reason"] == "invalid_link"
    assert records() == []


def test_a_link_alone_is_a_part_that_can_be_opened_but_not_inserted():
    got = save(product_url=HAMMER, price="12.5", notes="left aisle")
    part = got["part"]
    assert got["ok"] and not got["updated"]
    assert part["name"] == "16 oz claw hammer (61262)" and part["vendor"] == "Harbor Freight"
    assert part["product_url"] == HAMMER and part["price"] == 12.5 and part["saved"]["notes"] == "left aisle"
    assert not part["placeable"] and not part["downloaded"] and part["source"] == "local"


def test_cad_added_later_joins_the_saved_link(step):
    save(product_url="https://www.mcmaster.com/91251A542/", name="Cap screw", price=3)
    got = save(cad_path=str(step), supplier="mcmaster-carr", part_number="91251a542", name="")
    assert got["updated"] and got["part"]["placeable"] and len(records()) == 1
    assert got["part"]["product_url"] and got["part"]["price"] == 3 and got["part"]["saved"]["name"]
    step.unlink()  # the library keeps its own copy
    assert Path(records()[0]["geometry_ref"]["path"]).read_text() == STEP


def test_a_zip_is_unpacked_and_several_models_are_a_choice(tmp_path):
    one, two = tmp_path / "one.zip", tmp_path / "two.zip"
    with zipfile.ZipFile(one, "w") as z:
        z.writestr("a/part.step", STEP)
        z.writestr("readme.txt", "hi")
    with zipfile.ZipFile(two, "w") as z:
        z.writestr("left.step", STEP)
        z.writestr("right.step", STEP.replace("'x'", "'right'"))
    assert records_path(save(cad_path=str(one), name="One")).suffix == ".step"
    asked = save(cad_path=str(two), name="Two")
    assert asked["reason"] == "choose_model" and asked["candidates"] == ["left.step", "right.step"]
    assert len(records()) == 1
    assert "right" in records_path(save(cad_path=str(two), name="Two", member="right.step")).read_text()


def records_path(reply):
    assert reply["ok"], reply
    row = next(r for r in records() if r["part_id"] == reply["part"]["id"])
    return Path(row["geometry_ref"]["path"])


@pytest.mark.parametrize("name, content, reason", [
    ("page.step", "<!doctype html><title>Sign in</title>", "invalid_cad"),
    ("sheet.pdf", "%PDF-1.4", "unsupported_cad"), ("part.sldprt", "x", "unsupported_cad"),
    ("bad.zip", "not a zip", "invalid_cad"), ("bad.brep", "hello", "invalid_cad")])
def test_a_file_that_is_not_cad_is_refused_and_nothing_is_kept(tmp_path, library, name, content, reason):
    path = tmp_path / name
    path.write_text(content)
    got = save(cad_path=str(path), name="x")
    assert got["reason"] == reason and got["hint"]
    assert records() == [] and not [p for p in library.rglob("*") if p.is_file() and p.name != "index.json.lock"]


def test_missing_input_is_explained():
    assert save()["reason"] == "nothing_to_save"
    assert save(cad_path="/nowhere/x.step")["reason"] == "file_missing"
    assert save(product_url="https://example.com/")["reason"] == "name_required"
    assert save(product_url=HAMMER, price="abc")["reason"] == "invalid_price"
    assert save(product_url=HAMMER, price="nan")["reason"] == "invalid_price"


def test_editing_replaces_every_field_and_moves_the_file(step, library):
    first = save(product_url="https://www.mcmaster.com/91251A542/", cad_path=str(step), price=3, notes="old")["part"]
    got = save(id=first["id"], supplier="McMaster-Carr", part_number="NEW-1", name="Renamed", product_url="",
               price="", notes="")["part"]
    assert got["id"] != first["id"] and len(records()) == 1
    assert got["name"] == "Renamed (NEW-1)" and got["price"] == 0 and got["product_url"] == ""
    assert got["placeable"]
    assert [p.name for p in library.rglob("*.step")] == ["new-1.step"]


def test_a_new_cad_format_replaces_the_old_copy(step, tmp_path, library):
    part = save(cad_path=str(step), name="Screw")["part"]
    stl = tmp_path / "screw.stl"
    stl.write_text("solid x\nfacet normal 0 0 1\nouter loop\nvertex 0 0 0\nvertex 1 0 0\nvertex 0 1 0\n"
                   "endloop\nendfacet\nendsolid x\n")
    saved = part["saved"]
    assert save(id=part["id"], name="Screw", part_number=saved["part_number"], cad_path=str(stl))["ok"]
    assert [p.suffix for p in library.rglob("*") if p.suffix in (".step", ".stl")] == [".stl"]


def test_editing_onto_another_part_is_refused():
    one = save(name="One", supplier="V", part_number="1", product_url="https://a.com/1")["part"]
    save(name="Two", supplier="V", part_number="2", product_url="https://a.com/2")
    assert save(id=one["id"], name="One", supplier="V", part_number="2")["reason"] == "already_in_library"
    assert len(records()) == 2
    save(name="Thread", supplier="V", part_number="1/4-20", product_url="https://a.com/3")
    assert save(name="Other", supplier="V", part_number="1-4-20",
                product_url="https://a.com/4")["reason"] == "already_in_library"


def test_removing_deletes_our_copy_but_not_the_download(step, library):
    part = save(cad_path=str(step), name="Screw")["part"]
    assert remove(part["id"]) == {"ok": True}
    assert records() == [] and step.exists() and not list(library.rglob("*.step"))
    assert remove(part["id"])["reason"] == "not_saved"


def test_a_part_in_the_watched_folder_keeps_its_file(tmp_path, library):
    folder = tmp_path / "parts_library"
    watched = folder / "McMaster-Carr" / "91251A542.step"
    watched.parent.mkdir(parents=True)
    watched.write_text(STEP)
    parts_library.scan_library_folder(str(folder))
    assert records() == []
    link = "https://www.mcmaster.com/91251A542/"
    part = save(product_url=link, notes="blue bin")["part"]
    assert part["placeable"] and part["saved"]["from_folder"] and len(records()) == 1
    assert save(product_url=link, cad_path=str(watched))["reason"] == "watched_file"
    watched.write_text(STEP + "\n")
    parts_library.scan_library_folder(str(folder))
    assert records()[0]["params"]["product_url"] == link
    assert remove(part["id"])["ok"] and watched.exists() and len(vendor_parts.list_parts()) == 1


def test_a_folder_scan_survives_a_part_saved_with_its_own_file(tmp_path, step):
    save(product_url="https://www.mcmaster.com/91251A542/", cad_path=str(step))
    folder = tmp_path / "parts_library"
    for name in ("91251A542", "other"):
        path = folder / "McMaster-Carr" / f"{name}.step"
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(STEP)
    assert parts_library.scan_library_folder(str(folder))["added"] == 1
    assert len(vendor_parts.list_parts()) == 2


def test_the_saved_view_lists_only_saved_parts_newest_first(monkeypatch):
    clock = iter(range(1000, 9000))
    monkeypatch.setattr(vendor_parts.time, "time", lambda: float(next(clock)))
    vendor_parts.register_local_cads([])
    save(product_url=HAMMER)
    save(name="Ball bearing", supplier="V", product_url="https://a.com/b", notes="for the spindle")

    def search(query=""):
        got = _parts_search({"query": query, "source": "saved", "live": True}, lambda _e: None)
        assert got["ok"] and got["total"] == len(got["results"]), got
        return [i["saved"]["name"] for i in got["results"]]
    assert search() == ["Ball bearing", "16 oz claw hammer"]
    assert search("claw") == ["16 oz claw hammer"] and search("spindle") == ["Ball bearing"]
    assert search("nothing") == []


def test_a_broken_registry_is_reported_and_left_alone(library):
    library.mkdir()
    (library / "index.json").write_text("{broken")
    got = save(product_url=HAMMER)
    assert got["reason"] == "save_failed" and (library / "index.json").read_text() == "{broken"


def test_a_scraped_price_row_is_not_a_saved_part(library):
    library.mkdir()
    (library / "index.json").write_text(json.dumps({"v::1": {
        "supplier": "V", "part_number": "1", "product_url": "https://a.com/1", "unit_price": 2.0, "stock": 7}}))
    assert records() == []
    part = save(product_url="https://a.com/1", supplier="V", part_number="1", name="Thing")["part"]
    assert part["price"] == 2.0 and part["stock"] == 7


def test_a_web_result_linked_with_a_trailing_slash_keeps_its_part_number():
    item = _record_to_item({"part_id": "catalog:mcmaster::https://www.mcmaster.com/5972K91/?s=608-bearing",
                            "title": "Ball Bearings", "domain": "catalog", "source": "live"})
    assert item["part_number"] == "5972K91"


def test_parts_that_only_share_a_name_are_kept_apart(tmp_path):
    def url(n):
        return f"https://www.printables.com/model/{n}-608-bearing"
    for n in (1, 2, 3, 2):
        assert save(product_url=url(n), name="608 Bearing", supplier="Printables")["ok"]
    assert sorted(r["params"]["product_url"] for r in records()) == [url(1), url(2), url(3)]
    paths = []
    for folder in ("a", "b"):
        path = tmp_path / folder / "bracket.step"
        path.parent.mkdir()
        path.write_text(STEP.replace("'x'", f"'{folder}'"))
        paths.append(records_path(save(cad_path=str(path))).read_text())
    assert paths[0] != paths[1] and len(records()) == 5


LONG = "Corrosion-Resistant Ultra-Coated Grade 8 Steel Hex Head Screw with Extra Long Shoulder, 1/2-13 Thread, 3 Inch, "


@pytest.mark.parametrize("name", [LONG * 2, "CON", "aux.1", "LPT1"])
def test_the_stored_cad_file_has_a_name_windows_takes(tmp_path, name):
    source = tmp_path / "model.step"
    source.write_text(STEP)
    stored = records_path(save(cad_path=str(source), name=name, supplier="NUL", part_number=name[:120]))
    root = vendor_parts.paths.VENDOR_PARTS.resolve()
    parts = stored.resolve().relative_to(root).parts
    assert len(str(Path(*parts))) < 160
    assert not any(p.split(".")[0] in ("con", "aux", "nul", "lpt1") for p in parts)
    assert stored.read_text() == STEP


def test_long_names_with_the_same_start_do_not_share_a_file(tmp_path):
    source = tmp_path / "model.step"
    source.write_text(STEP)
    a, b = (records_path(save(cad_path=str(source), part_number=LONG[:90] + end)) for end in "ab")
    assert a != b and a.is_file() and b.is_file()


def test_names_in_other_scripts_are_kept_apart():
    names = ["ねじ", "ボルト", "ピン"]   # one registry key for all: it keeps only plain letters
    for n, name in enumerate(names):
        assert save(product_url=f"https://example.com/{n}", name=name)["ok"]
    assert sorted(r["title"].split(" ")[0] for r in records()) == sorted(names)


GRABCAD = "https://grabcad.com/library/sg90-servo-1"
LIVE = "catalog:grabcad::" + GRABCAD


@pytest.fixture
def vendor(monkeypatch, step):
    """A vendor page that gives ``step``, or refuses with ``answer``; counts the requests."""
    from services import parts
    state = {"asked": 0, "answer": {
        "part_id": LIVE, "domain": "catalog", "title": "SG90 Servo", "source": "live",
        "params": {"site": "grabcad", "thumbnail": "https://grabcad.com/card.jpg"},
        "license_note": "Read the licence.", "geometry_ref": {"kind": "import_file", "path": str(step)}}}

    def get(part_id, *, include_live=True, acquire=False):
        if not include_live:
            return None
        state["asked"] += 1
        return state["answer"]
    monkeypatch.setattr(parts, "get", get)
    return state


def test_a_fetched_model_joins_the_library_and_is_not_fetched_twice(vendor, step):
    first = parts_library.acquire_part(LIVE)
    saved = records("sg90")
    assert len(saved) == 1 and saved[0]["part_id"] == first["library_part_id"] and saved[0]["title"]
    kept = Path(saved[0]["geometry_ref"]["path"])
    assert kept != step and kept.read_text() == STEP
    row = vendor_parts.list_parts()[0]
    assert row["supplier"] == "GrabCAD" and row["product_url"] == GRABCAD
    assert row["notes"] == "Read the licence." and row["image_url"] == "https://grabcad.com/card.jpg"
    again = parts_library.acquire_part(LIVE, offline=True)
    assert vendor["asked"] == 1 and again["geometry_ref"]["path"] == str(kept)
    assert again["part_id"] == LIVE and again["library_part_id"] == first["library_part_id"]


def test_a_removed_model_is_fetched_again(vendor):
    saved = parts_library.acquire_part(LIVE)["library_part_id"]
    assert remove(saved)["ok"]
    parts_library.acquire_part(LIVE)
    assert vendor["asked"] == 2


def test_a_vendor_refusal_reaches_the_caller_whole(vendor):
    from services.parts import worker_rpc
    vendor["answer"] = refusal = {"ok": False, "reason": "login_required", "hint": "Sign in.",
                                  "files": [{"name": "a.step", "format": "step"}]}
    assert parts_library.acquire_part(LIVE) == refusal
    assert worker_rpc._part_acquire({"part_id": LIVE}, lambda _e: None) == refusal
    assert records() == []


def test_a_library_that_cannot_be_written_only_costs_the_copy(vendor, monkeypatch, step):
    monkeypatch.setattr(saved_parts, "save", lambda _p: (_ for _ in ()).throw(OSError("disk full")))
    got = parts_library.acquire_part(LIVE)
    assert got["geometry_ref"]["path"] == str(step) and "library_part_id" not in got
