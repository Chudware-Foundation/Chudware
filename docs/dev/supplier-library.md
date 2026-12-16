# Supplier access, quantity pricing and engineering references

## Find a part and verify the offer

Search for a designation or pick a supplier in the Parts Library. For a known
SKU, specify the vendor to avoid waiting on unrelated sites. For example,
`part_search("2993", vendors="pololu", quantity=25, previews=False)` requests
the product and its available price ladder. It does not fetch a STEP file.
Check the SKU, currency, stock, quantity and source date before using the
merchandise subtotal. Local records and previously visited pages can be cached.
Confirm pricing and availability with the supplier before purchasing.

An explicit download resolves the product resources again. A single supported
STEP link goes through the public HTTPS downloader and content validator. When
there are several models, choose one of the returned links. A data sheet
remains a document. In the desktop workspace, import a validated model from
the download queue. For an agent, use `part_acquire(part_id)` and verify
the geometry against the drawing, including units and mounting dimensions.

## U.S. dispatch and delivery deadlines

For a time-sensitive build, compare the same part, quantity, package size and
destination ZIP code. The default route starts with relevant distributors with
U.S. inventory, including McMaster-Carr, Grainger and Fastenal for hardware,
DigiKey and Mouser for electronics, and Pololu for robotics. Global suppliers
remain searchable. Use the vendor category or pass a specific adapter name
to narrow the search. See [Amazon sourcing](amazon-sourcing.md) for ASINs.

Match and fit take precedence. For equally relevant live results, listings
with U.S. dispatch evidence rank first, followed by distributors with U.S.
facilities, unverified listings and known international dispatch. Only an
explicit ship-from country and evidence URL identify a dispatch location.
A U.S. distribution network can include imported stock and drop shipments.
For instance, [Pololu's ordering guide](https://www.pololu.com/ordering)
lists shipping options from Nevada. Confirm the actual seller, warehouse,
available quantity, cutoff time, handling time and delivery date for each
offer before committing to a deadline. Check these again after changing
quantity or seller.

## Quote a design

In **Parts Library → Quick quote**, choose a process and quantity. For a
mechanical part use **Export active part**. For a PCB use **Export active
PCB** with KiCad CLI installed; the layers and size come from the board,
which needs a closed outline. Both actions write to a new temporary folder.
Alternatively select an existing STEP, cutting DXF or Gerber ZIP. Enter the
layers and size yourself for a ZIP. A DXF must be saved in millimeters. The
file check does not replace DRC, DFM or a visual check of the exported geometry. Verify units, drill files, outline,
revision and tolerances before sharing.

### Get prices without typing totals

Review **Show file** and the destinations under **Live prices**. Choose
**Get PCB prices** or **Share files and get prices** once. Each response
appears with a timestamp, quantity, average unit cost, fabrication subtotal
and terms. A failed check leaves the other results available. Use **Open
supplier** to confirm the current offer. The links open the calculator in
your browser and do not restore the temporary session. Preparing again or
changing inputs clears results. Delete temporary exports after review.

| Input | Shared with calculators | Scope |
| --- | --- | --- |
| Two-layer PCB | Dimensions and quantity only to [JLCPCB](https://cart.jlcpcb.com/quote) and [PCBWay](https://www.pcbway.com/orderonline.aspx) | Enter 10–400 mm per side and 5, 10, 20, 30, 50 or 100 boards. FR-4, 1.6 mm, green, 1 oz, lead-free HASL. Prices assume a standard board. The ZIP is never uploaded. |
| Cutting DXF in mm | DXF to [FoxFab](https://quote.foxfablaser.com/) and [Conroe](https://conroelasersolutions.com/instant-quote/) | 1–1000 pieces of as-cut 16 ga steel. Confirm the grade. FoxFab specifies A1008 and Conroe lists carbon steel. |
| CNC | STEP to [MonteMachining](https://www.montemachining.com/instant-cnc-quote), plus an engine-exported STL to [Calloy](https://calloy.app/quote) for a checked single solid from an active part | 6061-T6 estimates. MonteMachining uses EUR and ±0.1 mm. Calloy uses USD and ±0.125 mm. A selected STEP alone goes to MonteMachining only. |
| Metal printing | Active single solid exported as STL to Calloy only | Stainless 316L, direct metal laser sintering (DMLS), as printed. One USD marketplace estimate. The worker deselects the default CNC process and rejects combined-process totals. |

Leave Material and Finish empty for the displayed preset. Files are limited
to 10 MiB each. Check that the design and any embedded metadata may be
shared with both destinations. Anonymous browser sessions do not confer
domestic shipping or account discounts. Check dispatch location, freight,
tax, delivery date and final engineering review separately. The calculator
does not request shop bids or place orders.

### Other offers

Use **Copy path** for a supplier's upload dialog. **Copy specifications**
keeps the quantity and process settings consistent. Sign in if needed,
then upload the file yourself. For these sites enter the returned USD total
and actual quantity under **Other offers**. Include shipping and taxes
consistently across offers.

| Process | Suppliers and prepared file |
| --- | --- |
| PCB fabrication | [OSH Park](https://oshpark.com/), [JLCPCB](https://cart.jlcpcb.com/quote), [PCBWay](https://www.pcbway.com/orderonline.aspx) · Gerber ZIP |
| CNC machining | [Xometry](https://get.xometry.com/quote), [Protolabs](https://www.protolabs.com/), [Fictiv](https://www.fictiv.com/why-choose-fictiv/how-it-works) · STEP |
| Metal or polymer printing | Xometry and Protolabs · STEP, choose the matching technology on the site |
| Sheet cutting and bending | [SendCutSend](https://app.sendcutsend.com/customer) and [OSH Cut](https://app.oshcut.com/) · DXF or STEP |

For a Gerber ZIP of a rectangular board, optionally enter width and height in mm.
The estimate uses [OSH Park's standard prototype schedule](https://docs.oshpark.com/services/)
as checked on 2026-12-15. For two, four and six layers, the rates are USD 5,
10 and 15 per square inch per set of three, respectively. For example,
four requested boards measuring 50.8 × 25.4 mm with four layers require two
sets, giving an estimated USD 40 for six boards. Check service limits and
actual pricing at checkout. This excludes discounts, expedited service,
shipping and taxes.

For MCP use `request_quote` once per supplier. Pass `open_browser=True`
only when the user asks to open a destination. A handoff is pending until
the user uploads the design and the supplier returns a price.

A native `.step+` is exported to a unique temporary folder. Check the returned
path before uploading. The old provider request body included a local path,
which cannot convey the design to a remote server. The MCP tool now prepares a
website handoff. The separate native RPC remains available for integration
testing. Do not advertise unattended quoting until a supplier accepts an
authorized file upload and returns a price tied to the uploaded revision.

## Search specifications and prints

Choose **Standards & Drawings** or pass `category_id="references"`. The
built-in entries link to [DLA ASSIST](https://quicksearch.dla.mil/),
[ASME Y14](https://www.asme.org/codes-standards/y14-standards) and
[ISO 128-1](https://www.iso.org/standard/65296.html). They are a starter
index. Check status, amendments, edition and contract requirements before
using a document. For example, [MIL-STD-100](https://quicksearch.dla.mil/qsDocDetails.aspx?ident_number=72837)
is canceled. The publisher's record explains its replacement.

Place authorized PDF, DXF and DWG files under the parts library. On Windows
the default root is `%APPDATA%\Chudware\parts_library\References`.
Use subfolders `MIL`, `Standards` and `Drawings`, and include document number
and revision in the filename, for example `Drawings/Fixture_A12_Rev_C.pdf`.
The index searches names and paths, not document contents. It refreshes on
the next search after library revalidation. Use **Open reference** to view
a file or publisher record. The index does not confer distribution rights.

### Reproduce the instant-price checks

Run `python -m pytest services/parts/test_live_quotes.py` offline. Put
new selectors and response checks in `services/parts/supplier_quotes.py`.
Keep consent and dispatch in `live_quotes.py`. Check the selected process,
quantity, units and currency before accepting a changed page. Fail closed
on a mismatch. Never substitute a cached result or a unit price for the lot.

With the existing browser runtime and native core installed, run
`python scripts/check_supplier_quotes.py --live-samples laser pcb cnc metal`
only to send these generated examples to the named calculators. Individual
processes can be selected. The script goes through the desktop worker
methods and exits unsuccessfully for a missing quote. On December 15, 2026
the 100 × 50 mm plate with four 6 mm holes returned USD 32.42 and USD 50 for
ten. Conroe's minimum overrode the lower part-card subtotal. The 50.8 ×
25.4 mm coupon returned USD 6.40 and USD 19.22 for ten. The 30 × 20 × 10 mm
block returned USD 45 and EUR 197.99 for five machined pieces. Printing five
in stainless steel returned a Calloy estimate of USD 829.23. These are examples from that
run, never expected constants. Check current prices on each site.

## Maintenance and regression checks

| Area | Where to change it | Regression check |
| --- | --- | --- |
| Supplier session | `services/browser/driver.py`, `session.py`, `pw_client.py` | Use one private profile for sign-in, search and download. Stop at login or challenge prompts. |
| Site parsing | `services/browser/adapters/` | Capture small offline fixtures for a match, no match, incomplete page, variant and document. Reject a different SKU. |
| Prices | `parts_provider.py`, `services/parts/pricing.py` | Test below, at and above each floor, missing stock, mixed currencies and conflicting prices. Keep stock and ladder on the same offer. |
| Local browsing | `services/parts/index.py`, `hub.py`, `gui_rpc.py` | Compare cold and warm pages with identical indexed inputs. Check stable IDs after rebuild, totals, offsets and filtering before pagination. |
| Documents | `services/parts/adapters/references_adapter.py`, `taxonomy.json` | Use permanent publisher records. Recheck cancellations, local filename aliases and category isolation. Bump the hub index version after metadata changes. |
| Quote destination | `services/parts/fabrication.py`, `taxonomy.json` | Verify the public link and file formats. Test failed export, human handoff and no background upload. |

The Windows CEF client rejects daemon calls. The installed Edge or Chrome
channel uses the existing [Playwright dependency](https://playwright.dev/python/docs/browsers).
The Store build retains its WebView2 login panel. [Playwright MCP's extension](https://github.com/microsoft/playwright/tree/main/packages/extension)
is an option for user-selected existing tabs, with separate installation and
connection approval. The current approach avoids requiring a second install
and keeps personal browsing sessions separate. Review [Microsoft Store policies](https://learn.microsoft.com/en-us/windows/apps/publish/store-policies)
and supplier terms before packaging changes.

For offline checks run `python -m pytest services/parts services/browser
services/mcp/test_parts_tools_v2.py services/mcp/test_parts_tool_dialect.py`
in the provisioned environment. For a live smoke test use an isolated profile,
a public item and an empty download directory outside the checkout. Never
commit supplier files, cookies or customer drawings.
