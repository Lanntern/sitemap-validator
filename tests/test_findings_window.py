"""Optional Chromium end-to-end coverage: pip install playwright; install Chromium or set CHROMIUM."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from playwright.sync_api import expect, sync_playwright


class FindingsWindowTest(unittest.TestCase):
    def test_triage_navigation_filters_evidence_and_native_retest(self):
        count = 83
        urls = [f"https://example.org/page-{i:03d}" for i in range(count)]
        report = {
            "schema_version": 1, "target": "https://example.org/", "coverage_complete": True,
            "summary": {"unique_page_urls": count, "page_check_limit": count},
            "pages": [{"url": url, "status": 200} for url in urls],
            "browser_pages": [{"html": True, "url": url, "requested_url": url, "quality": {}}
                              for url in urls[:2]],
            "findings": [{"url": url, "severity": "warning", "code": "page.fixture",
                          "message": f"Finding {i:03d}"} for i, url in enumerate(urls)],
        }
        # Exercise evidence-only search and inert markup across a page boundary.
        # These characters must remain visible text after the lazy HTML parse.
        literal = '</script><img src=x onerror=alert(1)> & café'
        report["pages"][0]["outlinks"] = [urls[82]]
        report["findings"][82]["evidence"] = {"html": literal, "id": "last-card-only"}
        binary = Path(os.environ.get("SITE_AUDIT_BINARY", "build/site-audit")).resolve()
        with tempfile.TemporaryDirectory() as temp, sync_playwright() as pw:
            saved, html = Path(temp) / "report.json", Path(temp) / "report.html"
            saved.write_text(json.dumps(report), encoding="utf-8")
            subprocess.run([binary, "report", saved, "--html", html], check=True)
            browser = pw.chromium.launch(executable_path=os.environ.get("CHROMIUM"))
            try:
                page = browser.new_page()
                page.add_init_script("""window.webkit = {messageHandlers: {
                  prepareRetest: {postMessage: args => window.verifiedRetest = args},
                  categoryPrefs: {postMessage: () => {}}
                }};""")
                errors = []
                page.on("pageerror", lambda error: errors.append(str(error)))
                page.goto(html.as_uri() + "#all-findings")
                rows = page.locator("#finding-rows button[data-finding]")
                detail = page.locator("#finding-pane > article")
                active = page.locator('#finding-rows [aria-current="true"]')
                self.assertEqual(rows.count(), 40)
                self.assertEqual(detail.count(), 1)
                self.assertIn("83", page.locator("#count").inner_text())
                self.assertEqual(active.get_attribute("data-finding"), "finding-0")
                rows.nth(1).click()
                expect(detail).to_have_attribute("id", "finding-1")
                expect(active).to_have_attribute("data-finding", "finding-1")
                rows.nth(1).press("ArrowDown")
                expect(detail).to_have_attribute("id", "finding-2")
                expect(rows.nth(2)).to_be_focused()
                page.locator("#finding-next").click()
                self.assertIn("41–80", page.locator("#finding-range").inner_text())
                self.assertEqual(rows.count(), 40)
                self.assertEqual(detail.count(), 1)
                page.locator("#search").fill("Finding 082")
                self.assertEqual(rows.count(), 1)
                page.locator("#search").fill("LAST-CARD-ONLY")
                self.assertEqual(rows.count(), 1)
                expect(detail).to_have_attribute("id", "finding-82")
                self.assertEqual(detail.locator(".evidence-fields").count(), 0)
                self.assertEqual(page.evaluate("window.auditFindingMatches('last-card-only', 1)")[0][0], "finding-82")
                detail.locator(".finding-retest").click()
                self.assertEqual(page.evaluate("window.verifiedRetest"), ["page.fixture", urls[82]])
                detail.locator(".evidence > summary").click()
                expect(detail.locator(".evidence pre")).to_have_text(literal)
                self.assertEqual(detail.locator(".evidence img").count(), 0)
                detail.get_by_role("button", name="Inspect page").click()
                expect(page.locator("#page-detail h3")).to_have_text(urls[82])
                expect(page.get_by_role("navigation", name="Audit workspace")
                       .get_by_role("link", name="Pages")).to_have_attribute("aria-current", "page")
                page.locator("#page-close").click()
                page.get_by_role("navigation", name="Audit workspace").get_by_role("link", name="Findings").click()
                expect(detail).to_have_attribute("id", "finding-82")
                detail.get_by_role("button", name="Pin", exact=True).click()
                expect(active).to_have_attribute("data-pinned", "")
                expect(page.get_by_role("button", name="Copy pinned (1)")).to_be_visible()
                page.locator("#reset").click()
                page.locator("#more-filters > summary").click()
                page.locator("#findings-page-filter").select_option(index=1)
                self.assertEqual(rows.count(), 1)
                self.assertEqual(page.locator("#site-explorer #page-filter").input_value(), "all")
                page.evaluate("location.hash='finding-82'")
                expect(detail).to_have_attribute("id", "finding-82")
                expect(active).to_have_attribute("data-finding", "finding-82")
                # The Pages inspector may filter on an HTTP-only page.
                page.evaluate("""url=>document.dispatchEvent(new CustomEvent('audit:page-findings',{detail:{url}}))""", urls[80])
                self.assertEqual(rows.count(), 1)
                expect(detail).to_have_attribute("id", "finding-80")
                page.locator("#reset").click()
                page.set_viewport_size({"width": 390, "height": 844})
                rows.first.click()
                expect(detail.locator("h3")).to_be_focused()
                self.assertEqual(page.evaluate("document.documentElement.scrollWidth"), 390)
                page.locator("#finding-back").click()
                expect(rows.first).to_be_focused()
                page.evaluate("window.auditJump()")
                page.locator('input[aria-label="Search report"]').fill("last-card-only")
                page.locator('dialog[open] button').first.click()
                expect(detail).to_have_attribute("id", "finding-82")
                self.assertFalse(errors)
            finally:
                browser.close()


if __name__ == "__main__":
    unittest.main()
