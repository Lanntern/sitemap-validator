#!/usr/bin/env python3
"""Replay site-audit CLI workloads with before/after metrics (Linux/macOS)."""

import argparse
import gzip
from hashlib import sha256
from html import escape
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import socket
import statistics
import subprocess
import sys
import tempfile
import threading
from urllib.parse import urlsplit
from xml.etree import ElementTree

NS = "http://www.sitemaps.org/schemas/sitemap/0.9"


def read_snapshot(path):
    data = path.read_bytes()
    if data.startswith(b"\x1f\x8b"):
        data = gzip.decompress(data)
    root = ElementTree.fromstring(data)
    if root.tag != f"{{{NS}}}urlset":
        raise ValueError(f"{path}: expected an XML urlset, not a sitemap index")
    return urlsplit(root.findtext(f"{{{NS}}}url/{{{NS}}}loc")), data, len(root)


class Replay(ThreadingHTTPServer):
    daemon_threads = True
    request_queue_size = 128

    def __init__(self, snapshot, count):
        super().__init__(("127.0.0.1", 0), Handler)
        self.origin = f"http://127.0.0.1:{self.server_port}"
        self.counts = None
        self.lock = threading.Lock()
        page_ids = [f"/docs/guide-{i}" for i in range(count)]
        self.source = "deterministic docs-style fixture"
        if snapshot:
            original, body, count = read_snapshot(snapshot)
            self.source = f"{original.netloc}, {count:,} entries, SHA256 {sha256(body).hexdigest()}"
            source_origin = f"{original.scheme}://{original.netloc}"
            self.sitemap = body.replace(source_origin.encode(), self.origin.encode())
        else:
            entries = "\n".join(f"<url><loc>{self.origin}{escape(p)}</loc><lastmod>2024-01-03</lastmod></url>" for p in page_ids)
            self.sitemap = f'<urlset xmlns="{NS}">\n{entries}\n</urlset>'.encode()
        self.sitemap_gzip = gzip.compress(self.sitemap, mtime=0)
        self.robots = f"User-agent: *\nDisallow: /internal\nSitemap: {self.origin}/sitemap.xml\n".encode()

    def begin(self):
        with self.lock:
            self.counts = dict(http_requests=0, connections=0, response_bytes=0, body_bytes=0, not_modified=0)

    def get_request(self):
        request = super().get_request()
        request[0].setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        with self.lock:
            if self.counts is not None:
                self.counts["connections"] += 1
        return request


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_):
        pass

    def do_GET(self):
        self.respond(False)

    def do_HEAD(self):
        self.respond(True)

    def respond(self, head_only):
        server = self.server
        path = urlsplit(self.path).path
        status, content_type = 200, "text/html; charset=utf-8"
        if path == "/sitemap.xml":
            body = server.sitemap
            content_type = "application/xml"
        elif path == "/robots.txt":
            body = server.robots
            content_type = "text/plain"
        elif path == "/llms.txt" or "missing-497da971" in path:
            status, body = 404, b"Not found"
        else:
            label = escape(path)
            section = '<p>Install the SDK, configure credentials and run your first example.</p>' * 320
            link = int(path.rsplit("-", 1)[-1]) + 1 if path.startswith("/docs/guide-") else 0
            next_page = f'<a href="/docs/guide-{link}">Next guide</a>' if link < 96 else ""
            body = (f'<!doctype html><html lang="en"><title>Guide {label}</title>'
                    f'<meta name="description" content="Documentation for {label}"><body>'
                    f'<main><h1>{label}</h1>{section}{next_page}</main></body></html>').encode()
        etag = '"' + sha256(body).hexdigest()[:16] + '"'
        encoded = "gzip" in self.headers.get("Accept-Encoding", "") and status == 200 and len(body) > 1024
        if status == 200 and self.headers.get("If-None-Match") == etag:
            status, body, encoded = 304, b"", False
        elif encoded:
            body = server.sitemap_gzip if path == "/sitemap.xml" else gzip.compress(body, mtime=0)
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("ETag", etag)
        self.send_header("Vary", "Accept-Encoding")
        self.send_header("Cache-Control", "public, max-age=0")
        if encoded:
            self.send_header("Content-Encoding", "gzip")
        wire_bytes = sum(map(len, self._headers_buffer)) + 2 + (0 if head_only else len(body))
        with server.lock:
            server.counts["http_requests"] += 1
            server.counts["response_bytes"] += wire_bytes
            server.counts["body_bytes"] += 0 if head_only else len(body)
            server.counts["not_modified"] += status == 304
        self.end_headers()
        if body and not head_only:
            try:
                self.wfile.write(body)
            except (BrokenPipeError, ConnectionResetError):
                # Native HTTP checks can deliberately stop after their inspection budget.
                pass


# On Linux a forked process can inherit its parent's RSS high-water floor.
# Measure from a fresh, small process, not the replay server/JSON comparator.
MEASURE = """
import json, os, subprocess, sys, tempfile, time
started = time.perf_counter()
with tempfile.TemporaryFile() as logs, subprocess.Popen(
        sys.argv[1:], stdout=subprocess.DEVNULL, stderr=logs) as child:
    _, status, usage = os.wait4(child.pid, 0)
    child.returncode = os.waitstatus_to_exitcode(status)
    if child.returncode:
        logs.seek(0)
        sys.stderr.buffer.write(logs.read())
        sys.exit(child.returncode)
    print(json.dumps(dict(wall_s=time.perf_counter() - started,
                          cpu_s=usage.ru_utime + usage.ru_stime,
                          peak_rss_bytes=usage.ru_maxrss * (1 if sys.platform == "darwin" else 1024))))
"""


def run(binary, server, flags, destination):
    server.begin()
    command = [str(binary), f"{server.origin}/sitemap.xml", "--json", str(destination),
               "--fail-on", "never", *map(str, flags)]
    sample = subprocess.run([sys.executable, "-Ic", MEASURE, *command],
                            capture_output=True, timeout=600)
    if sample.returncode:
        raise RuntimeError(f"{command}: {sample.stderr.decode(errors='replace')}")
    result = dict(**json.loads(sample.stdout), report_bytes=destination.stat().st_size, **server.counts)
    report = json.loads(destination.read_bytes())
    # Transport state is intentionally observed separately; everything else must agree.
    def strip_transport(value):
        if isinstance(value, dict):
            return {k: strip_transport(v) for k, v in value.items() if k not in {"revalidated", "validation_status"}}
        if isinstance(value, list):
            return [strip_transport(v) for v in value]
        return value

    return result, sha256(json.dumps(strip_transport(report), sort_keys=True).encode()).hexdigest()


def cache_size(path):
    return sum(f.stat().st_size for f in path.rglob("*") if f.is_file())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", required=True, type=Path)
    parser.add_argument("--after", required=True, type=Path)
    parser.add_argument("--snapshot", type=Path, help="Local copy of a real XML urlset, optionally .gz")
    parser.add_argument("--keep-inventory", type=Path, help="Copy out one baseline JSON report")
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--pages", type=int, default=15000, help="Synthetic sitemap size")
    args = parser.parse_args()
    binaries = {"before": args.before.resolve(), "after": args.after.resolve()}
    if args.repeats < 1 or not 1 <= args.pages <= 50_000:
        parser.error("Use positive repetitions and 1–50000 fixture pages")
    with Replay(args.snapshot, args.pages) as server, tempfile.TemporaryDirectory() as scratch:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        root = Path(scratch)
        scenarios = {"inventory": ["--sitemap-only", "--inventory"]}
        if not args.snapshot:
            scenarios.update(cold=["--max-pages", 192, "--jobs", 4],
                             warm=["--max-pages", 192, "--jobs", 4],
                             reachability=["--sitemap-only", "--crawl", 96, "--jobs", 4])
        output = {"source": server.source, "scenarios": {}}
        try:
            for name, flags in scenarios.items():
                samples = {"before": [], "after": []}
                digests = set()
                for trial in range(args.repeats):
                    sequence = ["before", "after"] if trial % 2 == 0 else ["after", "before"]
                    for label in sequence:
                        cache = root / f"{name}-{trial}-{label}"
                        out = root / f"{label}.json"
                        invocation = list(flags)
                        if name == "warm":
                            invocation += ["--cache-dir", cache]
                            run(binaries[label], server, invocation, out)
                        measurements, digest = run(binaries[label], server, invocation, out)
                        if name == "warm":
                            measurements["cache_bytes"] = cache_size(cache)
                        if args.keep_inventory and name == "inventory" and trial == 0 and label == "before":
                            args.keep_inventory.write_bytes(out.read_bytes())
                        digests.add(digest)
                        samples[label].append(measurements)
                if len(digests) != 1:
                    raise RuntimeError(f"{name}: reports differ after ignoring transport-only metadata")
                output["scenarios"][name] = {
                    label: {m: statistics.median(sample[m] for sample in series) for m in series[0]}
                    for label, series in samples.items()
                }
        finally:
            server.shutdown()
            thread.join()
    print(json.dumps(output, indent=2))


if __name__ == "__main__":
    main()
