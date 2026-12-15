"""A native-window smoke test against an isolated report directory and local site."""
import ctypes
import json
from ctypes import wintypes
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

user = ctypes.WinDLL("user32", use_last_error=True)


def function(name, result, *args):
    method = getattr(user, name)
    method.restype = result
    method.argtypes = args
    return method


find_window = function("FindWindowW", wintypes.HWND, wintypes.LPCWSTR, wintypes.LPCWSTR)
item = function("GetDlgItem", wintypes.HWND, wintypes.HWND, ctypes.c_int)
post = function("PostMessageW", wintypes.BOOL, wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM)
send = function("SendMessageW", wintypes.LPARAM, wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM)
enabled = function("IsWindowEnabled", wintypes.BOOL, wintypes.HWND)
move_window = function("MoveWindow", wintypes.BOOL, wintypes.HWND, ctypes.c_int, ctypes.c_int,
                       ctypes.c_int, ctypes.c_int, wintypes.BOOL)


def until(test, message, seconds=45):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if result := test():
            return result
        time.sleep(0.05)
    raise AssertionError(message)


def label(hwnd):
    text = ctypes.create_unicode_buffer(256)
    send(hwnd, 0x000D, len(text), ctypes.addressof(text))  # WM_GETTEXT is marshaled cross-process.
    return text.value


def set_text(hwnd, value):
    text = ctypes.create_unicode_buffer(value)
    assert send(hwnd, 0x000C, 0, ctypes.addressof(text)), "WM_SETTEXT failed"


class Fixture(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        if self.path == "/slow.xml":
            self.server.slow_requested.set()
            time.sleep(6)
        root = f"http://127.0.0.1:{self.server.server_port}"
        mime = "text/plain"
        status = 200
        if self.path in {"/sitemap.xml", "/slow.xml"}:
            mime = "application/xml"
            body = f'<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9"><url><loc>{root}/</loc></url></urlset>'
        elif self.path == "/robots.txt":
            body = f"Sitemap: {root}/sitemap.xml"
        elif self.path == "/":
            body = "<html><title>Fixture</title></html>"
            mime = "text/html"
        else:
            body = ""
            status = 404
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


def desktop_test(executable):
    server = ThreadingHTTPServer(("127.0.0.1", 0), Fixture)
    server.slow_requested = threading.Event()
    thread = threading.Thread(target=server.serve_forever)
    thread.start()
    base = f"http://127.0.0.1:{server.server_port}"
    try:
        with tempfile.TemporaryDirectory() as temporary:
            reports = Path(temporary) / "reports"
            env = dict(os.environ, SITE_AUDIT_DATA_DIR=temporary, SITE_AUDIT_CLASSIC="1")
            def launch():
                return subprocess.Popen([executable], env=env)
            def window():
                return until(lambda: find_window("SiteAuditWindow", None), "The application window never appeared")

            process = launch()
            try:
                hwnd = window()
                edit = until(lambda: item(hwnd, 200), "URL control never appeared")
                scan = until(lambda: item(hwnd, 201), "Scan control never appeared")
                compare = until(lambda: item(hwnd, 206), "Compare control never appeared")
                history = until(lambda: item(hwnd, 204), "History control never appeared")
                stopped = item(hwnd, 203)
                assert not enabled(compare)
                set_text(edit, base)
                post(hwnd, 0x0111, 201, 0)
                until(lambda: len(list(reports.glob("*/archive.json"))) == 1 and label(scan) == "Scan", "First report was not committed")
                assert not enabled(compare)
                post(hwnd, 0x0111, 201, 0)
                until(lambda: len(list(reports.glob("*/archive.json"))) == 2 and enabled(compare), "Second report did not enable comparison")
                assert send(history, 0x1004, 0, 0) == 2
                post(hwnd, 0x0111, 206, 0)
                comparisons = Path(temporary) / "comparisons"
                until(lambda: list(comparisons.glob("*/comparison.html")), "Comparison report was not generated")
                set_text(edit, base + "/slow.xml")
                post(hwnd, 0x0111, 201, 0)
                until(lambda: label(scan) == "Cancel", "Scan did not enter the running state")
                post(hwnd, 0x0111, 201, 0)
                until(lambda: label(scan) == "Scan" and label(stopped) == "Scan cancelled.", "Cancellation did not settle")
                assert len(list(reports.glob("*/archive.json"))) == 2
                post(hwnd, 0x0010, 0, 0)
                assert process.wait(timeout=10) == 0
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait()
            settings = {"sites": {base + "/": {"schedule":"daily","max_pages":1}}}
            (Path(temporary)/"settings.json").write_text(json.dumps(settings))
            subprocess.run([executable, "--scheduled"], env=env, timeout=30, check=True)
            assert not find_window("SiteAuditWindow", None)
            assert len(list(reports.glob("*/archive.json"))) == 3
            subprocess.run([executable, "--scheduled"], env=env, timeout=30, check=True)
            assert len(list(reports.glob("*/archive.json"))) == 3, "Schedule repeated before it was due"
            process = launch()
            try:
                hwnd = window()
                until(lambda: len(list(reports.glob("*/archive.json"))) == 3, "Scheduled scan missing")
                assert not list(reports.glob("*/report.json"))
                assert not list(reports.glob("*/report.html"))
                compare = until(lambda: item(hwnd, 206), "Compare control missing after reopening")
                until(lambda: enabled(compare), "Previous reports were not restored")
                assert len(list(Path(temporary).glob("*.schedule.json"))) == 1
                post(hwnd, 0x0010, 0, 0)
                assert process.wait(timeout=10) == 0
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait()
            if os.environ.get("SITE_AUDIT_TEST_WINUI"):
                env.pop("SITE_AUDIT_CLASSIC")
                env["SITE_AUDIT_WINUI_TEST"]="1"
                process=launch()
                try:
                    def ready():
                        if process.poll() is not None:
                            raise AssertionError(f"WinUI exited before render: {process.returncode:#x}")
                        return find_window(None, "Site Audit report ready")
                    hwnd=until(ready, "WinUI could not render the saved report", seconds=25)
                    assert move_window(hwnd, 0, 0, 730, 680, True)
                    script = Path(__file__).with_name("test_winui_controls.ps1")
                    subprocess.run(["powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass",
                                    "-File", str(script), str(hwnd), base], timeout=55, check=True)
                    post(hwnd, 0x0010, 0, 0)
                    assert process.wait(timeout=10)==0
                finally:
                    log = Path(temporary)/"winui.log"
                    print("WinUI stages:", log.read_text(errors="replace") if log.exists() else "no startup log")
                    if process.poll() is None:
                        process.kill()
                        process.wait()
    finally:
        server.shutdown()
        server.server_close()
        thread.join()


if __name__ == "__main__":
    desktop_test(str(Path(sys.argv[1]).resolve()))
