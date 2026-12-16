"""Verify the ZIP, signed staged activation, and rollback through the launcher."""
import base64
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import threading
import zipfile
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from test_desktop_windows import find_window, post, until

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "desktop"))
from release import package

# RFC 8032 test vector. This key is accepted only by the CMake test launcher.
KEY = """-----BEGIN PRIVATE KEY-----
MC4CAQAwBQYDK2VwBCIEIJ1hsZ3v/VpguoRK9JLsLMREScVpezJpGXA7rAMcrn9g
-----END PRIVATE KEY-----
"""
PUBLIC_KEY = "11qYAYKxCrfVS/7TyWQHOg7hcvPapiMlrwIaaPcHURo="


class UpdateFeed(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        if self.path == "/windows-x64.channel" and getattr(self.server, "channel", None):
            self.server.requests.append(("channel", self.path))
            self.send_response(200)
            self.send_header("Content-Length", str(len(self.server.channel)))
            self.end_headers()
            self.wfile.write(self.server.channel)
            return
        route, name = self.path.rsplit("/", 1)
        version = self.server.latest if route == "/latest/download" else route.removeprefix("/download/v")
        if version not in self.server.packages or Path(name).name != name or not name:
            self.send_error(404)
            return
        path = self.server.packages[version] / name
        if not path.is_file():
            self.send_error(404)
            return
        self.server.requests.append((version, name))
        self.send_response(200)
        self.send_header("Content-Length", str(path.stat().st_size))
        self.end_headers()
        with path.open("rb") as stream:
            shutil.copyfileobj(stream, self.wfile)


def test_update(build, test_launcher, work, feed):
    os.environ.update(SPARKLE_PRIVATE_KEY=KEY, SITE_AUDIT_SPARKLE_PUBLIC_KEY=PUBLIC_KEY)
    extracted = work / "installed"
    output = work / "package"
    output.mkdir()
    package(build, output, "0.0.1")
    with zipfile.ZipFile(output / "Site-Audit-Windows-x64.zip") as archive:
        archive.extractall(extracted)
    assert (extracted / "Microsoft.WindowsAppRuntime.Bootstrap.dll").is_file()
    assert (extracted / "resources.pri").is_file()

    def launch(filename,*args):
        return subprocess.Popen([extracted / filename,*args], env=env)

    def close_window():
        hwnd = until(lambda: find_window(None, "Site Audit"), "Packaged WinUI window never started", seconds=35)
        post(hwnd, 0x0010, 0, 0)
        until(lambda: not find_window(None, "Site Audit"), "Packaged window did not close")

    data = work / "data"
    env = dict(os.environ, SITE_AUDIT_DATA_DIR=str(data), SITE_AUDIT_WINUI_TEST="1")
    env.pop("SITE_AUDIT_CLASSIC", None)
    (extracted / "disable-updates").touch()
    normal = launch("Site Audit.exe")
    close_window()
    assert normal.wait(timeout=10) == 0

    shutil.copyfile(test_launcher, extracted / "Site Audit.exe")
    updates = extracted / "updates"
    (extracted / "disable-updates").unlink()
    env["SITE_AUDIT_UPDATE_TEST_PORT"] = str(feed.server_port)
    healthy = updates / "v0.0.1"
    broken_source = work / "broken-source"
    shutil.copytree(build, broken_source)
    shutil.copyfile(broken_source / "site-audit.exe", broken_source / "site-audit-desktop.exe")
    broken_output = work / "bad-package"
    broken_output.mkdir()
    axe=broken_source / "axe.min.js"
    original=axe.read_bytes()
    axe.write_bytes(original[:32768]+b"delta fixture insertion"+original[32768:])
    package(broken_source,broken_output,"0.0.2",(output / "Site-Audit-Windows-x64.zip",))
    # Leave the broken executable without a delta to exercise the per-file fallback.
    for patch in broken_output.glob("win-delta-1-*.patch"):
        patch.unlink()
    delta_name="win-delta-2-"+hashlib.sha256(original).hexdigest()+".patch"
    assert (broken_output / delta_name).stat().st_size < len(original)
    broken = updates / "v0.0.2"
    feed.packages = {"0.0.1": output, "0.0.2": broken_output}
    feed.requests = []
    feed.latest = "0.0.1"

    first = launch("Site Audit.exe")
    close_window()
    assert first.wait(timeout=15) == 0
    assert (healthy / "resources.pri").is_file(), "Signed release was not staged"
    assert not (healthy / "startup-ok").exists(), "A staged release started in the same launch"
    assert len(feed.requests) == 2, "Unchanged payload files should be reused"

    feed.latest = "0.0.2"
    second = launch("Site Audit.exe")
    until(lambda: (healthy / "startup-ok").is_file(), "Earlier signed version did not start")
    close_window()
    assert second.wait(timeout=15) == 0
    assert (broken / "windows-x64.txt").is_file(), "Second release was not staged"
    assert ("0.0.2","site-audit-desktop.exe") in feed.requests
    assert ("0.0.2",delta_name) in feed.requests and ("0.0.2","axe.min.js") not in feed.requests
    assert (broken / "axe.min.js").read_bytes() == axe.read_bytes()

    third = launch("Site Audit.exe")
    until(lambda: (broken / "startup-failed").is_file(), "Signed broken desktop did not trigger rollback")
    close_window()
    assert third.wait(timeout=15) == 0
    events = (data / "winui.log").read_text().splitlines()
    assert events.count("activated") == 4, events

    # An all-users install is read-only to the updater. Manual checks still work
    # when background downloads are switched off.
    managed = work / "all-users"
    shutil.copytree(build,managed)
    shutil.copyfile(test_launcher,managed / "Site Audit.exe")
    runtime = managed / "Runtime"
    runtime.mkdir()
    for path in managed.iterdir():
        if path.is_file() and path.name != "Site Audit.exe":
            filename = {"site-audit.exe": "Site Audit CLI.exe",
                        "site-audit-desktop.exe": "Site Audit Desktop.exe"}.get(path.name,path.name)
            path.rename(runtime / filename)
    (managed / "installed-mode.txt").touch()
    managed_data = work / "managed-data"
    managed_data.mkdir()
    (managed_data / "settings.json").write_text(json.dumps({"desktop":{"automatic_updates":False}}))
    env["SITE_AUDIT_DATA_DIR"] = str(managed_data)
    feed.latest = "0.0.1"
    before = len(feed.requests)
    managed_process = subprocess.Popen([managed / "Site Audit.exe"],env=env)
    close_window()
    assert managed_process.wait(timeout=10) == 0
    assert len(feed.requests) == before
    feed.channel = (base64.b64encode((output / "windows-x64.txt.sig").read_bytes()) + b"\n"
                    + (output / "windows-x64.txt").read_bytes())
    # A Windows-only release may be newer than the combined GitHub release.
    feed.latest = "unavailable"
    subprocess.run([managed / "Site Audit.exe","--check-updates"],env=env,timeout=20,check=True)
    assert feed.requests[before:] == [("channel", "/windows-x64.channel")], "Renamed installed files should be reused"
    staged = managed_data / "installed-updates" / "v0.0.1"
    installed_resources = runtime / "resources.pri"
    staged_resources = staged / "resources.pri"
    assert staged_resources.read_bytes() == installed_resources.read_bytes()
    assert not os.path.samefile(staged_resources, installed_resources)
    assert not (managed / "updates").exists()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder, ThreadingHTTPServer(("127.0.0.1", 0), UpdateFeed) as feed:
        worker = threading.Thread(target=feed.serve_forever)
        worker.start()
        try:
            test_update(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(folder), feed)
        finally:
            feed.shutdown()
            worker.join()
