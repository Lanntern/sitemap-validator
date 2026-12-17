"""Optional Chromium end-to-end coverage: pip install playwright; install Chromium or set CHROMIUM."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from playwright.sync_api import expect, sync_playwright


class PageInspectorTest(unittest.TestCase):
    def test_persistent_inspector_uses_split_and_narrow_views(self):
        first, second = "https://example.org/a", "https://example.org/z"
        report = {
            "schema_version": 1, "target": "https://example.org/", "coverage_complete": True,
            "summary": {"unique_page_urls": 2, "page_check_limit": 2},
            "findings": [],
            "pages": [
                {"url": first, "status": 200, "source_text": "Static title", "outlinks": [second]},
                {"url": second, "status": 404, "source_text": "Second </script> captured"},
                *({"url": f"https://example.org/m{i:02d}", "status": 200} for i in range(16)),
            ],
            "browser_pages": [{"url": first, "html": True, "crawler_text": {
                "body": "Visible title", "visible": "Visible title",
                "dom": "Visible title Hidden phrase",
            }}],
        }
        binary = Path(os.environ.get("SITE_AUDIT_BINARY", "build/site-audit")).resolve()
        with tempfile.TemporaryDirectory() as temp, sync_playwright() as pw:
            saved, html = Path(temp) / "report.json", Path(temp) / "report.html"
            saved.write_text(json.dumps(report), encoding="utf-8")
            subprocess.run([binary, "report", saved, "--html", html], check=True)
            browser = pw.chromium.launch(executable_path=os.environ.get("CHROMIUM"))
            try:
                page = browser.new_page(viewport={"width": 1200, "height": 780})
                errors = []
                page.on("pageerror", lambda error: errors.append(str(error)))
                # Even exported HTML must open offline without constructing
                # any hidden Pages rows or parsing raw capture chunks.
                page.context.set_offline(True)
                page.add_init_script("""(() => {
                    window.pagePayloadLoads = [];
                    const original = JSON.parse;
                    JSON.parse = function(input, ...args) {
                        if (typeof input === 'string') {
                            if (input.includes('"observed_inlinks"')) window.pagePayloadLoads.push('index');
                            if (input.includes('"outlinks"')) window.pagePayloadLoads.push('links');
                            if (input.includes('Static title')) window.pagePayloadLoads.push('text');
                            if (input.includes('captured"')) window.pagePayloadLoads.push('late text');
                        }
                        return original.call(this,input,...args);
                    };
                })()""")
                page.goto(html.as_uri())
                inspector = page.locator("#page-detail")
                rows = page.locator("#page-rows")
                expect(rows.locator("tr")).to_have_count(0)
                self.assertEqual(page.evaluate("window.pagePayloadLoads"), [])
                page.get_by_role("navigation", name="Audit workspace").get_by_role("link", name="Pages").click()
                expect(rows.locator("tr")).to_have_count(18)
                self.assertEqual(page.evaluate("window.pagePayloadLoads"), ["index"])
                rows.get_by_role("button", name=first, exact=True).click()
                expect(rows).to_be_visible()
                expect(inspector).to_be_visible()
                expect(inspector.get_by_role("heading")).to_have_text(first)
                expect(inspector.get_by_text("Noindex directive", exact=True)).to_be_visible()
                self.assertEqual(page.evaluate("window.pagePayloadLoads"), ["index"])
                inspector.get_by_role("button", name="Text", exact=True).click()
                inspector.get_by_role("searchbox", name="Check a phrase").fill("hidden phrase")
                expect(inspector.get_by_text("Rendered visible text — Not found", exact=True)).to_be_visible()
                expect(inspector.get_by_text("Rendered DOM text (includes hidden text) — Found", exact=True)).to_be_visible()
                self.assertEqual(page.evaluate("window.pagePayloadLoads"), ["index", "text"])
                inspector.get_by_role("button", name="Links", exact=True).click()
                inspector.get_by_text("Outlinks (1)", exact=True).click()
                self.assertEqual(page.evaluate("window.pagePayloadLoads"), ["index", "text", "links"])
                inspector.get_by_role("button", name=second, exact=True).click()
                expect(inspector.get_by_role("heading")).to_have_text(second)
                inspector.get_by_role("button", name="Text", exact=True).click()
                expect(inspector.get_by_text("Second </script> captured", exact=True)).to_be_visible()
                expect(inspector.get_by_text("Rendered visible text · Not captured", exact=True)).to_be_visible()
                self.assertEqual(page.evaluate("window.pagePayloadLoads"), ["index", "text", "links", "late text"])
                page.set_viewport_size({"width": 600, "height": 780})
                expect(rows).to_be_hidden()
                expect(inspector).to_be_visible()
                inspector.get_by_role("button", name="Back to URL list").click()
                expect(rows).to_be_visible()
                expect(inspector).to_be_hidden()
                expect(rows.get_by_role("button", name=first, exact=True)).to_be_focused()
                # Opening from a saved deep link must also hydrate the index.
                page.goto(html.as_uri() + "?direct=1#site-explorer")
                expect(rows.locator("tr")).to_have_count(18)
                self.assertEqual(page.evaluate("window.pagePayloadLoads"), ["index"])
                self.assertFalse(errors)
            finally:
                browser.close()


    def test_return_to_finding_preserves_filters_selection_focus_and_scroll(self):
        count = 24
        urls = [f"https://example.org/article-{i:02}" for i in range(count)]
        report = {
            "schema_version": 1, "target": "https://example.org/", "coverage_complete": True,
            "summary": {"unique_page_urls": count, "page_check_limit": count},
            "findings": [{"url": url, "severity": "warning", "code": "page.fixture",
                          "message": f"Navigation issue {i:02}"} for i, url in enumerate(urls)],
            "pages": [{"url": url, "status": 200} for url in urls],
        }
        binary = Path(os.environ.get("SITE_AUDIT_BINARY", "build/site-audit")).resolve()
        with tempfile.TemporaryDirectory() as temp, sync_playwright() as pw:
            saved, html = Path(temp) / "report.json", Path(temp) / "report.html"
            saved.write_text(json.dumps(report), encoding="utf-8")
            subprocess.run([binary, "report", saved, "--html", html], check=True)
            browser = pw.chromium.launch(executable_path=os.environ.get("CHROMIUM"))
            try:
                page = browser.new_page(viewport={"width": 390, "height": 700})
                errors = []
                page.on("pageerror", lambda error: errors.append(str(error)))
                page.goto(html.as_uri() + "#all-findings")
                page.locator("#search").fill("navigation issue")
                row = page.locator("#finding-rows button[data-finding]").nth(18)
                row.click()
                detail = page.locator("#finding-pane > article")
                active_id = detail.get_attribute("id")
                inspect = detail.get_by_role("button", name="Inspect page")
                inspect.scroll_into_view_if_needed()
                before = page.evaluate("window.scrollY")
                self.assertGreater(before, 200)
                inspect.click()
                expect(page.locator("#page-heading")).to_have_text(urls[18])
                page.get_by_role("button", name="Return to finding").click()
                expect(detail).to_have_attribute("id", active_id)
                expect(page.locator("#search")).to_have_value("navigation issue")
                expect(inspect).to_be_focused()
                self.assertAlmostEqual(page.evaluate("window.scrollY"), before, delta=12)
                nav = page.get_by_role("navigation", name="Audit workspace")
                # Click the visible sticky toolbar without Playwright centering
                # its anchor in the document (which would alter the scroll input).
                def click_tab(name):
                    box = nav.get_by_role("link", name=name).bounding_box()
                    self.assertIsNotNone(box)
                    page.mouse.click(box["x"] + box["width"] / 2, box["y"] + box["height"] / 2)

                click_tab("Pages")
                expect(page.locator("#page-heading")).to_have_text(urls[18])
                click_tab("Findings")
                expect(detail).to_have_attribute("id", active_id)
                expect(page.locator("#search")).to_have_value("navigation issue")
                self.assertAlmostEqual(page.evaluate("window.scrollY"), before, delta=12)
                self.assertFalse(errors)
            finally:
                browser.close()


if __name__ == "__main__":
    unittest.main()
