"""McMaster-Carr search and CAD download, on table rows kept from real pages (2027-01-02)."""
from __future__ import annotations

import html
import importlib

import pytest


@pytest.fixture()
def mcmaster_mods(tmp_path, monkeypatch):
    monkeypatch.setenv("APPDATA", str(tmp_path))
    import services.browser.session as session
    from services.browser.adapters import mcmaster
    importlib.reload(mcmaster)
    return mcmaster, session


# Two header rows, a full-width material row and thread row, then the part; the last
# two columns are a second pack of it and the key that fits it.
SCREWS = (
    '<h2>Steel Socket Head Screws</h2>'
    '<img srcset="/mvC/Contents/gfx/ImageCache/900/90044a123.png 1x">'
    '<table><tr><th></th><th></th><th colspan="2">Head</th><th></th><th></th><th></th></tr>'
    '<tr><th></th><th>Lg.</th><th>Dia.</th><th>Ht.</th><th><div>Pkg.<br>Qty.</div></th><th></th><th>Pkg.</th></tr>'
    '<tr><td colspan="7"><div>Black-Oxide Alloy Steel</div></td></tr>'
    '<tr><td colspan="6"><div>1/4"-20</div></td></tr>'
    '<tr><td>2 1/2"</td><td>0.375"</td><td>0.25"</td><td>50</td>'
    '<td><a class="_partNumberLink_krvpj_49" href="/91251A051/?s=x">91251A051</a></td><td>$21.40</td></tr></table>')
# One part left: its link has another class and the prices are by quantity.
O_RING = (
    '<h2>Oil-Resistant Buna-N O-Rings</h2><table>'
    '<tr><th></th><th><div>Dash<br>No.</div></th><th>OD</th><th><div>Temp. Range,<br>° F</div></th>'
    '<th><div>Pkg.<br>Qty.</div></th><th></th><th>1-9</th><th>10-49</th></tr>'
    '<tr><td>214</td><td>1 1/4</td><td>-30 to 212</td><td>100</td>'
    '<td><a class="_selectedPartNumberLinkOrderBox_krvpj_89" href="/9452K34/">9452K34</a></td>'
    '<td>$9.15</td><td>$7.78</td></tr></table>')
# Sold by the length: the price columns are lengths, so no price can be called the part's.
TUBE = (
    '<h2>Aluminum Tubing</h2><table><tr><th></th><th>OD</th><th>ID</th><th></th><th>1 ft.</th><th>3 ft.</th></tr>'
    '<tr><td>3/16"</td><td>\u2014</td>'
    '<td><a class="_partNumberLink_krvpj_49" href="/89965K21/">89965K21</a></td>'
    '<td>$5.88</td><td>$14.02</td></tr></table>')
STEP_PATH = "/mvC/Library/CAD2/20261105/D49999F6/91290A115_Black-Oxide Alloy Steel Socket Head Screw.STEP"
STEP = b"ISO-10303-21;\nHEADER;\nENDSEC;\nEND-ISO-10303-21;"


def _page(status="ok", body="", *, tiles="", file=""):
    return (f'<html><body>{body}</body><div id="__aicad_capture" hidden="" data-status="{status}" '
            f'data-url="https://www.mcmaster.com/products/x/" data-file="{html.escape(file)}">{tiles}</div></html>')


def _show(monkeypatch, session, content):
    """The page script leaves ``content``; returns what it was asked."""
    asked = []

    def interact(url, site, script, **options):
        asked.append({"url": url, "script": script, **options})
        return {"ok": True, "content": content, "final_url": url}

    monkeypatch.setattr(session, "browser_interact", interact)
    return asked


def test_a_row_becomes_a_part_with_its_sizes_and_pack_price(mcmaster_mods, monkeypatch):
    mcmaster, session = mcmaster_mods
    _show(monkeypatch, session, _page(body=SCREWS))
    hit, = mcmaster.ADAPTER.search("1/4-20 socket head screw 2 1/2 long")
    assert hit["title"] == 'Steel Socket Head Screws, Black-Oxide Alloy Steel, 1/4"-20, 2 1/2" Lg. (91251A051)'
    assert hit["description"] == '2 1/2" Lg., 0.375" Head Dia., 0.25" Head Ht.'
    assert (hit["kind"], hit["sku"], hit["url"]) == (
        "product", "91251A051", "https://www.mcmaster.com/91251A051/")
    assert (hit["price"], hit["pack_qty"], hit["pack_price"], hit["currency"]) == (0.428, 50, 21.40, "USD")
    assert hit["thumbnail"] == "https://www.mcmaster.com/mvC/Contents/gfx/ImageCache/900/90044a123.png"


def test_the_one_part_left_and_prices_by_quantity(mcmaster_mods, monkeypatch):
    mcmaster, session = mcmaster_mods
    _show(monkeypatch, session, _page("partial", O_RING))
    hit, = mcmaster.ADAPTER.search("AS568 214 o-ring")
    assert (hit["sku"], hit["price"], hit["pack_price"]) == ("9452K34", 0.0915, 9.15)
    assert hit["description"] == "214 Dash No., 1 1/4 OD, -30 to 212 ° F Temp. Range"


def test_a_price_for_a_length_is_not_called_the_price(mcmaster_mods, monkeypatch):
    mcmaster, session = mcmaster_mods
    _show(monkeypatch, session, _page(body=TUBE))
    hit, = mcmaster.ADAPTER.search("aluminum tube")
    assert hit["price"] is None
    assert hit["description"] == '3/16" OD'  # a dash means "none"


def test_families_come_before_sections(mcmaster_mods, monkeypatch):
    mcmaster, session = mcmaster_mods
    tiles = ('<a href="https://www.mcmaster.com/products/nuts/framing~/" title="Framing Nuts" data-kind="category"></a>'
             '<a href="https://www.mcmaster.com/products/nuts/hex~~/" title="Hex Nuts" data-kind="series" '
             'data-image="/mvC/Contents/gfx/ImageCache/hex.png"></a>')
    _show(monkeypatch, session, _page(tiles=tiles))
    family, section = mcmaster.ADAPTER.search("nut")
    assert (family["kind"], family["title"], family["sku"]) == ("series", "Hex Nuts", None)
    assert family["url"] == "https://www.mcmaster.com/products/nuts/hex~~/"
    assert family["thumbnail"] == "https://www.mcmaster.com/mvC/Contents/gfx/ImageCache/hex.png"
    assert (section["kind"], section["title"]) == ("category", "Framing Nuts")


def test_what_the_page_script_is_asked(mcmaster_mods, monkeypatch):
    mcmaster, session = mcmaster_mods
    asked = _show(monkeypatch, session, _page(body=SCREWS))
    mcmaster.ADAPTER.search('M8 x 1.25 "socket" screw')
    assert asked[-1]["url"] == "https://www.mcmaster.com/"
    assert asked[-1]["script"].endswith('("M8 x 1.25 \\"socket\\" screw",false,false);')
    keep = asked[-1]["cacheable"]
    assert keep(_page("ok")) and keep(_page("none")) and not keep(_page("timeout")) and not keep("<html></html>")
    # A family's address lists what it holds.
    mcmaster.ADAPTER.search("https://www.mcmaster.com/products/nuts/hex~~/")
    assert asked[-1]["url"] == "https://www.mcmaster.com/products/nuts/hex~~/"
    assert asked[-1]["script"].endswith('("",false,false);')
    assert len({call["cache_key"] for call in asked}) == 2


def test_a_part_number_gives_that_part_only(mcmaster_mods, monkeypatch):
    mcmaster, session = mcmaster_mods
    asked = _show(monkeypatch, session, _page(body=SCREWS + O_RING))
    hit, = mcmaster.ADAPTER.search("9452k34")
    assert hit["sku"] == "9452K34"
    assert asked[0]["script"].endswith('("9452K34",true,false);')


def test_no_results_is_an_empty_list(mcmaster_mods, monkeypatch):
    mcmaster, session = mcmaster_mods
    _show(monkeypatch, session, _page("none"))
    assert mcmaster.ADAPTER.search("qzxv") == []


@pytest.mark.parametrize(("content", "reason"), [
    (_page("timeout", "<title>Access Denied</title>"), "blocked"),
    (_page("timeout", "Please complete the security check"), "captcha"),
    (_page("timeout"), "parse_failed"),
    (_page("nobox"), "parse_failed"),
    ("<html>the script never ran</html>", "parse_failed"),
])
def test_a_page_without_results_is_never_an_empty_search(mcmaster_mods, monkeypatch, content, reason):
    mcmaster, session = mcmaster_mods
    _show(monkeypatch, session, content)
    failure, = mcmaster.ADAPTER.search("bolt")
    assert (failure["site"], failure["op"], failure["reason"]) == ("mcmaster", "search", reason)


def test_a_failed_page_load_keeps_its_reason(mcmaster_mods, monkeypatch):
    mcmaster, session = mcmaster_mods
    monkeypatch.setattr(session, "browser_interact",
                        lambda *a, **kw: {"ok": False, "reason": "timeout", "hint": "slow"})
    failure, = mcmaster.ADAPTER.search("bolt")
    assert (failure["reason"], failure["hint"]) == ("timeout", "slow")
    assert mcmaster.ADAPTER.acquire({"url": "https://www.mcmaster.com/91290A115/"})["reason"] == "timeout"


def test_the_login_page_says_how_to_go_on(mcmaster_mods, monkeypatch):
    mcmaster, session = mcmaster_mods
    _show(monkeypatch, session, _page("login"))
    for failure in (mcmaster.ADAPTER.search("bolt")[0],
                    mcmaster.ADAPTER.acquire({"url": "https://www.mcmaster.com/91290A115/"})):
        assert failure["reason"] == "login_required"
        assert "Sign in once" in failure["hint"]
        assert "vendor_login(site='mcmaster')" in failure["next_step"]
        assert failure["ask_user"]["kind"] == "approval"


def test_acquire_downloads_the_step_file_the_page_names(mcmaster_mods, monkeypatch):
    mcmaster, session = mcmaster_mods
    asked = _show(monkeypatch, session, _page(body=O_RING.replace("9452K34", "91290A115"), file=STEP_PATH))
    fetched = []

    def download(url, site, dest):
        fetched.append(url)
        dest.write_bytes(STEP)
        return {"ok": True, "dest": str(dest), "session_profile_used": "mcmaster"}

    monkeypatch.setattr(session, "browser_download", download)
    out = mcmaster.ADAPTER.acquire({"url": "https://www.mcmaster.com/products/x/hex~~/", "part_number": "91290a115"})
    assert out["ok"] is True
    assert asked[0]["script"].endswith('("91290A115",true,true);')
    assert asked[0]["cache_key"] == ""  # the file's address is only good for a while
    assert fetched == ["https://www.mcmaster.com" + STEP_PATH.replace(" ", "%20")]
    assert (out["sku"], out["source_url"]) == ("91290A115", "https://www.mcmaster.com/91290A115/")
    assert (out["artifact_kind"], out["format"]) == ("cad", "step")
    assert (out["price"], out["pack_qty"], out["currency"]) == (0.0915, 100, "USD")


def test_a_refused_file_asks_for_the_login(mcmaster_mods, monkeypatch):
    mcmaster, session = mcmaster_mods
    _show(monkeypatch, session, _page(file=STEP_PATH))
    monkeypatch.setattr(session, "browser_download",
                        lambda *a: {"ok": False, "reason": "blocked", "status": 403, "hint": "HTTP 403"})
    out = mcmaster.ADAPTER.acquire({"url": "https://www.mcmaster.com/91290A115/"})
    assert out["reason"] == "login_required"
    assert "91290A115" in out["hint"] and "vendor_login" in out["next_step"]


@pytest.mark.parametrize(("page", "reason"), [
    (_page("none"), "not_found"),
    (_page("nofile"), "unsupported"),
    (_page(file="//elsewhere.example/x.STEP"), "parse_failed"),
    (_page(file="/CAD/page.html"), "parse_failed"),
])
def test_acquire_without_a_usable_file(mcmaster_mods, monkeypatch, page, reason):
    mcmaster, session = mcmaster_mods
    _show(monkeypatch, session, page)
    monkeypatch.setattr(session, "browser_download", lambda *a: pytest.fail("there is no file to fetch"))
    assert mcmaster.ADAPTER.acquire({"url": "https://www.mcmaster.com/91290A115/"})["reason"] == reason


def test_acquire_of_a_family_names_the_parts_to_choose_from(mcmaster_mods, monkeypatch):
    mcmaster, session = mcmaster_mods
    _show(monkeypatch, session, _page(body=SCREWS + O_RING))
    monkeypatch.setattr(session, "browser_download", lambda *a: pytest.fail("no part was chosen"))
    out = mcmaster.ADAPTER.acquire({"url": "https://www.mcmaster.com/products/x/hex~~/", "kind": "series"})
    assert (out["reason"], out["ask_user"]["required"]) == ("unsupported", True)
    assert "91251A051" in out["ask_user"]["prompt"] and "9452K34" in out["ask_user"]["prompt"]


def test_acquire_rejects_a_false_file_and_a_conflicting_part(mcmaster_mods, monkeypatch):
    mcmaster, session = mcmaster_mods
    _show(monkeypatch, session, _page(file=STEP_PATH))

    def download(url, site, dest):
        dest.write_bytes(b"<html>Sign in</html>")
        return {"ok": True, "dest": str(dest)}

    monkeypatch.setattr(session, "browser_download", download)
    out = mcmaster.ADAPTER.acquire({"url": "https://www.mcmaster.com/91290A115/"})
    assert out["reason"] == "parse_failed" and "artifact_path" not in out
    assert mcmaster.ADAPTER.acquire(
        {"url": "https://www.mcmaster.com/91290A115/", "sku": "91290A116"})["reason"] == "unsupported"
    assert mcmaster.ADAPTER.acquire({"title": "no address"})["reason"] == "unsupported"
