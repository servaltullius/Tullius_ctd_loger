"""Guard that the static-analysis and test gates are actually invoked by CI.

Every gate covered here already existed as configuration before it ran anywhere:
`.clang-tidy` was committed and referenced in the changelog while nothing
executed it, the fuzz harnesses built only on a developer's machine, and the
Windows-only ctest targets were invisible to the Linux job. Configuration that
no workflow calls looks like coverage in review and provides none, so these
tests assert the call sites rather than the config files.

Both the normal CI caller and the tag-triggered release caller must enable the
full Linux gate set. Version tags are excluded from ci.yml, so relying on a
previous branch run would let a directly tagged commit bypass those checks.
"""

import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
WORKFLOWS = REPO_ROOT / ".github" / "workflows"
ACTIONS = REPO_ROOT / ".github" / "actions"
WINDOWS_SETUP = "./.github/actions/windows-setup"


def _read(path: Path) -> str:
    return path.read_text(encoding="utf-8")


def _load_script(name: str):
    path = REPO_ROOT / "scripts" / name
    spec = importlib.util.spec_from_file_location(f"skydiag_test_{path.stem}", path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"failed to load script: {path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check_clang_tidy_header_filter(tidy_config: str, failures: list[str]) -> None:
    """HeaderFilterRegex must reach project headers under either separator.

    The Windows compile database spells include directories with backslashes,
    so clang reports a header as G:\\...\\helper\\src\\CrashCapture.h, with a
    forward slash only where the #include spelling has one. A "helper/" filter
    matched no Windows header and every finding there was dropped as non-user
    code. Python re stands in for llvm::Regex here; the pattern sticks to
    syntax both read the same way ([\\\\/] is "backslash or slash" in each).
    """
    match = re.search(r"^HeaderFilterRegex:\s*'((?:[^']|'')*)'\s*$", tidy_config, re.MULTILINE)
    if match is None:
        failures.append(".clang-tidy must set HeaderFilterRegex as a single-quoted YAML string")
        return
    # Inside YAML single quotes a backslash is literal and '' is a quote.
    pattern = match.group(1).replace("''", "'")
    try:
        header_filter = re.compile(pattern)
    except re.error as exc:
        failures.append(f".clang-tidy HeaderFilterRegex does not compile: {exc}")
        return

    project_headers = (
        r"G:\r\helper\include\SkyrimDiagHelper/ManualCaptureHotkey.h",
        r"G:\r\helper\src\CrashCapture.h",
        r"G:\r\plugin\include\SkyrimDiag/CrashHandler.h",
        r"G:\r\dump_tool\src\WctTypes.h",
        r"G:\r\shared\SkyrimDiagWctWait.h",
        "/home/runner/work/r/dump_tool/src/WctTypes.h",
        "/home/runner/work/r/helper/src/CrashCapture.h",
        "/home/runner/work/r/shared/SkyrimDiagWctWait.h",
    )
    for path in project_headers:
        if header_filter.search(path) is None:
            failures.append(
                f".clang-tidy HeaderFilterRegex skips project header {path}; "
                "its findings would never fail the gate"
            )

    dependency_headers = (
        r"D:\a\r\build-win\vcpkg_installed\x64-windows-static\include\fmt\core.h",
        "/home/runner/work/r/build-tidy/vcpkg_installed/x64-linux/include/fmt/core.h",
    )
    for path in dependency_headers:
        if header_filter.search(path) is not None:
            failures.append(
                f".clang-tidy HeaderFilterRegex matches dependency header {path}"
            )


def check_clang_tidy_is_wired(failures: list[str]) -> None:
    tidy_config = _read(REPO_ROOT / ".clang-tidy")
    if "WarningsAsErrors: '*'" not in tidy_config:
        failures.append(
            ".clang-tidy must keep WarningsAsErrors: '*' so a new finding fails "
            "CI instead of scrolling past in the log"
        )
    check_clang_tidy_header_filter(tidy_config, failures)

    linux_runner = REPO_ROOT / "scripts" / "run_clang_tidy.sh"
    windows_runner = REPO_ROOT / "scripts" / "run_clang_tidy.py"
    if not linux_runner.is_file():
        failures.append("scripts/run_clang_tidy.sh is missing")
        return
    if not windows_runner.is_file():
        failures.append("scripts/run_clang_tidy.py is missing")
        return

    linux_runner_text = _read(linux_runner)
    if "compile_commands.json" not in linux_runner_text:
        failures.append(
            "run_clang_tidy.sh must derive its file list from the compile "
            "database, not from a hardcoded list that new sources bypass"
        )

    windows_runner_text = _read(windows_runner)
    for contract in (
        "PRODUCTION_DIRS",
        "dump_tool/src",
        "helper/src",
        "plugin/src",
        "production sources missing from compile database",
        "production source has no product target compile entry",
        "SkyrimDiagPluginInfo.cpp",
    ):
        if contract not in windows_runner_text:
            failures.append(
                f"full Windows clang-tidy runner missing coverage contract: {contract}"
            )

    linux = _read(WORKFLOWS / "linux-tests.yml")
    if "run_clang_tidy:" not in linux:
        failures.append("linux-tests.yml is missing the run_clang_tidy input")
    if "scripts/run_clang_tidy.sh" not in linux:
        failures.append("linux-tests.yml never calls scripts/run_clang_tidy.sh")

    for name in ("ci.yml", "release.yml"):
        caller = _read(WORKFLOWS / name)
        if "run_clang_tidy: true" not in caller:
            failures.append(f"{name} does not enable the clang-tidy job")
        if "scripts/run_clang_tidy.py" not in caller:
            failures.append(
                f"{name} does not lint the complete Windows production source set"
            )
        if "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON" not in caller:
            failures.append(
                f"{name} does not export the Windows compile database"
            )
        # WarningsAsErrors with the runner image's unpinned LLVM: a new major
        # must stop with a version message, not with unexplained new findings.
        if re.search(r"scripts/run_clang_tidy\.py[^\n]*--expect-major \d+", caller) is None:
            failures.append(f"{name} must pass --expect-major to the Windows clang-tidy runner")

    runner = _load_script("run_clang_tidy.py")
    for output, expected in (
        ("LLVM (http://llvm.org/):\n  LLVM version 20.1.8\n  Optimized build.\n", 20),
        ("Ubuntu LLVM version 18.1.3\n", 18),
        ("not clang-tidy\n", 0),
    ):
        got = runner.parse_llvm_major_version(output)
        if got != expected:
            failures.append(f"run_clang_tidy.py parsed LLVM major {got} from {output!r}, expected {expected}")


def check_clang_tidy_rejects_test_only_entries(failures: list[str]) -> None:
    runner = _load_script("run_clang_tidy.py")
    with tempfile.TemporaryDirectory(prefix="skydiag_tidy_product_entry_") as temp:
        root = Path(temp)
        alias_anchor = root / "path_alias"
        alias_anchor.mkdir()
        repo_alias = alias_anchor / ".."
        source = root / "dump_tool" / "src" / "OnlyInTest.cpp"
        source.parent.mkdir(parents=True)
        source.write_text("int only_in_test = 0;\n", encoding="utf-8")
        (root / "helper" / "src").mkdir(parents=True)
        (root / "plugin" / "src").mkdir(parents=True)

        build = root / "build"
        generated = build / "plugin" / "generated" / "SkyrimDiagPluginInfo.cpp"
        generated.parent.mkdir(parents=True)
        generated.write_text("int generated_plugin_info = 0;\n", encoding="utf-8")
        database = [
            {
                "directory": str(build),
                "file": str(source),
                "command": (
                    "clang++ -o CMakeFiles/skydiag_test_only.dir/OnlyInTest.cpp.obj "
                    f"-c {source}"
                ),
            },
            {
                "directory": str(build),
                "file": str(generated),
                "command": (
                    "clang++ -o CMakeFiles/SkyrimDiag.dir/"
                    f"SkyrimDiagPluginInfo.cpp.obj -c {generated}"
                ),
            },
        ]
        (build / "compile_commands.json").write_text(
            json.dumps(database), encoding="utf-8"
        )
        try:
            runner.prepare_full_production_database(repo_alias, build)
        except ValueError as exc:
            if "no product target compile entry" not in str(exc):
                failures.append(
                    "run_clang_tidy.py rejected a test-only entry for the wrong reason: "
                    f"{exc}"
                )
        else:
            failures.append(
                "run_clang_tidy.py treated a test-only compile entry as production coverage"
            )

        database[0]["command"] = (
            "clang++ -o CMakeFiles/SkyrimDiagDumpToolCore.dir/"
            f"OnlyInTest.cpp.obj -c {source}"
        )
        (build / "compile_commands.json").write_text(
            json.dumps(database), encoding="utf-8"
        )
        try:
            runner.prepare_full_production_database(repo_alias, build)
        except (OSError, ValueError) as exc:
            failures.append(
                "run_clang_tidy.py rejected the production dump-tool core target: "
                f"{exc}"
            )


def check_release_notes_rc_fallback(failures: list[str]) -> None:
    resolver = _load_script("resolve_release_notes.py")
    release_workflow = _read(WORKFLOWS / "release.yml")
    if "scripts/resolve_release_notes.py" not in release_workflow:
        failures.append("release.yml does not use the tested release-notes resolver")

    with tempfile.TemporaryDirectory(prefix="skydiag_release_notes_") as temp:
        root = Path(temp)
        drafts = root / "docs" / "release" / "drafts"
        drafts.mkdir(parents=True)
        (drafts / "v1.2.3.md").write_text("base draft\n", encoding="utf-8")
        (root / "CHANGELOG.md").write_text(
            "## v1.2.3\nbase changelog\n\n## v1.2.2\nold\n",
            encoding="utf-8",
        )

        rc_notes = resolver.resolve_release_notes(root, "v1.2.3-rc4")
        if rc_notes != "base draft\n":
            failures.append("RC tag did not resolve the base-version release draft")

        (drafts / "v1.2.3-rc4.md").write_text("exact RC draft\n", encoding="utf-8")
        exact_notes = resolver.resolve_release_notes(root, "v1.2.3-rc4")
        if exact_notes != "exact RC draft\n":
            failures.append("exact RC release draft did not take precedence")

        beta_notes = resolver.resolve_release_notes(root, "v1.2.3-beta1")
        if beta_notes != "Release v1.2.3-beta1\n":
            failures.append(
                "non-RC prerelease incorrectly fell back to base-version release notes"
            )

        # The release workflow must not publish that one-line placeholder.
        if "--strict" not in release_workflow:
            failures.append("release.yml does not resolve release notes with --strict")
        out = root / "notes.md"
        if resolver.main(["--repo-root", str(root), "--tag", "v1.2.3-beta1", "--output", str(out), "--strict"]) == 0:
            failures.append("--strict accepted a tag with no draft or CHANGELOG section")
        if resolver.main(["--repo-root", str(root), "--tag", "v1.2.3-rc4", "--output", str(out), "--strict"]) != 0:
            failures.append("--strict rejected a tag that has a draft")

        # Notes that are only headings are no notes either.
        (drafts / "v1.2.4.md").write_text("\n", encoding="utf-8")
        (root / "CHANGELOG.md").write_text(
            "## v1.2.6\n\n### 변경\n- 실제 내용\n\n## v1.2.5 - 2026-10-31\n\n### 수정\n\n## v1.2.3\nbase changelog\n",
            encoding="utf-8",
        )
        (drafts / "v1.2.7.md").write_text("# v1.2.7\n\n<!-- 작성 예정:\n- 변경 -->\n", encoding="utf-8")
        (drafts / "v1.2.8.md").write_text("# v1.2.8\n<!-- 메모 -->\n- 실제 내용\n", encoding="utf-8")
        for tag, why in (("v1.2.4", "an empty draft"), ("v1.2.5", "a CHANGELOG section of headings only"),
                         ("v1.2.7", "a draft of a heading and a comment")):
            if resolver.main(["--repo-root", str(root), "--tag", tag, "--output", str(out), "--strict"]) == 0:
                failures.append(f"--strict accepted {why}")
        for tag, why in (("v1.2.6", "a CHANGELOG section with text"), ("v1.2.8", "a draft with a comment and text")):
            if resolver.main(["--repo-root", str(root), "--tag", tag, "--output", str(out), "--strict"]) != 0:
                failures.append(f"--strict rejected {why}")


def check_markdown_has_no_strikethrough_ranges(failures: list[str]) -> None:
    # v0.2.72 shipped with `0.5~0.9GB ... 58~60MB` struck through on GitHub,
    # and the same ranges sat in README_KO and two ADRs.
    resolver = _load_script("resolve_release_notes.py")
    # Each expectation is what GitHub's renderer (gh api markdown, gfm) struck.
    cases = {
        "덤프 0.5~0.9GB였고, 수동 캡처가 58~60MB였습니다.\n": [1],
        "- 첫 줄 0.5~0.9GB\n  이어지는 줄 58~60MB\n": [1, 2],
        "덤프 0.5\\~0.9GB였고, 수동 캡처가 58\\~60MB였습니다.\n": [],
        "- 0.5~0.9GB\n- 58~60MB\n": [],
        "0.5~0.9GB\n\n58~60MB\n": [],
        "`a~b` 그리고 c~d\n": [],
        "~~~\n0.5~0.9 58~60\n~~~\n": [],
        "rc1~rc5 확인, 범위 a ~ b\n": [],
        "> 덤프 0.5~0.9GB였고\n> 수동 58~60MB였습니다\n": [1, 2],
        "> 0.5~0.9GB\n>\n> 58~60MB\n": [],
        "> - 0.5~0.9GB\n> - 58~60MB\n": [],
        "범위 0.5~0.9GB였고\n2. 수동 58~60MB였습니다\n": [1, 2],
        "1. 0.5~0.9GB\n2. 58~60MB\n": [],
        "PR CI(#170, #172~#176, #178, #180~#183)\n": [],
        "# 제목 0.5~0.9GB\n본문 58~60MB\n": [],
        "| a | b |\n|---|---|\n| 0.5~0.9GB | 58~60MB |\n": [],
        "| 설명 |\n|---|\n| 0.5~0.9GB와 58~60MB |\n": [3],
        "```\na\n```python\nb~c d~e\n```\n": [],
        "0.5~0.9GB → 58~60MB\n": [1],
        "a~ b ~c\n": [],
        "0.5~~0.9 and 1~2\n": [],
        "a\\\\~b c~d\n": [1],
        "제목 0.5~0.9\n---\n본문 58~60\n": [],
    }
    for text, expected in cases.items():
        actual = resolver.find_strikethrough_tildes(text)
        if actual != expected:
            failures.append(f"find_strikethrough_tildes({text!r}) = {actual}, expected {expected}")

    # The files GitHub shows; a local note outside git is not checked.
    try:
        listed = subprocess.run(
            ["git", "ls-files", "-z", "--", "*.md"], cwd=REPO_ROOT, capture_output=True,
            text=True, encoding="utf-8", check=True).stdout
        notes = sorted(REPO_ROOT / name for name in listed.split("\0") if name)
    except (OSError, subprocess.CalledProcessError):
        notes = sorted(REPO_ROOT.glob("*.md"))
        for folder in ("doc", "docs", "tests", "tools"):
            notes += sorted((REPO_ROOT / folder).rglob("*.md"))
    if not notes:
        failures.append("found no markdown files to check for strikethrough ranges")
    for path in notes:
        for line in resolver.find_strikethrough_tildes(_read(path)):
            failures.append(
                f"{path.relative_to(REPO_ROOT).as_posix()}:{line}: GitHub renders text between "
                "two `~` as strikethrough; write ranges as `\\~`"
            )


def check_release_prerelease_classification(failures: list[str]) -> None:
    contract = _load_script("release_contract.py")
    stable_cases = ("v0.2.58", "v1.0.0")
    prerelease_cases = (
        "v0.2.58-rc1",
        "v0.2.58-beta.2",
        "v0.2.58-preview-nightly",
    )
    for tag in stable_cases:
        if contract.release_tag_is_prerelease(tag):
            failures.append(f"stable tag was classified as a prerelease: {tag}")
    for tag in prerelease_cases:
        if not contract.release_tag_is_prerelease(tag):
            failures.append(f"suffixed tag was not classified as a prerelease: {tag}")
    for tag in ("v0.2", "v0.2.58-", "v01.2.58", "release-v0.2.58"):
        try:
            contract.release_tag_is_prerelease(tag)
        except ValueError:
            continue
        failures.append(f"invalid release tag was accepted: {tag}")

    release_workflow = _read(WORKFLOWS / "release.yml")
    # Nothing is public before the readback: created as a draft, verified,
    # then published.
    create = release_workflow.find('"release", "create"')
    readback = release_workflow.find("Verify public release readback")
    publish = release_workflow.find("--draft=false")
    if create < 0 or '"--draft"' not in release_workflow[create:create + 200]:
        failures.append("release.yml must create the release as a draft")
    if not (0 <= create < readback < publish):
        failures.append("release.yml must publish the release only after the readback check")
    if "_symbols.zip" not in release_workflow:
        failures.append("release.yml must attach the release symbols (PDBs) to the release")
    for contract_text in (
        "release_tag_is_prerelease",
        "is_prerelease=$isPrerelease",
        '$actualPrerelease = [bool]$release.isPrerelease',
        "$actualPrerelease -ne $expectedPrerelease",
    ):
        if contract_text not in release_workflow:
            failures.append(
                "release.yml is missing bidirectional prerelease contract: "
                f"{contract_text}"
            )


def check_fuzzers_are_wired(failures: list[str]) -> None:
    linux = _read(WORKFLOWS / "linux-tests.yml")
    for target in ("fuzz_crashlogger_parser", "fuzz_wct_parser", "fuzz_skse_log_parser"):
        if target not in linux:
            failures.append(f"linux-tests.yml never runs {target}")

    if "-max_total_time=" not in linux:
        failures.append(
            "the fuzz job must bound its run time; an unbounded fuzzer in CI "
            "hangs the workflow instead of reporting a regression"
        )

    for name in ("ci.yml", "release.yml"):
        caller = _read(WORKFLOWS / name)
        if "run_fuzz: true" not in caller:
            failures.append(f"{name} does not enable the fuzz job")


def check_sanitizers_are_wired(failures: list[str]) -> None:
    for name in ("ci.yml", "release.yml"):
        caller = _read(WORKFLOWS / name)
        if "run_asan: true" not in caller:
            failures.append(f"{name} does not enable the ASan + UBSan job")


def check_windows_tests_are_wired(failures: list[str]) -> None:
    # if(WIN32) test targets cannot run in the Linux job, so if these two
    # workflows skip ctest the targets never execute anywhere.
    for name in ("ci.yml", "release.yml"):
        text = _read(WORKFLOWS / name)
        ctest = re.search(r"ctest --test-dir build-win[^\n]+", text)
        required = (r"--parallel\s+3\b", r"--timeout\s+600\b", r"--output-on-failure\b")
        if not ctest or not all(re.search(flag, ctest[0]) for flag in required):
            failures.append(f"{name} must run Windows ctest three at a time with failure output and a 600s timeout")


def check_test_runs_are_bounded(failures: list[str]) -> None:
    # A hung test held the job until its own limit and never said which test
    # it was; ctest --timeout stops it and names it. Python tests run with -E,
    # so a developer's PYTHONPATH or PYTHONSTARTUP does not change them.
    for path in sorted(WORKFLOWS.glob("*.yml")):
        for match in re.finditer(r"\bctest --test-dir\b[^\n]*(?:\n[ \t]+-\S[^\n]*)*", _read(path)):
            if "--timeout" not in match.group(0):
                failures.append(f"{path.name}: ctest without --timeout: {match.group(0).splitlines()[0].strip()}")
    for match in re.finditer(r'COMMAND "\$\{Python3_EXECUTABLE\}"(?! -E )[^\n]*', _read(REPO_ROOT / "tests" / "CMakeLists.txt")):
        failures.append(f"tests/CMakeLists.txt: Python test without -E: {match.group(0)}")


def check_windows_build_retries_once(failures: list[str]) -> None:
    # The runner sometimes fails to link a freshly built test ("Access is
    # denied" / "used by another process"); without a retry the whole job fails.
    for name in ("ci.yml", "release.yml"):
        text = _read(WORKFLOWS / name)
        if "Build failed once; retrying the remaining steps." not in text:
            failures.append(f"{name} does not retry the Windows build after a transient link failure")


def check_docs_only_skip_is_pr_only(failures: list[str]) -> None:
    # Docs-only PRs may skip the Windows job, but a push to main and the
    # release workflow must always build, test and package.
    ci = _read(WORKFLOWS / "ci.yml")
    if "needs.changes.outputs.code == 'true'" not in ci:
        failures.append("ci.yml Windows job is not gated by the docs-only check")
    if 'if [ "$EVENT_NAME" = "pull_request" ]; then' not in ci:
        failures.append("ci.yml docs-only check must apply to pull requests only")
    if "          code=true" not in ci:
        failures.append("ci.yml docs-only check must default to running the Windows job")
    release = _read(WORKFLOWS / "release.yml")
    if "needs.changes" in release:
        failures.append("release.yml must never skip the Windows job")


def check_pull_request_tidy_scope(failures: list[str]) -> None:
    # Pull requests lint only the production sources they change, or everything
    # when a header or build setting changes; main pushes and releases lint all.
    runner = _load_script("run_clang_tidy.py")
    labels = ["dump_tool/src/A.cpp", "helper/src/B.cpp", "plugin/src/C.cpp"]
    cases = [
        (["dump_tool/src/A.cpp", "docs/x.md"], [0]),
        (["README.md"], []),
        (["dump_tool/src/A.cpp", "dump_tool/src/A.h"], None),
        (["shared/SkyrimDiagRtti.h"], None),
        ([".clang-tidy"], None),
        (["helper/CMakeLists.txt"], None),
        (["scripts/run_clang_tidy.py"], None),
        (["plugin/src/PluginInfo.cpp.in"], None),
    ]
    for changed, expected in cases:
        got = runner.select_changed_sources(changed, labels)
        if got != expected:
            failures.append(f"run_clang_tidy.py scope for {changed}: expected {expected}, got {got}")
    ci = _read(WORKFLOWS / "ci.yml")
    if '$env:EVENT_NAME -eq "pull_request"' not in ci or "--changed-since" not in ci:
        failures.append("ci.yml must narrow clang-tidy for pull requests only")
    if "--changed-since" in _read(WORKFLOWS / "release.yml"):
        failures.append("release.yml must always lint the full production set")


def check_compiler_cache_is_ci_only(failures: list[str]) -> None:
    # CI caches compiles with sccache, which needs /Z7 instead of /Zi; the
    # release workflow must keep building every object from scratch.
    ci = _read(WORKFLOWS / "ci.yml")
    if re.search(r"uses: mozilla-actions/sccache-action@[0-9a-f]{40}\b", ci) is None:
        failures.append("ci.yml must pin sccache-action to a commit SHA")
    for needed in (
        "-DCMAKE_C_COMPILER_LAUNCHER=sccache",
        "-DCMAKE_CXX_COMPILER_LAUNCHER=sccache",
        'SCCACHE_GHA_ENABLED: "true"',
        "-DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded",
        "-DCMAKE_POLICY_DEFAULT_CMP0141=NEW",
        'SCCACHE_IGNORE_SERVER_IO_ERROR: "1"',
    ):
        if needed not in ci:
            failures.append(f"ci.yml compiler cache is missing {needed}")
    release = _read(WORKFLOWS / "release.yml").lower()
    for marker in ("sccache", "commonlib_cache", "skydiag_commonlib_archive"):
        if marker in release:
            failures.append(f"release.yml must build production libraries from source (found {marker})")
    for step in re.split(r"^      - ", release, flags=re.M):
        if "uses: actions/cache@" in step and "commonlib" in step:
            failures.append("release.yml must not restore a CommonLibSSE archive")


def _job_blocks(text: str) -> dict[str, str]:
    """Top-level jobs of a workflow, keyed by id, as their raw text."""
    lines = text.splitlines()
    start = next((i for i, line in enumerate(lines) if line.rstrip() == "jobs:"), None)
    if start is None:
        return {}
    jobs: dict[str, list[str]] = {}
    current = None
    for line in lines[start + 1:]:
        match = re.match(r"^  ([A-Za-z0-9_-]+):\s*$", line)
        if match:
            current = match.group(1)
            jobs[current] = []
        elif line and not line.startswith(" ") and not line.startswith("#"):
            break
        elif current is not None:
            jobs[current].append(line)
    return {name: "\n".join(body) for name, body in jobs.items()}


def check_workflows_are_pinned_and_bounded(failures: list[str]) -> None:
    # A third-party action moved by its owner, or vcpkg master moving on,
    # changes the build without a commit here; a hung step otherwise holds a
    # runner for the 6-hour default.
    # GitHub's own actions too: a tag can be moved, a commit cannot.
    # The local actions (.github/actions/*/action.yml) are held to the same.
    for path in sorted(WORKFLOWS.glob("*.yml")) + sorted(ACTIONS.glob("*/action.yml")):
        text = _read(path)
        for match in re.finditer(r"uses:\s*([^\s#]+)@([^\s#]+)", text):
            action, ref = match.groups()
            if action.startswith("./"):
                continue
            if re.fullmatch(r"[0-9a-f]{40}", ref) is None:
                failures.append(f"{path.name}: {action} must be pinned to a commit SHA, not {ref}")
        # The token stays out of .git/config for the rest of the job, where
        # every build script and action could read it.
        for match in re.finditer(r"uses:\s*actions/checkout@[^\n]*\n((?:[ \t]{8,}[^\n]*\n)*)", text):
            if not re.search(r"^\s+persist-credentials:\s*false\s*$", match.group(1), re.M):
                failures.append(f"{path.name}: every checkout must set persist-credentials: false")
        # The ports' ABI includes the overlay triplet (cmake/triplets), so the
        # cache key must change with it or stale archives are never replaced.
        if "vcpkg/archives" in text and "cmake/triplets/" not in text:
            failures.append(f"{path.name}: the vcpkg binary cache key must hash cmake/triplets")
        for job, body in _job_blocks(text).items():
            if re.search(r"^    runs-on:", body, re.M) and not re.search(r"^    timeout-minutes:\s*\d+", body, re.M):
                failures.append(f"{path.name}: job {job} needs a job-level timeout-minutes")
            # The plugin builds CommonLibSSE-NG from the extern/ submodule.
            builds = "bootstrap-vcpkg" in body or f"uses: {WINDOWS_SETUP}" in body
            if builds and not re.search(r"^\s+submodules:\s*true\b", body, re.M):
                failures.append(f"{path.name}: job {job} builds the plugin but does not check out submodules")
            # Python, .NET, MSVC and vcpkg come from the one shared setup, so
            # the four Windows jobs cannot drift apart again.
            if re.search(r"^    runs-on:\s*windows", body, re.M) and f"uses: {WINDOWS_SETUP}" not in body:
                failures.append(f"{path.name}: Windows job {job} must use {WINDOWS_SETUP}")
        if "https://github.com/microsoft/vcpkg" in text:
            if "'default-registry'.baseline" not in text or "checkout --quiet --detach $baseline" not in text:
                failures.append(f"{path.name}: the vcpkg clone must be checked out at the manifest baseline")


def check_windows_setup_action(failures: list[str]) -> None:
    action = ACTIONS / "windows-setup" / "action.yml"
    if not action.is_file():
        failures.append(f"{action.relative_to(REPO_ROOT)} is missing")
        return
    text = _read(action)
    for needed in (
        "using: composite",
        "actions/setup-python@",
        "ilammy/msvc-dev-cmd@",
        "https://github.com/microsoft/vcpkg",
        "--filter=blob:none --no-checkout",
        "vcpkg-tool-",
        "vcpkg/archives",
    ):
        if needed not in text:
            failures.append(f"windows-setup/action.yml must contain {needed!r}")
    # Native-only jobs can skip the .NET SDK.
    if not re.search(r"Setup \.NET SDK\n\s+if: \$\{\{ inputs\.dotnet == 'true' \}\}", text):
        failures.append("windows-setup/action.yml must install .NET only when inputs.dotnet is 'true'")
    for path in sorted(WORKFLOWS.glob("*.yml")):
        workflow = _read(path)
        for inline in ("https://github.com/microsoft/vcpkg", "ilammy/msvc-dev-cmd@"):
            if inline in workflow:
                failures.append(f"{path.name}: {inline!r} belongs in the windows-setup action")


def check_release_job_hardening(failures: list[str]) -> None:
    text = _read(WORKFLOWS / "release.yml")
    jobs = _job_blocks(text)
    header = text.split("\njobs:", 1)[0]
    if re.search(r"^permissions:\s*\n\s+contents:\s*read\s*$", header, re.M) is None:
        failures.append("release.yml must default the token to contents: read")
    for name, body in jobs.items():
        writes = re.search(r"^\s+contents:\s*write\b", body, re.M) is not None
        if writes != (name in {"release", "publish"}):
            failures.append(f"release.yml: contents: write is required only for release and publish (job {name})")

    release = jobs.get("release", "")
    publish = jobs.get("publish", "")
    if set(jobs) != {"linux", "tidy", "release", "publish"}:
        failures.append("release.yml must define linux, tidy, release and publish")
    for name in ("linux", "tidy", "release"):
        if re.search(r"^    (needs|if):", jobs.get(name, ""), re.M):
            failures.append(f"release.yml: {name} must run independently for both push and dispatch")
    needs = re.search(r"^    needs: \[([^\]]+)\]$", publish, re.M)
    if needs is None or {job.strip() for job in needs[1].split(",")} != {"linux", "tidy", "release"}:
        failures.append("release.yml: publish must wait for linux, tidy and release")
    if "skydiag_analyzer_build" not in jobs.get("tidy", "") or not re.search(
        r"scripts/run_clang_tidy\.py[^\n]+--expect-major 20\b", jobs.get("tidy", "")
    ) or "scripts/run_clang_tidy.py" in release:
        failures.append("release.yml: the independent tidy job must generate the analyzer header and lint with LLVM 20")

    tag_push = "github.event_name == 'push' && startsWith(github.ref, 'refs/tags/v')"
    if not re.search(r"^  workflow_dispatch:\n    inputs:\n      tag:", header, re.M):
        failures.append("release.yml must accept a tag for a manual validation run")
    if f"    if: {tag_push}" not in publish.splitlines():
        failures.append("release.yml: only a successful tag push may publish")
    draft_steps = {"Create GitHub Release (draft)", "Verify public release readback"}
    guarded = set()
    for step in re.split(r"^      - name: ", release, flags=re.M)[1:]:
        name, _, body = step.partition("\n")
        conditions = re.findall(r"^        if: (.+)$", body, re.M)
        if conditions:
            guarded.add(name)
            if conditions != [tag_push]:
                failures.append(f"release.yml: {name} must be gated on tag push")
    if guarded != draft_steps:
        failures.append("release.yml: dispatch must run every release step except draft creation and readback")
    # pwsh only fails a step on its last command's exit code.
    if re.search(
        r"python scripts/verify_release_zip\.py[^\n]*(?:\n[^\n]*`[ \t]*)*\n[^\n]*\n[ \t]*if \(\$LASTEXITCODE -ne 0\) \{ throw",
        release,
    ) is None:
        failures.append("release.yml must fail the readback when verify_release_zip.py fails")

    # The zip ships without PDBs; the shipped binaries' PDBs are kept as an
    # artifact of the release run.
    if "--no-pdb" not in release:
        failures.append("release.yml must package the zip without PDBs")
    upload = re.search(r"uses: actions/upload-artifact@[^\n]*\n((?:[ \t]{8,}[^\n]*\n)*)", release)
    if upload is None:
        failures.append("release.yml must upload the PDBs of the shipped binaries")
    else:
        for pdb in (
            "SkyrimDiag.pdb",
            "SkyrimDiagHelper.pdb",
            "SkyrimDiagDumpToolNative.pdb",
            "SkyrimDiagDumpToolCli.pdb",
            "SkyrimDiagDumpToolWinUI.pdb",
        ):
            if f"build-win/bin/{pdb}" not in upload.group(1):
                failures.append(f"release.yml symbol artifact is missing {pdb}")


def check_dump_stress_repeats_only_after_a_build(failures: list[str]) -> None:
    # A failed build would otherwise show up as a second, misleading ctest
    # failure in every shard.
    text = _read(WORKFLOWS / "dump-stress.yml")
    if "steps.build.outcome == 'success'" not in text:
        failures.append("dump-stress.yml repeats tests even after a failed build")


def _docs_only_detector_script() -> str:
    lines = _read(WORKFLOWS / "ci.yml").splitlines()
    start = next(i for i, line in enumerate(lines) if line.strip() == "id: diff")
    run = next(i for i in range(start, len(lines)) if lines[i].strip() == "run: |")
    indent = len(lines[run]) - len(lines[run].lstrip()) + 2
    body: list[str] = []
    for line in lines[run + 1:]:
        if line.strip() and len(line) - len(line.lstrip()) < indent:
            break
        body.append(line[indent:])
    return "\n".join(body) + "\n"


def _find_bash() -> str | None:
    """A bash that runs the detector the way the CI runner's Git Bash does.

    On Windows, PATH usually lists C:\\Windows\\System32 first, so
    shutil.which("bash") returns the WSL launcher there. WSL reads the
    Windows GITHUB_OUTPUT path as a relative file name, so the detector's
    output never reached the test (2026-10-13: the test failed whenever
    ctest ran from PowerShell or cmd and passed from Git Bash).
    """
    if os.name != "nt":
        return shutil.which("bash")
    system_root = Path(os.environ.get("SystemRoot", r"C:\Windows")).resolve()
    candidates: list[Path] = []
    git = shutil.which("git")
    if git:
        # <Git>\cmd\git.exe or <Git>\mingw64\bin\git.exe -> <Git>\bin\bash.exe
        for parent in Path(git).resolve().parents:
            candidates += [parent / "bin" / "bash.exe", parent / "usr" / "bin" / "bash.exe"]
    for entry in os.environ.get("PATH", "").split(os.pathsep):
        if entry:
            candidates.append(Path(entry) / "bash.exe")
    for candidate in candidates:
        try:
            resolved = candidate.resolve()
        except OSError:
            continue
        if resolved.is_file() and system_root not in resolved.parents:
            return str(resolved)
    return None


def check_docs_only_detector_behaviour(failures: list[str]) -> None:
    # Run the detector itself on a scratch repository.
    bash = _find_bash()
    git = shutil.which("git")
    if not bash or not git:
        print("ci_wiring_tests: bash/git not found; docs-only detector behaviour not checked")
        return
    script = _docs_only_detector_script()
    cases = [
        ("docs only", {"README.md": "b", "docs/a.md": "b"}, [], "false"),
        ("non-ASCII doc path", {"doc/안내.md": "b"}, [], "false"),
        ("code change", {"src/a.cpp": "b"}, [], "true"),
        ("script moved into docs", {}, [("scripts/tool.py", "docs/tool.py")], "true"),
    ]
    with tempfile.TemporaryDirectory() as tmp:
        for name, writes, moves, expected in cases:
            repo = Path(tmp) / name.replace(" ", "_")
            repo.mkdir()

            def run(*args: str) -> str:
                return subprocess.run(
                    [git, "-c", "user.name=t", "-c", "user.email=t@t", *args],
                    cwd=repo, check=True, capture_output=True, text=True, encoding="utf-8",
                ).stdout.strip()

            run("init", "-q")
            for path, text in {"README.md": "a", "src/a.cpp": "a", "scripts/tool.py": "x = 1\n" * 20,
                               "doc/안내.md": "a"}.items():
                (repo / path).parent.mkdir(parents=True, exist_ok=True)
                (repo / path).write_text(text, encoding="utf-8")
            run("add", "-A")
            run("commit", "-q", "-m", "base")
            base = run("rev-parse", "HEAD")
            for path, text in writes.items():
                (repo / path).parent.mkdir(parents=True, exist_ok=True)
                (repo / path).write_text(text, encoding="utf-8")
            for src, dst in moves:
                (repo / dst).parent.mkdir(parents=True, exist_ok=True)
                run("mv", src, dst)
            run("add", "-A")
            run("commit", "-q", "-m", "change")
            head = run("rev-parse", "HEAD")

            output = repo / "github_output.txt"
            env = dict(os.environ, EVENT_NAME="pull_request", BASE_SHA=base, HEAD_SHA=head,
                       GITHUB_OUTPUT=str(output))
            subprocess.run([bash, "-c", script], cwd=repo, env=env, check=True, capture_output=True)
            if not output.is_file():
                failures.append(f"docs-only detector, {name}: {bash} wrote no GITHUB_OUTPUT file")
                continue
            got = output.read_text(encoding="utf-8").strip()
            if got != f"code={expected}":
                failures.append(f"docs-only detector, {name}: expected code={expected}, got {got!r}")


_FAKE_RELEASE_CONTRACT = '''\
REQUIRED_ZIP_ENTRIES = ["SKSE/Plugins/Required.dll"]


def project_version(root):
    return "1.2.3"


def release_zip_name(tag):
    return f"Fake_{tag}.zip"


def nested_winui_path_regex():
    return r"^SKSE/Plugins/Viewer/Viewer/"
'''


def check_release_gate_behaviour(failures: list[str]) -> None:
    # Run the gate itself on a fake repository. Steps 1-5 read only its
    # release_contract.py, build-winui and the zip; step 6 then stops on the
    # missing verify_release_zip.py, so reaching it means steps 1-5 passed.
    bash = _find_bash()
    if not bash or subprocess.run(
        [bash, "-c", "command -v unzip && command -v sha256sum"], capture_output=True
    ).returncode != 0:
        print("ci_wiring_tests: bash/unzip not found; release gate behaviour not checked")
        return
    gate_text = _read(REPO_ROOT / "scripts" / "verify_release_gate.sh").replace("\r\n", "\n")
    filler = [f"SKSE/Plugins/Filler/{i:05d}.txt" for i in range(30000)]
    winui = 'REQUIRED_WINUI_BUILD_OUTPUTS = ["App.exe"]\n'
    cases = [
        # (name, contract's WinUI list, zip entries, expected in stdout, not expected in stdout,
        #  expected in stderr). The unreadable list must stop the gate on that list, not on any
        # earlier failure: its ImportError is in stderr, and no step has started.
        ("unreadable contract list", "", ["SKSE/Plugins/Required.dll"], [], ["[gate] repo="],
         ["REQUIRED_WINUI_BUILD_OUTPUTS"]),
        ("empty contract list", "REQUIRED_WINUI_BUILD_OUTPUTS = []\n", ["SKSE/Plugins/Required.dll"],
         ["lists no required"], ["[gate] 2/8"], []),
        ("nested path first in a long listing", winui,
         ["SKSE/Plugins/Viewer/Viewer/App.exe", *filler, "SKSE/Plugins/Required.dll"],
         ["nested winui output detected in zip"], ["[gate] 6/8"], []),
        ("required entry first in a long listing", winui, ["SKSE/Plugins/Required.dll", *filler],
         ["[gate] 6/8"], ["missing zip entry"], []),
    ]
    with tempfile.TemporaryDirectory(prefix="skydiag_gate_") as tmp:
        for name, winui_list, entries, expected, unexpected, expected_stderr in cases:
            root = Path(tmp) / name.replace(" ", "_")
            (root / "scripts").mkdir(parents=True)
            (root / "scripts" / "verify_release_gate.sh").write_bytes(gate_text.encode("utf-8"))
            (root / "scripts" / "release_contract.py").write_text(
                _FAKE_RELEASE_CONTRACT + winui_list, encoding="utf-8")
            (root / "build-winui").mkdir()
            (root / "build-winui" / "App.exe").write_bytes(b"")
            zip_path = root / "dist" / "Fake_v1.2.3.zip"
            zip_path.parent.mkdir()
            with zipfile.ZipFile(zip_path, "w") as archive:
                for entry in entries:
                    archive.writestr(entry, b"")
            result = subprocess.run(
                [bash, (root / "scripts" / "verify_release_gate.sh").as_posix(),
                 root.as_posix(), root.as_posix(), zip_path.as_posix()],
                capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300,
            )
            if result.returncode == 0:
                failures.append(f"release gate, {name}: passed a fake repository with no verifier")
            for needle in expected:
                if needle not in result.stdout:
                    failures.append(f"release gate, {name}: no {needle!r} in its output:\n{result.stdout}")
            for needle in unexpected:
                if needle in result.stdout:
                    failures.append(f"release gate, {name}: {needle!r} in its output:\n{result.stdout}")
            for needle in expected_stderr:
                if needle not in result.stderr:
                    failures.append(f"release gate, {name}: no {needle!r} in its errors:\n{result.stderr}")


def check_vcpkg_overlay_reaches_existing_build_dirs(failures: list[str]) -> None:
    # The vcpkg toolchain caches VCPKG_OVERLAY_TRIPLETS, empty when nothing set
    # it, so a build folder configured before the overlay existed only gets it
    # when the top-level CMakeLists.txt appends it and forces the cache value.
    text = _read(REPO_ROOT / "CMakeLists.txt")
    if "if(NOT DEFINED VCPKG_OVERLAY_TRIPLETS)" in text:
        failures.append("CMakeLists.txt must not skip the triplet overlay when the toolchain cached the variable")
    if "IN_LIST VCPKG_OVERLAY_TRIPLETS" not in text or not re.search(
        r'set\(VCPKG_OVERLAY_TRIPLETS "\$\{VCPKG_OVERLAY_TRIPLETS\}" CACHE STRING "" FORCE\)', text
    ):
        failures.append("CMakeLists.txt must append the triplet overlay when missing and force the cache value")
    if text.find("VCPKG_OVERLAY_TRIPLETS") > text.find("project("):
        failures.append("CMakeLists.txt must set the triplet overlay before project()")


def check_apt_installs_are_bounded(failures: list[str]) -> None:
    # 2026-10-22: an unbounded apt-get in "Install fuzz dependencies" ran into
    # the Fuzz job's limit and cancelled the v0.2.69 release run. Every apt
    # install goes through scripts/ci_apt_install.sh (bounded attempts with
    # retries) and has its own step timeout.
    script = REPO_ROOT / "scripts" / "ci_apt_install.sh"
    if not script.is_file():
        failures.append("scripts/ci_apt_install.sh is missing")
    else:
        text = _read(script)
        for needle in (
            "timeout ",
            "Acquire::Retries",
            "Acquire::http::Timeout",
            "attempts",
            "dpkg-query",
            "Dir::Etc::sourcelist",
        ):
            if needle not in text:
                failures.append(f"ci_apt_install.sh lost its bound/fallback: {needle!r}")
    for path in sorted(WORKFLOWS.glob("*.yml")):
        text = _read(path)
        if re.search(r"\bapt-get\b", text):
            failures.append(f"{path.name}: call scripts/ci_apt_install.sh instead of apt-get")
        for match in re.finditer(r"^( +)- name: ([^\n]*)\n((?:\1  [^\n]*\n)*)", text, re.M):
            body = match.group(3)
            if "ci_apt_install.sh" in body and not re.search(r"^\s+timeout-minutes:\s*\d+", body, re.M):
                failures.append(f"{path.name}: step {match.group(2).strip()!r} needs a step timeout-minutes")


def main() -> int:
    failures: list[str] = []
    check_clang_tidy_is_wired(failures)
    check_clang_tidy_rejects_test_only_entries(failures)
    check_release_notes_rc_fallback(failures)
    check_markdown_has_no_strikethrough_ranges(failures)
    check_release_prerelease_classification(failures)
    check_fuzzers_are_wired(failures)
    check_sanitizers_are_wired(failures)
    check_windows_tests_are_wired(failures)
    check_test_runs_are_bounded(failures)
    check_windows_build_retries_once(failures)
    check_docs_only_skip_is_pr_only(failures)
    check_docs_only_detector_behaviour(failures)
    check_release_gate_behaviour(failures)
    check_dump_stress_repeats_only_after_a_build(failures)
    check_pull_request_tidy_scope(failures)
    check_compiler_cache_is_ci_only(failures)
    check_vcpkg_overlay_reaches_existing_build_dirs(failures)
    check_workflows_are_pinned_and_bounded(failures)
    check_windows_setup_action(failures)
    check_release_job_hardening(failures)
    check_apt_installs_are_bounded(failures)

    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1

    print("ci wiring tests passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
