"""Verify the ZIP, signed staged activation, and rollback through the launcher."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import zipfile

from test_desktop_windows import find_window, post, until

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "desktop"))
from release import package

# RFC 8032 test vector. This key is accepted only by the CMake test launcher.
KEY = """-----BEGIN PRIVATE KEY-----
MC4CAQAwBQYDK2VwBCIEIJ1hsZ3v/VpguoRK9JLsLMREScVpezJpGXA7rAMcrn9g
-----END PRIVATE KEY-----
"""
PUBLIC_KEY = "11qYAYKxCrfVS/7TyWQHOg7hcvPapiMlrwIaaPcHURo="


def test_update(build, test_launcher, work):
    os.environ.update(SPARKLE_PRIVATE_KEY=KEY, SITE_AUDIT_SPARKLE_PUBLIC_KEY=PUBLIC_KEY)
    extracted = work / "installed"
    output = work / "package"
    output.mkdir()
    package(build, output, "0.0.1")
    with zipfile.ZipFile(output / "Site-Audit-Windows-x64.zip") as archive:
        archive.extractall(extracted)
    assert (extracted / "Microsoft.WindowsAppRuntime.Bootstrap.dll").is_file()
    assert (extracted / "resources.pri").is_file()

    def launch(filename):
        return subprocess.Popen([extracted / filename], env=env)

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
    updates.mkdir()
    healthy = updates / "v0.0.1"
    output.rename(healthy)
    broken_source = work / "broken-source"
    shutil.copytree(build, broken_source)
    shutil.copyfile(broken_source / "site-audit.exe", broken_source / "site-audit-desktop.exe")
    broken = updates / "v0.0.2"
    broken.mkdir()
    package(broken_source, broken, "0.0.2")

    first = launch("Site Audit.exe")
    until(lambda: (broken / "startup-failed").is_file(), "Signed broken desktop did not trigger rollback")
    until(lambda: (healthy / "startup-ok").is_file(), "Earlier signed version did not start")
    close_window()
    assert first.wait(timeout=10) == 0
    second = launch("Site Audit.exe")
    close_window()
    assert second.wait(timeout=10) == 0


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        test_update(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(folder))
