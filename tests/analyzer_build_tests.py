"""Tests for scripts/write_analyzer_build.py (ADR-0020).

The viewer analyzes a dump again when its saved summary has another build id,
so the id must move with the analyzer's code and data, and not with line
endings, docs or the viewer.
"""

import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO_ROOT / "scripts"))
import write_analyzer_build as build  # noqa: E402


def make_repo(root: Path) -> None:
    for rel, content in {
        "dump_tool/src/Analyzer.cpp": b"int a;\nint b;\n",
        "dump_tool/data/address_db/functions.json": b"{}\n",
        "shared/SkyrimDiagProtocol.h": b"#pragma once\n",
        "docs/notes.md": b"notes\n",
        "dump_tool_winui/MainWindow.cs": b"class A {}\n",
    }.items():
        path = root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(content)


def test_id_follows_the_analyzer_only(root: Path) -> None:
    make_repo(root)
    base = build.analyzer_build_id(root)
    assert len(base) == 16 and int(base, 16) >= 0, base

    source = root / "dump_tool/src/Analyzer.cpp"
    source.write_bytes(b"int a;\r\nint b;\r\n")
    assert build.analyzer_build_id(root) == base, "line endings do not count"
    (root / "docs/notes.md").write_bytes(b"other\n")
    (root / "dump_tool_winui/MainWindow.cs").write_bytes(b"class B {}\n")
    (root / "dump_tool/src/Analyzer.cpp.orig").write_bytes(b"leftover\n")
    assert build.analyzer_build_id(root) == base, "docs, the viewer and leftovers do not count"

    seen = {base}
    for rel in ("dump_tool/src/Analyzer.cpp", "dump_tool/data/address_db/functions.json",
                "shared/SkyrimDiagProtocol.h"):
        (root / rel).write_bytes(b"changed\n")
        seen.add(build.analyzer_build_id(root))
    source.rename(source.with_name("Renamed.cpp"))
    seen.add(build.analyzer_build_id(root))
    assert len(seen) == 5, "code, data, shared headers and file names each change it"


def test_header_is_rewritten_only_when_changed(root: Path) -> None:
    make_repo(root)
    header = root / "build/generated/SkyrimDiagAnalyzerBuild.h"
    args = ["--repo-root", str(root), "--output", str(header)]
    assert build.main(args) == 0
    assert f'"{build.analyzer_build_id(root)}"' in header.read_text(encoding="utf-8")
    text = header.read_bytes()
    assert not build.write_if_changed(header, text.decode("utf-8")), "unchanged: the file is left alone"
    (root / "dump_tool/src/Analyzer.cpp").write_bytes(b"int c;\n")
    assert build.main(args) == 0 and header.read_bytes() != text


def test_missing_inputs_fail(root: Path) -> None:
    header = root / "SkyrimDiagAnalyzerBuild.h"
    assert build.main(["--repo-root", str(root), "--output", str(header)]) == 1
    assert not header.exists(), "no id for a tree without the analyzer"


if __name__ == "__main__":
    for test in (test_id_follows_the_analyzer_only, test_header_is_rewritten_only_when_changed,
                 test_missing_inputs_fail):
        with tempfile.TemporaryDirectory() as tmp:
            test(Path(tmp))
    print("analyzer_build_tests: OK")
