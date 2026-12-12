#!/usr/bin/env python3
"""Bundle the Mach-O dylib closure and leave OS libraries to dyld."""
import re
import shutil
import subprocess
import sys
from pathlib import Path

engine, frameworks = map(Path, sys.argv[1:])
frameworks.mkdir(parents=True, exist_ok=True)
originals = {engine.name: engine.resolve()}
packaged = {engine.name: engine}


def capture(*args):
    return subprocess.check_output(args, text=True)


def system(path):
    return path.startswith(("/usr/lib/", "/System/Library/"))


def runpaths(binary):
    return re.findall(r"^\s*path (.+?) \(offset \d+\)$", capture("otool", "-l", binary), re.M)


def expand(reference, original):
    return Path(reference.replace("@loader_path", str(original.parent))
                .replace("@executable_path", str(engine.parent)))


def resolve(dep, original):
    if dep.startswith("@rpath/"):
        tail = dep.removeprefix("@rpath/")
        for source in (original, engine):
            for entry in runpaths(source):
                candidate = expand(entry, source) / tail
                if candidate.is_file():
                    return candidate
        raise RuntimeError(f"Unresolved dependency {dep} in {original}")
    candidate = expand(dep, original)
    if not candidate.is_file():
        raise RuntimeError(f"Missing dependency {dep} in {original}")
    return candidate


queue = [engine.name]
while queue:
    name = queue.pop()
    binary, original = packaged[name], originals[name]
    dependencies = capture("otool", "-L", str(original)).splitlines()[1:]
    identity = None
    if name != engine.name:
        lines = capture("otool", "-D", str(original)).splitlines()
        identity = lines[1].strip() if len(lines) > 1 else None
    for line in dependencies:
        dep = line.strip().rsplit(" (compatibility version ", 1)[0]
        if dep == identity or system(dep):
            continue
        path = resolve(dep, original)
        if system(str(path)):
            subprocess.run(["install_name_tool", "-change", dep, str(path), str(binary)], check=True)
            continue
        leaf = path.name
        canonical = path.resolve()
        if leaf in originals and originals[leaf] != canonical:
            raise RuntimeError(f"Conflicting dylib names for {leaf}")
        if leaf not in originals:
            originals[leaf] = canonical
            packaged[leaf] = frameworks / leaf
            shutil.copyfile(canonical, packaged[leaf])
            packaged[leaf].chmod(0o755)
            subprocess.run(["install_name_tool", "-id", "@loader_path/" + leaf, str(packaged[leaf])], check=True)
            queue.append(leaf)
            # Homebrew packages install license files near their cellar root.
            notices = frameworks.parent / "Resources" / "Dependency Notices"
            for notice in canonical.parent.parent.glob("*"):
                if notice.is_file() and notice.name.upper().startswith(("LICENSE", "COPYING", "NOTICE")):
                    notices.mkdir(parents=True, exist_ok=True)
                    shutil.copyfile(notice, notices / (leaf + "-" + notice.name))
        prefix = "@loader_path/../Frameworks/" if binary == engine else "@loader_path/"
        if dep != prefix + leaf:
            subprocess.run(["install_name_tool", "-change", dep, prefix + leaf, str(binary)], check=True)
