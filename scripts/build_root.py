"""Resolve the same output tree for native Windows, Git Bash and WSL."""
from __future__ import annotations

import os
import sys
from pathlib import Path


def build_root(repo: Path) -> Path:
    repo = repo.resolve()
    override = os.environ.get("SKYDIAG_BUILD_ROOT")
    if override:
        path = Path(override)
        if not path.is_absolute():
            raise ValueError("SKYDIAG_BUILD_ROOT must be an absolute path")
        return path.resolve()
    # Keep standalone clones and CI layouts when no shared build area exists.
    if repo.drive:
        volume = Path(repo.anchor)
    elif len(repo.parts) >= 3 and repo.parts[1] == "mnt" and len(repo.parts[2]) == 1:
        volume = Path(*repo.parts[:3])
    else:
        return repo
    shared = volume / "skyrim-build"
    if not shared.is_dir():
        return repo
    return shared / repo.name


if __name__ == "__main__":
    source = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[1]
    print(build_root(source))
