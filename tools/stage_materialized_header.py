#!/usr/bin/env python3
"""Apply Spectr's header layout to build-local copies of the native assets."""

import argparse
import shutil
from pathlib import Path
from tempfile import TemporaryDirectory

import patch_materialized_header_chip_slot
import patch_materialized_tracing_badge


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()

    args.output.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(dir=args.output) as scratch:
        document = Path(scratch) / "materialized-document.runtime.json"
        script = Path(scratch) / "runtime.js"
        for path in (document, script):
            shutil.copyfile(args.source / path.name, path)
        result = patch_materialized_header_chip_slot.main(document, script)
        if result:
            return result
        result = patch_materialized_tracing_badge.main(document)
        if result:
            return result
        for path in (document, script):
            target = args.output / path.name
            if target.is_file() and target.read_bytes() == path.read_bytes():
                continue
            path.replace(target)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
