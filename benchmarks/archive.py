#!/usr/bin/env python3
"""Measure scan-history disk use and cold, repeated, and export costs."""

import argparse
from hashlib import file_digest
import json
from pathlib import Path
import shutil
import statistics
import subprocess
import sys
import tempfile

from workloads import MEASURE


def measure(*command):
    result = subprocess.run([sys.executable, "-Ic", MEASURE, *map(str, command)],
                            capture_output=True, timeout=600)
    if result.returncode:
        raise RuntimeError(f"{command}: {result.stderr.decode(errors='replace')}")
    return json.loads(result.stdout)


def usage(*folders):
    seen = set()
    logical = allocated = 0
    for folder in folders:
        for path in folder.rglob("*"):
            if not path.is_file():
                continue
            stat = path.stat()
            key = stat.st_dev, stat.st_ino
            if key not in seen:
                seen.add(key)
                logical += stat.st_size
                allocated += stat.st_blocks * 512
    return {"logical_bytes": logical, "allocated_bytes": allocated, "unique_files": len(seen)}


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def bench(binary, sample, expected_digest):
    with tempfile.TemporaryDirectory() as scratch:
        root = Path(scratch)
        first, second = root / "first", root / "second"
        manifest, restored = root / "summary.json", root / "restored.json"
        manifest.write_text('{"target":"https://example.invalid/"}', encoding="utf-8")
        for folder in (first, second):
            folder.mkdir()
            shutil.copyfile(sample, folder / "report.json")
        cold = measure(binary, "archive", "seal", first, manifest)
        first_disk = usage(first)
        warm = measure(binary, "archive", "seal", second, manifest, first)
        repeated_disk = usage(first, second)
        export = measure(binary, "archive", "restore", second, restored)
        if digest(restored) != expected_digest:
            raise RuntimeError(f"{binary} did not restore the original report bytes")
        return {"seal": {**cold, **first_disk},
                "reseal": {**warm, **{k: repeated_disk[k] - v for k, v in first_disk.items()}},
                "restore": export}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", required=True, type=Path)
    parser.add_argument("--after", required=True, type=Path)
    parser.add_argument("--report", required=True, type=Path)
    parser.add_argument("--repeats", type=int, default=5)
    args = parser.parse_args()
    if args.repeats < 1:
        parser.error("Use positive repetitions")
    binaries = {"before": args.before.resolve(), "after": args.after.resolve()}
    expected_digest = digest(args.report)
    samples = {label: [] for label in binaries}
    for trial in range(args.repeats):
        for label in (list(binaries) if trial % 2 == 0 else reversed(binaries)):
            samples[label].append(bench(binaries[label], args.report, expected_digest))
    output = {"report_bytes": args.report.stat().st_size, "report_sha256": expected_digest}
    for label, series in samples.items():
        output[label] = {phase: {key: statistics.median(sample[phase][key] for sample in series)
                                 for key in series[0][phase]}
                         for phase in series[0]}
    print(json.dumps(output, indent=2))


if __name__ == "__main__":
    main()
