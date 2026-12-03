#!/usr/bin/env python3
"""Write the header that identifies the analyzer's code and data (ADR-0020).

The id is a hash of everything an analysis result depends on in this
repository. Line endings do not count, so a local build and a CI build of the
same sources get the same id.
"""
from __future__ import annotations

import argparse
import hashlib
import sys
from pathlib import Path

INPUT_DIRS = ("dump_tool/src", "dump_tool/data", "shared")
INPUT_SUFFIXES = {".cpp", ".h", ".json"}


def analyzer_inputs(root: Path) -> list[Path]:
    inputs: list[Path] = []
    for rel_dir in INPUT_DIRS:
        found = [
            path for path in (root / rel_dir).rglob("*")
            if path.is_file() and path.suffix.lower() in INPUT_SUFFIXES
        ]
        if not found:
            raise FileNotFoundError(f"no analyzer inputs in {root / rel_dir}")
        inputs.extend(found)
    return sorted(inputs, key=lambda path: path.relative_to(root).as_posix())


def analyzer_build_id(root: Path) -> str:
    digest = hashlib.sha256()
    for path in analyzer_inputs(root):
        content = path.read_bytes().replace(b"\r\n", b"\n")
        digest.update(path.relative_to(root).as_posix().encode("utf-8") + b"\0")
        digest.update(hashlib.sha256(content).digest())
    return digest.hexdigest()[:16]


def write_if_changed(output: Path, text: str) -> bool:
    data = text.encode("utf-8")
    if output.is_file() and output.read_bytes() == data:
        return False
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(data)
    return True


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Write the analyzer build id header.")
    parser.add_argument("--repo-root", default=str(Path(__file__).resolve().parents[1]))
    parser.add_argument("--output", required=True)
    args = parser.parse_args(argv)
    try:
        build_id = analyzer_build_id(Path(args.repo_root).resolve())
        write_if_changed(
            Path(args.output),
            f'#pragma once\n\n#define SKYDIAG_ANALYZER_BUILD "{build_id}"\n',
        )
    except OSError as exc:
        print(f"ERROR: could not write the analyzer build id: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
