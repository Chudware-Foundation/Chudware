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
mechanical part use **Export active part**. For a PCB, check the layer
count and use **Export active PCB** with KiCad CLI installed. Both actions
write to a new temporary folder. Alternatively select an existing STEP,
cutting DXF or Gerber ZIP. The file check does not replace DRC, DFM or a
visual check of the exported geometry. Verify units, drill files, outline,
revision and tolerances before sharing.

Use **Show file** to review the packet and **Copy path** to paste its location
into a supplier's upload dialog. **Copy specifications** keeps the quantity
and process settings consistent across sites. Select a supplier, sign in if
needed, then upload the file yourself. Confirm dispatch and delivery time.
Enter each returned USD total and the supplier's actual quantity to compare
cost per delivered unit. Use the same treatment of setup, shipping and taxes
for each offer. Comparisons stay in memory. Preparing again clears them.
Remove temporary design files after the quotes are complete.

| Process | Suppliers and prepared file |
| --- | --- |
| PCB fabrication | [OSH Park](https://oshpark.com/), [JLCPCB](https://cart.jlcpcb.com/quote), [PCBWay](https://www.pcbway.com/orderonline.aspx) · Gerber ZIP |
| CNC machining | [Xometry](https://get.xometry.com/quote), [Protolabs](https://www.protolabs.com/), [Fictiv](https://www.fictiv.com/why-choose-fictiv/how-it-works) · STEP |
| Metal or polymer printing | Xometry and Protolabs · STEP, choose the matching technology on the site |
| Sheet cutting and bending | [SendCutSend](https://app.sendcutsend.com/customer) and [OSH Cut](https://app.oshcut.com/) · DXF or STEP |

For rectangular prototype boards, optionally enter width and height in mm.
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
