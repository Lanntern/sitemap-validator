#!/usr/bin/env python3
"""Compute the effective deployment target for every Mach-O in the bundle."""
import re
import subprocess
import sys
from pathlib import Path


def version(value):
    return tuple(map(int, value.split(".")))


def deployment_versions(load_commands):
    for command in re.split(r"^Load command \d+\s*$", load_commands, flags=re.M):
        kind = re.search(r"^\s*cmd\s+(\S+)$", command, re.M)
        if kind is None:
            continue
        if kind[1] == "LC_BUILD_VERSION":
            platform = re.search(r"^\s*platform\s+(\S+)$", command, re.M)
            if platform is None or platform[1].lower() not in {"1", "macos"}:
                continue
            field = "minos"
        elif kind[1] == "LC_VERSION_MIN_MACOSX":
            field = "version"
        else:
            continue
        minimum = re.search(rf"^\s*{field}\s+(\d+(?:\.\d+)+)$", command, re.M)
        if minimum:
            yield version(minimum[1])


def main():
    versions = [(14, 0)]
    for binary in map(Path, sys.argv[1:]):
        load_commands = subprocess.check_output(["otool", "-l", binary], text=True)
        targets = list(deployment_versions(load_commands))
        if not targets:
            raise SystemExit(f"No macOS deployment target found in {binary}")
        versions.extend(targets)
    minimum = max(versions)
    host = subprocess.check_output(["sw_vers", "-productVersion"], text=True).strip()
    if minimum > version(host):
        raise SystemExit(f"Bundle targets {'.'.join(map(str, minimum))} but this Mac runs {host}")
    print(".".join(map(str, minimum)))


if __name__ == "__main__":
    main()
