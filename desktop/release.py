"""Package the portable Windows build and sign its fixed list of updatable files."""
import base64
import hashlib
import os
from pathlib import Path
import re
import subprocess
import tempfile
import zipfile
from delta import make_patches


def package(source, output, version, previous=()):
    if not re.fullmatch(r"[0-9]{1,6}\.[0-9]{1,6}\.[0-9]{1,6}", version):
        raise ValueError("Invalid version")
    names = ("site-audit.exe", "site-audit-desktop.exe", "axe.min.js", "axe-LICENSE", "axe-SOURCE.txt", "Microsoft.WindowsAppRuntime.Bootstrap.dll","resources.pri")
    lines = ["site-audit-windows-x64-v1 " + version]
    with zipfile.ZipFile(output / "Site-Audit-Windows-x64.zip", "w", zipfile.ZIP_DEFLATED) as archive:
        archive.write(source / "Site Audit.exe", "Site Audit.exe")
        for name in names:
            data = (source / name).read_bytes()
            if not 0 < len(data) <= 64 * 1024 * 1024:
                raise ValueError(name)
            lines.append(name + " " + hashlib.sha256(data).hexdigest())
            (output / name).write_bytes(data)
            archive.writestr(name, data)
        notice = source / "axe-LICENSE-3RD-PARTY.txt"
        if notice.exists():
            archive.write(notice, notice.name)
    make_patches(names,source,output,previous)
    manifest = output / "windows-x64.txt"
    manifest.write_bytes(("\n".join(lines)+"\n").encode("ascii"))
    with tempfile.TemporaryDirectory() as work:
        key = Path(work) / "key.pem"
        key.touch(mode=0o600)
        key.write_text(os.environ["SPARKLE_PRIVATE_KEY"].rstrip()+"\n")
        public = subprocess.check_output(["openssl","pkey","-in",key,"-pubout","-outform","DER"])
        if public != bytes.fromhex("302a300506032b6570032100")+base64.b64decode(os.environ["SITE_AUDIT_SPARKLE_PUBLIC_KEY"],validate=True):
            raise ValueError("Windows update signing key mismatch")
        subprocess.run(["openssl","pkeyutl","-sign","-rawin","-inkey",key,"-in",manifest,
                        "-out",output/"windows-x64.txt.sig"],check=True)


if __name__ == "__main__":
    import sys
    package(Path("windows"),Path("dist"),os.environ["VERSION"],sys.argv[1:])
