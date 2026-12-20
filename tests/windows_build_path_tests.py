"""Verify the Windows build environment without starting another build."""
from __future__ import annotations

import os
import subprocess
import tempfile
from pathlib import Path


def main() -> None:
    scripts = Path(__file__).resolve().parents[1] / "scripts"
    system = Path(os.environ["SystemRoot"]) / "System32"
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        # Search for files only. Never launch these placeholders.
        chosen = root / "한글 tools"
        chosen.mkdir()
        tools = ["python.exe", "git.exe", "dotnet.exe"]
        for name in tools:
            (chosen / name).touch()
        probe = root / "probe.cmd"
        probe.write_text(
            '@echo off\nsetlocal\ncall "%BUILD_SCRIPTS%\\build-path.cmd"\n'
            'if errorlevel 1 exit /b 1\n'
            'for %%T in (reg.exe python.exe git.exe dotnet.exe) do echo(%%~$PATH:T\n'
            'set PATH\n', encoding="ascii")
        regular = f"{chosen};{system}"
        for path in (regular, str(chosen), f"{chosen};" + "C:\\unused;" * 950):
            env = dict(os.environ)
            env.update(PATH=path, BUILD_SCRIPTS=str(scripts))
            result = subprocess.run([str(system / "cmd.exe"), "/d", "/u", "/c", probe.name],
                                    cwd=root, env=env, capture_output=True, check=True, timeout=15)
            lines = result.stdout.decode("utf-16-le").splitlines()
            assert Path(lines[0]) == system / "reg.exe", lines[:4]
            assert [Path(line) for line in lines[1:4]] == [chosen / name for name in tools], lines[:4]
            if path == regular:
                assert f"PATH={regular}".lower() in [line.lower() for line in lines[4:]]
    print("windows_build_path_tests: OK")


if __name__ == "__main__":
    main()
