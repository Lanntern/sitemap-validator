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
        first, second = "https://example.org/a", "https://example.org/b"
        report = {
            "schema_version": 1, "target": "https://example.org/", "coverage_complete": True,
            "summary": {"unique_page_urls": 2, "page_check_limit": 2},
            "findings": [],
            "pages": [
                {"url": first, "status": 200, "source_text": "Static title", "outlinks": [second]},
                {"url": second, "status": 404},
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
                page.goto(html.as_uri() + "#site-explorer")
                inspector = page.locator("#page-detail")
                rows = page.locator("#page-rows")
                rows.get_by_role("button", name=first, exact=True).click()
                expect(rows).to_be_visible()
                expect(inspector).to_be_visible()
                expect(inspector.get_by_role("heading")).to_have_text(first)
                expect(inspector.get_by_text("Noindex directive", exact=True)).to_be_visible()
                inspector.get_by_role("button", name="Text", exact=True).click()
                inspector.get_by_role("searchbox", name="Check a phrase").fill("hidden phrase")
                expect(inspector.get_by_text("Rendered visible text — Not found", exact=True)).to_be_visible()
                expect(inspector.get_by_text("Rendered DOM text (includes hidden text) — Found", exact=True)).to_be_visible()
                inspector.get_by_role("button", name="Links", exact=True).click()
                inspector.get_by_text("Outlinks (1)", exact=True).click()
                inspector.get_by_role("button", name=second, exact=True).click()
                expect(inspector.get_by_role("heading")).to_have_text(second)
                inspector.get_by_role("button", name="Text", exact=True).click()
                expect(inspector.get_by_text("Initial HTML text · Not captured", exact=True)).to_be_visible()
                page.set_viewport_size({"width": 600, "height": 780})
                expect(rows).to_be_hidden()
                expect(inspector).to_be_visible()
                inspector.get_by_role("button", name="Back to URL list").click()
                expect(rows).to_be_visible()
                expect(inspector).to_be_hidden()
                expect(rows.get_by_role("button", name=first, exact=True)).to_be_focused()
                self.assertFalse(errors)
            finally:
                browser.close()


if __name__ == "__main__":
    unittest.main()
