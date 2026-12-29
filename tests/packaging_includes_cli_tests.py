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
SCRIPTS_DIR = REPO_ROOT / "scripts"
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))


def _load_release_contract():
    contract_path = SCRIPTS_DIR / "release_contract.py"
    spec = importlib.util.spec_from_file_location("release_contract", contract_path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"Failed to load release contract module: {contract_path}")

    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


_RELEASE_CONTRACT = _load_release_contract()
REQUIRED_ZIP_ENTRIES = tuple(_RELEASE_CONTRACT.REQUIRED_ZIP_ENTRIES)
EXCLUDED_WINUI_TOP_LEVEL_DIRS = frozenset(
    _RELEASE_CONTRACT.EXCLUDED_WINUI_TOP_LEVEL_DIRS
)
REQUIRED_WINUI_BUILD_OUTPUTS = tuple(_RELEASE_CONTRACT.REQUIRED_WINUI_BUILD_OUTPUTS)
find_winui_build_root = _RELEASE_CONTRACT.find_winui_build_root
# Any account name, written the Linux, WSL or Windows way. A literal name would
# only catch one machine.
_HOME_PATH_PATTERN = re.compile(r"[\\/](?:home|users)[\\/]+[\w.-]+", re.IGNORECASE)


def _load_smoke_script():
    path = SCRIPTS_DIR / "smoke_release_zip.py"
    spec = importlib.util.spec_from_file_location("smoke_release_zip_for_tests", path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"Failed to load packaged smoke module: {path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


_SMOKE_SCRIPT = _load_smoke_script()


def _touch(path: Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(b"x")


def _check_smoke_identity_family_contract() -> None:
    with tempfile.TemporaryDirectory(prefix="skydiag_smoke_identity_") as td:
        root = Path(td)
        output = root / "out"
        output.mkdir()
        dump = root / "release-smoke.dmp"
        dump.write_bytes(b"valid synthetic dump bytes")
        stat = dump.stat()
        identity = {
            "schema": "skydiag.dump_identity.v1",
            "sha256": _SMOKE_SCRIPT._sha256_path(dump),
            "size_bytes": stat.st_size,
            "last_write_time_utc_100ns": (
                stat.st_mtime_ns // 100
                + _SMOKE_SCRIPT.WINDOWS_EPOCH_FILETIME_100NS
            ),
        }
        summary_data = {
            "schema": {"name": "SkyrimDiagSummary", "version": 2},
            "dump_identity": identity,
            "summary_sentence": "identity-family smoke fixture",
        }
        summary_text = json.dumps(summary_data, sort_keys=True) + "\n"
        legacy_summary = output / "release-smoke_SkyrimDiagSummary.json"
        legacy_report = output / "release-smoke_SkyrimDiagReport.txt"
        legacy_summary.write_text(summary_text, encoding="utf-8")
        legacy_report.write_text("same report\n", encoding="utf-8")

        family_dir = (
            output
            / ".skydiag-analysis"
            / identity["sha256"]
            / (
                f"{identity['size_bytes']:016x}."
                f"{identity['last_write_time_utc_100ns']:016x}"
            )
        )
        family_dir.mkdir(parents=True)
        family_summary = family_dir / "Summary.json"
        family_report = family_dir / "Report.txt"
        family_summary.write_text(summary_text, encoding="utf-8")
        family_report.write_text("same report\n", encoding="utf-8")

        _SMOKE_SCRIPT._validate_analysis_artifacts(output, dump)

        mismatched = dict(summary_data)
        mismatched["dump_identity"] = dict(identity)
        mismatched["dump_identity"]["size_bytes"] += 1
        family_summary.write_text(
            json.dumps(mismatched, sort_keys=True) + "\n", encoding="utf-8"
        )
        try:
            _SMOKE_SCRIPT._validate_analysis_artifacts(output, dump)
        except RuntimeError as exc:
            assert "different dump_identity" in str(exc), str(exc)
        else:
            raise AssertionError(
                "packaged smoke accepted a mismatched dump identity family"
            )


# What package.py and its provenance read from the repository root.
PACKAGING_FIXTURE_FILES = (
    "scripts/package.py",
    "scripts/build_root.py",
    "scripts/release_contract.py",
    "scripts/write_build_provenance.py",
    "CMakeLists.txt",
    "vcpkg.json",
    "NOTICE",
    "COPYING",
    "dist/SkyrimDiag.ini",
    "dist/SkyrimDiagHelper.ini",
)


def _git(root: Path, *args: str) -> None:
    subprocess.run(["git", "-C", str(root), *args], check=True, capture_output=True)


def _packaging_fixture_repo(root: Path) -> Path:
    """A committed copy of what packaging reads, so its provenance cannot be
    changed by edits to the real checkout while the test runs: the checks hash
    the whole working tree several times, under WSL for minutes (Linux git sees
    every file of a Windows CRLF checkout as modified), and another session or
    an editor saving a file in between failed the test with a source state
    mismatch."""
    for rel in PACKAGING_FIXTURE_FILES:
        target = root / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(REPO_ROOT / rel, target)
    shutil.copytree(REPO_ROOT / "dump_tool" / "data", root / "dump_tool" / "data")
    # The scripts import each other: their bytecode must not dirty the copy.
    (root / ".gitignore").write_text("__pycache__/\n", encoding="utf-8")
    _git(root, "init", "-q")
    _git(root, "config", "user.email", "tests@example.invalid")
    _git(root, "config", "user.name", "SkyrimDiag Tests")
    _git(root, "add", ".")
    _git(root, "commit", "-q", "-m", "packaging fixture")
    return root


def main() -> int:
    agents_md = (REPO_ROOT / "AGENTS.md").read_text(encoding="utf-8")
    development_md = (REPO_ROOT / "docs" / "DEVELOPMENT.md").read_text(encoding="utf-8")
    prerelease_template_path = REPO_ROOT / "docs" / "release" / "PRERELEASE_NOTES_TEMPLATE.md"
    release_workflow = (REPO_ROOT / ".github" / "workflows" / "release.yml").read_text(
        encoding="utf-8"
    )
    gate_script = (REPO_ROOT / "scripts" / "verify_release_gate.sh").read_text(encoding="utf-8")
    zip_verifier = (REPO_ROOT / "scripts" / "verify_release_zip.py").read_text(
        encoding="utf-8"
    )
    smoke_script = (REPO_ROOT / "scripts" / "smoke_release_zip.py").read_text(
        encoding="utf-8"
    )
    build_win_script = (REPO_ROOT / "scripts" / "build-win.cmd").read_text(encoding="utf-8")
    build_winui_script = (REPO_ROOT / "scripts" / "build-winui.cmd").read_text(encoding="utf-8")
    plugin_cmake = (REPO_ROOT / "plugin" / "CMakeLists.txt").read_text(encoding="utf-8")
    plugin_info_template = (
        REPO_ROOT / "cmake" / "SkyrimDiagPluginInfo.cpp.in"
    ).read_text(encoding="utf-8")
    winui_project = (
        REPO_ROOT / "dump_tool_winui" / "SkyrimDiagDumpToolWinUI.csproj"
    ).read_text(encoding="utf-8")
    winui_manifest_template = (
        REPO_ROOT / "dump_tool_winui" / "app.manifest.in"
    ).read_text(encoding="utf-8")
    linux_workflow = (REPO_ROOT / ".github" / "workflows" / "linux-tests.yml").read_text(encoding="utf-8")
    ci_workflow = (REPO_ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
    smoke_workflow_path = REPO_ROOT / ".github" / "workflows" / "winui-headless-smoke.yml"
    smoke_workflow = smoke_workflow_path.read_text(encoding="utf-8")
    build_win_from_wsl = (REPO_ROOT / "scripts" / "build-win-from-wsl.sh").read_text(
        encoding="utf-8"
    )
    build_winui_from_wsl = (
        REPO_ROOT / "scripts" / "build-winui-from-wsl.sh"
    ).read_text(encoding="utf-8")
    release_zip_name = getattr(_RELEASE_CONTRACT, "release_zip_name", None)
    release_zip_glob = getattr(_RELEASE_CONTRACT, "release_zip_glob", None)

    assert callable(release_zip_name), (
        "release contract must expose a helper for versioned release zip names"
    )
    assert callable(release_zip_glob), (
        "release contract must expose a helper for release zip globbing"
    )
    assert release_zip_name("v0.2.44") == "Tullius_ctd_loger_v0.2.44.zip", (
        "release zip helper must preserve the Git tag in the asset filename"
    )
    assert release_zip_glob() == "Tullius_ctd_loger_v*.zip", (
        "release zip glob helper must match versioned release assets"
    )

    assert "scripts/release_contract.py" in gate_script, (
        "release gate must sync release_contract.py to catch mirror drift"
    )
    assert "scripts/verify_release_zip.py" in gate_script, (
        "release gate must sync and run the reusable release zip verifier"
    )
    assert "scripts/analyze_bucket_quality.py" in gate_script, (
        "release gate must sync the optional reviewed-corpus quality checker"
    )
    assert "release_zip_name" in gate_script and "project_version" in gate_script, (
        "release gate must resolve one exact versioned zip name when no path is supplied"
    )
    assert "scripts/verify_release_gate.sh" in gate_script, (
        "release gate must sync verify_release_gate.sh to catch mirror drift"
    )
    assert "scripts/build-win.cmd" in gate_script, (
        "release gate must sync build-win.cmd alongside packaging scripts"
    )
    assert 'WINUI_BUILD_ROOT="${OUTPUT_ROOT}/build-winui"' in gate_script, (
        "release gate must use the exact WinUI publish path instead of recursively selecting a candidate"
    )
    assert "cygpath -u" in gate_script, (
        "release gate must normalize Windows publish paths before bash file existence checks"
    )
    assert "%$'\\r'}" in gate_script, (
        "release gate must trim Windows CRLF output from Python helper snippets before path checks"
    )
    assert "DEFAULT_REPO_ROOT" in gate_script, (
        "release gate must derive its default repo root from its own script location"
    )
    assert 'WIN_ROOT="${2:-${REPO_ROOT}}"' in gate_script, (
        "release gate must default to the current repo root after the Windows drive relocation"
    )
    home_path = _HOME_PATH_PATTERN.search(gate_script)
    assert home_path is None, (
        f"release gate must not name a folder under a user's home: {home_path.group()}"
    )
    assert "SKYDIAG_QUALITY_CORPUS" in gate_script, (
        "release gate must support a reviewed real-incident corpus"
    )
    assert "SKIPPED (not measured" in gate_script, (
        "missing real-incident corpus must be reported as unmeasured, not passed"
    )
    for verifier_contract in (
        "architecture-neutral managed PE",
        "release payload contains no PE .exe/.dll entries",
        "PDB must not be shipped",
        "packaged file differs from current build",
        "release zip filename mismatch",
        "binary version mismatch",
        "SKSE plugin metadata version mismatch",
        "package provenance build manifest mismatch",
    ):
        assert verifier_contract in zip_verifier, (
            f"release zip verifier missing hard contract: {verifier_contract}"
        )
    assert "nlohmann-json3-dev" in linux_workflow, (
        "Linux workflow must install nlohmann-json3-dev before configuring CMake tests"
    )
    assert "scripts/smoke_release_zip.py" in gate_script, (
        "the hard release gate must execute the packaged launcher smoke"
    )
    assert "verify_release_gate.sh" in ci_workflow, (
        "main CI must execute the hard gate that includes packaged launcher smoke"
    )
    assert smoke_workflow_path.is_file(), (
        "manual WinUI smoke workflow must exist"
    )
    assert "workflow_dispatch" in smoke_workflow, (
        "manual WinUI smoke workflow must be runnable on demand"
    )
    assert "release_zip_name" in release_workflow, (
        "release workflow must resolve the zip asset name from the release contract helper"
    )
    assert "verify_release_gate.sh" in release_workflow, (
        "tag releases must pass the hard gate before GitHub Release creation"
    )
    assert "Verify public release readback" in release_workflow, (
        "tag releases must download and verify the authoritative public asset"
    )
    assert "--require-clean" in release_workflow and "Get-FileHash" in release_workflow, (
        "public release readback must enforce clean provenance and byte identity"
    )
    assert '${{ steps.release_zip.outputs.zip_path }}' in ci_workflow, (
        "CI must pass the exact newly packaged zip path to the hard gate"
    )
    assert "dist/Tullius_ctd_loger.zip" not in release_workflow, (
        "release workflow must not publish an unversioned zip asset"
    )
    assert "timeout-minutes: 2" in smoke_workflow, (
        "manual smoke workflow must cap the smoke step duration"
    )
    assert "scripts/smoke_release_zip.py" in smoke_workflow, (
        "manual smoke workflow must use the same extracted-package smoke as the release gate"
    )
    assert "SkyrimDiagDumpToolWinUI.exe" in smoke_script, (
        "packaged smoke must execute the top-level WinUI launcher"
    )
    assert "skydiag_minidump_fixture_writer.exe" in smoke_script, (
        "packaged smoke must generate a valid minidump through the native fixture writer"
    )
    assert "_SkyrimDiagReport.txt" in smoke_script and "_SkyrimDiagSummary.json" in smoke_script, (
        "packaged smoke must require the real report artifacts"
    )
    assert ".skydiag-analysis" in smoke_script and "dump_identity" in smoke_script, (
        "packaged smoke must validate the authoritative dump identity family"
    )
    _check_smoke_identity_family_contract()
    assert 'pushd "%~dp0.."' in build_win_script, (
        "build-win.cmd must self-map the repo root so WSL/UNC launches do not break cmd/lib.exe"
    )
    assert "popd" in build_win_script, (
        "build-win.cmd must restore the working directory after UNC-safe pushd handling"
    )
    assert 'pushd "%~dp0.."' in build_winui_script, (
        "build-winui.cmd must self-map the repo root so WSL/UNC launches stay on a drive path"
    )
    assert "popd" in build_winui_script, (
        "build-winui.cmd must restore the working directory after UNC-safe pushd handling"
    )
    assert "wslpath -w" in build_win_from_wsl, (
        "build-win-from-wsl.sh must convert the batch path to a Windows absolute path"
    )
    assert "powershell.exe" in build_win_from_wsl, (
        "build-win-from-wsl.sh must invoke Windows PowerShell with the absolute batch path"
    )
    assert "wslpath -w" in build_winui_from_wsl, (
        "build-winui-from-wsl.sh must convert the batch path to a Windows absolute path"
    )
    assert "powershell.exe" in build_winui_from_wsl, (
        "build-winui-from-wsl.sh must invoke Windows PowerShell with the absolute batch path"
    )
    assert "bash scripts/build-win-from-wsl.sh" in agents_md, (
        "AGENTS build guide must document the WSL build wrapper entry point"
    )
    assert "bash scripts/build-winui-from-wsl.sh" in agents_md, (
        "AGENTS build guide must document the WSL WinUI build wrapper entry point"
    )
    assert "--out dist/Tullius_ctd_loger.zip" not in agents_md, (
        "AGENTS packaging entry point must not create an unversioned release zip"
    )
    assert "Release decisions use the local verification commands in this file as the source of truth." in agents_md, (
        "AGENTS build guide must state that local verification is the release source of truth"
    )
    assert ".github/workflows/winui-headless-smoke.yml" in agents_md, (
        "AGENTS build guide must point to the manual WinUI headless smoke workflow"
    )
    assert "bash scripts/build-win-from-wsl.sh" in development_md, (
        "DEVELOPMENT.md must document the WSL build wrapper entry point"
    )
    assert "bash scripts/build-winui-from-wsl.sh" in development_md, (
        "DEVELOPMENT.md must document the WSL WinUI build wrapper entry point"
    )
    assert "Local verification is the release source of truth for this repository." in development_md, (
        "DEVELOPMENT.md must state that release decisions are based on local verification"
    )
    assert "GitHub Actions is optional/reference only" in development_md, (
        "DEVELOPMENT.md must mark GitHub Actions as optional/reference"
    )
    assert "dist/Tullius_ctd_loger_v<version>.zip" in development_md, (
        "DEVELOPMENT.md must document versioned release zip names"
    )
    assert "--out dist/Tullius_ctd_loger.zip" not in development_md, (
        "DEVELOPMENT.md must not recommend an unversioned release zip"
    )
    assert ".github/workflows/winui-headless-smoke.yml" in development_md, (
        "DEVELOPMENT.md must document the manual WinUI smoke workflow path"
    )
    assert "cmd.exe /c scripts\\\\build-win.cmd" in development_md, (
        "DEVELOPMENT.md must explain that relative cmd.exe launches from WSL are not supported"
    )
    assert "SkyrimDiagDumpToolWinUI.runtimeconfig.json" in build_winui_script, (
        "build-winui.cmd must require WinUI runtimeconfig sidecar when selecting output"
    )
    assert "SkyrimDiagDumpToolWinUI.deps.json" in build_winui_script, (
        "build-winui.cmd must require WinUI deps sidecar when selecting output"
    )
    assert not (REPO_ROOT / "plugin" / "src" / "PluginInfo.cpp").exists(), (
        "stale hand-written SKSE version metadata must not coexist with the generated source"
    )
    assert "SkyrimDiagPluginInfo.cpp.in" in plugin_cmake, (
        "plugin metadata must be generated from the root CMake version"
    )
    for component in (
        "@CMAKE_PROJECT_VERSION_MAJOR@",
        "@CMAKE_PROJECT_VERSION_MINOR@",
        "@CMAKE_PROJECT_VERSION_PATCH@",
    ):
        assert component in plugin_info_template, (
            f"generated SKSE metadata missing project-version component: {component}"
        )
    assert "SkyrimDiagVersion" in winui_project and "FileVersion" in winui_project, (
        "WinUI assembly/file metadata must receive the canonical project version"
    )
    assert "SkyrimDiagApplicationManifest" in winui_project, (
        "WinUI build must require the generated versioned application manifest"
    )
    assert '@SKYDIAG_VERSION@.0' in winui_manifest_template, (
        "WinUI application manifest must be generated from the project version"
    )
    assert "generate_winui_manifest.py" in build_winui_script, (
        "build-winui.cmd must generate the application manifest before publish"
    )
    assert "write_build_provenance.py" in build_winui_script, (
        "build-winui.cmd must bind the exact publish output to source provenance"
    )
    for runtime_asset in (
        "Microsoft.WindowsAppRuntime.Bootstrap.dll",
        "Microsoft.WindowsAppRuntime.dll",
        "Microsoft.WindowsAppRuntime.pri",
        "Microsoft.ui.xaml.dll",
        "Microsoft.UI.pri",
        "CoreMessagingXP.dll",
    ):
        assert runtime_asset in REQUIRED_WINUI_BUILD_OUTPUTS, (
            f"release contract must require self-contained WinUI runtime asset: {runtime_asset}"
        )
        assert runtime_asset in build_winui_script, (
            f"build-winui.cmd must reject incomplete self-contained output: {runtime_asset}"
        )
    assert "dotnet publish" in build_winui_script, (
        "build-winui.cmd must publish the WinUI viewer instead of using a framework-dependent build"
    )
    assert "--self-contained true" in build_winui_script, (
        "build-winui.cmd must produce a self-contained .NET WinUI publish"
    )
    assert "WindowsAppSDKSelfContained=true" in build_winui_script, (
        "build-winui.cmd must self-contain Windows App SDK runtime files"
    )
    assert '--output "%STAGING_OUT%"' in build_winui_script, (
        "build-winui.cmd must force dotnet publish into one exact staging directory"
    )
    assert 'set "WINUI_PLATFORM=x64"' in build_winui_script, (
        "build-winui.cmd must make the MSBuild platform independent of the caller environment"
    )
    assert "-p:Platform=%WINUI_PLATFORM%" in build_winui_script, (
        "build-winui.cmd must pass the canonical x64 platform explicitly to dotnet publish"
    )
    assert r"bin\%WINUI_PLATFORM%\Release" in build_winui_script, (
        "build-winui.cmd must read XAML assets from the explicit x64 output tree"
    )
    assert r"obj\%WINUI_PLATFORM%\Release" in build_winui_script, (
        "build-winui.cmd must isolate the explicit x64 intermediate tree"
    )
    assert 'if exist "%XAML_BUILD_ROOT%" rmdir /s /q "%XAML_BUILD_ROOT%"' in build_winui_script, (
        "build-winui.cmd must clear the exact XAML output tree before publish"
    )
    assert build_winui_script.count('if exist "%XAML_BUILD_ROOT%"') >= 2, (
        "build-winui.cmd must verify that the exact XAML output tree was deleted"
    )
    assert (
        'if exist "%XAML_INTERMEDIATE_ROOT%" rmdir /s /q "%XAML_INTERMEDIATE_ROOT%"'
        in build_winui_script
    ), "build-winui.cmd must clear the exact XAML intermediate tree before publish"
    assert build_winui_script.count('if exist "%XAML_INTERMEDIATE_ROOT%"') >= 2, (
        "build-winui.cmd must verify that the exact XAML intermediate tree was deleted"
    )
    assert r"dump_tool_winui\bin\Release" not in build_winui_script, (
        "build-winui.cmd must not depend on the environment-sensitive platformless output path"
    )
    assert 'if exist "%STAGING_OUT%" rmdir /s /q "%STAGING_OUT%"' in build_winui_script, (
        "build-winui.cmd must clear staging before publish so stale output cannot pass"
    )
    assert "BUILD_OUT_RID" not in build_winui_script and "BUILD_OUT_X64" not in build_winui_script, (
        "build-winui.cmd must not select among stale candidate publish directories"
    )
    assert 'move "%STAGING_OUT%" "%OUT%"' in build_winui_script, (
        "build-winui.cmd must install only the freshly validated staging output"
    )
    assert prerelease_template_path.is_file(), (
        "prerelease release-notes template must exist at docs/release/PRERELEASE_NOTES_TEMPLATE.md"
    )
    prerelease_template = prerelease_template_path.read_text(encoding="utf-8")
    for heading in (
        "## 핵심 변경",
        "## WinUI / 사용성",
        "## 엔진 변경",
        "## 빌드 / 운영",
        "## 주의사항",
        "## 검증",
    ):
        assert heading in prerelease_template, (
            f"prerelease template must include required section heading: {heading}"
        )
    assert "로컬 검증 결과를 우선 적습니다" in prerelease_template, (
        "prerelease template must prefer local verification results over CI status summaries"
    )
    assert "PRERELEASE_NOTES_TEMPLATE.md" in development_md, (
        "DEVELOPMENT.md must point to the prerelease release-notes template"
    )
    assert "--notes-file" in development_md, (
        "DEVELOPMENT.md must document the gh release --notes-file flow"
    )
    assert "Do not block prerelease solely on GitHub Actions." in development_md, (
        "DEVELOPMENT.md release checklist must keep prerelease decisions tied to local verification"
    )
    assert "Windows-only synthetic helper runtime trigger checks:" in development_md, (
        "DEVELOPMENT.md must document the game-off helper runtime trigger checks"
    )
    assert "This is not an analysis-quality regression suite." in development_md, (
        "DEVELOPMENT.md must distinguish runtime trigger checks from analysis-quality regression"
    )
    for runtime_test in (
        "skydiag_helper_runtime_smoke_tests.exe",
        "skydiag_helper_false_positive_runtime_tests.exe",
        "skydiag_helper_hang_runtime_tests.exe",
    ):
        assert runtime_test in development_md, (
            f"DEVELOPMENT.md must document the Windows helper runtime test executable: {runtime_test}"
        )
    assert "run them one at a time" in development_md, (
        "DEVELOPMENT.md must require sequential execution for the helper runtime tests"
    )

    with tempfile.TemporaryDirectory(prefix="skydiag_pkg_test_") as td:
        td_path = Path(td)
        outputs = td_path / "external outputs"
        build_dir = outputs / "build-win"
        winui_dir = outputs / "build-winui"
        out_zip = td_path / "out.zip"
        fixture_root = _packaging_fixture_repo(td_path / "repo")

        # Minimal fake build artifacts expected by scripts/package.py
        (build_dir / "CMakeCache.txt").parent.mkdir(parents=True, exist_ok=True)
        (build_dir / "CMakeCache.txt").write_text(
            "CMAKE_BUILD_TYPE:STRING=RelWithDebInfo\n", encoding="utf-8"
        )
        _touch(build_dir / "bin" / "SkyrimDiag.dll")
        _touch(build_dir / "bin" / "SkyrimDiagHelper.exe")
        _touch(build_dir / "bin" / "SkyrimDiagDumpToolNative.dll")
        _touch(build_dir / "bin" / "SkyrimDiagDumpToolCli.exe")
        _touch(build_dir / "bin" / "SkyrimDiagDumpToolWinUI.exe")

        # Minimal fake WinUI publish folder.
        _touch(winui_dir / "SkyrimDiagDumpToolWinUI.exe")
        _touch(winui_dir / "SkyrimDiagDumpToolWinUI.pri")
        _touch(winui_dir / "SkyrimDiagDumpToolWinUI.runtimeconfig.json")
        _touch(winui_dir / "SkyrimDiagDumpToolWinUI.deps.json")
        _touch(winui_dir / "App.xbf")
        _touch(winui_dir / "MainWindow.xbf")
        for output in REQUIRED_WINUI_BUILD_OUTPUTS:
            _touch(winui_dir / output)
        # Nested build/publish output should be ignored by the packager.
        _touch(winui_dir / "publish" / "SkyrimDiagDumpToolWinUI.exe")
        _touch(winui_dir / "win-x64" / "SkyrimDiagDumpToolWinUI.exe")

        nested_only_dir = td_path / "nested-winui"
        for output in REQUIRED_WINUI_BUILD_OUTPUTS:
            _touch(nested_only_dir / "publish" / output)
        assert find_winui_build_root(nested_only_dir) is None, (
            "release contract must reject nested WinUI candidates instead of selecting by search order"
        )

        provenance_writer = fixture_root / "scripts" / "write_build_provenance.py"
        native_manifest = build_dir / "bin" / _RELEASE_CONTRACT.BUILD_PROVENANCE_FILENAME
        native_command = [
            sys.executable,
            str(provenance_writer),
            "--repo-root",
            str(fixture_root),
            "--output",
            str(native_manifest),
            "--kind",
            "native",
            "--configuration",
            "RelWithDebInfo",
        ]
        for filename, _ in _RELEASE_CONTRACT.NATIVE_BUILD_ZIP_MAPPINGS:
            native_command.extend(
                ["--artifact", f"{filename}={build_dir / 'bin' / filename}"]
            )
        subprocess.run(native_command, check=True, cwd=fixture_root)
        native_provenance = json.loads(native_manifest.read_text(encoding="utf-8"))
        assert native_provenance["git_dirty"] is False, (
            "the packaging fixture is a clean commit, not the working checkout"
        )
        subprocess.run(
            [
                sys.executable,
                str(provenance_writer),
                "--repo-root",
                str(fixture_root),
                "--output",
                str(winui_dir / _RELEASE_CONTRACT.BUILD_PROVENANCE_FILENAME),
                "--kind",
                "winui",
                "--configuration",
                "Release",
                "--artifact-root",
                str(winui_dir),
            ],
            check=True,
            cwd=fixture_root,
        )

        proc = subprocess.run(
            [
                sys.executable,
                str(fixture_root / "scripts" / "package.py"),
                "--build-dir",
                str(build_dir),
                "--winui-dir",
                str(winui_dir),
                "--config",
                "RelWithDebInfo",
                "--out",
                str(out_zip),
                "--no-pdb",
            ],
            cwd=str(fixture_root),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        if proc.returncode != 0:
            raise AssertionError(
                f"package.py failed ({proc.returncode})\\nstdout:\\n{proc.stdout}\\nstderr:\\n{proc.stderr}"
            )

        assert out_zip.is_file(), "package.py did not produce zip"

        # Defaults must use this build, not old artifacts under the source tree.
        subprocess.run(
            [sys.executable, str(fixture_root / "scripts" / "package.py"), "--no-pdb"],
            cwd=fixture_root,
            env={**os.environ, "SKYDIAG_BUILD_ROOT": str(outputs)},
            check=True,
        )
        version = _RELEASE_CONTRACT.project_version(fixture_root)
        default_zip = outputs / "dist" / _RELEASE_CONTRACT.release_zip_name(f"v{version}")
        assert default_zip.read_bytes() == out_zip.read_bytes()
        assert not (fixture_root / "dist" / default_zip.name).exists()

        for output in REQUIRED_WINUI_BUILD_OUTPUTS:
            assert (winui_dir / output).is_file(), (
                f"Expected fake WinUI build output for contract check: {output}"
            )

        with zipfile.ZipFile(out_zip, "r") as zf:
            names = set(zf.namelist())

        for entry in REQUIRED_ZIP_ENTRIES:
            assert entry in names, f"Missing required zip entry in zip: {entry}"

        assert "SKSE/Plugins/SkyrimDiagWinUI/SkyrimDiagDumpToolWinUI.exe" in names, (
            "Expected top-level WinUI launcher exe to remain easy to find"
        )
        assert "SKSE/Plugins/SkyrimDiagWinUI/app/SkyrimDiagDumpToolWinUI.exe" in names, (
            "Expected self-contained WinUI app exe to live under the app subfolder"
        )
        assert "SKSE/Plugins/SkyrimDiagWinUI/app/SkyrimDiagDumpToolNative.dll" in names, (
            "Expected native analyzer DLL beside the real WinUI app executable"
        )
        assert "SKSE/Plugins/SkyrimDiagWinUI/SkyrimDiagDumpToolNative.dll" not in names, (
            "Top-level WinUI folder should expose the launcher, not mixed runtime/native sidecars"
        )

        assert "SKSE/Plugins/SkyrimDiag.ini" in names, (
            "Expected SkyrimDiag.ini to be packaged"
        )
        assert "SKSE/Plugins/SkyrimDiagHelper.ini" in names, (
            "Expected SkyrimDiagHelper.ini to be packaged"
        )

        for nested_dir in sorted(EXCLUDED_WINUI_TOP_LEVEL_DIRS):
            forbidden_prefix = f"SKSE/Plugins/SkyrimDiagWinUI/{nested_dir}/"
            assert not any(name.startswith(forbidden_prefix) for name in names), (
                f"Nested WinUI output must not be packaged: {forbidden_prefix}"
            )

        data_root = fixture_root / "dump_tool" / "data"
        expected_data = [
            p.relative_to(data_root).as_posix()
            for p in data_root.rglob("*")
            if p.is_file()
        ]
        assert expected_data, "Expected at least one dump_tool/data file in repository"
        for rel in expected_data:
            plugin_data_path = f"SKSE/Plugins/data/{rel}"
            winui_data_path = f"SKSE/Plugins/SkyrimDiagWinUI/app/data/{rel}"
            assert plugin_data_path in names, (
                f"Missing plugin data file in zip: {plugin_data_path}"
            )
            assert winui_data_path in names, (
                f"Missing WinUI data file in zip: {winui_data_path}"
            )

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
