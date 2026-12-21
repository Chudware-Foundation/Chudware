"""After npm run build, run python tests/docs_search.py with Playwright Chromium."""

from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import Thread

from playwright.sync_api import expect, sync_playwright


# Use the built index and real snippets, holding back only the requested response.
DELAY = """
import {createInstance as open} from '/pagefind/pagefind.js?real';
export function createInstance(options) {
  const index = open(options);
  return {
    init: () => index.init(),
    async search(query) {
      const reply = await index.search(query);
      if (query === window.delayQuery) {
        await new Promise(resolve => window.resumeSearch = resolve);
      }
      return reply;
    }
  };
}
"""


def check(page, origin):
    page.route("**/pagefind/pagefind.js", lambda route: route.fulfill(
        content_type="text/javascript", body=DELAY))
    page.goto(origin + "/docs/keyboard-reference/")
    # The public /assets/ path can serve yesterday's script with today's HTML.
    expect(page.locator('script[src^="/_astro/docs-search."]')).to_have_count(1)
    box = page.get_by_role("searchbox")
    submit = page.get_by_role("button", name="Submit search")
    clear = page.get_by_role("button", name="Clear search")
    article = page.locator("[data-doc-article]")
    results = page.locator("[data-search-results]")
    links = results.get_by_role("link")
    box.fill("shell")
    # Both events arrive before the dynamic import and index initialization finish.
    submit.evaluate("button => { button.click(); button.click(); }")
    expect(links.first).to_be_visible()
    urls = links.evaluate_all("links => links.map(link => link.href)")
    assert len(urls) == len(set(urls))
    expect(results.get_by_role("heading")).to_contain_text("“shell”")
    clear.click()
    expect(box).to_be_focused()
    expect(article).to_be_visible()
    expect(links).to_have_count(0)

    for replace in (True, False):
        page.evaluate("() => { window.delayQuery = 'shell'; window.resumeSearch = null; }")
        box.fill("shell")
        box.press("Enter")
        page.wait_for_function("() => !!window.resumeSearch")
        if replace:
            box.fill("sketch")
            box.press("Enter")
            expect(links.first).to_be_visible()
        else:
            box.press("ControlOrMeta+a")
            box.press("Backspace")
        page.evaluate("() => { window.resumeSearch(); return new Promise(requestAnimationFrame); }")
        if replace:
            expect(results.get_by_role("heading")).to_contain_text("“sketch”")
            box.press("Escape")
        expect(article).to_be_visible()
        expect(links).to_have_count(0)


if __name__ == "__main__":
    dist = Path(__file__).resolve().parents[1] / "dist"
    if not (dist / "pagefind/pagefind.js").is_file():
        raise SystemExit("Build the website and its search index first.")
    handler = partial(SimpleHTTPRequestHandler, directory=str(dist))
    with ThreadingHTTPServer(("127.0.0.1", 0), handler) as server, sync_playwright() as pw:
        Thread(target=server.serve_forever, daemon=True).start()
        try:
            with pw.chromium.launch() as browser:
                check(browser.new_page(), f"http://127.0.0.1:{server.server_port}")
        finally:
            server.shutdown()
