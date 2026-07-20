#!/usr/bin/env python3
"""Source-tree wrapper for ``hd-epic-processor validate``."""

from pathlib import Path
import sys


sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "src"))

from hd_epic_processor.cli import main  # noqa: E402


if __name__ == "__main__":
    raise SystemExit(main(["validate", *sys.argv[1:]]))
