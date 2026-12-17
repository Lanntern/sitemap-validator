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
                page.get_by_role("button", name="View related findings").click()
                expect(detail).to_have_attribute("id", "finding-82")
                detail.get_by_text("More actions", exact=True).click()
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

    def test_shared_header_groups_and_retests_135_pages_without_overclaiming(self):
        urls = [f"https://example.org/shared-{i:03d}" for i in range(135)]
        sample = {"selector": ["header .logo"], "html": '<a class="logo" href="/"></a>',
                  "explanation": "No accessible name"}
        def finding(url, nodes, count=None):
            return {"url": url, "severity": "error", "code": "a11y.link-name", "message": "Links need a name",
                    "evidence": {"nodes": nodes, "count": len(nodes) if count is None else count,
                                 "page_metadata": url}}
        report = {"schema_version": 1, "target": "https://example.org/", "coverage_complete": True,
                  "summary": {}, "findings": [finding(url, [sample]) for url in urls]}
        report["findings"].append(finding("https://example.org/other", [{**sample, "selector": ["footer a"]}]))
        report["findings"].append(finding("https://example.org/partial", [sample], 15))
        binary = Path(os.environ.get("SITE_AUDIT_BINARY", "build/site-audit")).resolve()
        with tempfile.TemporaryDirectory() as temp, sync_playwright() as pw:
            saved, html = Path(temp) / "report.json", Path(temp) / "report.html"
            saved.write_text(json.dumps(report), encoding="utf-8")
            subprocess.run([binary, "report", saved, "--html", html], check=True)
            browser = pw.chromium.launch(executable_path=os.environ.get("CHROMIUM"))
            try:
                page = browser.new_page()
                page.add_init_script("""window.webkit = {messageHandlers: {
                  prepareGroupRetest: {postMessage: args => window.groupRetest = args},
                }};""")
                page.goto(html.as_uri() + "#all-findings")
                expect(page.locator("#finding-rows button")).to_have_count(3)
                card = page.locator("#finding-pane article")
                expect(card.locator(".finding-heading")).to_contain_text("135 URLs")
                expect(card.locator(".group-result")).to_contain_text("135 not rechecked")
                expect(card.locator(".affected > [data-affected-url]")).to_have_count(3)
                card.get_by_role("button", name="Retest 3 examples").click()
                self.assertEqual(["finding-0", "a11y.link-name", *urls[:3]], page.evaluate("window.groupRetest"))
                page.evaluate("""urls => window.auditGroupRetestResult('finding-0', {
                    [urls[0]]: 'verified fixed', [urls[1]]: 'still failing',
                    [urls[2]]: 'not rechecked', [urls[4]]: 'verified fixed'
                })""", urls[:5])
                expect(card.locator(".group-result")).to_have_text("1 verified fixed · 1 still failing · 133 not rechecked")
                card.get_by_text("Show remaining affected URLs (132)").click()
                expect(card.locator(".affected-more [data-affected-url]")).to_have_count(50)
                card.get_by_role("button", name="Verify all affected pages").click()
                self.assertEqual(["finding-0", "a11y.link-name", *urls], page.evaluate("window.groupRetest"))
                page.evaluate("""urls => window.auditGroupRetestResult('finding-0',
                    Object.fromEntries(urls.map(url => [url, 'verified fixed'])))""", urls)
                expect(card.locator(".group-result")).to_have_text("135 verified fixed · 0 still failing · 0 not rechecked")
                # Match both the lazily mounted batch and URLs still in the template.
                for route in ("shared-004", "shared-134"):
                    page.locator("#search").fill(route)
                    expect(page.locator("#finding-rows button")).to_have_count(1)
                page2 = browser.new_page()
                page2.goto(html.as_uri() + "#all-findings")
                expect(page2.get_by_role("button", name="Verify all affected pages")).to_have_count(0)
            finally:
                browser.close()


if __name__ == "__main__":
    unittest.main()
