"""Exercise the actual bundled engine and workspace on macOS."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class Fixture(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        domain = f"http://127.0.0.1:{self.server.server_port}"
        mime = "text/plain"
        status = 200
        if self.path == "/robots.txt":
            body = f"Sitemap: {domain}/sitemap.xml"
        elif self.path in {"/sitemap.xml", "/slow.xml"}:
            if self.path == "/slow.xml":
                time.sleep(4)
            mime = "application/xml"
            body = f'<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9"><url><loc>{domain}/</loc></url></urlset>'
        elif self.path == "/":
            mime, body = "text/html", "<html><title>Fixture</title></html>"
        else:
            status, body = 404, ""
        payload = body.encode()
        self.send_response(status)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        if payload:
            try:
                self.wfile.write(payload)
            except (BrokenPipeError, ConnectionResetError):
                pass


def main():
    smoke, app = map(Path, sys.argv[1:])
    engine = app / "Contents" / "Helpers" / "site-audit"
    binary = app / "Contents" / "MacOS" / "SiteAudit"
    assert engine.is_file() and binary.is_file()
    server = ThreadingHTTPServer(("127.0.0.1", 0), Fixture)
    worker = threading.Thread(target=server.serve_forever)
    worker.start()
    try:
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run(
                [smoke, engine, f"http://127.0.0.1:{server.server_port}/", tmp],
                timeout=80, check=True,
            )
            root = Path(tmp) / "Reports"
            assert len(list(root.glob("*/report.json"))) == 3
            results = [json.loads(path.read_text()) for path in root.glob("*/report.json")]
            assert all(item["schema_version"] == 1 for item in results)
    finally:
        server.shutdown()
        server.server_close()
        worker.join()


if __name__ == "__main__":
    main()
