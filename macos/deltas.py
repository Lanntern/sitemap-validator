"""Build and verify Sparkle deltas without granting the packaging job a signing key."""
import base64
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
from xml.etree import ElementTree as XML
from zipfile import ZipFile

from release import BUNDLE, NAMESPACE, REPOSITORY, build_number

ARCHIVE = "Site-Audit-macOS-arm64.zip"
FEED = "appcast-arm64.xml"
SPARKLE = "{" + NAMESPACE + "}"
APP = Path(BUNDLE).parts[0]


def github(*args):
    return subprocess.check_output(["gh", "release", *args, "--repo", os.environ["GITHUB_REPOSITORY"]], text=True)


def versioned_releases(current):
    releases = json.loads(github("list", "--limit", "10", "--json", "tagName,isDraft,isPrerelease"))
    earlier = []
    for release in releases:
        tag = release["tagName"]
        if release["isDraft"] or release["isPrerelease"] or not re.fullmatch(r"v\d+\.\d+\.\d+", tag):
            continue
        number = int(build_number(tag[1:]))
        if number < int(current):
            earlier.append((number, tag))
    return [tag for _, tag in sorted(earlier, reverse=True)]


def info(archive):
    with ZipFile(archive) as package:
        return plistlib.loads(package.read(BUNDLE))


def unpack(archive, directory):
    subprocess.run(["ditto", "-x", "-k", archive, directory], check=True)
    app = directory / APP
    subprocess.run(["codesign", "--verify", "--deep", "--strict", app], check=True)
    return app


def verify_baseline(directory, tag, key):
    archive = directory / ARCHIVE
    root = XML.parse(directory / FEED)
    enclosures = root.findall("./channel/item/enclosure")
    expected = f"{REPOSITORY}/releases/download/{tag}/{ARCHIVE}"
    candidates = [item for item in enclosures if item.get("url") == expected]
    if len(candidates) != 1:
        raise ValueError(f"{tag} has no unambiguous signed archive")
    enclosure = candidates[0]
    if enclosure.get("length") != str(archive.stat().st_size):
        raise ValueError(f"{tag} archive size differs from its feed")
    signature = directory / "signature"
    signature.write_bytes(base64.b64decode(enclosure.attrib[SPARKLE + "edSignature"], validate=True))
    public_key = directory / "public.der"
    public_key.write_bytes(bytes.fromhex("302a300506032b6570032100") + base64.b64decode(key, validate=True))
    openssl = os.environ.get("OPENSSL", "openssl")
    subprocess.run([openssl, "pkeyutl", "-verify", "-rawin", "-pubin", "-keyform", "DER", "-inkey", public_key,
                    "-in", archive, "-sigfile", signature], check=True)
    metadata = info(archive)
    if metadata.get("SUPublicEDKey") != key or metadata["CFBundleVersion"] != build_number(tag[1:]):
        raise ValueError(f"{tag} archive was not built for this signed update channel")
    return archive


def manifest(app):
    files = {}
    for path in sorted(app.rglob("*")):
        if path.is_symlink():
            contents = ("symlink", os.readlink(path))
        elif path.is_dir():
            contents = ("directory",)
        else:
            with path.open("rb") as stream:
                contents = ("file", hashlib.file_digest(stream, "sha256").hexdigest())
        mode = path.lstat().st_mode & 0o777
        files[str(path.relative_to(app))] = (mode, contents)
    return files


def round_trip(tool, before, after, patch, restored):
    subprocess.run([tool, "create", "--version=4", before, after, patch], check=True)
    subprocess.run([tool, "apply", before, restored, patch], check=True)
    subprocess.run(["codesign", "--verify", "--deep", "--strict", restored], check=True)
    if manifest(restored) != manifest(after):
        raise ValueError("Applied delta does not reproduce the packaged application")


def smoke(tool, after, directory):
    before = directory / "delta-smoke-original.app"
    subprocess.run(["ditto", after, before], check=True)
    (before / "Contents" / "Resources" / "Delta Smoke.txt").write_text("Temporary baseline only.\n")
    subprocess.run(["codesign", "--force", "--sign", "-", before], check=True)
    patch = directory / "delta-smoke.delta"
    round_trip(tool, before, after, patch, directory / "delta-smoke-restored.app")
    print(f"Delta smoke test passed ({patch.stat().st_size} patch bytes).", flush=True)


def main(archive, tool, destination):
    current = info(archive)
    key = current["SUPublicEDKey"]
    build = current["CFBundleVersion"]
    with tempfile.TemporaryDirectory() as temp:
        directory = Path(temp)
        after = unpack(archive, directory / "current")
        count = 0
        for tag in versioned_releases(build):
            names = json.loads(github("view", tag, "--json", "assets"))
            if FEED not in {row["name"] for row in names["assets"]}:
                continue
            base = directory / tag
            base.mkdir()
            github("download", tag, "--dir", str(base), "--pattern", ARCHIVE, "--pattern", FEED)
            before = unpack(verify_baseline(base, tag, key), base / "original")
            patch = base / f"Site-Audit-arm64-{build_number(tag[1:])}-to-{build}.delta"
            round_trip(tool, before, after, patch, base / "restored.app")
            if patch.stat().st_size < archive.stat().st_size:
                shutil.move(patch, destination / patch.name)
                print(f"Verified delta from {tag} ({(destination / patch.name).stat().st_size} bytes).", flush=True)
            else:
                print(f"Using full archive from {tag}; its delta would be larger.")
            count += 1
            if count == 3:
                break
        if not count:
            smoke(tool, after, directory)


if __name__ == "__main__":
    main(*(Path(part).resolve() for part in sys.argv[1:]))
