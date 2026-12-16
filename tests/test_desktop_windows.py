"""A native-window smoke test against an isolated report directory and local site."""
import ctypes
import json
from ctypes import wintypes
import os
from pathlib import Path
import shutil
import subprocess
import sys
import struct
import zlib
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


def png_chunk(tag, body):
    return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body))


SITE_ICON = (
    b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0))
    + png_chunk(b"IDAT", zlib.compress(b"\x00\x33\x99\xee")) + png_chunk(b"IEND", b"")
)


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
            body = '<html><head><title>Fixture</title><link rel="icon" href="/site-icon.png"></head></html>'
            mime = "text/html"
        elif self.path == "/site-icon.png":
            body = SITE_ICON
            mime = "image/png"
        else:
            body = ""
            status = 404
        payload = body if isinstance(body, bytes) else body.encode()
        self.send_response(status)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(payload)))
        try:
            self.end_headers()
            if payload:
                self.wfile.write(payload)
        except (BrokenPipeError, ConnectionResetError):
            pass


def save_winui_diagnostics(temporary, pid):
    destination = os.environ.get("SITE_AUDIT_TEST_ARTIFACTS")
    if not destination:
        return
    try:
        folder = Path(destination)
        folder.mkdir(parents=True, exist_ok=True)
        log = Path(temporary) / "winui.log"
        if log.exists():
            shutil.copyfile(log, folder / log.name)
        env = dict(os.environ, SITE_AUDIT_SMOKE_PID=str(pid),
                   SITE_AUDIT_SMOKE_PNG=str(folder / "winui-window.png"))
        # Capture the fixture window while it still exists. CI owns this desktop.
        subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", """
            Add-Type -AssemblyName System.Drawing
            Add-Type @'
            using System;
            using System.Runtime.InteropServices;
            public static class SmokeWindow {
                [StructLayout(LayoutKind.Sequential)]
                public struct Rect { public int Left, Top, Right, Bottom; }
                [DllImport("user32.dll")]
                public static extern bool GetWindowRect(IntPtr window, out Rect bounds);
            }
'@
            $app = Get-Process -Id ([int]$env:SITE_AUDIT_SMOKE_PID) -ErrorAction SilentlyContinue
            if (!$app -or !$app.MainWindowHandle) { exit 0 }
            $rect = New-Object SmokeWindow+Rect
            if (![SmokeWindow]::GetWindowRect($app.MainWindowHandle, [ref]$rect)) { exit 0 }
            $width = $rect.Right - $rect.Left
            $height = $rect.Bottom - $rect.Top
            if ($width -le 0 -or $height -le 0) { exit 0 }
            $bitmap = New-Object System.Drawing.Bitmap($width, $height)
            $graphics = [System.Drawing.Graphics]::FromImage($bitmap)
            try {
                $graphics.CopyFromScreen($rect.Left, $rect.Top, 0, 0, $bitmap.Size)
                $bitmap.Save($env:SITE_AUDIT_SMOKE_PNG, [System.Drawing.Imaging.ImageFormat]::Png)
            } finally {
                $graphics.Dispose()
                $bitmap.Dispose()
            }
        """], env=env, timeout=8, check=True)
    except (OSError, subprocess.SubprocessError) as error:
        print(f"Could not capture WinUI diagnostics: {error}", file=sys.stderr)


def seed_winui_reports(executable, temporary, base):
    (Path(temporary) / "settings.json").write_text(json.dumps({"sites": {}}))
    root = Path(temporary) / "reports"
    for index in range(2):
        folder = root / f"smoke-{index}"
        folder.mkdir(parents=True)
        report = folder / "report.json"
        scan = subprocess.run([Path(executable).with_name("site-audit.exe"), base,
                               "--max-pages", "1", "--diagnose", "--json", report],
                              timeout=15, capture_output=True, text=True)
        if scan.returncode not in (0, 1) or not report.is_file():
            raise AssertionError(f"Could not generate the WinUI report fixture: {scan.stderr}")
        payload = json.loads(report.read_text(encoding="utf-8"))
        (folder / "scan.json").write_text(json.dumps({
            "target": payload["target"], "created": f"2026-01-01T00:00:0{index}Z",
            "started_ticks": index + 1, "findings": len(payload["findings"]),
        }), encoding="utf-8")


def winui_test(executable, temporary, base, *, interactions=False):
    env = dict(os.environ, SITE_AUDIT_DATA_DIR=temporary)
    env.pop("SITE_AUDIT_CLASSIC", None)
    env["SITE_AUDIT_WINUI_TEST"]="1"
    expected_title = "Site Audit report ready"
    if interactions or os.environ.get("SITE_AUDIT_UI_SMOKE"):
        env["SITE_AUDIT_WINUI_SMOKE_TARGET"] = base + "/slow.xml"
        expected_title = "Site Audit interactions ready"
    process=subprocess.Popen([executable], env=env)
    try:
        def ready():
            if process.poll() is not None:
                raise AssertionError(f"WinUI exited before render: {process.returncode:#x}")
            if find_window(None, "Site Audit interaction test failed"):
                raise AssertionError("WinUI interaction test failed")
            if find_window(None, "Site Audit report viewer unavailable"):
                raise AssertionError("WinUI could not display the shared HTML report")
            return find_window(None, expected_title)
        hwnd=until(ready, "WinUI did not reach " + expected_title, seconds=45)
        log = Path(temporary) / "winui.log"
        until(lambda: log.exists() and "site icon displayed" in log.read_text(errors="replace"),
              "WinUI did not display the fixture's declared site icon", seconds=12)
        post(hwnd, 0x0010, 0, 0)
        assert process.wait(timeout=10)==0
        profile = Path(temporary) / "report-browser"

        def remove_report_profile():
            try:
                shutil.rmtree(profile)
            except FileNotFoundError:
                return not profile.exists()
            except PermissionError:
                return False
            return True

        until(remove_report_profile, "WebView2 did not release its test profile", seconds=25)
    except Exception:
        save_winui_diagnostics(temporary, process.pid)
        raise
    finally:
        log = Path(temporary)/"winui.log"
        print("WinUI stages:", log.read_text(errors="replace") if log.exists() else "no startup log")
        if process.poll() is None:
            hwnd = next((find_window(None, title) for title in
                         ("Site Audit report ready", "Site Audit interaction test failed", "Site Audit")
                         if find_window(None, title)), None)
            if hwnd:
                post(hwnd, 0x0010, 0, 0)
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()


def desktop_test(executable, *, winui_only=False):
    server = ThreadingHTTPServer(("127.0.0.1", 0), Fixture)
    server.slow_requested = threading.Event()
    thread = threading.Thread(target=server.serve_forever)
    thread.start()
    base = f"http://127.0.0.1:{server.server_port}"
    try:
        with tempfile.TemporaryDirectory() as temporary:
            if winui_only:
                seed_winui_reports(executable, temporary, base)
                winui_test(executable, temporary, base, interactions=True)
                return
            reports = Path(temporary) / "reports"
            env = dict(os.environ, SITE_AUDIT_DATA_DIR=temporary, SITE_AUDIT_CLASSIC="1")
            def launch(*args):
                return subprocess.Popen([executable, *args], env=env)
            def window():
                return until(lambda: find_window("SiteAuditWindow", None), "The application window never appeared")

            project = Path(temporary) / "fixture.siteaudit"
            project.write_text(json.dumps({"url": base + "/"}))
            process = launch("--open", str(project))
            try:
                hwnd = window()
                edit = until(lambda: item(hwnd, 200), "URL control never appeared")
                until(lambda: label(edit) == base + "/", "Opening a project did not populate the URL")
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
                checkpoint = Path(temporary) / "interrupted-scan.json"
                assert not checkpoint.exists()
                post(hwnd, 0x0111, 201, 0)
                until(lambda: checkpoint.is_file() and label(scan) == "Cancel", "Recovery checkpoint missing")
                process.kill()
                process.wait(timeout=10)
                process = launch("--recover")
                hwnd = window()
                scan = item(hwnd, 201)
                until(lambda: label(scan) == "Cancel", "Interrupted scan did not restart")
                post(hwnd, 0x0111, 201, 0)
                until(lambda: label(scan) == "Scan" and not checkpoint.exists(), "Recovery cancellation did not settle")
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
                winui_test(executable, temporary, base)
    finally:
        server.shutdown()
        server.server_close()
        thread.join()


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--winui-only", action="store_true", help="Run the WinUI fixture without the classic shell suite")
    args = parser.parse_args()
    desktop_test(str(args.executable.resolve()), winui_only=args.winui_only)
