"""Search of the Marco Rubber shop. The card is from ``/store?searchQuery=viton+214``, fetched
2027-01-02, without its icons and Angular attributes."""
from __future__ import annotations

import importlib

import pytest


CARD = """<app-product-results-card><div class="card product-results-card align-items-stretch"><div class="card-body">
<h5><a class="text-primary" href="/product/V1000-214">V1000-214</a></h5>
<img class="product-thumbnail w-100" src="/product-images/thumb/V1000-214-thumb-BLK.png">
<div class="col"><b>Material Type</b><br> FKM (Viton®) </div><hr>
<div class="col"><b>CS: </b><span>3.53mm</span><br></div><div class="col"><fa-icon></fa-icon><span>205 °C</span></div>
<div class="col"><b>ID: </b><span>24.99mm</span><br></div><div class="col"><fa-icon></fa-icon><span>-30 °C</span></div>
<div class="col"><b class="pt-2">Properties</b><br> General Purpose<br><a href="/product/V1000-214">More</a></div></div>
<div class="mt-auto product-card-footer"><b class="pr-1">Color:</b> Black <b class="pr-1 ml-auto">Hardness:</b> 75
<rating><span class="sr-only">(*)</span><span class="dollar">$</span></rating><span>In Stock</span><button>Buy</button>
</div></div></app-product-results-card>"""

@pytest.fixture()
def mr_mod(tmp_path, monkeypatch):
    monkeypatch.setenv("APPDATA", str(tmp_path))
    from services import paths as engine_paths
    importlib.reload(engine_paths)
    from services.browser import profiles, session
    importlib.reload(profiles)
    importlib.reload(session)
    from services.browser import adapters as adapters_pkg
    importlib.reload(adapters_pkg)
    from services.browser.adapters import marcorubber
    importlib.reload(marcorubber)
    yield session, marcorubber
    monkeypatch.delenv("APPDATA", raising=False)
    importlib.reload(engine_paths)


def _answer(monkeypatch, session, content):
    asked = []
    monkeypatch.setattr(session, "browser_fetch", lambda url, site: asked.append(url) or {"ok": True, "content": content})
    return asked


def test_a_standard_size_finds_the_items_of_the_shop(mr_mod, monkeypatch):
    session, mr = mr_mod
    asked = _answer(monkeypatch, session, CARD)
    hit, = mr.ADAPTER.search("viton AS568-214")
    assert asked == ["https://www.marcorubber.com/store?searchQuery=viton+214"]  # its own name for the size
    assert (hit["title"], hit["sku"], hit["kind"]) == ("V1000-214 O-Ring, FKM (Viton®)", "V1000-214", "product")
    assert hit["url"] == "https://www.marcorubber.com/product/V1000-214"
    assert hit["thumbnail"] == "https://www.marcorubber.com/product-images/thumb/V1000-214-thumb-BLK.png"
    assert hit["material"] == "FKM (Viton®)" and hit["price"] is None
    assert hit["description"] == ("Size AS568-214, ID 24.99mm, CS 3.53mm, Black, hardness 75, -30 °C to 205 °C, "
                                  "General Purpose, In stock")


def test_nothing_in_the_shop_is_no_results(mr_mod, monkeypatch):
    session, mr = mr_mod
    _answer(monkeypatch, session, "<b>0 Results</b><p>Sorry, no product results were found matching your criteria.</p>")
    assert mr.ADAPTER.search("socket head screw") == []
