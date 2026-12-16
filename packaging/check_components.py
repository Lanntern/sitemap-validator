"""Check the staged payload using logical component names shared by both platforms."""
import argparse
import json
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("platform", choices=("macos", "windows"))
    parser.add_argument("root", type=Path)
    args = parser.parse_args()
    manifest = json.loads(Path(__file__).with_name("components.json").read_text(encoding="utf-8"))
    if manifest["schema_version"] != 1:
        parser.error("Unsupported component manifest version")
    missing = []
    for component, paths in manifest["components"].items():
        if relative := paths.get(args.platform):
            path = args.root / relative
            if not path.is_file() or path.stat().st_size == 0:
                missing.append(f"{component} ({relative})")
    if missing:
        parser.error("Missing package components: " + ", ".join(missing))


if __name__ == "__main__":
    main()
