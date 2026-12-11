import gzip
import json
import os
from pathlib import Path
import subprocess
import tempfile
import threading
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PROJECT = Path(__file__).resolve().parents[1]
BINARY = PROJECT / "build/site-audit"
NS = "http://www.sitemaps.org/schemas/sitemap/0.9"


class Fixtures(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        base = f"http://127.0.0.1:{self.server.server_port}"
        pagemap = f"""<urlset xmlns="{NS}" xmlns:image="http://www.google.com/schemas/sitemap-image/1.1">
<url><loc>{base}/good</loc><lastmod>2024-02-29</lastmod><priority>1.0</priority><image:image><image:loc>{base}/pic.webp</image:loc></image:image></url>
<url><loc>{base}/gone</loc><lastmod>2025-02-29</lastmod></url>
<url><loc>{base}/good</loc></url>
<url><loc>{base}/jump</loc><lastmod>2024-05-01T04:30:02+02:00</lastmod><priority>1.1</priority></url>
<url><loc>{base}/noindex</loc><lastmod>9999-12-30</lastmod><changefreq>often</changefreq></url>
<url><loc>{base}/bad#fragment</loc></url>
<url><loc>{base}/loop</loc></url>
<url><loc>{base}/external</loc></url>
</urlset>"""
        status, content_type, extra = 200, "text/html", {}
        body = "<html lang=en><title>Fixture</title><h1>Fixture</h1></html>"
        if self.path == "/robots.txt":
            content_type = "text/plain"
            body = f"User-agent: *\r\nDisallow: /good\r\nUser-agent: Googlebot\r\nDisallow: /g*\r\nAllow: /good$\r\nAllow: /good$\r\nCrawl-delay: 5\r\nSitemap: {base}/index.xml\r\nSitemap: /relative.xml\r\n"
        elif self.path == "/llms.txt":
            content_type = "text/plain; charset=utf-8"
            body = """# Fixture
> Do something with the docs.
Base URL: /docs
## Documentation
- [Plain text](docs/readme.md)
- [Duplicate](docs/readme.md)
- [Gone](gone)
- [HTML fallback](landing.md)
- [Wrong link](mailto:hello@example.com)
"""
        elif self.path == "/docs/llms.txt":
            content_type = "text/markdown"
            body = f"""# Nested index
> An example.
Base URL: {base}/docs
## API
A brief introduction.
- [Markdown](readme.md): useful
- [Out of scope](http://localhost:1/test)
"""
        elif self.path == "/docs/readme.md":
            content_type = "text/markdown"
            body = "# Markdown resource"
        elif self.path == "/fallback/llms.txt":
            body = "<!doctype html><html><title>Fallback</title></html>"
        elif self.path == "/index.xml":
            content_type = "application/xml"
            body = f'<sitemapindex xmlns="{NS}"><sitemap><loc>{base}/urls.xml.gz</loc></sitemap></sitemapindex>'
        elif self.path == "/urls.xml.gz":
            content_type = "application/gzip"
            body = gzip.compress(pagemap.encode())
        elif self.path == "/http-gzip.xml":
            content_type = "application/xml"
            extra["Content-Encoding"] = "gzip"
            body = gzip.compress(f'<urlset xmlns="{NS}"><url><loc>{base}/good</loc></url></urlset>'.encode())
        elif self.path == "/broken.xml":
            content_type = "application/xml"
            body = f'<urlset xmlns="{NS}">\n<url><loc>{base}/good</loc></url]'
        elif self.path == "/wrong-namespace.xml":
            content_type = "application/xml"
            body = "<urlset><url/></urlset>"
        elif self.path == "/entity.xml":
            content_type = "application/xml"
            body = '<?xml version="1.0"?><!DOCTYPE urlset [<!ENTITY x "test">]><urlset/>'
        elif self.path == "/feeds.txt":
            content_type = "text/plain"
            body = f"{base}/good\n\n{base}/other?x=3\n"
        elif self.path == "/gone":
            status = 404
        elif self.path in {"/jump", "/loop", "/external"}:
            status = 302
            extra["Location"] = {"/jump": "/good", "/loop": "/loop", "/external": "http://localhost:1/"}[self.path]
        elif self.path == "/noindex":
            extra["X-Robots-Tag"] = "googlebot: noindex, nofollow"
        elif self.path in {"/viewer-blocked.xml", "/viewer-fixed.xml"}:
            content_type = "application/xml"
            extra["Content-Security-Policy"] = "default-src 'none'; script-src 'none'; style-src " + (
                "'none'" if "blocked" in self.path else "'unsafe-inline'"
            )
            body = f'<urlset xmlns="{NS}"><url><loc>{base}/good</loc></url></urlset>'
        elif self.path == "/console":
            body = """<!doctype html><meta name="robots" content="noindex"><title>Fixture</title>
<h1>Fixture</h1><script src="/gone"></script><script>console.error("fixture console error");
throw new Error("Uncaught fixture error")</script>"""
        elif self.path == "/html-report-escape.xml":
            content_type = "application/xml"
            body = f'<urlset xmlns="{NS}"><url><loc>{base}/good</loc><lastmod>&lt;script&gt;bad()&lt;/script&gt;</lastmod></url></urlset>'
        if isinstance(body, str):
            body = body.encode()
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        for key, value in extra.items():
            self.send_header(key, value)
        self.end_headers()
        self.wfile.write(body)


class AuditTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), Fixtures)
        cls.base = f"http://127.0.0.1:{cls.server.server_port}"
        cls.thread = threading.Thread(target=cls.server.serve_forever)
        cls.thread.start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()
        cls.thread.join()

    def audit(self, *args, target="", status=0):
        result = subprocess.run(
            [BINARY, self.base + target, "--json", "-", *args],
            text=True, capture_output=True, timeout=90,
        )
        self.assertEqual(status, result.returncode, result.stdout + result.stderr)
        return json.loads(result.stdout)

    def test_sitemap_index_gzip_url_diagnostics(self):
        report = self.audit(status=1)
        by_code = {item["code"]: item for item in report["findings"]}
        self.assertTrue({
            "lastmod.invalid", "lastmod.missing", "lastmod.future", "url.duplicate",
            "url.invalid_loc", "page.fetch", "page.redirect", "page.header_noindex",
            "sitemap.invalid_optional_field", "page.robots_disallowed",
        }.issubset(by_code))
        self.assertEqual(self.base + "/gone", by_code["page.robots_disallowed"]["url"])
        self.assertEqual(4, by_code["url.duplicate"]["line"])
        self.assertEqual(2, by_code["url.duplicate"]["evidence"]["first_line"])
        self.assertEqual(1, report["sitemaps"][1]["image_entries"])
        self.assertEqual(6, report["summary"]["page_http_checks"])
        pages = {item["url"]: item for item in report["pages"]}
        self.assertIn("loop", pages[self.base + "/loop"]["error"])
        self.assertIn("outside audit scope", pages[self.base + "/external"]["error"])

    def test_partial_coverage_and_source_modes(self):
        report = self.audit("--max-pages", "1", "--fail-on", "never")
        self.assertFalse(report["coverage_complete"])
        self.assertEqual(1, report["summary"]["page_http_checks"])
        report = self.audit("--max-sitemaps", "1", "--sitemap-only")
        self.assertFalse(report["coverage_complete"])
        text = self.audit("--sitemap-only", target="/feeds.txt")
        self.assertEqual("text", text["sitemaps"][0]["format"])
        self.assertEqual(2, text["summary"]["unique_page_urls"])
        http_gzip = self.audit("--sitemap-only", target="/http-gzip.xml")
        self.assertEqual(1, http_gzip["summary"]["unique_page_urls"])

    def test_malformed_xml_namespace_and_doctype(self):
        for path, code in [("/broken.xml", "sitemap.invalid_xml"),
                           ("/wrong-namespace.xml", "sitemap.invalid_root"),
                           ("/entity.xml", "sitemap.invalid_xml")]:
            with self.subTest(path=path):
                report = self.audit("--sitemap-only", target=path, status=1)
                self.assertIn(code, {item["code"] for item in report["findings"]})
                self.assertFalse(report["coverage_complete"])

    def test_html_report_escapes_findings(self):
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "report.html"
            self.audit("--html", str(output), "--sitemap-only", target="/html-report-escape.xml", status=1)
            html = output.read_text()
            self.assertIn("&lt;script&gt;bad()&lt;/script&gt;", html)
            self.assertNotIn("<script>bad()", html)

    def test_only_robots_checks_policy_and_syntax(self):
        report = self.audit("--only", "robots", "--bot", "Googlebot", "--bot", "GPTBot",
                            "--robots-path", "/good", "--robots-path", "/gone")
        self.assertEqual([], report["sitemaps"])
        robot = report["crawl_files"][0]
        self.assertEqual([True, False, False, True], [x["allowed"] for x in robot["probes"]])
        findings = {x["code"]: x for x in report["findings"]}
        self.assertIn("robots.invalid_sitemap", findings)
        self.assertIn("robots.duplicate_rule", findings)
        self.assertIn("robots.google_unsupported_directive", findings)
        self.assertEqual(4, robot["probes"][1]["line"])

    def test_only_llms_validates_and_checks_resources(self):
        report = self.audit("--only", "llms", "--llms", "/llms.txt", "--llms", "/docs/llms.txt",
                            "--bot", "Googlebot", status=1)
        self.assertEqual([], report["sitemaps"])
        one, two = report["crawl_files"]
        self.assertEqual(3, one["checked_links"])
        self.assertEqual(1, two["checked_links"])
        self.assertEqual(1, two["out_of_scope_links"])
        self.assertEqual(self.base + "/docs/readme.md", two["links"][0]["url"])
        by_code = {x["code"] for x in report["findings"]}
        self.assertTrue({"llms.invalid_base", "llms.duplicate_link", "llms.link_fetch",
                         "llms.link_html_fallback", "llms.invalid_list_link",
                         "llms.link_robots_disallowed"}.issubset(by_code))
        fallback = self.audit("--only", "llms", target="/fallback/llms.txt", status=1)
        self.assertEqual("llms.html_fallback", fallback["findings"][0]["code"])

    def test_browser_transport_and_classification(self):
        report = self.browser_report(str(PROJECT / "tests/fake-chromium"))
        by_code = {item["code"] for item in report["findings"]}
        self.assertIn("browser.request_failed", by_code)
        self.assertIn("browser.xml_viewer_csp", by_code)
        viewer = [x["url"] for x in report["findings"] if x["code"] == "browser.xml_viewer_csp"]
        self.assertEqual([self.base + "/viewer-blocked.xml"], viewer)

    def browser_report(self, browser):
        report = self.audit("--sitemap-only", "--browser", browser, "--timeout", "20",
                            "--browser-wait", "200", "--browser-url", "/viewer-blocked.xml",
                            "--browser-url", "/viewer-fixed.xml", "--browser-url", "/console",
                            target="/viewer-fixed.xml", status=1)
        self.assertEqual(3, report["summary"]["browser_checks"], report["findings"])
        self.assertEqual(1, report["sitemaps"][0]["entries"])
        by_code = {item["code"] for item in report["findings"]}
        self.assertTrue({"browser.console_error", "browser.exception", "browser.http_error",
                         "html.meta_noindex"}.issubset(by_code), by_code)
        return report

    @unittest.skipUnless(os.environ.get("SITE_AUDIT_CHROME"), "Set SITE_AUDIT_CHROME to test a real Chromium")
    def test_real_browser(self):
        self.browser_report(os.environ["SITE_AUDIT_CHROME"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
