# Amazon product lookup

Use the Amazon marketplace in Parts or call `part_search("M3 nut", vendors="amazon")`.
For an exact variant, use its ten-character ASIN or full HTTPS Amazon.com product
link. The adapter reduces supported links to `https://www.amazon.com/dp/<ASIN>`
before fetching. Shortened redirects and links to other sites are unsupported.
A lookup checks one listing. It does not index a catalog, place an order or
provide geometry.

If a challenge or rate limit appears, stop automated requests and give the user
the returned link. Ask them to check the selected variant, seller, pack size,
listing price and delivery estimate at the intended destination. The price is
per listing, which can represent a multipack. Treat freight, tax, quantity
discounts and shipping origin as unknown until explicitly confirmed. A Prime
badge, USD amount or Amazon.com URL cannot establish domestic shipment.
Only a single explicit shipFromCountry field on the selected variant can supply
a shipping country. The parser recognizes US, Canada, Mexico and China.
Recheck any cached price at checkout.

## Maintenance

Keep listing and recommendation prices separate. Check the selected ASIN
before reporting an offer. If the listing price is absent or conflicting, leave
it unknown. For offline regression tests run
`python -m pytest services/browser/adapters/test_amazon_parser.py services/browser/adapters/test_adapters.py -k amazon`.
The product-page cases use synthetic HTML. They do not verify live account
prices or delivery promises.

For an approved procurement integration, evaluate the
[Amazon Business Product Search API](https://docs.business.amazon.com/docs/product-search-api-overview).
This requires developer onboarding, an app client and authorization tokens.
The separate [Creators API](https://affiliate-program.amazon.com/creatorsapi/docs/)
requires Associates enrollment and credentials. Neither is a keyless public
catalog. Review supplier permissions before enabling any broader collection or
distribution of product data.
