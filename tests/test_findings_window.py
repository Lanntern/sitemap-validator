"""Optional Chromium end-to-end coverage: pip install playwright; install Chromium or set CHROMIUM."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from playwright.sync_api import sync_playwright


class FindingsWindowTest(unittest.TestCase):
    def test_inventory_and_findings_have_independent_filters_and_full_search(self):
        count = 83
        urls = [f"https://example.org/page-{i:03d}" for i in range(count)]
        report = {
            "schema_version": 1, "target": "https://example.org/", "coverage_complete": True,
            "summary": {"unique_page_urls": count, "page_check_limit": count},
            "pages": [{"url": url, "status": 200} for url in urls],
            "browser_pages": [{"html": True, "url": url, "requested_url": url, "quality": {}}
                              for url in urls[:2]],
            "findings": [{"url": url, "severity": "warning", "code": "seo.fixture",
                          "message": f"Finding {i:03d}"} for i, url in enumerate(urls)],
        }
        binary = Path(os.environ.get("SITE_AUDIT_BINARY", "build/site-audit")).resolve()
        with tempfile.TemporaryDirectory() as temp, sync_playwright() as pw:
            saved, html = Path(temp) / "report.json", Path(temp) / "report.html"
            saved.write_text(json.dumps(report), encoding="utf-8")
            subprocess.run([binary, "report", saved, "--html", html], check=True)
            browser = pw.chromium.launch(executable_path=os.environ.get("CHROMIUM"))
            try:
                page = browser.new_page()
                errors = []
                page.on("pageerror", lambda error: errors.append(str(error)))
                page.goto(html.as_uri())
                cards = page.locator("#findings > details")
                self.assertEqual(cards.count(), 40)
                self.assertIn("83", page.locator("#count").inner_text())
                page.locator("#finding-next").click()
                self.assertIn("41–80", page.locator("#finding-range").inner_text())
                page.locator("#search").fill("Finding 082")
                self.assertEqual(cards.count(), 1)
                page.locator("#reset").click()
                page.locator("#more-filters > summary").click()
                page.locator("#findings-page-filter").select_option(index=1)
                self.assertEqual(cards.count(), 1)
                self.assertEqual(page.locator("#site-explorer #page-filter").input_value(), "all")
                page.evaluate("location.hash='finding-82'")
                page.locator("#finding-82[open]").wait_for()
                page.evaluate("window.auditJump()")
                page.locator('input[aria-label="Search report"]').fill("page-082")
                page.locator('dialog[open] button').first.click()
                self.assertIn("page-082", page.locator("#page-heading").inner_text())
                self.assertFalse(errors)
            finally:
                browser.close()


if __name__ == "__main__":
    unittest.main()
