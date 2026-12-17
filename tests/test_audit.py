import base64
import binascii
import gzip
import hashlib
import html
import json
import os
import re
from pathlib import Path
import struct
import subprocess
import tempfile
import threading
import unittest
from unittest.mock import patch
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PROJECT = Path(__file__).resolve().parents[1]
BINARY = Path(os.environ["SITE_AUDIT_BINARY"]) if "SITE_AUDIT_BINARY" in os.environ else PROJECT / "build/site-audit"
NS = "http://www.sitemaps.org/schemas/sitemap/0.9"


def fixture_png(width, height):
    def chunk(name, data):
        return struct.pack(">I", len(data)) + name + data + struct.pack(">I", binascii.crc32(name + data))
    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(bytes((1 + width * 3) * height)))
            + chunk(b"IEND", b""))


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
            if hasattr(self.server, "robots_fixture"):
                body = self.server.robots_fixture
        elif self.path == "/controls.xml":
            content_type = "application/xml"
            body = f'<urlset xmlns="{NS}">' + ''.join(
                f'<url><loc>{base}/control-{i}/doc</loc></url>' for i in range(14)) + '</urlset>'
        elif self.path == "/localized.xml":
            content_type = "application/xml"
            def alternate(lang, slug):
                return f'<h:link href="{base}/{slug}" hreflang="{lang}" rel="alternate"/>'
            peers = ''.join(alternate(f"q{i}", f"other-{i}") for i in range(20))
            body = (f'<urlset xmlns="{NS}" xmlns:h="http://www.w3.org/1999/xhtml">'
                    f'<url><loc>{base}/first</loc>{alternate("en", "first")}{alternate("sv", "second")}</url>'
                    f'<url><loc>{base}/second</loc>{alternate("sv", "second")}{peers}</url>'
                    f'<url><loc>{base}/third</loc>{alternate("es", "third")}{alternate("fr", "fourth")}</url>'
                    f'<url><loc>{base}/fourth</loc>{alternate("fr", "fourth")}{alternate("es", "third")}{peers}</url>'
                    '</urlset>')
        elif self.path.startswith("/control-"):
            body = "<html><head><title>Common shell</title></head><body>Fixture</body></html>"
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
        elif self.path == "/state.xml":
            content_type = "application/xml"
            active = "old" if self.server.audit_state == 0 else "new"
            date = "" if self.server.audit_state in {0, 2} else "<lastmod>2024-01-02</lastmod>"
            base_issue = "<lastmod>invalid</lastmod>" if self.server.audit_state != 3 else "<lastmod>2024-03-01</lastmod>"
            extra["ETag"] = f'"state-{self.server.audit_state}"'
            body = f"""<urlset xmlns="{NS}">
<url><loc>{base}/stable</loc>{base_issue}</url>
<url><loc>{base}/{active}</loc>{date}</url>
</urlset>"""
        elif self.path == "/history.xml":
            content_type = "application/xml"
            body = f"""<urlset xmlns="{NS}">
<url><loc>{base}/current</loc><lastmod>2024-03-01</lastmod></url>
<url><loc>{base}/older</loc><lastmod>2024-01-01</lastmod></url>
<url><loc>{base}/later</loc><lastmod>2024-09-01</lastmod></url>
<url><loc>{base}/missing</loc></url>
</urlset>"""
        elif self.path == "/cache.xml":
            content_type = "application/xml"
            extra["Last-Modified"] = "Fri, 01 Mar 2024 12:00:00 GMT"
            body = f'<urlset xmlns="{NS}"><url><loc>{base}/good</loc></url></urlset>'
        elif self.path == "/large-cache.xml":
            content_type = "application/xml"
            extra["ETag"] = '"large-cache"'
            body = f'<urlset xmlns="{NS}">' + ''.join(
                f'<url><loc>{base}/docs/reference/{i}</loc><lastmod>2026-02-01</lastmod></url>'
                for i in range(250)
            ) + '</urlset>'
        elif self.path == "/header-cache":
            extra["ETag"] = '"header-cache"'
            if self.headers.get("If-None-Match") == extra["ETag"]:
                extra["X-Robots-Tag"] = "noindex"
        elif self.path == "/private-cache.xml":
            content_type = "application/xml"
            extra.update({"ETag": '"private"', "Cache-Control": "no-store"})
            body = f'<urlset xmlns="{NS}"><url><loc>{base}/good</loc></url></urlset>'
        elif self.path == "/policy.xml":
            content_type = "application/xml"
            body = f'<urlset xmlns="{NS}"><url><loc>{base}/conflict</loc></url><url><loc>{base}/canonical</loc></url><url><loc>http://localhost:1/draft</loc></url></urlset>'
        elif self.path == "/conflict":
            extra["Link"] = '</final>; title="hello, world"; rel=canonical, </other>; rel=alternate'
            body = """<html><head><!-- <meta name=robots content=noindex> -->
<script>const tag='<link rel=canonical href=/foo>';</script>
<template><link rel=canonical href=/nested></template>
<link REL='alternate canonical' href='http://localhost:1/draft'><meta name="robots" content="noindex">
</head><body>Real content</body></html>"""
        elif self.path == "/canonical":
            body = f"""<head><base href="{base}/docs/"><link rel=canonical href="target?a=1&amp;b=2"></head><main>Content</main>"""
        elif self.path == "/discovery.xml":
            content_type = "application/xml"
            body = f"""<urlset xmlns="{NS}">
<url><loc>{base}/</loc></url><url><loc>{base}/unlinked</loc></url><url><loc>{base}/missing-shell</loc></url>
</urlset>"""
        elif self.path == "/":
            body = '<html><body><a href="/reachable?q=1&amp;x=2">Doc</a><script>window.fake = "<a href=/fake>";</script></body></html>'
        elif self.path.startswith("/site-audit-missing-497da971") or self.path in {"/missing-shell", "/landing.md"}:
            body = "<html><title>Common fallback</title></html>"
        elif self.path == "/reachable?q=1&x=2":
            body = """<html><head><title>Crawler fixture</title></head><body><main>
<p>Initial Skill</p><p hidden>Hidden Skill</p><span id="dynamic"></span><span class="generated"></span>
<style>.generated::before { content: 'CSS-only Skill'; }</style>
<script>document.getElementById('dynamic').textContent = 'Rendered Skill';</script>
</main></body></html>"""
        elif self.path == "/migrate-old":
            status = 308
            extra["Location"] = "/reachable?q=1&x=2"
        elif self.path == "/bad-mime.xml":
            body = "<html><title>Route fallback</title></html>"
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
        elif self.path in {"/gone", "/missing-deep"}:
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
        elif self.path == "/setup":
            body = """<!doctype html><html><head><title>Set up</title>
<link rel="icon" href="/browser-icon.ico" sizes="16x16">
<link rel="icon" href="/dark-icon.svg" sizes="any" media="(prefers-color-scheme: dark)">
<link rel="apple-touch-icon" href="/touch-180.png" sizes="180x180">
<link rel="manifest" href="/test.webmanifest">
<meta property="og:image" content="/social.jpg?v=abc"></head><body>Site</body></html>"""
        elif self.path == "/test.webmanifest":
            content_type = "application/manifest+json"
            body = json.dumps({"name": "Fixture", "short_name": "Test", "description": "A test app",
                "id": "/app", "start_url": "/setup", "scope": "/", "display": "standalone",
                "icons": [{"src": "/icon-192.png", "sizes": "192x192"}, {"src": "/wide-512.png", "sizes": "512x512"}],
                "screenshots": [{"src": "/wide-512.png", "sizes": "512x512", "form_factor": "wide", "label": "Overview"}]})
        elif self.path in {"/touch-180.png", "/icon-192.png", "/wide-512.png", "/favicon.ico"}:
            dimension = {"/touch-180.png": 180, "/icon-192.png": 192, "/wide-512.png": 512, "/favicon.ico": 16}[self.path]
            content_type = "image/png"
            body = fixture_png(dimension, dimension)
        elif self.path == "/social.jpg?v=abc":
            content_type = "image/jpeg"
            body = base64.b64decode("/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAMCAgICAgMCAgIDAwMDBAYEBAQEBAgGBgUGCQgKCgkICQkKDA8MCgsOCwkJDRENDg8QEBEQCgwSExIQEw8QEBD/2wBDAQMDAwQDBAgEBAgQCwkLEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBD/wAARCAAGAAwDAREAAhEBAxEB/8QAFQABAQAAAAAAAAAAAAAAAAAAAAf/xAAUEAEAAAAAAAAAAAAAAAAAAAAA/8QAFgEBAQEAAAAAAAAAAAAAAAAAAAYI/8QAFBEBAAAAAAAAAAAAAAAAAAAAAP/aAAwDAQACEQMRAD8AjS7ZUAf/2Q==")
        elif self.path == "/browser-icon.ico":
            content_type = "image/x-icon"
            image = fixture_png(16, 16)
            body = struct.pack("<HHHBBBBHHII", 0, 1, 1, 16, 16, 0, 0, 1, 32, len(image), 22) + image
        elif self.path == "/dark-icon.svg":
            content_type = "image/svg+xml"
            body = '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16"/>'
        elif self.path == "/delivery.xml":
            content_type = "application/xml"
            body = f'<urlset xmlns="{NS}"><url><loc>{base}/delivery</loc></url></urlset>'
        elif self.path == "/delivery":
            extra["ETag"] = '"delivery"'
            extra["Permissions-Policy"] = "camera=*, geolocation=()"
            extra["Cross-Origin-Resource-Policy"] = "sameorigin"
            extra["X-Large-Fixture"] = "z" * 7400
            extra["Cache-Control"] = "public, max-age=60"
            extra["Content-Security-Policy-Report-Only"] = "script-src 'unsafe-inline'; frame-ancestors 'none'"
            body = "<!doctype html><title>Delivery</title>"
        elif self.path == "/hidden-start":
            body = '<a href="/exclude-meta">Meta</a><a href="/exclude-header">Header</a>'
        elif self.path == "/exclude-meta":
            body = '<html><head><meta name="robots" content="noindex"></head><body>Draft</body></html>'
        elif self.path == "/exclude-header":
            extra["X-Robots-Tag"] = "noindex"
            body = "Hidden"
        elif self.path == "/trial":
            body = """<!doctype html><html lang=en><head><title>Trials</title>
            <style>body {backdrop-filter:none} @keyframes slide { to { transform:translateX(20px) } }
            h1 {animation:slide 2s infinite}</style></head>
            <body><h1>Local comparison</h1><p>Stable content</p></body></html>"""
        elif self.path == "/staging":
            body = """<!doctype html><html lang=en><head><title>Staging</title></head><body>
<button type=button data-site-audit-toggle aria-expanded=false onclick="this.setAttribute('aria-expanded',this.getAttribute('aria-expanded')!=='true')">Toggle</button>
<button type=button data-site-audit-accept onclick="this.hidden=true">Accept</button>
<button type=button data-site-audit-reject onclick="this.hidden=true">Reject</button>
<input type=search data-site-audit-search><div data-site-audit-results data-query=old></div>
<script>document.querySelector("input").oninput=e=>{if(e.target.value)fetch("/api-status?q="+encodeURIComponent(e.target.value))}</script></body></html>"""
        elif self.path in ("/quality", "/quality-csp", "/quality-csp-blocked"):
            body = """<!doctype html><html lang=en><head><title>Quality fixture</title></head>
<style>.same { color: red } .same { color: red } :root { --brand: red }</style>
<body><dialog open id="notice">Welcome</dialog><main><h1>Definately test this</h1>
<details><summary>Test menu</summary>More</details>
<p>Expires 2020-01-01 <span role="button">today</span></p>
<div aria-hidden="true" style="color:#eee;background:white" id="skip-contrast">Invisible to AT</div><p>2025-01-19 and 21/01/2025</p>
<form><input type=email id=contact tabindex=2><input aria-label="Phone" autocomplete=tel></form>
<script type="application/ld+json">{"@type":"Product","name":"Example"}</script>
<p class=same>Existing interface</p><button></button><script src="/quality.js"></script></main></body></html>"""
            if self.path != "/quality":
                body = body.replace("</main>", '<p id="spacing-probe">Measured layout</p></main>')
                body = body.replace("</style>", "#spacing-probe{font:16px/1 Arial;height:17px;overflow:hidden}</style>")
                css = re.search(r"<style>(.*?)</style>", body).group(1)
                hashes = " ".join(
                    "'sha256-" + base64.b64encode(hashlib.sha256(value.encode()).digest()).decode() + "'"
                    for value in (css, "color:#eee;background:white")
                )
                extra["Content-Security-Policy"] = f"default-src 'self'; style-src 'self' 'unsafe-hashes' {hashes}"
                if self.path == "/quality-csp-blocked":
                    body = body.replace("</head>", "<style>main{color:magenta}</style></head>")
        elif self.path == "/quality.js":
            content_type = "text/javascript"
            extra["Cache-Control"] = "no-store"
            body = """window.fixture = true;
document.querySelector('h1').textContent='Definately test this page';
fetch('/api-status').catch(()=>{document.querySelector('main').insertAdjacentHTML('beforeend','<div role=alert>Retry</div>')});""" + " " * 20000
        elif self.path == "/api-status":
            content_type = "application/json"
            body = "{}"
        elif self.path == "/console":
            body = """<!doctype html><meta name="robots" content="noindex"><title>Fixture</title>
<h1>Fixture</h1><script src="/gone"></script><script>console.error("fixture console error");
throw new Error("Uncaught fixture error")</script>"""
        elif self.path == "/html-report-escape.xml":
            content_type = "application/xml"
            body = f'<urlset xmlns="{NS}"><url><loc>{base}/good</loc><lastmod>&lt;script&gt;bad()&lt;/script&gt;</lastmod></url></urlset>'
        if (extra.get("ETag") and self.headers.get("If-None-Match") == extra["ETag"]) or (
            extra.get("Last-Modified") and self.headers.get("If-Modified-Since") == extra["Last-Modified"]
        ):
            status, body = 304, b""
            if self.path == "/delivery":
                extra.pop("ETag", None)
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
        cls.server.audit_state = 0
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

    def test_streamed_json_preserves_large_alternate_set_evidence(self):
        target = "/localized.xml"
        flags = ["--sitemap-only", "--inventory", "--fail-on", "never"]
        report = self.audit(*flags, target=target)
        self.assertEqual(4, report["summary"]["unique_page_urls"])
        missing = [finding for finding in report["findings"] if finding["code"] == "hreflang.missing_return"]
        self.assertEqual([(self.base + "/first", self.base + "/second", "sv")],
                         [(f["url"], f["evidence"]["alternate_url"], f["evidence"]["hreflang"]) for f in missing])
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "report.json"
            subprocess.run([BINARY, self.base + target, "--json", output, *flags],
                           capture_output=True, check=True, timeout=15)
            self.assertEqual(report, json.loads(output.read_text(encoding="utf-8")))
            comparison = self.audit(*flags, "--baseline", output, target=target)
            self.assertEqual({"recurring"}, {finding["baseline_status"] for finding in comparison["findings"]})

    def test_shared_scan_profile_and_diagnostics(self):
        with tempfile.TemporaryDirectory() as tmp:
            profile = Path(tmp) / "profile.json"
            profile.write_text(json.dumps({"schema_version": 1, "kind": "sitemap",
                                           "sitemap_structure_only": True}))
            report = self.audit("--scan-profile", profile, "--fail-on", "never")
            direct = self.audit("--sitemap-only", "--fail-on", "never")
            self.assertEqual(direct["coverage_complete"], report["coverage_complete"])
            self.assertEqual(direct["findings"], report["findings"])
            report["target"] = "https://private.example/?access_token=secret"
            source = Path(tmp) / "report.json"
            source.write_text(json.dumps(report))
            output = Path(tmp) / "diagnostics.json"
            subprocess.run([BINARY, "report", source, "--diagnostics", output],
                           check=True, timeout=15)
            summary = json.loads(output.read_text())
            self.assertEqual(len(report["findings"]), summary["findings"])
            self.assertNotIn("private.example", output.read_text())
            version = (PROJECT / "macos/VERSION").read_text().strip()
            self.assertEqual(version, summary["engine_version"])
            profile.write_text('{"schema_version": 999}')
            result = subprocess.run([BINARY, self.base, "--progress", "--scan-profile", profile],
                                    capture_output=True, timeout=10)
            self.assertEqual(2, result.returncode)
            failure = json.loads(result.stderr.splitlines()[-2])["error"]
            self.assertEqual("scan.profile_invalid", failure["code"])
            self.assertTrue(failure["remedy"])

    def test_verify_preset_limits_checks_and_allows_browser_waiver(self):
        with tempfile.TemporaryDirectory() as tmp:
            profile = Path(tmp) / "profile.json"
            options = {"schema_version": 1, "verify_routes": True, "changes": "/good\n\n /jump ",
                       "browser": False, "quality": False}
            profile.write_text(json.dumps(options))
            report = self.audit("--scan-profile", profile, "--fail-on", "never")
            self.assertEqual(2, report["summary"]["page_http_checks"])
            self.assertEqual(0, report["summary"]["browser_checks"])
            self.assertEqual({self.base + "/good", self.base + "/jump"},
                             {page["url"] for page in report["pages"]})
            profile.write_text(json.dumps({**options, "browser": True, "quality": True}))
            failed_browser = self.audit("--scan-profile", profile, "--browser", str(Path(tmp) / "missing-chromium.exe"),
                                        "--fail-on", "never")
            self.assertEqual(2, failed_browser["summary"]["page_http_checks"])
            self.assertEqual(0, failed_browser["summary"]["browser_checks"])
            self.assertFalse(failed_browser["coverage_complete"])
            self.assertTrue(any(f["code"] == "browser.unavailable" for f in failed_browser["findings"]))
            for invalid in ("", "\n".join(f"/route/{n}" for n in range(21))):
                profile.write_text(json.dumps({**options, "changes": invalid}))
                result = subprocess.run([BINARY, self.base, "--scan-profile", profile],
                                        text=True, capture_output=True, timeout=10)
                self.assertEqual(2, result.returncode)
                self.assertRegex(result.stderr, "at least one path|up to 20 paths")

    def test_live_output_aliases_are_rejected_before_writing(self):
        with tempfile.TemporaryDirectory() as tmp:
            file = Path(tmp)/"baseline.json"
            file.write_text("unchanged")
            for args in (["--html",file,"--csv",file], ["--json",file,"--baseline",file],
                         ["--html",file,"--copy-style",file]):
                result = subprocess.run([BINARY,self.base,*args],capture_output=True,timeout=10)
                self.assertEqual(2,result.returncode)
                self.assertEqual("unchanged",file.read_text())

    def test_focused_http_retest_skips_discovery(self):
        for route, status in (("/jump", "reproduced"), ("/good", "passed"), ("/gone", "inconclusive")):
            with self.subTest(route=route):
                report = self.audit("--changed-only", "--changed", route, "--retest", "page.redirect",
                                    "--fail-on", "never", status=3 if status=="inconclusive" else 0)
                self.assertEqual(status, report["diagnostics"]["retest_status"])
                self.assertEqual("http", report["diagnostics"]["retest_strategy"])
                self.assertEqual(1, report["diagnostics"]["retest_requested"])
                page_status={"reproduced":"still failing","passed":"verified fixed","inconclusive":"not rechecked"}
                self.assertEqual({self.base+route: page_status[status]}, report["diagnostics"]["retest_pages"])
                self.assertFalse(report["sitemaps"])
                self.assertEqual(1, len(report["pages"]))

    def test_focused_retest_keeps_mixed_coverage_per_page(self):
        report = self.audit("--changed-only", "--changed", "/jump", "--changed", "/good",
                            "--changed", "/gone", "--retest", "page.redirect", "--fail-on", "never")
        self.assertEqual("reproduced", report["diagnostics"]["retest_status"])
        self.assertEqual({self.base+"/jump": "still failing", self.base+"/good": "verified fixed",
                          self.base+"/gone": "not rechecked"}, report["diagnostics"]["retest_pages"])

    def test_shared_archive_restores_legacy_mac_and_rejects_damage(self):
        for legacy_mac in (False, True):
            with self.subTest(legacy_mac=legacy_mac), tempfile.TemporaryDirectory() as work:
                folder = Path(work)
                payload = (json.dumps({"rows": ["shared"] * 30000}) + "\n").encode()
                chunks = [payload[i:i + 65536] for i in range(0, len(payload), 65536)]
                store = folder / ("Chunks" if legacy_mac else "chunks")
                store.mkdir()
                keys = [hashlib.sha256(chunk).hexdigest() for chunk in chunks]
                for key, chunk in zip(keys, chunks):
                    (store / key).write_bytes(chunk)
                manifest = {"version": 1, "size": len(payload), "chunks": keys,
                            "snapshot": {"target": "https://example.test/"},
                            "contentDigest" if legacy_mac else "digest": hashlib.sha256(payload).hexdigest()}
                (folder / "archive.json").write_text(json.dumps(manifest))
                output = folder / "out.json"
                subprocess.run([BINARY, "archive", "restore", folder, output], check=True, timeout=15)
                self.assertEqual(payload, output.read_bytes())
                (store / keys[0]).write_bytes(b"damaged")
                result = subprocess.run([BINARY, "archive", "restore", folder, output], capture_output=True, timeout=15)
                self.assertEqual(2, result.returncode)
                self.assertEqual(payload, output.read_bytes())

    def test_compact_archive_storage_roundtrip_and_integrity(self):
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            first, second, third = (folder / part for part in ("first", "second", "third"))
            payload = (json.dumps({"rows": ["repeat finding"] * 30000}) + "\n").encode()
            summary = folder / "summary.json"
            summary.write_text('{"target":"https://example.test/"}')
            for current, peers in ((first, ()), (second, (first,))):
                current.mkdir()
                (current / "report.json").write_bytes(payload)
                subprocess.run([BINARY, "archive", "seal", current, summary, *peers], check=True, timeout=15)
                self.assertFalse((current / "report.json").exists())
            index = second / "archive.json"
            manifest = json.loads(index.read_text())
            self.assertEqual(2, manifest["version"])
            self.assertEqual(len(payload), manifest["size"])
            store = second / "chunks-v2"
            self.assertLess(sum(p.stat().st_size for p in store.iterdir()), len(payload) // 20)
            key = manifest["chunks"][0]
            compressed = store / key
            self.assertTrue(os.path.samefile(first / "chunks-v2" / key, compressed))
            output = folder / "out.json"
            subprocess.run([BINARY, "archive", "restore", second, output], check=True, timeout=15)
            self.assertEqual(payload, output.read_bytes())
            original = compressed.read_bytes()
            self.assertEqual(1, original[0])
            compressed.write_bytes(original + b"trailing")
            result = subprocess.run([BINARY, "archive", "restore", second, output], capture_output=True, timeout=15)
            self.assertEqual(2, result.returncode)
            self.assertEqual(payload, output.read_bytes())

            # A corrupt reusable chunk must be replaced with fresh data.
            third.mkdir()
            (third / "report.json").write_bytes(payload)
            subprocess.run([BINARY, "archive", "seal", third, summary, second], check=True, timeout=15)
            self.assertFalse(os.path.samefile(third / "chunks-v2" / key, compressed))
            subprocess.run([BINARY, "archive", "restore", third, output], check=True, timeout=15)
            self.assertEqual(payload, output.read_bytes())

            # Reordering individually intact chunks is not accepted.
            index = third / "archive.json"
            manifest["chunks"].reverse()
            self.assertNotEqual(manifest["chunks"][0], manifest["chunks"][-1])
            index.write_text(json.dumps(manifest))
            result = subprocess.run([BINARY, "archive", "restore", third, output], capture_output=True, timeout=15)
            self.assertEqual(2, result.returncode)
            self.assertEqual(payload, output.read_bytes())

    def test_archive_packs_base64_without_changing_report_bytes(self):
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            snap = folder / "summary.json"
            snap.write_text('{"target":"https://example.test/"}')
            binary = b"".join(hashlib.sha256(i.to_bytes(4, "little")).digest() for i in range(5000))[:-1]
            payload = json.dumps({"screenshots": [base64.b64encode(binary).decode()]}).encode()
            (folder / "report.json").write_bytes(payload)
            subprocess.run([BINARY, "archive", "seal", folder, snap], check=True, timeout=15)
            chunks = list((folder / "chunks-v2").iterdir())
            packed = next(chunk for chunk in chunks if chunk.read_bytes()[:1] == bytes([2]))
            self.assertLess(sum(c.stat().st_size for c in chunks), len(payload) * .8)
            output = folder / "out.json"
            subprocess.run([BINARY, "archive", "restore", folder, output], check=True, timeout=15)
            self.assertEqual(payload, output.read_bytes())
            data = packed.read_bytes()
            packed.write_bytes(data[:1] + bytes([255]) * 4 + data[5:])
            result = subprocess.run([BINARY, "archive", "restore", folder, output], capture_output=True, timeout=15)
            self.assertEqual(2, result.returncode)
            self.assertEqual(payload, output.read_bytes())

            tiny = folder / "tiny"
            tiny.mkdir()
            (tiny / "report.json").write_bytes(b"{}")
            subprocess.run([BINARY, "archive", "seal", tiny, snap], check=True, timeout=15)
            chunk = next((tiny / "chunks-v2").iterdir())
            self.assertEqual(bytes([0]) + b"{}", chunk.read_bytes())
            subprocess.run([BINARY, "archive", "restore", tiny, output], check=True, timeout=15)
            self.assertEqual(b"{}", output.read_bytes())

    @unittest.skipUnless(os.environ.get("SITE_AUDIT_CHROME"), "Set SITE_AUDIT_CHROME for focused browser coverage")
    def test_focused_browser_retests_skip_unrelated_checks(self):
        for route, rule, strategy in (
            ("/quality-csp-blocked", "browser.csp", "browser"),
            ("/quality", "performance.ttfb_ms", "cold timings"),
        ):
            with self.subTest(rule=rule):
                report = self.audit("--deep", "--browser", os.environ["SITE_AUDIT_CHROME"], "--browser-url", route,
                                    "--retest", rule, "--fail-on", "never")
                self.assertEqual(strategy, report["diagnostics"]["retest_strategy"])
                self.assertEqual(1, report["diagnostics"]["retest_observed"])
                self.assertFalse(report["sitemaps"])
                page = report["browser_pages"][0]
                self.assertNotIn("deep", page)
                if rule == "browser.csp":
                    self.assertEqual("reproduced", report["diagnostics"]["retest_status"])
                else:
                    self.assertGreaterEqual(page["retest_evidence"]["samples"], 3)

    def test_unmeasured_retest_is_inconclusive(self):
        r=self.audit("--sitemap-only","--retest","performance.scroll_stalls",status=3)
        self.assertFalse(r["coverage_complete"])
        self.assertEqual("inconclusive",r["diagnostics"]["retest_status"])
        self.assertIn("retest.inconclusive",{f["code"] for f in r["findings"]})

    def test_baseline_requires_positive_cache_observation(self):
        old=self.audit("--sitemap-only","--fail-on","never")
        asset=self.base+"/bundle.js"
        old["findings"]=[dict(severity="warning",code="cache.asset_short_ttl",url=asset,message="Short cache")]
        with tempfile.TemporaryDirectory() as d:
            base=Path(d)/"base.json"
            base.write_text(json.dumps(old))
            r=self.audit("--sitemap-only","--fail-on","never","--baseline",str(base))
            self.assertFalse(r["baseline"]["fixed"])
            self.assertEqual(asset,r["baseline"]["unverified"][0]["url"])

    @unittest.skipIf(os.name=="nt","The fixture uses POSIX descriptors")
    def test_browser_workers_preserve_order_and_reject_stale_events(self):
        args=["--sitemap-only","--browser",str(PROJECT/"tests/fake-chromium"),"--browser-wait","0",
              "--fail-on","never","--browser-url","/console","--browser-url","/quality"]
        serial=self.audit(*args)
        parallel=self.audit(*args,"--browser-jobs","2")
        self.assertEqual([self.base+"/console",self.base+"/quality"],
                         [p["requested_url"] for p in parallel["browser_pages"]])
        self.assertEqual(serial["findings"],parallel["findings"])
        reversed_order=self.audit(*args[:-4],"--browser-url","/quality","--browser-url","/console")
        self.assertNotEqual(serial["audit_profile"],reversed_order["audit_profile"])
        failed=self.audit(*args[:-4],"--browser-url","/stale-load","--timeout","1")
        self.assertIn("browser.scan_failed",{f["code"] for f in failed["findings"]})

    @unittest.skipIf(os.name=="nt","The fixture uses POSIX descriptors")
    def test_dependency_expansion(self):
        with tempfile.TemporaryDirectory() as d:
            data=Path(d)/"scan.json"
            asset={"url":self.base+"/shared.js"}
            data.write_text(json.dumps({"target":self.base+"/","browser_pages":[
                {"requested_url":self.base+path,"quality":{"cache":{"assets":[asset]}}}
                for path in ("/quality","/console","/quality")]}))
            r=self.audit("--changed-only","--changed","/shared.js","--affected-by",str(data),
                         "--browser",str(PROJECT/"tests/fake-chromium"),"--browser-wait","0","--fail-on","never")
            self.assertEqual([self.base+"/console",self.base+"/quality"],
                             [p["requested_url"] for p in r["browser_pages"]])

    def test_retest_scopes_findings_and_preserves_audit_errors(self):
        result = self.audit("--retest", "lastmod.missing", "--fail-on", "never")
        self.assertIn("lastmod.missing", {row["code"] for row in result["findings"]})
        self.assertNotIn("lastmod.future", {row["code"] for row in result["findings"]})
        self.assertEqual("lastmod.missing", result["audit_profile"]["retest"])

    def test_deployment_comparison(self):
        def sample(old):
            asset = {"url": self.base + ("/old.css" if old else "/new.css"), "immutable": True,
                     "body_fingerprint": "same"}
            page = {"requested_url": self.base, "origin_costs": [{"origin": self.base}],
                    "quality": {"cache": {"assets": [asset]}}}
            if not old:
                page["origin_costs"].append({"origin": "https://cdn.example", "external": True})
            return {"schema_version": 1, "summary": {}, "target": self.base, "coverage_complete": True,
                    "audit_profile": {"quality": True}, "browser_pages": [page], "findings": [],
                    "sitemap_inventory": [{"url": self.base, "lastmod": "2026-01-01"}],
                    "pages": [{"url": self.base, "body_fingerprint": "a" if old else "b"}]}
        with tempfile.TemporaryDirectory() as tmp:
            a, b, csv = (Path(tmp) / name for name in ("before.json","after.json","changes.csv"))
            a.write_text(json.dumps(sample(True)))
            b.write_text(json.dumps(sample(False)))
            subprocess.run([BINARY, "report", b, "--baseline", a, "--csv", csv, "--fail-on", "never"], check=True)
            data = csv.read_text()
            for code in ("cache.renamed_unchanged","lastmod.response_changed","privacy.new_origin"):
                self.assertIn(code, data)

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

    def test_progress_reports_observed_work_without_touching_json(self):
        result = subprocess.run(
            [BINARY, self.base, "--progress", "--json", "-", "--max-pages", "3", "--fail-on", "never"],
            text=True, capture_output=True, timeout=90, check=True,
        )
        events = [json.loads(line) for line in result.stderr.splitlines()]
        self.assertEqual("preparing", events[0]["stage"])
        self.assertEqual("writing", events[-1]["stage"])
        self.assertTrue(any(event["stage"] == "sitemaps" and event.get("item") for event in events))
        pages = [event for event in events if event["stage"] == "pages"]
        self.assertEqual(0, pages[0]["completed"])
        self.assertEqual(3, pages[-1]["completed"])
        self.assertTrue(all(event["total"] == 3 for event in pages))
        self.assertEqual(sorted(event["completed"] for event in pages),
                         [event["completed"] for event in pages])
        self.assertEqual(3, json.loads(result.stdout)["summary"]["page_http_checks"])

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

    def test_large_robots_prefixes_preserve_wildcards_and_ties(self):
        rules = ["User-agent: *", "Disallow: /store/*", "Allow: /store/a", "Disallow: /store/a",
                 "Disallow: /store/b$", "Disallow: /store/b*", "Allow: /store/b/open$"]
        rules.extend(f"Disallow: /store/{i}/private*" for i in range(200))
        paths = ["/store/a", "/store/b", "/store/b/open", "/store/123/private-x", "/other"]
        with patch.object(self.server, "robots_fixture", "\n".join(rules), create=True):
            result = self.audit("--only", "robots", "--bot", "Googlebot", "--fail-on", "never",
                                *(arg for path in paths for arg in ("--robots-path", path)))
        probes = result["crawl_files"][0]["probes"]
        self.assertEqual([True, False, True, False, True], [p["allowed"] for p in probes])
        self.assertEqual(5, probes[1]["line"])
        self.assertEqual(131, probes[3]["line"])

    def test_parallel_controls_keep_budget_and_order(self):
        for jobs in ("1", "4"):
            result = self.audit("--only", "sitemap", "--diagnose", "--jobs", jobs, "--fail-on", "never",
                                target="/controls.xml")
            self.assertEqual([self.base + f"/control-{i}/doc" for i in range(12)],
                             [f["url"] for f in result["findings"] if f["code"] == "page.soft_404_candidate"])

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

    def test_baseline_distinguishes_regressions_and_partial_coverage(self):
        try:
            self.server.audit_state = 0
            initial = self.audit("--sitemap-only", target="/state.xml", status=1)
            with tempfile.TemporaryDirectory() as tmp:
                baseline = Path(tmp) / "baseline.json"
                baseline.write_text(json.dumps(initial))
                self.server.audit_state = 1
                report = self.audit("--sitemap-only", "--baseline", str(baseline), "--new-only",
                                    target="/state.xml")
                self.assertEqual(["lastmod.invalid"], [x["code"] for x in report["baseline"]["recurring"]])
                self.assertEqual(["lastmod.missing"], [x["code"] for x in report["baseline"]["fixed"]])
                partial = self.audit("--only", "sitemap", "--baseline", str(baseline), "--new-only", "--max-pages", "1",
                                     target="/state.xml", status=1)
                self.assertFalse(partial["baseline"]["comparable_scope"])
                self.assertEqual([], partial["baseline"]["fixed"])
                self.assertEqual(1, len(partial["baseline"]["unverified"]))
                self.server.audit_state = 2
                regressed = self.audit("--sitemap-only", "--baseline", str(baseline), "--new-only",
                                       "--fail-on", "never", target="/state.xml")
                self.assertEqual(["lastmod.missing"], [x["code"] for x in regressed["baseline"]["new"]])
                baseline.write_text(json.dumps(report))
                self.server.audit_state = 0
                returned = self.audit("--sitemap-only", "--baseline", str(baseline),
                                      "--fail-on", "never", target="/state.xml")
                self.assertEqual(3, returned["baseline"]["scan_number"])
                self.assertTrue(any(x.get("returned_after")==1 for x in returned["baseline"]["finding_history"].values()))
                self.server.audit_state = 2
                initial["findings"][0]["severity"] = "warning"
                baseline.write_text(json.dumps(initial))
                escalated = self.audit("--sitemap-only", "--baseline", str(baseline), "--new-only",
                                       target="/state.xml", status=1)
                self.assertEqual(["lastmod.invalid"], [x["code"] for x in escalated["baseline"]["escalated"]])
        finally:
            self.server.audit_state = 0

    def test_http_batch_reuses_keep_alive_connections(self):
        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *_):
                pass

            def do_GET(self):
                base = f"http://127.0.0.1:{self.server.server_port}"
                if self.path == "/batch.xml":
                    entries = "".join(f"<url><loc>{base}/p/{i}</loc></url>" for i in range(24))
                    body = f'<urlset xmlns="{NS}">{entries}</urlset>'.encode()
                    content_type = "application/xml"
                else:
                    body = f"<!doctype html><title>{self.path}</title>".encode()
                    content_type = "text/html"
                self.send_response(200)
                self.send_header("Content-Type", content_type)
                self.send_header("Content-Length", str(len(body)))
                self.send_header("ETag", f'"{self.path}"')
                self.end_headers()
                self.wfile.write(body)

        class Server(ThreadingHTTPServer):
            connections = 0

            def get_request(self):
                import socket
                client, address = super().get_request()
                client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                self.connections += 1
                return client, address

        server = Server(("127.0.0.1", 0), Handler)
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            url = f"http://127.0.0.1:{server.server_port}/batch.xml"
            result = subprocess.run([BINARY, url, "--only", "sitemap", "--jobs", "4", "--json", "-",
                                     "--fail-on", "never"], text=True, capture_output=True, timeout=20, check=True)
            pages = json.loads(result.stdout)["pages"]
            self.assertEqual(24, len(pages))
            self.assertLessEqual(server.connections, 7)
            for page in pages:
                self.assertEqual(200, page["status"])
                path = "/p/" + page["url"].rsplit("/", 1)[-1]
                self.assertEqual(f'"{path}"', page["headers"]["etag"][0])
        finally:
            server.shutdown()
            server.server_close()
            thread.join()

    def test_conditional_cache_and_full_bypass(self):
        with tempfile.TemporaryDirectory() as tmp:
            args = ("--cache-dir", tmp, "--sitemap-only")
            for target in ("/state.xml", "/cache.xml", "/private-cache.xml"):
                with self.subTest(target=target):
                    status = 1 if target == "/state.xml" else 0
                    cold = self.audit(*args, target=target, status=status)
                    warm = self.audit(*args, target=target, status=status)
                    fresh = self.audit(*args, "--full", target=target, status=status)
                    self.assertNotIn("revalidated", cold["sitemaps"][0])
                    self.assertNotIn("revalidated", fresh["sitemaps"][0])
                    if target != "/private-cache.xml":
                        self.assertEqual(304, warm["sitemaps"][0]["http_status"])
                        self.assertEqual(cold["findings"], warm["findings"])
                    else:
                        self.assertNotIn("revalidated", warm["sitemaps"][0])
            self.server.audit_state = 3
            try:
                changed = self.audit(*args, target="/state.xml")
                self.assertNotIn("revalidated", changed["sitemaps"][0])
            finally:
                self.server.audit_state = 0

    def test_keepalive_across_native_batches(self):
        class KeepAliveServer(ThreadingHTTPServer):
            accepted = 0

            def get_request(self):
                import socket
                client, address = super().get_request()
                self.accepted += 1
                client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                return client, address

        class KeepAliveFixtures(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *_):
                pass

            def do_GET(self):
                base = f"http://127.0.0.1:{self.server.server_port}"
                if self.path == "/routes.xml":
                    body = f'<urlset xmlns="{NS}">' + ''.join(
                        f'<url><loc>{base}/route/{i}</loc></url>' for i in range(130)) + '</urlset>'
                    status, content_type = 200, "application/xml"
                elif self.path == "/robots.txt":
                    body, status, content_type = "User-agent: *\n", 200, "text/plain"
                elif self.path.startswith("/route/"):
                    if self.path == "/route/65":
                        self.send_response(302)
                        self.send_header("Location", "/redirect-target")
                        self.send_header("Content-Length", "0")
                        self.end_headers()
                        return
                    body, status, content_type = "<html><title>Fixture</title></html>", 200, "text/html"
                else:
                    body, status, content_type = "<html><title>Redirect Target</title></html>", 200, "text/html"
                body = body.encode()
                self.send_response(status)
                self.send_header("Content-Type", content_type)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

        with KeepAliveServer(("127.0.0.1", 0), KeepAliveFixtures) as server:
            thread = threading.Thread(target=server.serve_forever)
            thread.start()
            try:
                base = f"http://127.0.0.1:{server.server_port}"
                run = subprocess.run([BINARY, base + "/routes.xml", "--only", "sitemap",
                                      "--max-pages", "130", "--jobs", "1", "--json", "-"],
                                     text=True, capture_output=True, timeout=30)
                self.assertEqual(0, run.returncode, run.stderr)
                report = json.loads(run.stdout)
                self.assertEqual(130, len(report["pages"]))
                self.assertEqual([base + "/redirect-target"], report["pages"][65]["redirects"])
                # One sitemap, one robots, and one pooled page connection.
                self.assertEqual(3, server.accepted)
            finally:
                server.shutdown()
                thread.join()

    def test_large_cache_compression_and_corruption_recovery(self):
        with tempfile.TemporaryDirectory() as tmp:
            args = ("--cache-dir", tmp, "--sitemap-only")
            target = "/large-cache.xml"
            cold = self.audit(*args, target=target)
            entry, = Path(tmp).glob("*.http")
            metadata_line, compressed = entry.read_bytes().split(b"\n", 1)
            metadata = json.loads(metadata_line)
            self.assertEqual(2, metadata["version"])
            self.assertEqual(len(compressed), metadata["payload_size"])
            plain = zlib.decompress(compressed)
            self.assertEqual(metadata["size"], len(plain))
            self.assertLess(entry.stat().st_size, len(plain) / 4)

            warm = self.audit(*args, target=target)
            self.assertEqual(304, warm["sitemaps"][0]["http_status"])
            self.assertEqual(cold["findings"], warm["findings"])

            legacy = dict(metadata, version=1)
            del legacy["payload_size"]
            entry.write_bytes(json.dumps(legacy).encode() + b"\n" + plain)
            warm_v1 = self.audit(*args, target=target)
            self.assertEqual(304, warm_v1["sitemaps"][0]["http_status"])
            self.assertEqual(cold["findings"], warm_v1["findings"])

            entry.write_bytes(metadata_line + b"\n" + compressed[:-4])
            recovered = self.audit(*args, target=target)
            self.assertNotIn("revalidated", recovered["sitemaps"][0])
            self.assertEqual(cold["findings"], recovered["findings"])
            self.assertEqual(304, self.audit(*args, target=target)["sitemaps"][0]["http_status"])

    def test_revalidation_keeps_new_indexing_headers(self):
        with tempfile.TemporaryDirectory() as tmp:
            args = ("--only", "sitemap", "--cache-dir", tmp, "--changed", "/header-cache", "--max-pages", "1")
            cold = self.audit(*args, target="/cache.xml")
            self.assertFalse(cold["pages"][0]["indexing"]["header_noindex"])
            warm = self.audit(*args, target="/cache.xml")
            self.assertEqual(304, warm["pages"][0]["http_status"])
            self.assertTrue(warm["pages"][0]["indexing"]["header_noindex"])
            self.assertIn("page.header_noindex", {x["code"] for x in warm["findings"]})

    def test_git_source_history_and_changed_route_priority(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            env = dict(os.environ, GIT_AUTHOR_DATE="2024-03-01T10:00:00+02:00", GIT_COMMITTER_DATE="2024-03-01T10:00:00+02:00")
            def git(*args):
                return subprocess.check_output(["git", "-C", tmp, *args], env=env, text=True, stderr=subprocess.PIPE).strip()
            git("init")
            git("config", "user.name", "Fixture")
            git("config", "user.email", "fixture@example.com")
            (repo / "content.md").write_text("one")
            (repo / "draft page.md").write_text("draft")
            git("add", "content.md", "draft page.md")
            git("commit", "-m", "initial")
            base = git("rev-parse", "HEAD")
            (repo / "draft page.md").write_text("changed")
            git("add", "draft page.md")
            git("commit", "-m", "changed unlisted route")
            manifest = repo / "routes.json"
            manifest.write_text(json.dumps({"routes": {
                "/current": ["content.md"], "/older": ["content.md"],
                "/later": ["content.md"], "/missing": ["content.md"], "/new-doc": ["draft page.md"],
            }}))
            opts = ("--only", "sitemap", "--source-map", str(manifest), "--source-repo", tmp, "--changed-since", base)
            report = self.audit(*opts, "--max-pages", "1", target="/history.xml")
            history = report["source_history"]
            self.assertEqual(4, history["checked"])
            self.assertEqual(1, history["matched"])
            self.assertEqual([self.base + "/new-doc"], history["changed_routes"])
            self.assertEqual([self.base + "/new-doc"], [x["url"] for x in report["pages"]])
            self.assertTrue(report["pages"][0]["changed_route"])
            codes = {x["code"] for x in report["findings"]}
            self.assertTrue({"lastmod.before_source", "lastmod.after_source", "lastmod.source_missing"} <= codes)
            (repo / "content.md").write_text("uncommitted")
            dirty = self.audit(*opts, "--sitemap-only", target="/history.xml")
            self.assertEqual(4, dirty["source_history"]["skipped"])
            self.assertIn("lastmod.source_unverified", {x["code"] for x in dirty["findings"]})

    def test_indexing_policy_and_soft_404(self):
        report = self.audit("--only", "sitemap", "--expect-indexable", "--preview-origin", "http://localhost:1",
                            target="/policy.xml", status=1)
        codes = {x["code"] for x in report["findings"]}
        self.assertTrue({"page.canonical_conflict", "page.sitemap_canonical_mismatch", "policy.preview_canonical",
                         "policy.preview_sitemap_url", "policy.noindex"} <= codes)
        pages = {x["url"]: x for x in report["pages"]}
        conflict = pages[self.base + "/conflict"]["indexing"]
        self.assertEqual(2, len(conflict["canonicals"]))
        self.assertEqual(self.base + "/final", conflict["canonicals"][0]["target"])
        canonical = pages[self.base + "/canonical"]["indexing"]["canonicals"][0]["target"]
        self.assertEqual(self.base + "/docs/target?a=1&b=2", canonical)
        llms = self.audit("--only", "llms", status=1)
        self.assertIn("llms.link_soft_404", {x["code"] for x in llms["findings"]})

    def test_unlisted_excludes_noindex(self):
        report = self.audit("--crawl", "6", "--fail-on", "never", target="/hidden-start")
        self.assertGreaterEqual(report["diagnostics"]["discovery"]["reached_urls"], 3)
        self.assertFalse(any("/exclude-" in f["url"] and "unlisted" in f["code"] for f in report["findings"]))

    def test_advanced_audit_joins_discovery_and_google_observations(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            gsc = directory / "gsc.json"
            gsc.write_text(json.dumps({
                "property": self.base + "/", "sitemaps": [{"path": self.base + "/discovery.xml", "errors": "2"}],
                "inspections": [{"url": self.base + "/unlinked", "inspectionResult": {
                    "indexStatusResult": {"verdict": "NEUTRAL", "googleCanonical": self.base + "/"},
                }}],
            }))
            expected = directory / "expected.json"
            expected.write_text(json.dumps(["/expected"]))
            redirects = directory / "redirects.json"
            redirects.write_text(json.dumps({"/migrate-old": "/reachable?q=1&x=2"}))
            csv = directory / "findings.csv"
            report = self.audit("--only", "sitemap", "--diagnose", "--crawl", "10",
                                "--route-manifest", str(expected), "--gsc-export", str(gsc),
                                "--redirect-map", str(redirects), "--csv", str(csv), "--rule",
                                "discovery.listed_unreached", target="/discovery.xml")
            findings = {item["code"]: item for item in report["findings"]}
            self.assertTrue({"page.soft_404_candidate", "discovery.reachable_unlisted",
                             "discovery.listed_unreached", "discovery.expected_missing_both",
                             "search_console.fetch_disagreement", "search_console.canonical_mismatch"}
                            <= set(findings))
            self.assertEqual(self.base + "/reachable?q=1&x=2", findings["discovery.reachable_unlisted"]["url"])
            self.assertTrue(report["diagnostics"]["search_console"]["matches_target"])
            self.assertNotIn("migration.redirect_mismatch", findings)
            self.assertNotIn(self.base + "/fake", str(report))
            self.assertNotIn("page.soft_404_candidate", csv.read_text())
            self.assertIn("discovery.listed_unreached", csv.read_text())
            self.assertEqual(3, len(report["sitemap_inventory"]))
            self.assertTrue(report["diagnostics"]["fetch_probes"])

    @unittest.skipUnless(os.environ.get("SITE_AUDIT_CHROME"), "Set SITE_AUDIT_CHROME for rendered crawler text")
    def test_explorer_crawler_text_distinguishes_dom_visibility(self):
        route = "/reachable?q=1&x=2"
        report = self.audit("--browser", os.environ["SITE_AUDIT_CHROME"], "--browser-url", route,
                            "--fail-on", "never", target="/discovery.xml")
        page = next(item for item in report["browser_pages"] if item["url"] == self.base + route)
        text = page["crawler_text"]
        self.assertIn("Rendered Skill", text["visible"])
        self.assertIn("Initial Skill", text["visible"])
        self.assertNotIn("Hidden Skill", text["visible"])
        self.assertNotIn("CSS-only Skill", text["dom"])
        self.assertIn("Hidden Skill", text["dom"])

    def test_explorer_chromium_inspection_boundaries(self):
        chrome = os.environ.get("SITE_AUDIT_CHROME")
        if not chrome:
            self.skipTest("Set SITE_AUDIT_CHROME for browser extraction")
        import importlib.util
        if importlib.util.find_spec("playwright") is None:
            self.skipTest("Install Playwright for isolated browser extraction")
        from playwright.sync_api import sync_playwright
        code = (PROJECT / "src/browser.cpp").read_text().split('constexpr auto inspection = R"JS(')[1].split(')JS"')[0]
        with sync_playwright() as pw:
            browser = pw.chromium.launch(executable_path=chrome)
            page = browser.new_page()
            page.set_content('<article>Teaser</article><main hidden>Hidden title</main><main><b>Fire</b>ball<h3>Ice</h3><h3>Storm</h3></main>')
            evidence = page.evaluate(code)["crawler_text"]
            self.assertIn("Fireball Ice Storm", evidence["dom"])
            self.assertNotIn("Teaser", evidence["visible"])
            self.assertNotIn("Hidden title", evidence["visible"])
            page.set_content('<nav>' + 'x'*8200 + '</nav><main>Ice Storm</main>')
            evidence = page.evaluate(code)["crawler_text"]
            self.assertTrue(evidence["body_limited"])
            self.assertFalse(evidence["visible_limited"])
            self.assertEqual("Ice Storm", evidence["visible"])
            page.set_content('<main>' + ''.join(f'<a href="https://example.test/{i}">link</a>' for i in range(300)) + '</main>')
            evidence = page.evaluate(code)
            self.assertTrue(evidence["crawler_links_limited"])
            self.assertEqual(256, len(evidence["crawler_links"]))
            browser.close()

    def test_site_explorer_links_traffic_and_baseline(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            gsc = directory / "gsc.json"
            target = self.base + "/reachable?q=1&x=2"
            gsc.write_text(json.dumps({
                "property": self.base + "/",
                "search_analytics": {"start_date": "2026-11-01", "end_date": "2026-11-28",
                                     "rows": [{"keys": [target], "clicks": 17, "impressions": 70},
                                              {"keys": ["https://other.invalid/"], "clicks": 1000}]},
            }))
            baseline = directory / "baseline.json"
            output = directory / "report.html"
            args = ("--only", "sitemap", "--crawl", "10", "--gsc-export", str(gsc), "--fail-on", "never")
            first = self.audit(*args, target="/discovery.xml")
            for page in first["diagnostics"]["crawl_pages"]:
                if page["url"] == target:
                    page["indexing"]["title"] = "Old fixture title </script><img src=x> & café"
            baseline.write_text(json.dumps(first))
            second = self.audit(*args, "--baseline", str(baseline), "--html", str(output), target="/discovery.xml")
            self.assertEqual(17, second["diagnostics"]["search_analytics_pages"][target]["clicks"])
            self.assertNotIn("https://other.invalid/", second["diagnostics"]["search_analytics_pages"])
            html = output.read_text(encoding="utf-8")
            model = re.search(r'<script id=page-model[^>]*>(.*?)</script>', html, re.S)
            self.assertIn(r'\u003c/script>', model[1])
            pages = json.loads(model[1])
            rows = dict(pages)
            self.assertNotIn("inlinks", rows[target])
            self.assertNotIn("outlinks", rows[self.base + "/"])
            ids = {url: i for i, (url, _) in enumerate(pages)}
            links = json.loads(re.search(r'<script id=page-links-0[^>]*>(.*?)</script>', html, re.S)[1])
            self.assertIn(self.base + "/", [pages[i][0] for i in links[str(ids[target])]["inlinks"]])
            self.assertIn(target, [pages[i][0] for i in links[str(ids[self.base + "/"])]["outlinks"]])
            self.assertEqual(17, rows[target]["traffic"]["clicks"])
            self.assertEqual("Old fixture title </script><img src=x> & café", rows[target]["changes"]["title"]["before"])

    def test_crawl_checkpoint_resumes_without_restarting(self):
        with tempfile.TemporaryDirectory() as tmp:
            checkpoint = Path(tmp) / "crawl.json"
            args = ("--only", "sitemap", "--crawl", "1", "--crawl-state", str(checkpoint))
            one = self.audit(*args, target="/discovery.xml")
            two = self.audit(*args, target="/discovery.xml")
            self.assertFalse(one["diagnostics"]["discovery"]["crawl_complete"])
            self.assertTrue(two["diagnostics"]["discovery"]["crawl_complete"])
            self.assertEqual(2, two["diagnostics"]["discovery"]["reached_urls"])

    def test_field_samples(self):
        data=self.audit("--sitemap-only","--deployment","abc123",target="/discovery.xml")
        url=self.base+"/article/"
        data["browser_pages"]=[{"requested_url":url,"quality":{"lab":{"score":95}}}]
        with tempfile.TemporaryDirectory() as tmp:
            src,field,html=[Path(tmp)/name for name in ("input.json","visits.json","out.html")]
            src.write_text(json.dumps(data))
            field.write_text(json.dumps([{"url":url,"inp_ms":v} for v in [80,140,110,400]]))
            cmd=[BINARY,"report",src,"--field-samples",field,"--html",html]
            subprocess.run(cmd,check=True)
            self.assertIn("abc123",html.read_text())
            self.assertIn("INP P75</span><strong>140 ms",html.read_text())
            field.write_text(json.dumps([{"url":url,"inp_ms":-1}]))
            self.assertEqual(2,subprocess.run(cmd).returncode)

    def test_local_mcp_fixed_scope(self):
        requests=[{"id":1,"method":"initialize"},{"method":"notifications/initialized"},
                  {"id":2,"method":"tools/list"},
                  {"id":3,"method":"tools/call","params":{"name":"audit_site","arguments":{"url":"other"}}},
                  {"id":4,"method":"tools/call","params":{"name":"audit_site"}},
                  {"id":5,"method":"tools/call","params":{"name":"last_report"}}]
        for i, (name, args) in enumerate([
            ("compare_runs", {}), ("get_regressions", {}),
            ("verify_fix", {"rule":"test.absent"}), ("get_dependencies", {"url":"other"})
        ], start=6):
            requests.append({"id":i,"method":"tools/call","params":{"name":name,"arguments":args}})
        lines="".join(json.dumps(dict(r,jsonrpc="2.0"))+"\n" for r in requests)
        run=subprocess.run([BINARY,"mcp",self.base+"/discovery.xml","--sitemap-only"],
                           text=True,input=lines,capture_output=True,timeout=20,check=True)
        replies=[json.loads(line) for line in run.stdout.splitlines()]
        self.assertEqual(len(replies),9)
        for reply in replies[5:7]:
            self.assertTrue(reply["result"]["content"][0]["text"])
        self.assertIn("Inconclusive",replies[7]["result"]["content"][0]["text"])
        self.assertEqual(replies[8]["error"]["code"],-32602)
        self.assertTrue({"get_dependencies","get_regressions","verify_fix","explain_finding"} <= {t["name"] for t in replies[1]["result"]["tools"]})
        self.assertEqual(replies[2]["error"]["code"],-32602)
        self.assertEqual(replies[3]["result"]["content"],replies[4]["result"]["content"])

    def test_project_policy_and_sarif(self):
        data = self.audit("--sitemap-only", target="/discovery.xml")
        url = self.base + "/example"
        data["findings"] = [{"code":"test.example","url":url,"message":"Sample","severity":"error"}]
        data["browser_pages"] = [{"requested_url":url,"origin_costs":[{"requests":21}],
                                  "quality":{"transfer":{"bytes":102}},
                                  "measurements":{"cold":{"metrics":{"lcp_ms":{"samples":3,"median":2000}}}}}]
        with tempfile.TemporaryDirectory() as tmp:
            src, policy, output = [Path(tmp)/name for name in ("input.json","policy.json","out.sarif")]
            src.write_text(json.dumps(data))
            rules={"budgets":{"requests":20,"asset_bytes":100,"lcp_ms":1800},
                   "accept":[{"url":url,"rule":"test.example","expires":"2099-12-31","reason":"Fixture"}]}
            policy.write_text(json.dumps(rules))
            cmd=[BINARY,"report",src,"--policy",policy,"--sarif",output,"--fail-on","warning"]
            self.assertEqual(1,subprocess.run(cmd).returncode)
            rows=json.loads(output.read_text())["runs"][0]["results"]
            self.assertEqual({r["ruleId"]:r["level"] for r in rows},
                             {"budget.requests":"warning","budget.asset_bytes":"note","budget.lcp_ms":"warning"})
            subprocess.run(cmd+["--new-only","--baseline",src],check=True)
            self.assertEqual([],json.loads(output.read_text())["runs"][0]["results"])
            rules["routes"]={"/":{"requests":100,"lcp_ms":2500},"/other/":{"requests":1}}
            policy.write_text(json.dumps(rules))
            subprocess.run(cmd,check=True)
            self.assertNotIn("budget.requests",output.read_text())
            rules["accept"][0]["expires"]="2000-01-01"
            policy.write_text(json.dumps(rules))
            self.assertEqual(1,subprocess.run(cmd).returncode)
            self.assertIn("test.example",output.read_text())
            rules["accept"][0]["expires"]="2026-02-29"
            policy.write_text(json.dumps(rules))
            self.assertEqual(2,subprocess.run(cmd).returncode)
            self.assertEqual(2,subprocess.run(cmd+["--sarif",src]).returncode)
            self.assertEqual(data,json.loads(src.read_text()))

    def test_page_matrix_and_regression_scope(self):
        report = self.audit("--sitemap-only", target="/discovery.xml")
        urls = [self.base + path for path in ("/base", "/base-extra", "/tiers")]
        report["browser_pages"] = [
            {"requested_url": url, "quality": {"lab": {"score": score}, "cache": {"score": 80},
                                              "accessibility": {"score": 99}}}
            for url, score in zip(urls, [95, 30, None])]
        shared = {"code": "headers.example", "message": "Same rule", "severity": "warning",
                  "evidence": {"header": "fixture-missing"}}
        report["findings"] = [dict(shared, url=urls[0]), dict(shared, url=urls[1]),
                              {"code": "a11y.example", "message": "Urgent", "severity": "error", "url": urls[2]},
                              {"code": "cache.example", "message": "Shared asset", "severity": "warning",
                               "url": self.base + "/site.js", "evidence": {"observed_on": urls[1:]}}]
        with tempfile.TemporaryDirectory() as tmp:
            saved, previous, html = [Path(tmp) / name for name in ("in.json", "old.json", "out.html")]
            saved.write_text(json.dumps(report), encoding="utf-8")
            previous.write_text(json.dumps(dict(report, findings=report["findings"][:1])), encoding="utf-8")
            subprocess.run([BINARY, "report", saved, "--baseline", previous, "--html", html], check=True, timeout=15)
            view = html.read_text(encoding="utf-8")
            self.assertIn("class=priority href='#finding-2'", view)
            self.assertRegex(view, r"""value='1' data-ids='0 ' data-changes=''""")
            self.assertRegex(view, r"""value='2' data-ids='0 3 ' data-changes='0 3 '""")
            self.assertIn("data-page=2>2 issues", view)
            if not os.environ.get("SITE_AUDIT_CHROME"):
                return
            nonce = re.search("script-src 'nonce-([a-f0-9]{32})'", view)[1]
            probe = """<script nonce="NONCE">
            window.addEventListener('load', () => {
                document.body.dataset.triage = "step 1";
                if (document.querySelectorAll('.priority').length !== 3 ||
                    !document.querySelector('.report-nav a[data-view=pages]') ||
                    ![...document.querySelectorAll('.priority')].some(card => card.textContent.includes('2 URLs'))) return;
                document.body.dataset.triage = "step 2";
                if (document.querySelector('[data-report-view=overview]').hidden ||
                    !document.querySelector('[data-report-view=pages]').hidden) return;
                document.querySelector('.report-nav a[data-view=changes]').click();
                document.body.dataset.triage = "step 3";
                if (document.querySelector('[data-report-view=changes]').hidden ||
                    !document.querySelector('#delta-unverified')) return;
                document.querySelector('.report-nav a[data-view=pages]').click();
                document.body.dataset.triage = "step 4";
                if (document.querySelector('[data-report-view=pages]').hidden) return;
                document.body.dataset.triage = "step 5";
                const shown = () => [...document.querySelectorAll('#finding-rows button[data-finding]')]
                    .map(el => el.dataset.finding).join(',');
                const first = () => document.querySelector('#matrix tbody a').textContent;
                document.querySelector('#matrix tbody .score-link').click();
                document.body.dataset.triage = "step 6";
                if (shown() !== 'finding-3' || document.querySelector('#findings-page-filter').value !== '2') return;
                document.querySelector('#reset').click();
                document.body.dataset.triage = "step 7";
                const categoryButton = document.querySelector('.jump button[aria-haspopup=dialog]');
                categoryButton.click();
                document.body.dataset.triage = "step 8";
                const menu = document.getElementById('categories');
                const caching = menu.querySelector('input[value="Caching"]');
                document.body.dataset.triage = "step 9";
                if (!menu.open || !caching.checked) return;
                const axeBox=menu.querySelector('input[value="Accessibility"]');
                axeBox.click();
                document.body.dataset.triage = "step 10";
                if (shown() !== 'finding-0,finding-3' || !location.hash.includes('hide=Accessibility')) return;
                axeBox.click();
                caching.click();
                document.body.dataset.triage = "step 11";
                if (shown() !== 'finding-2,finding-0' || !location.hash.includes('hide=Caching')) return;
                document.body.dataset.triage = "step 12";
                if (!document.querySelector('.priority[href="#finding-3"]').hidden) return;
                menu.querySelector('[aria-label="Only Caching"]').click();
                document.body.dataset.triage = "step 13";
                if (menu.open || shown() !== 'finding-3') return;
                document.querySelector('#reset').click();
                const topic = document.querySelector('#topic');
                topic.value = 'Caching';
                topic.dispatchEvent(new Event('change'));
                document.body.dataset.triage = "step 14";
                if (shown() !== 'finding-3' || !location.hash.includes('topic=Caching')) return;
                document.body.dataset.triage = "step 15";
                if (first() !== '/base-extra') return;
                document.querySelector('#matrix [data-sort]').click();
                document.body.dataset.triage = "step 16";
                if (first() !== '/base') return;
                document.querySelector('[data-page="1"]').click();
                document.body.dataset.triage = "step 17";
                if (shown() !== 'finding-0') return;
                document.querySelector('#changed').click();
                document.body.dataset.triage = "step 18";
                if (shown() !== '') return;
                document.querySelector('[data-page="2"]').click();
                document.body.dataset.triage = "step 19";
                if (shown() !== 'finding-0,finding-3') return;
                document.querySelector('#reset').click();
                document.body.dataset.triage = "step 20";
                if (shown() === 'finding-2,finding-0,finding-3') document.body.dataset.triage = 'pass';
            });
            </script>""".replace("NONCE", nonce)
            html.write_text(view.replace("</main>", probe + "</main>"), encoding="utf-8")
            result = subprocess.run([os.environ["SITE_AUDIT_CHROME"], "--headless", "--no-first-run",
                                     "--disable-background-networking", "--disable-extensions",
                                     "--user-data-dir=" + str(Path(tmp) / "profile"), "--dump-dom", html.as_uri()],
                                    capture_output=True, text=True, timeout=30, check=True)
            outcome = re.search(r'data-triage="([^"]+)"', result.stdout)
            self.assertEqual('pass', outcome.group(1) if outcome else 'probe did not start')

    def test_render_saved_report_offline(self):
        report = self.audit("--sitemap-only", target="/discovery.xml")
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            saved = directory / "report.json"
            html = directory / "rendered.html"
            csv = directory / "findings.csv"
            report["findings"].append({
                "severity": "warning", "code": "test.regression", "url": report["target"],
                "message": "A test regression.", "evidence": {"observed": "fixture"},
            })
            report["sitemaps"][0]["entries"] = "<img src=x onerror=alert(1)>"
            saved.write_text(json.dumps(report), encoding="utf-8")
            subprocess.run([BINARY, "report", saved, "--baseline", saved, "--html", html, "--csv", csv],
                           capture_output=True, check=True, timeout=15)
            rendered = html.read_text(encoding="utf-8")
            self.assertIn("<h2 id=changes>Changes</h2>", rendered)
            self.assertIn("No new or worsened findings.", rendered)
            baseline = directory / "baseline.json"
            original = json.loads(saved.read_text(encoding="utf-8"))
            original["findings"] = []
            baseline.write_text(json.dumps(original), encoding="utf-8")
            self.assertTrue(report["findings"])
            subprocess.run([BINARY, "report", saved, "--baseline", baseline, "--html", html],
                           capture_output=True, check=True, timeout=15)
            rendered = html.read_text(encoding="utf-8")
            self.assertRegex(rendered, r'''href=["']#finding-0["']''')
            self.assertIn("id=finding-0", rendered)
            self.assertEqual(1, rendered.count("id=comparison"))
            self.assertNotIn("<dt>Confidence</dt>", rendered)
            self.assertNotIn("<dt>Reproduce</dt>", rendered)
            self.assertIn("<p class=standalone-copy", rendered)
            self.assertIn("What to do", rendered)
            self.assertIn("Technical evidence", rendered)
            self.assertLess(rendered.index("New and worsened findings"), rendered.index("<h2>Sitemaps"))
            self.assertIn("&lt;img src=x onerror=alert(1)&gt;", html.read_text(encoding="utf-8"))
            self.assertIn("severity,code", csv.read_text(encoding="utf-8"))
            response = subprocess.run([BINARY, "report", saved, "--html", saved],
                                      capture_output=True, timeout=15)
            self.assertEqual(response.returncode, 2)
            self.assertEqual(json.loads(saved.read_text(encoding="utf-8"))["schema_version"], 1)

    def test_report_summarizes_console_messages_and_rounds_timings(self):
        report = self.audit("--sitemap-only", target="/discovery.xml")
        message = ("Applying inline style violates the following Content Security Policy directive "
                   + "'style-src " + "'sha384-fixture' " * 22 + "'. The action has been blocked.")
        report["findings"].append({
            "severity": "error", "code": "browser.console_error", "url": report["target"],
            "message": message,
            "evidence": {"LayoutDuration_ms": 0.23500000000000082, "TaskDuration_ms": 31.772000000000023},
        })
        with tempfile.TemporaryDirectory() as tmp:
            saved = Path(tmp) / "report.json"
            html = Path(tmp) / "report.html"
            saved.write_text(json.dumps(report), encoding="utf-8")
            subprocess.run([BINARY, "report", saved, "--html", html], capture_output=True, check=True, timeout=15)
            rendered = html.read_text(encoding="utf-8")
            self.assertIn("Content Security Policy blocked an inline style", rendered)
            summary = rendered.split("id=review-first", 1)[1].split("id=metrics", 1)[0].split("</section>", 1)[0]
            self.assertNotIn("sha384-fixture", summary)
            self.assertIn("sha384-fixture", rendered)
            self.assertIn("0.24 ms", rendered)
            self.assertIn("31.77 ms", rendered)
            self.assertNotIn("31.772000000000023", rendered)
            self.assertIn("finding-actions", rendered)

    def test_clean_report_has_no_empty_findings_filters(self):
        report = self.audit("--sitemap-only", target="/discovery.xml")
        report["findings"] = []
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            saved, html = directory / "report.json", directory / "report.html"
            saved.write_text(json.dumps(report), encoding="utf-8")
            subprocess.run([BINARY, "report", saved, "--html", html], check=True, timeout=15)
            rendered = html.read_text(encoding="utf-8")
            self.assertIn("No findings.", rendered)
            self.assertNotIn("id=severity", rendered)

    def test_exact_changed_routes_and_xml_error_positions(self):
        exact = self.audit("--only", "sitemap", "--changed-only", "--changed", "/good",
                           target="/discovery.xml")
        self.assertEqual([self.base + "/good"], [item["url"] for item in exact["pages"]])
        self.assertFalse(exact["coverage_complete"])
        html = self.audit("--sitemap-only", target="/bad-mime.xml", status=1)
        self.assertIn("sitemap.html_fallback", {item["code"] for item in html["findings"]})
        broken = self.audit("--sitemap-only", target="/broken.xml", status=1)
        issue = next(item for item in broken["findings"] if item["code"] == "sitemap.invalid_xml")
        self.assertGreater(issue["evidence"]["column"], 0)
        self.assertIn("<url>", issue["evidence"]["excerpt"])

    @unittest.skipIf(os.name == "nt", "The fake browser uses POSIX descriptors; Windows runs real Chrome below")
    def test_browser_transport_and_classification(self):
        with patch.dict(os.environ, {"AUDIT_TEST_PRIVATE_VALUE": "fixture"}):
            report = self.browser_report(str(PROJECT / "tests/fake-chromium"))
        by_code = {item["code"] for item in report["findings"]}
        self.assertIn("browser.request_failed", by_code)
        self.assertIn("browser.xml_viewer_csp", by_code)
        viewer = [x["url"] for x in report["findings"] if x["code"] == "browser.xml_viewer_csp"]
        self.assertEqual([self.base + "/viewer-blocked.xml"], viewer)

    @unittest.skipIf(os.name == "nt", "The fixture uses POSIX descriptors")
    def test_browser_refuses_to_navigate_without_download_policy(self):
        with tempfile.TemporaryDirectory() as tmp:
            browser = Path(tmp) / "reject-policy"
            browser.write_bytes((PROJECT / "tests/fake-chromium").read_bytes())
            browser.chmod(0o700)
            report = self.audit("--sitemap-only", "--browser", str(browser), "--browser-url", "/console",
                                "--fail-on", "never", target="/viewer-fixed.xml")
            self.assertFalse(report["coverage_complete"])
            self.assertFalse(report["browser_pages"])
            self.assertTrue(any("Download policy rejected" in issue["message"] for issue in report["findings"]))

    def test_browser_startup_probe_and_scan_launch_diagnostics(self):
        with tempfile.TemporaryDirectory() as tmp:
            missing = Path(tmp) / "missing-chromium.exe"
            probe = subprocess.run([BINARY, "browser-test", "--browser", missing],
                                   capture_output=True, text=True, timeout=15)
            self.assertEqual(1, probe.returncode, probe.stderr)
            self.assertIn("Launch: Chromium executable not found: missing-chromium.exe", probe.stderr)
            self.assertNotIn(tmp, probe.stderr)
            report = self.audit("--sitemap-only", "--browser", str(missing), "--browser-url", "/good",
                                "--fail-on", "never")
            start = next(issue for issue in report["findings"] if issue["code"] == "browser.unavailable")
            self.assertFalse(report["coverage_complete"])
            self.assertEqual("Launch", start["evidence"]["phase"])
            self.assertEqual(missing.name, start["evidence"]["browser_executable"])
        browser = os.environ.get("SITE_AUDIT_CHROME")
        if not browser and os.name != "nt":
            browser = str(PROJECT / "tests/fake-chromium")
        if browser:
            probe = subprocess.run([BINARY, "browser-test", "--browser", browser],
                                   capture_output=True, text=True, timeout=15)
            self.assertEqual(0, probe.returncode, probe.stderr)
            self.assertIn("is ready for scans", probe.stdout)

    def test_page_rings_match_overview_and_show_only_exception_status(self):
        report = {"schema_version": 1, "summary": {}, "target": self.base, "coverage_complete": True,
                  "findings": [], "browser_pages": [{"requested_url": self.base + "/base/",
                  "quality": {"lab": {"score": 30}, "cache": {"score": 92},
                              "accessibility": {"score": 100}},
                  "deep": {"observations": {"frontend": {"status": "measured", "visual_style": {"score": 100}},
                                            "keyboard": {"status": "incomplete"}}}}]}
        with tempfile.TemporaryDirectory() as tmp:
            saved, html = Path(tmp) / "scores.json", Path(tmp) / "scores.html"
            saved.write_text(json.dumps(report), encoding="utf-8")
            subprocess.run([BINARY, "report", saved, "--html", html], check=True, timeout=15)
            view = html.read_text(encoding="utf-8")
            rings = re.findall(r"<circle class='arc'[^>]*stroke-dasharray='([0-9]+) 100'", view)
            self.assertEqual(["30", "92", "100", "100"] * 2, rings)
            self.assertNotIn(">measured<", view)
            self.assertIn("<span class=badge>incomplete</span>", view)
            for label in ("Cache deductions", "Accessibility deductions", "Visual style evidence",
                          "Visual style measures", "Scores stop at zero", "First-party assets only"):
                self.assertNotIn(label,view)
            self.assertNotIn("href='#asset-score-1'",view)
            self.assertNotIn("href='#axe-score-1'",view)
            sample=report["browser_pages"][0]
            sample["deep"]["field"]={"scope":"unavailable","reason":"No data"}
            sample["deep"]["observations"]["controls"]={"status":"No eligible controls","profile":"Unthrottled"}
            sample["quality"]["cache"]={"score":100,"unfresh":0}
            sample["quality"]["accessibility"]={"score":100,"violations":[]}
            saved.write_text(json.dumps(report),encoding="utf-8")
            subprocess.run([BINARY,"report",saved,"--html",html],check=True)
            view=html.read_text(encoding="utf-8")
            for label in ("Cache deductions","Accessibility deductions","CrUX field data","Control timings"):
                self.assertNotIn(label,view)
            sample["quality"]["cache"]={"score":92,"short_ttl":1}
            sample["quality"]["accessibility"]={"score":65,"violations":[{"help":"Label the control","impact":"serious"}]}
            saved.write_text(json.dumps(report),encoding="utf-8")
            subprocess.run([BINARY,"report",saved,"--html",html],check=True)
            view=html.read_text(encoding="utf-8")
            for label in ("Cache deductions","Short lifetime","Accessibility deductions","Label the control"):
                self.assertIn(label,view)

    def test_site_setup_verifies_icon_formats_and_manifest_assets(self):
        with tempfile.TemporaryDirectory() as tmp:
            html = Path(tmp) / "setup.html"
            report = self.audit("--html", str(html), "--fail-on", "never", target="/setup")
            setup = report["diagnostics"]["site_setup"]
            self.assertTrue(setup["favicon_verified"])
            self.assertTrue(setup["apple_touch_verified"])
            self.assertEqual("A test app", setup["manifest"]["description"])
            self.assertTrue(setup["manifest"]["icon_192"])
            self.assertTrue(setup["manifest"]["icon_512"])
            formats = {item["url"].rsplit("/", 1)[-1]: item["format"] for item in setup["assets"] if "format" in item}
            self.assertEqual({"social.jpg?v=abc": "JPEG", "browser-icon.ico": "ICO", "dark-icon.svg": "SVG", "favicon.ico": "PNG",
                              "touch-180.png": "PNG", "icon-192.png": "PNG", "wide-512.png": "PNG"}, formats)
            self.assertTrue(any(x["code"] == "setup.favicon_ico_format" for x in report["findings"]))
            page = html.read_text(encoding="utf-8")
            self.assertIn("Site setup", page)
            self.assertIn("og:image:alt",page)
            self.assertIn("background_color",page)
            self.assertIn("Apple touch icon",page)
            self.assertNotIn("<th>Detected format",page)
            self.assertIn("data:image/png;base64,", page)
            self.assertIn("data:image/x-icon;base64,", page)
            self.assertIn("data:image/jpeg;base64,", page)
            self.assertIn('href="' + self.base + '/social.jpg?v=abc"', page)
            self.assertNotIn("data:image/svg+xml;base64,", page)
            self.assertIn("class=asset-link", page)
            self.assertIn("pointerenter", page)
            self.assertIn("focusin", page)
            self.assertIn("event.key === 'Escape'", page)
            self.assertEqual(1, sum("preview_png" in row for row in setup["assets"]
                                    if row["url"].endswith("/wide-512.png")))
            self.assertIn("(prefers-color-scheme: dark)", page)

    @unittest.skipUnless(os.environ.get("SITE_AUDIT_CHROME"), "Set SITE_AUDIT_CHROME for preview interaction")
    def test_asset_preview_hover_focus_and_escape(self):
        with tempfile.TemporaryDirectory() as tmp:
            html = Path(tmp) / "preview.html"
            self.audit("--html", str(html), "--fail-on", "never", target="/setup")
            page = html.read_text(encoding="utf-8")
            nonce = re.search("script-src 'nonce-([a-f0-9]{32})'", page)[1]
            probe = """<script nonce="NONCE">
            window.addEventListener('load', () => {
                window.auditShowView('pages');
                document.body.dataset.previewResult = 'table';
                const wrap=document.querySelector('#setup .icons');
                if (!wrap || wrap.scrollHeight > wrap.clientHeight+1) return;
                const end=wrap.querySelector('tr:last-child td:last-child');
                if (end.getBoundingClientRect().bottom > wrap.getBoundingClientRect().bottom+1) return;
                document.body.dataset.previewResult = 'preview controls';
                const item = document.querySelector('.asset-link');
                const panel = document.querySelector('.asset-popover');
                if (!item.querySelector('.media-zoom svg') || !item.querySelector('.media-zoom').ariaLabel) return;
                document.body.dataset.previewResult = 'hover';
                item.dispatchEvent(new PointerEvent('pointerenter', {pointerType:'mouse'}));
                if (!panel.offsetWidth || panel.querySelector('img').src !== item.querySelector('img').src) return;
                document.body.dataset.previewResult = 'pointer leave';
                item.dispatchEvent(new PointerEvent('pointerleave'));
                if (!panel.hidden) return;
                document.body.dataset.previewResult = 'keyboard focus';
                item.querySelector('a').focus({preventScroll:true});
                if (panel.hidden) return;
                document.body.dataset.previewResult = 'escape';
                document.dispatchEvent(new KeyboardEvent('keydown', {key:'Escape'}));
                if (!panel.hidden) return;
                document.body.dataset.previewResult = 'section toggle';
                const row = document.querySelector('[data-report-view=pages] summary');
                row.scrollIntoView({block:'center',behavior:'instant'});
                const rect = row.getBoundingClientRect();
                const target = document.elementFromPoint(rect.right - 5, rect.top + rect.height / 2);
                if (target.closest('summary') !== row) return;
                target.click();
                if (!row.parentElement.open) return;
                target.click();
                if (!row.parentElement.open) document.body.dataset.previewResult = 'pass';
            });
            </script>""".replace("NONCE", nonce)
            html.write_text(page.replace("</main>", probe + "</main>"), encoding="utf-8")
            result = subprocess.run([os.environ["SITE_AUDIT_CHROME"], "--headless", "--no-first-run",
                                     "--disable-background-networking", "--disable-extensions",
                                     "--user-data-dir=" + str(Path(tmp) / "profile"), "--dump-dom", html.as_uri()],
                                    capture_output=True, text=True, timeout=30, check=True)
            outcome = re.search(r'data-preview-result="([^"]+)"', result.stdout)
            self.assertEqual("pass", outcome.group(1) if outcome else "probe did not start")

    def test_delivery_lint_distinguishes_report_only_csp_and_revalidation(self):
        with tempfile.TemporaryDirectory() as tmp:
            html = Path(tmp) / "security.html"
            report = self.audit("--only", "sitemap", "--delivery", "--fail-on", "never",
                                "--html", str(html), target="/delivery.xml")
            view = html.read_text(encoding="utf-8")
            self.assertIn("Security basics <span class=badge>1 document", view)
            self.assertIn("Enforced CSP present 0", view)
            self.assertIn("Framing restriction 0", view)
        page = report["pages"][0]["delivery"]
        self.assertIn("headers.field_size", {f["code"] for f in report["findings"]})
        self.assertEqual(["info"], [f["severity"] for f in report["findings"] if f["code"]=="http.revalidation_headers_missing"])
        self.assertFalse(page["enforced_csp"])
        self.assertTrue(page["report_only_csp"])
        self.assertEqual("revalidated", page["validator_probe"]["outcome"])
        codes = {item["code"] for item in report["findings"]}
        self.assertTrue({"headers.csp_absent", "headers.csp_report_only_broad_scripts",
                         "headers.permission_wildcard", "headers.isolation_token", "headers.framing_policy"}.issubset(codes), codes)

    def test_group_identical_304_findings_without_losing_urls_or_evidence(self):
        report = self.audit("--sitemap-only", "--fail-on", "never", target="/viewer-fixed.xml")
        paths = ["/operators/", "/tiers/", "/base/", "/codes/"]
        report["findings"] = [
            {"severity": "warning", "code": "http.revalidation_headers_missing",
             "url": self.base + path, "message": "Missing response headers.", "fix": "Preserve headers.",
             "evidence": {"headers_missing_on_304": [header], "status": 304, "type": "ETag"}}
            for path, header in [(p, "etag") for p in paths + [paths[0]]] + [("/other/", "vary")]]
        with tempfile.TemporaryDirectory() as tmp:
            saved, html = Path(tmp) / "in.json", Path(tmp) / "report.html"
            saved.write_text(json.dumps(report), encoding="utf-8")
            subprocess.run([BINARY, "report", saved, "--html", html], check=True, timeout=15)
            view = html.read_text(encoding="utf-8")
            self.assertIn("All findings <span class=badge>2</span>", view)
            rows = view.split("<section id=findings ", 1)[1]
            self.assertEqual(rows.count("Missing response headers."), 2)
            self.assertEqual(rows.count("Affected URLs"), 1)
            self.assertIn(">4 URLs</span>", rows)
            for path in paths:
                self.assertEqual(rows.count(f'href="{self.base}{path}"'), 1)
            self.assertIn(">vary<", rows)
            self.assertIn(">etag<", rows)

    def test_archived_pagespeed_limit_is_one_service_notice(self):
        report = self.audit("--sitemap-only", "--fail-on", "never", target="/viewer-fixed.xml")
        report.setdefault("diagnostics", {})["pagespeed"] = {"observations": [
            {"url": self.base, "strategy": strategy, "reason": "PageSpeed returned HTTP 429.", "status": "unavailable"}
            for strategy in ("desktop", "mobile")]}
        with tempfile.TemporaryDirectory() as tmp:
            saved, html = Path(tmp) / "in.json", Path(tmp) / "report.html"
            saved.write_text(json.dumps(report), encoding="utf-8")
            subprocess.run([BINARY, "report", saved, "--html", html], check=True, timeout=15)
            view = html.read_text(encoding="utf-8")
            self.assertEqual(1, view.count("Google limited PageSpeed requests"))
            self.assertNotIn("PageSpeed returned HTTP", view)
            self.assertNotIn("Configured checks completed.", view)

    def test_agent_handoff_groups_findings_and_escapes_web_content(self):
        report = self.audit("--sitemap-only", "--fail-on", "never", target="/viewer-fixed.xml")
        report["findings"] = [{
            "severity": "warning", "code": "copy.fixture", "message": "</textarea><script>window.injected=true</script>",
            "url": self.base + path + "?token=hidden", "fix": "Fix exactly once."
        } for path in ("/first", "/second")]
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            saved, agent, html = root / "input.json", root / "findings.txt", root / "report.html"
            saved.write_text(json.dumps(report), encoding="utf-8")
            subprocess.run([BINARY, "report", saved, "--agent", agent, "--html", html], check=True, timeout=15)
            text = agent.read_text(encoding="utf-8")
            self.assertEqual(1, text.count("WARN copy.fixture"))
            self.assertEqual(1, text.count("Fix exactly once."))
            self.assertIn("/first?…", text)
            self.assertIn("/second?…", text)
            self.assertNotIn("token=hidden", text)
            rendered = html.read_text(encoding="utf-8")
            self.assertIn("id=copy-agent", rendered)
            self.assertIn("viewBox", rendered)
            self.assertNotIn("</textarea><script>window.injected", rendered)
            self.assertIn("default-src 'none'", rendered)
            nonce = re.search("script-src 'nonce-([a-f0-9]{32})'", rendered)[1]
            self.assertEqual(rendered.count(f'<script nonce="{nonce}">'), 2)
            self.assertNotIn("<script>", rendered)

    @unittest.skipIf(os.name == "nt", "The fixture uses POSIX descriptors")
    def test_median_and_external_policy(self):
        with tempfile.TemporaryDirectory() as tmp:
            html = Path(tmp) / "report.html"
            report = self.audit("--sitemap-only", "--browser", str(PROJECT / "tests/fake-chromium"),
                                "--quality", "--browser-url", "/median", "--browser-wait", "0",
                                "--fail-on", "never", "--html", str(html))
            page = report["browser_pages"][0]
            self.assertEqual(100, page["quality"]["lab"]["score"])
            for state in ("cold","warm"):
                self.assertEqual(3, page["measurements"][state]["runs"])
                self.assertEqual(1844, page["measurements"][state]["metrics"]["lcp_ms"]["median"])
            self.assertTrue(all(f["reproduce"] and 0 < f["confidence"] <= 100 for f in report["findings"]))
            issues = {f["code"]:f for f in report["findings"]}
            self.assertEqual("near_miss", issues["performance.lcp_ms"]["severity"])
            self.assertEqual(44, issues["performance.lcp_ms"]["evidence"]["margin"])
            self.assertEqual("info", issues["cache.asset_short_ttl"]["severity"])
            self.assertIn("cdn.repeated_miss", issues)
            self.assertIn("Cold and warm medians", html.read_text())

    @unittest.skipIf(os.name == "nt", "The fixture uses POSIX descriptors")
    def test_download_opportunities(self):
        with tempfile.TemporaryDirectory() as tmp:
            html = Path(tmp) / "performance.html"
            report = self.audit("--sitemap-only", "--browser", str(PROJECT / "tests/fake-chromium"),
                                "--quality", "--browser-url", "/perf-fixture-a", "--browser-url", "/perf-fixture-b",
                                "--browser-wait", "0", "--fail-on", "never", "--html", str(html))
            issues = [f for f in report["findings"] if f["code"].startswith("performance.asset_")]
            self.assertEqual(len(issues), 5, issues)
            indexed = {f["code"].split("_", 1)[1]: f for f in issues}
            self.assertEqual(set(indexed), {"compression", "blocking", "repeated", "oversized", "lazy_lcp"})
            self.assertTrue(indexed["compression"]["url"].endswith("/site.js"))
            self.assertEqual(indexed["repeated"]["evidence"]["transfer_bytes"], 579)
            self.assertEqual(len(indexed["blocking"]["evidence"]["observed_on"]), 2)
            self.assertEqual(report["browser_pages"][0]["quality"]["transfer"]["bytes"], 156883)
            view = html.read_text(encoding="utf-8")
            self.assertIn("192 KiB", view)
            self.assertIn(">Render blocking</a>", view)
            self.assertIn(">Image size</a>", view)

    @unittest.skipIf(os.name == "nt", "The fixture uses POSIX descriptors")
    def test_cache_view(self):
        with tempfile.TemporaryDirectory() as tmp:
            html = Path(tmp) / "preview.html"
            self.audit("--sitemap-only", "--browser", str(PROJECT / "tests/fake-chromium"),
                       "--quality", "--browser-url", "/image-test", "--browser-wait", "0",
                       "--html", str(html), "--fail-on", "never")
            view = html.read_text(encoding="utf-8")
            self.assertIn("data:image/webp;base64,UklGRg==", view)
            self.assertIn("<span class=badge>immutable</span>", view)
            self.assertIn('test=&quot;a,b&quot;', view)
            self.assertIn("CSS values by property", view)
            self.assertIn("<code>16px</code> <small>×12</small>", view)

    @unittest.skipIf(os.name == "nt", "The fixture uses POSIX descriptors")
    def test_typo_precision(self):
        for suffix in ("english", "swedish"):
            report = self.audit("--sitemap-only", "--browser", str(PROJECT / "tests/fake-chromium"),
                                "--quality", "--browser-url", "/typo-fixture-" + suffix, "--browser-wait", "0",
                                "--fail-on", "never")
            self.assertFalse(any(f["code"] == "copy.dictionary_spelling" for f in report["findings"]))
            matches = [f["evidence"] for f in report["findings"] if f["code"] == "copy.possible_typo"]
            self.assertEqual([(m["suggestion"], m["count"]) for m in matches],
                             [("Received", 2), ("receiving", 1)] if suffix == "english" else [])

    @unittest.skipIf(os.name == "nt", "The fixture uses POSIX descriptors")
    def test_strict_audit_finds_cache_copy_and_accessibility_issues(self):
        with tempfile.TemporaryDirectory() as tmp:
            axe = Path(tmp) / "fixture.js"
            axe.write_text("/* fixture script */", encoding="utf-8")
            html = Path(tmp) / "report.html"
            report = self.audit("--sitemap-only", "--browser", str(PROJECT / "tests/fake-chromium"),
                                "--quality", "--browser-url", "/quality", "--browser-wait", "0",
                                "--date-format", "YYYY-MM-DD", "--axe-script", str(axe), "--html", str(html),
                                "--fail-on", "never")
            audit = report["browser_pages"][0]["quality"]
            codes = {item["code"] for item in report["findings"]}
            self.assertTrue({"cache.asset_not_fresh", "cache.asset_short_ttl", "cache.long_ttl_unversioned",
                             "performance.lcp_ms", "copy.possible_typo", "copy.date_format", "a11y.image-alt"}.issubset(codes), codes)
            paint = audit["lab"]["paint"]
            self.assertEqual([600, 100, 400, 1700], [paint[key] for key in
                ("server_ms", "delay_ms", "load_ms", "render_ms")])
            self.assertIn("render-blocking", paint["guidance"])
            self.assertIn("LCP breakdown", html.read_text(encoding="utf-8"))
            self.assertLess(audit["lab"]["score"], 50)
            self.assertEqual(4, len(audit["cache"]["assets"]))
            self.assertNotIn("finding", next(x for x in audit["cache"]["assets"] if "0123abcd" in x["url"]))
            view = html.read_text(encoding="utf-8")
            self.assertIn("0/1 CLS ≤ 0.03", view)
            self.assertIn("href='#page-1'", view)
            self.assertIn("Fix first", view)
            self.assertIn("Target ≤ 1800 ms", view)
            self.assertIn("Target ≤ 0.03", view)
            self.assertIn("−35 points", view)
            self.assertIn("Security basics <span class=badge>Not measured", view)
            self.assertIn("3 need attention</span>", view)
            self.assertIn("4 checked</span>", view)
            cards = view.split("<div class=score-cards>", 1)[1].split("<div class=metrics>", 1)[0]
            self.assertIn(f"stroke-dasharray='{audit['lab']['score']} 100'", cards)
            self.assertNotIn("stroke-width=3/>", cards)
            self.assertNotIn(">measured</span>", view)
            self.assertNotIn(">Pass<", view)
            self.assertNotIn("Keep the policy", view)
            self.assertIn("no-store prevents storing the asset", view)
            self.assertIn("365 days", view)
            self.assertIn("MMMM D, YYYY", audit["copy"]["date_formats"])

    @unittest.skipIf(os.name == "nt", "The fixture uses POSIX descriptors")
    def test_share_one_cache_warning_across_pages_and_render_readable_evidence(self):
        report = self.audit("--sitemap-only", "--browser", str(PROJECT / "tests/fake-chromium"),
                            "--quality", "--browser-url", "/quality", "--browser-url", "/tiers/quality",
                            "--browser-wait", "0", "--fail-on", "never")
        warnings = [item for item in report["findings"] if item["code"] == "cache.asset_short_ttl"]
        self.assertEqual(len(warnings), 1)
        self.assertEqual(warnings[0]["evidence"]["observed_on"],
                         [self.base + "/quality", self.base + "/tiers/quality"])
        # An archived report can still contain the original duplicate issue.
        warnings[0]["evidence"].pop("observed_on")
        report["findings"].append(warnings[0])
        report["diagnostics"] = {"discovery": {"attempted": 100, "crawl_complete": False,
                                 "reached_urls": 100, "remaining": 36}}
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            saved, html = directory / "report.json", directory / "report.html"
            saved.write_text(json.dumps(report), encoding="utf-8")
            subprocess.run([BINARY, "report", saved, "--html", html], check=True, timeout=15)
            rendered = html.read_text(encoding="utf-8")
            self.assertEqual(rendered.count('data-rule="cache.asset_short_ttl"><h3'), 1)
            self.assertIn(f'href="{self.base}/tiers/quality"><code>/tiers/quality</code>', rendered)
            self.assertIn("<dt>Crawl status</dt><dd>Incomplete</dd>", rendered)
            self.assertIn("<dt>URLs remaining</dt><dd>36</dd>", rendered)
            self.assertNotIn("&quot;crawl_complete&quot;", rendered)

    @unittest.skipIf(os.name == "nt", "The fixture uses POSIX descriptors")
    def test_deep_audit_covers_states_and_distinguishes_warm_delivery(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            html, style = directory / "report.html", directory / "style.json"
            style.write_text(json.dumps({"language": "en", "ignore": ["definately"],
                                         "preferred": {"January": "Jan"}}), encoding="utf-8")
            report = self.audit("--browser", str(PROJECT / "tests/fake-chromium"),
                                "--deep", "--repeat", "2", "--browser-url", "/quality",
                                "--browser-wait", "0", "--copy-style", str(style),
                                "--html", str(html), "--fail-on", "never")
            self.assertEqual(len(report["browser_pages"]), 1, report["findings"])
            steps = report["browser_pages"][0]["deep"]["observations"]
            self.assertEqual(0.12, steps["scroll"]["post_load_cls"])
            self.assertEqual("measured", steps["keyboard"]["status"])
            self.assertEqual("no eligible controls", steps["interactions"]["status"])
            self.assertEqual(3, steps["repeats"]["runs"])
            self.assertTrue(steps["navigation"]["restored_from_bfcache"])
            deliveries = {item["url"].split("/")[-1]: item["delivery"] for item in steps["warm-cache"]["assets"]}
            self.assertEqual("browser cache", deliveries["asset.0123abcd.js"])
            self.assertEqual("revalidated", deliveries["brief.js"])
            codes = {item["code"] for item in report["findings"]}
            self.assertTrue({"performance.post_load_cls", "a11y.narrow_reflow", "seo.invalid_json_ld",
                             "seo.broken_anchor", "seo.broken_internal_link", "copy.preferred_form"}.issubset(codes), codes)
            self.assertNotIn("copy.possible_typo", codes)
            view = html.read_text(encoding="utf-8")
            self.assertIn("Warm cache revisit", view)
            self.assertIn("Visual style", view)
            self.assertNotIn("What’s working", view)
            self.assertIn("Enhancements to consider", view)
            self.assertLess(steps["frontend"]["visual_style"]["score"], 100)
            self.assertIn("css.design_token_scale", codes)

    @unittest.skipUnless(os.environ.get("SITE_AUDIT_CHROME"), "Set SITE_AUDIT_CHROME for trials")
    def test_real_experiments(self):
        with tempfile.TemporaryDirectory() as tmp:
            html = Path(tmp)/"trial.html"
            data = self.audit("--sitemap-only","--browser",os.environ["SITE_AUDIT_CHROME"],
                              "--browser-url","/trial","--experiments","--browser-wait","250",
                              "--timeout","12","--html",str(html),"--fail-on","never")
            rows=data["browser_pages"][0]["experiments"]
            self.assertEqual(["motion"],[r["kind"] for r in rows])
            self.assertIn(len(rows[0]["pairs"]), (3, 5))
            for pair in rows[0]["pairs"]:
                self.assertFalse(pair["control"]["applied"])
                self.assertTrue(pair["variant"]["applied"])
            self.assertIn("ttfb_ms",rows[0]["metrics"])
            view=html.read_text()
            self.assertIn("Compare screenshots",view)
            self.assertIn("id=experiments",view)
            self.assertNotIn("browser.scan_failed",{row["code"] for row in data["findings"]})

    @unittest.skipUnless(os.environ.get("SITE_AUDIT_CHROME"), "Set SITE_AUDIT_CHROME for a real browser run")
    def test_marked_staging_journeys(self):
        report = self.audit("--sitemap-only", "--browser", os.environ["SITE_AUDIT_CHROME"],
                            "--journeys", "--browser-url", "/staging", "--browser-wait", "250",
                            "--timeout", "12", "--fail-on", "never")
        probes = report["browser_pages"][0]["journeys"]
        self.assertEqual(20, probes["journey"]["toggle"]["cycles"])
        self.assertTrue(probes["journey"]["search"]["earlier_request_held"])
        self.assertTrue(probes["reject"]["banner_returned"])
        self.assertTrue(probes["accept"]["dismissed"])
        self.assertIn("browser.search_stale", {row["code"] for row in report["findings"]})

    @unittest.skipUnless(os.environ.get("SITE_AUDIT_CHROME"), "Set SITE_AUDIT_CHROME for a real browser run")
    def test_real_deep_browser_capture(self):
        report = self.audit("--sitemap-only", "--browser", os.environ["SITE_AUDIT_CHROME"],
                            "--deep", "--repeat", "2", "--browser-url", "/quality-csp",
                            "--browser-wait", "250", "--timeout", "12", "--fail-on", "never")
        self.assertEqual(1, len(report["browser_pages"]), report["findings"])
        self.assertNotIn("browser.csp", {item["code"] for item in report["findings"]}, report["findings"])
        steps = report["browser_pages"][0]["deep"]["observations"]
        self.assertIn("#spacing-probe", steps["experience"]["clipped_text"])
        self.assertEqual("measured", steps["review"]["status"], steps["review"])
        self.assertEqual("measured", steps["experience"]["status"], steps["experience"])
        self.assertIn("experience", report["browser_pages"][0]["deep"]["duration_ms"])
        self.assertTrue(steps["review"]["expired"])
        self.assertTrue(steps["review"]["autofill"])
        self.assertTrue(steps["review"]["keyboard_hint"])
        self.assertTrue(steps["review"]["focus_order"])
        self.assertTrue(steps["review"]["rich_fields"])
        self.assertEqual(len(steps["layout"]["viewports"]),4)
        self.assertGreater(report["browser_pages"][0]["origin_costs"][0]["requests"],0)
        self.assertTrue(steps["review"]["reader_gaps"])
        self.assertEqual("measured", steps["slow-controls"]["status"], steps["slow-controls"])
        self.assertEqual(3,len(steps["slow-controls"]["controls"][0]["keyboard"]))
        self.assertTrue(steps["review"]["render"]["changes"])
        self.assertTrue(steps["fallbacks"]["requests"][0]["blocked"], steps["fallbacks"])
        self.assertTrue(steps["fallbacks"]["requests"][0]["error_message"])
        self.assertFalse(any(f["code"]=="a11y.modal_escape" for f in report["findings"]))
        self.assertEqual("measured", steps["scroll"]["status"], steps["scroll"])
        self.assertGreaterEqual(steps["frontend"]["counts"]["variables"], 1)
        self.assertEqual(".same", steps["frontend"]["duplicate"][0]["selector"])
        self.assertLess(steps["frontend"]["visual_style"]["score"], 100)
        self.assertEqual(3, steps["repeats"]["runs"], steps["repeats"])
        self.assertEqual("measured", steps["warm-cache"]["status"], steps["warm-cache"])

    @unittest.skipUnless(os.environ.get("SITE_AUDIT_CHROME") and os.environ.get("SITE_AUDIT_AXE_PATH"),
                         "Set SITE_AUDIT_CHROME and SITE_AUDIT_AXE_PATH for a real axe run")
    def test_real_strict_audit(self):
        report = self.audit("--sitemap-only", "--browser", os.environ["SITE_AUDIT_CHROME"],
                            "--quality", "--timeout", "20", "--browser-url", "/quality-csp",
                            "--axe-script", os.environ["SITE_AUDIT_AXE_PATH"], "--fail-on", "never")
        codes = {item["code"] for item in report["findings"]}
        self.assertNotIn("browser.csp", codes, report["findings"])
        self.assertTrue({"a11y.button-name", "copy.possible_typo", "copy.date_format", "cache.asset_not_fresh"}.issubset(codes),
                        report["findings"])
        quality = report["browser_pages"][0]["quality"]
        conditions = report["browser_pages"][0]["conditions"]
        self.assertEqual(1, conditions["overlay_count"])
        self.assertEqual({"light","dark"}, set(conditions["contrast_failures"]))
        self.assertNotIn("skip-contrast", json.dumps([f for f in report["findings"] if "contrast" in f["code"]]))
        self.assertIn("performance.asset_compression", codes)
        self.assertIsNotNone(quality["lab"]["ttfb_ms"])
        self.assertIsNotNone(quality["lab"]["cls"])
        self.assertTrue(quality["accessibility"]["version"].startswith("4."))
        focused = self.audit("--browser", os.environ["SITE_AUDIT_CHROME"], "--browser-url", "/quality-csp",
                             "--quality", "--retest", "a11y.button-name", "--axe-script", os.environ["SITE_AUDIT_AXE_PATH"],
                             "--fail-on", "never")
        self.assertEqual("axe rule", focused["diagnostics"]["retest_strategy"])
        self.assertEqual("reproduced", focused["diagnostics"]["retest_status"])
        self.assertEqual({"a11y.button-name"}, {f["code"] for f in focused["findings"]})

    @unittest.skipUnless(os.environ.get("SITE_AUDIT_CHROME"), "Set SITE_AUDIT_CHROME for a real browser run")
    def test_real_site_csp_is_reported(self):
        report = self.audit("--sitemap-only", "--browser", os.environ["SITE_AUDIT_CHROME"],
                            "--browser-url", "/quality-csp-blocked", "--browser-wait", "200",
                            "--fail-on", "never")
        self.assertIn("browser.csp", {item["code"] for item in report["findings"]}, report["findings"])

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
