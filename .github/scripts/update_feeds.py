"""Advance the public update feeds after their immutable release assets are live."""
import base64
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from xml.etree import ElementTree

BRANCH = "update-feeds"
WINDOWS = "windows-x64.channel"
MACOS = "appcast-arm64.xml"


def api(path, method="GET", data=None, *, optional=False):
    repo = os.environ["GITHUB_REPOSITORY"]
    args = ["gh", "api", "--method", method, f"repos/{repo}/{path}"]
    if data is not None:
        args += ["--input", "-"]
    result = subprocess.run(args, input=json.dumps(data) if data is not None else None,
                            capture_output=True, text=True)
    if result.returncode:
        if optional and "HTTP 404" in result.stderr:
            return None
        raise RuntimeError(result.stderr.strip() or f"GitHub API failed for {path}")
    return json.loads(result.stdout)


def version(value):
    if not re.fullmatch(r"\d{1,6}\.\d{1,6}\.\d{1,6}", value):
        raise ValueError(f"Invalid feed version: {value!r}")
    return tuple(map(int, value.split(".")))


def feed_version(name, payload):
    if name == WINDOWS:
        _, manifest = payload.split(b"\n", 1)
        title, number = manifest.splitlines()[0].decode("ascii").split()
        if title != "site-audit-windows-x64-v1":
            raise ValueError("Invalid Windows manifest")
    else:
        number = ElementTree.fromstring(payload).findtext(
            "./channel/item/{http://www.andymatuschak.org/xml-namespaces/sparkle}shortVersionString"
        )
    return version(number or "")


def current_feed(name, parent=None):
    ref = parent or BRANCH
    entry = api(f"contents/{name}?ref={ref}", optional=True)
    return base64.b64decode(entry["content"]) if entry else None


def source_payloads(platform, directory):
    payloads = {}
    if platform in ("both", "windows"):
        manifest = (directory / "windows-x64.txt").read_bytes()
        signature = (directory / "windows-x64.txt.sig").read_bytes()
        if len(signature) != 64:
            raise ValueError("Invalid Windows manifest signature length")
        payloads[WINDOWS] = base64.b64encode(signature) + b"\n" + manifest
    if platform in ("both", "macos"):
        payloads[MACOS] = (directory / MACOS).read_bytes()
    return payloads


def publish(platform, number, directory):
    payloads = source_payloads(platform, directory)
    expected = version(number)
    ref = api(f"git/ref/heads/{BRANCH}", optional=True)
    parent = ref["object"]["sha"] if ref else os.environ["GITHUB_SHA"]
    tree = api(f"git/commits/{parent}")["tree"]["sha"]
    edits = []
    for name, payload in payloads.items():
        if feed_version(name, payload) != expected:
            raise ValueError(f"{name} does not match release {number}")
        old = current_feed(name, parent) if ref else None
        if old is not None:
            if old == payload:
                continue
            if feed_version(name, old) >= expected:
                raise ValueError(f"{name} already points to this version or a newer release")
        blob = api("git/blobs", "POST", {"content": base64.b64encode(payload).decode(), "encoding": "base64"})
        edits.append({"path": name, "mode": "100644", "type": "blob", "sha": blob["sha"]})
    if not edits:
        return
    updated = api("git/trees", "POST", {"base_tree": tree, "tree": edits})
    commit = api("git/commits", "POST", {"message": f"Advance Site Audit {platform} feed to {number}",
                                       "tree": updated["sha"], "parents": [parent]})
    if ref:
        api(f"git/refs/heads/{BRANCH}", "PATCH", {"sha": commit["sha"], "force": False})
    else:
        api("git/refs", "POST", {"ref": f"refs/heads/{BRANCH}", "sha": commit["sha"]})


def preflight(platform, number):
    expected = version(number)
    feeds = {name: current_feed(name) for name in (WINDOWS, MACOS)}
    if platform != "both" and any(feed is None for feed in feeds.values()):
        raise ValueError("Publish a combined migration release before publishing an individual platform")
    for name in feeds if platform == "both" else (WINDOWS if platform == "windows" else MACOS,):
        if feeds[name] is not None and feed_version(name, feeds[name]) > expected:
            raise ValueError(f"{name} already points to a newer release")


if __name__ == "__main__":
    match sys.argv[1:]:
        case ["preflight", platform, number] if platform in ("both", "windows", "macos"):
            preflight(platform, number)
        case ["publish", platform, number, directory] if platform in ("both", "windows", "macos"):
            publish(platform, number, Path(directory))
        case _:
            raise SystemExit("Expected preflight PLATFORM VERSION or publish PLATFORM VERSION DIRECTORY")
