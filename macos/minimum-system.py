#!/usr/bin/env python3
"""Compute the effective deployment target for every Mach-O in the bundle."""
import re
import subprocess
import sys
from pathlib import Path

versions = [(14, 0)]
for binary in (Path(value) for value in sys.argv[1:]):
    load_commands = subprocess.check_output(["otool", "-l", binary], text=True)
    for result in re.findall(r"^\s+(?:minos|version) (\d+(?:\.\d+)+)$", load_commands, re.M):
        # LC_VERSION_MIN_MACOSX spells this field "version"; dylib versions
        # are labeled "current version" and do not match the expression.
        versions.append(tuple(map(int, result.split("."))))
print(".".join(map(str, max(versions))))
