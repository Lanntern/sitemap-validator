"""Extract the pinned axe-core script and notices without needing Node.js."""
import base64
import hashlib
import io
import os
from pathlib import Path
import sys
import tarfile
import urllib.request

VERSION = "4.12.1"
SCRIPT_SHA256 = "ZqiqqVqLBEp/10pUNYc78E/2WhynVWfJIbdQl0IIWhQ="
LIMIT = 4 * 1024 * 1024


def main(destination):
    source = os.environ.get("SITE_AUDIT_AXE_ARCHIVE")
    if source:
        with open(source, "rb") as package:
            data = package.read(LIMIT + 1)
    else:
        address = f"https://registry.npmjs.org/axe-core/-/axe-core-{VERSION}.tgz"
        with urllib.request.urlopen(address, timeout=30) as package:
            data = package.read(LIMIT + 1)
    if len(data) > LIMIT:
        raise SystemExit("axe-core package exceeds size limit")
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as archive:
        def read(name, limit):
            member = archive.getmember("package/" + name)
            if not member.isfile() or not 0 < member.size <= limit:
                raise SystemExit("Invalid axe-core package member " + name)
            return archive.extractfile(member).read()
        script = read("axe.min.js", LIMIT)
        if base64.b64encode(hashlib.sha256(script).digest()).decode() != SCRIPT_SHA256:
            raise SystemExit("axe-core script integrity mismatch")
        destination.mkdir(parents=True, exist_ok=True)
        for notice in ("LICENSE", "LICENSE-3RD-PARTY.txt"):
            try:
                contents = read(notice, 256 * 1024)
            except KeyError:
                if notice == "LICENSE":
                    raise
                continue
            (destination / ("axe-" + notice)).write_bytes(contents)
        (destination / "axe-SOURCE.txt").write_text(
            f"axe-core {VERSION} is distributed under the Mozilla Public License 2.0.\n"
            f"Source: https://github.com/dequelabs/axe-core/tree/v{VERSION}\n",
            encoding="utf-8",
        )
        (destination / "axe.min.js").write_bytes(script)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
