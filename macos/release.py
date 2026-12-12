"""Configure the signed update channel and generate its GitHub Release appcast."""
import base64
import os
from pathlib import Path
import plistlib
import re
import subprocess
import sys
import tempfile
from urllib.parse import urlsplit
from xml.etree import ElementTree as XML
from zipfile import ZipFile

NAMESPACE = "http://www.andymatuschak.org/xml-namespaces/sparkle"
REPOSITORY = "https://github.com/Lanntern/sitemap-validator"
BUNDLE = "Site Audit.app/Contents/Info.plist"


def configure(plist):
    url = os.environ.get("SITE_AUDIT_SPARKLE_FEED", "")
    key = os.environ.get("SITE_AUDIT_SPARKLE_PUBLIC_KEY", "")
    parts = urlsplit(url)
    if parts.scheme != "https" or not parts.hostname or parts.username or parts.password:
        raise SystemExit("Use an HTTPS update feed URL")
    if len(base64.b64decode(key, validate=True)) != 32:
        raise SystemExit("Provide a 32-byte Ed25519 update public key")
    data = plistlib.loads(plist.read_bytes())
    data.update(SUFeedURL=url, SUPublicEDKey=key, SUEnableAutomaticChecks=True, SUAutomaticallyUpdate=True,
                SUVerifyUpdateBeforeExtraction=True, SUAllowsKeyRotationBeforeExtraction=False)
    plist.write_bytes(plistlib.dumps(data))


def build_number(version):
    if not re.fullmatch(r"(?:0|[1-9][0-9]{0,2})(?:\.(?:0|[1-9][0-9]{0,2})){2}", version):
        raise SystemExit("Expected a three-part numeric release version")
    major, minor, patch = map(int, version.split("."))
    return str(major * 1_000_000 + minor * 1_000 + patch)


def set_version(plist, version):
    data = plistlib.loads(plist.read_bytes())
    data.update(CFBundleShortVersionString=version, CFBundleVersion=build_number(version))
    plist.write_bytes(plistlib.dumps(data))


def appcast(archive, feed, version, patches=()):
    build = build_number(version)
    with ZipFile(archive) as package:
        info = plistlib.loads(package.read(BUNDLE))
    if info["CFBundleShortVersionString"] != version or info["CFBundleVersion"] != build:
        raise SystemExit("The release tag and archive version differ")
    with tempfile.TemporaryDirectory() as work:
        key = Path(work) / "key.pem"
        key.touch(mode=0o600)
        key.write_text(os.environ["SPARKLE_PRIVATE_KEY"].rstrip() + "\n")
        openssl = os.environ.get("OPENSSL", "openssl")
        public_der = subprocess.check_output([openssl, "pkey", "-in", key, "-pubout", "-outform", "DER"])
        expected_der = bytes.fromhex("302a300506032b6570032100") + base64.b64decode(info["SUPublicEDKey"], validate=True)
        if public_der != expected_der:
            raise SystemExit("Signing key does not match the key embedded in the application")
        def sign(path):
            raw = subprocess.check_output([openssl, "pkeyutl", "-sign", "-rawin", "-inkey", key, "-in", path])
            return base64.b64encode(raw).decode("ascii")

        signature = sign(archive)
        deltas = []
        for patch in patches:
            match = re.fullmatch(r"Site-Audit-arm64-(\d+)-to-(\d+)\.delta", patch.name)
            if not match or match[2] != build or int(match[1]) >= int(build):
                raise SystemExit(f"Unexpected delta filename: {patch.name}")
            if not 0 < patch.stat().st_size < archive.stat().st_size:
                raise SystemExit(f"Delta is empty or no smaller than the full archive: {patch.name}")
            deltas.append((match[1], patch, sign(patch)))
        if len({old for old, _, _ in deltas}) != len(deltas):
            raise SystemExit("More than one delta targets the same installed build")

    XML.register_namespace("sparkle", NAMESPACE)
    sparkle = "{" + NAMESPACE + "}"
    root = XML.Element("rss", {"version": "2.0"})
    channel = XML.SubElement(root, "channel")
    XML.SubElement(channel, "title").text = "Site Audit"
    item = XML.SubElement(channel, "item")
    XML.SubElement(item, "title").text = "Site Audit " + version
    XML.SubElement(item, sparkle + "version").text = build
    XML.SubElement(item, sparkle + "shortVersionString").text = version
    XML.SubElement(item, sparkle + "minimumSystemVersion").text = info["LSMinimumSystemVersion"]
    if archive.name == "Site-Audit-macOS-arm64.zip":
        XML.SubElement(item, sparkle + "hardwareRequirements").text = "arm64"
    XML.SubElement(item, "enclosure", {
        "url": f"{REPOSITORY}/releases/download/v{version}/{archive.name}",
        "length": str(archive.stat().st_size),
        "type": "application/octet-stream",
        sparkle + "edSignature": signature,
    })
    if deltas:
        parent = XML.SubElement(item, sparkle + "deltas")
        for old, patch, signed in sorted(deltas, key=lambda row: int(row[0]), reverse=True):
            XML.SubElement(parent, "enclosure", {
                "url": f"{REPOSITORY}/releases/download/v{version}/{patch.name}",
                "length": str(patch.stat().st_size),
                "type": "application/octet-stream",
                sparkle + "deltaFrom": old,
                sparkle + "edSignature": signed,
            })
    XML.ElementTree(root).write(feed, encoding="utf-8", xml_declaration=True)


if __name__ == "__main__":
    match sys.argv[1:]:
        case ["configure", plist]:
            configure(Path(plist))
        case ["version", plist, version]:
            set_version(Path(plist), version)
        case ["appcast", archive, feed, version, *patches]:
            appcast(Path(archive), Path(feed), version, tuple(map(Path, patches)))
        case _:
            raise SystemExit("Expected configure PLIST, version PLIST VERSION, or appcast ARCHIVE FEED VERSION")
