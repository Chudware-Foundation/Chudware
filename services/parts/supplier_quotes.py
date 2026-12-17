"""Public instant-price forms only. No accounts, checkout, cart or RFQ actions."""
from __future__ import annotations

import asyncio
from datetime import datetime, timezone
from decimal import Decimal
import re
from urllib.parse import urlsplit

_MONEY = r"\$(?:\d{1,3}(?:,\d{3})+|\d+)\.\d{2}"


def _require(ok):
    if not ok:
        raise ValueError("Unverified supplier response")


def _usd(text):
    _require(re.fullmatch(_MONEY, text.strip()))
    total = Decimal(text.strip()[1:].replace(",", ""))
    _require(0 < total < 100_000_000)
    return total


def _match(pattern, text):
    match = re.search(pattern, text)
    _require(match)
    return match


def _row(total, qty, lead, terms, currency="USD"):
    return {"subtotal": float(total), "unit_price": float(total / qty), "currency": currency,
            "quantity": qty, "lead": lead, "terms": terms}


def _fox_result(text, qty):
    pattern = (rf"({_MONEY}) each\s*✓ Exact" if qty == 1 else
               rf"each\s*·\s*({_MONEY}) for {qty}\b\s*✓ Exact")
    total = _usd(_match(pattern, text)[1])
    economy = _match(rf"Economy\s*(?:ⓘ\s*)?({_MONEY}) (Ships [^$]{{1,70}}?) Economy trades", text)
    _require(total == _usd(economy[1]) and "16 ga steel" in text and "Finish As cut" in text)
    return _row(total, qty, economy[2], "A1008 cold-rolled steel, 16 ga, as cut. Economy.")


def _conroe_result(total, unit, qty):
    # The part card can be cheaper than the shop minimum. Read the order subtotal.
    total = _usd(total)
    each = _match(rf"^({_MONEY}) each(?: for (\d+) parts?)?$", unit.strip())
    _require(int(each[2] or "1") == qty and abs(_usd(each[1]) - total / qty) <= Decimal("0.005"))
    return _row(total, qty, "Confirmed after file review", "Carbon steel, 16 ga, as cut. Grade unspecified.")


def _way_result(text, qty, selected_price):
    # Shipping and tax modules can load later. Use only the selected fabrication row.
    selected = _match(rf"PCB Price Build Time Qty Total ([^$]{{1,45}}?) {qty} ({_MONEY})", text)
    total = _usd(selected[2])
    _require(total == _usd(selected_price))
    return _row(total, qty, "Build: " + selected[1], "PCB price before freight. Subject to supplier review.")


def _jlc_result(text, qty):
    total = _usd(_match(rf"({_MONEY}) Web Price\b", text)[1])
    lead = _match(r"PCB Build Time (\d+ (?:days?|hours?)) ", text)[1]
    return _row(total, qty, "Build: " + lead, "Web price before freight. Check promotional eligibility.")


async def _body(page):
    return " ".join((await page.locator("body").inner_text()).split())


async def _fill(page, selector, value):
    field = page.locator(selector)
    await field.fill(str(value))
    await field.blur()


async def _dxf(page, key, selector, spec):
    _require(_same_origin(page.url, _FORMS[key][1]))
    await page.locator(selector).set_input_files({
        "name": f"plate_QTY{spec['quantity']}.dxf", "mimeType": "application/dxf", "buffer": spec["dxf"]})


async def _fox(page, spec):
    qty = spec["quantity"]
    await _dxf(page, "fox", "#file", spec)
    await page.locator(".gchg").filter(has_text="Pick").first.click()
    await page.get_by_text("Steel, A1008 cold-rolled", exact=True).last.click()
    await page.locator("tr.pick").filter(has_text="Steel, A1008 cold-rolled").filter(
        has_text="16 ga (0.060 in)").click()
    await page.locator(".gprice").filter(has_text="each" if qty == 1 else f"for {qty}").wait_for()
    _require(await page.locator("input.qty:visible").input_value() == str(qty))
    return _fox_result(await _body(page), qty)


async def _conroe(page, spec):
    qty = spec["quantity"]
    await _dxf(page, "conroe", "#cls-file", spec)
    await page.locator("#cls-units").select_option("mm")
    await page.locator("#cls-material").select_option("carbon_steel")
    await page.locator("#cls-thickness").select_option("16ga")
    await _fill(page, "#cls-qty", qty)
    await page.locator("#cls-parts").filter(has_text=re.compile(rf"Qty\s+{qty}\b")).wait_for()
    for key, value in (("units", "mm"), ("material", "carbon_steel"), ("thickness", "16ga"), ("qty", str(qty))):
        _require(await page.locator("#cls-" + key).input_value() == value)
    return _conroe_result(await page.locator("#cls-total").inner_text(),
                          await page.locator("#cls-unit").inner_text(), qty)


async def _way(page, spec):
    qty = spec["quantity"]
    await _fill(page, "#hidLength", spec["width"])
    await _fill(page, "#hidWidth", spec["height"])
    await page.locator("#hidNum").click()
    await page.locator(f'input[name=countNumer][value="{qty}"]').locator("..").click()
    await page.locator('.clsPlatingType[data="HASL lead free"]').click()
    await page.locator("input[value=Calculate]:visible").first.click()
    await page.locator(".clsChoDelivery.selected .extra").filter(has_text="$").wait_for()
    for field, value in (("Length", spec["width"]), ("Width", spec["height"]), ("Num", qty)):
        _require(float(await page.locator("#hid" + field).input_value()) == value)
    for key, expected in (("hidLayers", "2 Layers"), ("Material", "FR-4"), ("BoardThickness", "1.6"),
                          ("SolderColor", "Green"), ("CopperThickness", "1 oz Cu"),
                          ("PlatingType", "HASL lead free")):
        _require((await page.locator(".cls" + key + ".active").inner_text()).strip() == expected)
    text = await _body(page)
    _require("EN / USD" in text)
    return _way_result(text, qty, await page.locator(".clsChoDelivery.selected .extra").inner_text())


async def _jlc(page, spec):
    from playwright.async_api import expect
    qty = spec["quantity"]
    finish = page.get_by_text("LeadFree HASL", exact=True)
    await expect(finish).to_be_enabled(timeout=30000)
    await _fill(page, "input[name=stencilLength]", spec["width"])
    await _fill(page, "input[name=stencilWidth]", spec["height"])
    await expect(finish).to_be_enabled(timeout=30000)
    await finish.click()
    selector = page.locator(".qtySelect:visible").first
    if (await selector.inner_text()).strip() != str(qty):
        await selector.click()
        await page.locator(".el-popover:visible button").filter(
            has_text=re.compile(rf"^\s*{qty}\s*$")).click()
    await expect(selector).to_have_text(str(qty), timeout=15000)
    # The calculator displays the previous total during asynchronous repricing.
    # Require stable form and charge details including the newly selected finish.
    previous = None
    for _ in range(40):
        await asyncio.sleep(1)
        body = await _body(page)
        text = body.split("Charge Details")[-1].split("SAVE TO CART")[0]
        if text == previous and "Surface Finish" in text and "Web Price" in text:
            break
        previous = text
    else:
        raise ValueError("Price did not settle")
    _require("USD" in body[:140] and (await selector.inner_text()).strip() == str(qty))
    for field, value in (("Length", spec["width"]), ("Width", spec["height"])):
        _require(float(await page.locator(f"input[name=stencil{field}]").input_value()) == value)
    chosen = {v.strip() for v in await page.locator("button.cur:visible").all_inner_texts()}
    _require({"FR-4", "2", "Single PCB", "1.6mm", "Green", "LeadFree HASL", "1 oz"} <= chosen)
    return _jlc_result(text, qty)


def _monte_result(text, qty):
    match = _match(rf"€([\d,]+\.\d{{2}}) total for {qty} pcs? Lead time ≈ (\d+ working days?)", text)
    total = _usd("$" + match[1])
    label = "Total" if qty == 1 else rf"Total \(all {qty} pieces\)"
    check = _match(rf"{label} €([\d,]+\.\d{{2}}) Estimated machining", text)
    _require(_usd("$" + check[1]) == total)
    return _row(total, qty, "Approx. " + match[2], "Supplier estimate, 6061-T6 ±0.1 mm. Engineering review required.", "EUR")


def _calloy_result(text, qty, volume_cm3, metal=False):
    preset = ("3D Printing Material Stainless 316L (DMLS) Cleaning None Finish As-Printed" if metal
              else "CNC Machining Material 6061-T6 Aluminum Cleaning None Finish As-Machined")
    _require(f"part.stl · {qty}×" in text and preset in text and "Standard (±0.125mm)" in text
             and "Calloy's estimate" in text and "CNC Mill 3D Print" not in text)
    # The marketplace must have read the same solid: compare with the engine's volume.
    # 3% covers the STL tessellation and the two decimals shown.
    shown = float(_match(r"VOLUME ([\d.]+) cm³", text)[1])
    _require(volume_cm3 > 0 and abs(shown - volume_cm3) <= 0.03 * volume_cm3 + 0.005)
    total = _usd(_match(rf" Total ({_MONEY}) ", text)[1])
    material = "316L DMLS, as printed" if metal else "6061-T6, as machined"
    return _row(total, qty, "Lead time requires shop bids",
                f"Marketplace estimate, {material}, ±0.125 mm. No bid requested.")


async def _monte(page, spec):
    qty = spec["quantity"]
    _require(_same_origin(page.url, _FORMS["monte"][1]))
    await page.locator("#qzFile").set_input_files(
        {"name": "part.step", "mimeType": "application/step", "buffer": spec["step"]})
    await _fill(page, "#qzQty", qty)
    for field, expected in (("Material", "al6061"), ("Tolerance", "standard"), ("Qty", str(qty)), ("Email", "")):
        _require(await page.locator("#qz" + field).input_value() == expected)
    button = page.locator("#qzSubmit").filter(has_text="Get My Instant Quote")
    _require(_same_origin(page.url, _FORMS["monte"][1]))
    await button.click()
    await page.get_by_text("Estimated machining", exact=False).first.wait_for(timeout=65000)
    return _monte_result(await _body(page), qty)


async def _calloy(page, spec):
    qty = spec["quantity"]
    _require(_same_origin(page.url, _FORMS["calloy"][1]))
    await page.locator('input[type=file][accept^=".step"]').set_input_files(
        {"name": "part.stl", "mimeType": "model/stl", "buffer": spec["stl"]})
    await page.get_by_text("6061-T6 Aluminum", exact=True).first.wait_for()
    metal = spec.get("metal", False)
    if metal:
        # Multi-select starts on milling. Choosing printing alone adds a second
        # process, which gives a different price even for the same material.
        cnc = page.get_by_text("CNC Machining", exact=True)
        await cnc.first.click()
        await page.get_by_text("3D Printing", exact=True).first.click()
        await cnc.last.click()
        await page.keyboard.press("Escape")
        await page.get_by_text("3D Printing", exact=True).first.wait_for()
        await page.get_by_text("Material", exact=True).first.locator("..").locator("button").click()
        await page.get_by_text("Stainless 316L (DMLS)", exact=True).first.click()
        await page.keyboard.press("Escape")
        await page.get_by_text("As-Printed", exact=True).first.wait_for()
    await _fill(page, "input[type=number]:visible", qty)
    await page.get_by_text(f"{qty}×", exact=False).first.wait_for()
    previous = None
    for _ in range(15):
        await asyncio.sleep(1)
        text = await _body(page)
        if " Total $" in text and text == previous:
            return _calloy_result(text, qty, spec["stl_volume_cm3"], metal)
        previous = text
    raise ValueError("Price did not settle")


_FORMS = {
    "monte": ("MonteMachining", "https://www.montemachining.com/instant-cnc-quote", _monte),
    "calloy": ("Calloy", "https://calloy.app/quote", _calloy),
    "conroe": ("Conroe Laser Solutions", "https://conroelasersolutions.com/instant-quote/", _conroe),
    "fox": ("FoxFab", "https://quote.foxfablaser.com/", _fox),
    "way": ("PCBWay", "https://www.pcbway.com/orderonline.aspx", _way),
    "jlc": ("JLCPCB", "https://cart.jlcpcb.com/quote", _jlc),
}


def _same_origin(actual, expected):
    return urlsplit(actual).scheme == "https" and urlsplit(actual).netloc == urlsplit(expected).netloc


async def _read(browser, key, spec, receive):
    name, url, form = _FORMS[key]
    page = None

    async def calculate():
        nonlocal page
        page = await browser.new_page(locale="en-US")
        page.set_default_timeout(25000)
        response = await page.goto(url, wait_until="domcontentloaded", timeout=45000)
        _require(response and response.ok and _same_origin(page.url, url))
        return await form(page, spec)

    try:
        row = await asyncio.wait_for(calculate(), timeout=105)
        _require(_same_origin(page.url, url))
        row.update(verified_at=datetime.now(timezone.utc).isoformat(timespec="seconds"))
    except Exception:
        row = {"error": "No verified price. Check the supplier site."}
    finally:
        receive({"supplier": name, "url": url, **row})


async def _compare(spec, receive):
    from playwright.async_api import async_playwright
    from services.browser.driver import system_channel
    if spec.get("metal"):
        keys = ("calloy",)
    elif "step" in spec:
        keys = ("calloy", "monte") if "stl" in spec else ("monte",)
    else:
        keys = ("conroe", "fox") if "dxf" in spec else ("way", "jlc")
    async with async_playwright() as pw:
        browser = await pw.chromium.launch(channel=system_channel(), headless=True)
        try:
            await asyncio.gather(*(_read(browser, key, spec, receive) for key in keys))
        finally:
            await browser.close()


def compare(spec, receive):
    asyncio.run(_compare(spec, receive))
