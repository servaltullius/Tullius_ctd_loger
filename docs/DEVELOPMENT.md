# Development (Contributors)

Check the [changelog](../CHANGELOG.md) for released and unreleased changes. If your checkout includes local verification reports, `build-verification/현황.md` identifies the build that was tested and the checks still pending. The reports are kept outside Git.

For end-users (player-facing docs), start here:
- `README.md` (English main)
- `docs/README_KO.md` (Korean expanded)
- `docs/BETA_TESTING.md` (issue reporting guide)

This repository contains an MVP implementation of the design in:
- `doc/1.툴리우스_ctd_로거_개발명세서.md`
- `doc/2.코드골격참고.md`

## What's Included

- SKSE plugin (DLL): shared-memory blackbox ringbuffer, main-thread heartbeat, passive crash mark (VEH)
  - Optional: recent resource load log (e.g. `.nif/.hkx/.tri`)
  - Optional: best-effort hitch/stutter signal (PerfHitch)
- Helper (EXE): attach/monitor, hang detection, WCT capture, MiniDumpWriteDump with user streams (blackbox, WCT JSON, plugin scan, GPU memory)
- DumpTool (CLI + WinUI + native analyzer DLL):
  - Headless CLI: `SkyrimDiagDumpToolCli.exe`
  - WinUI launcher: `SkyrimDiagWinUI/SkyrimDiagDumpToolWinUI.exe`
  - Self-contained WinUI app/runtime/native analyzer: `SkyrimDiagWinUI/app/`

## Install (MO2) (Local Testing)

Install as a mod with:
- `SKSE/Plugins/SkyrimDiag.dll`
- `SKSE/Plugins/SkyrimDiag.ini`
- `SKSE/Plugins/SkyrimDiagHelper.exe`
- `SKSE/Plugins/SkyrimDiagHelper.ini`
- `SKSE/Plugins/SkyrimDiagDumpToolCli.exe`
- `SKSE/Plugins/SkyrimDiagWinUI/SkyrimDiagDumpToolWinUI.exe`
- `SKSE/Plugins/SkyrimDiagWinUI/app/SkyrimDiagDumpToolWinUI.exe`
- `SKSE/Plugins/SkyrimDiagWinUI/app/SkyrimDiagDumpToolNative.dll`

Default behavior: launching SKSE will auto-start the helper (`AutoStartHelper=1` in `SkyrimDiag.ini`).

Runtime prerequisites for release distribution:
- WinUI release builds are self-contained (`v0.2.52+`). In `v0.2.53+`, the easy-to-find top-level `SkyrimDiagDumpToolWinUI.exe` is a native launcher and the .NET + Windows App SDK files live under `SkyrimDiagWinUI/app/`.
- Microsoft Visual C++ Redistributable 2015-2022 (x64): https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist

## Use (For Testing)

- Outputs:
  - Dumps/WCT/stats are written by the helper. Set `OutputDir` in `SkyrimDiagHelper.ini` for an easy-to-find folder.
  - Startup preflight output: `SkyrimDiag_Preflight.json` (`EnableCompatibilityPreflight=1`)
  - WER LocalDumps hint: `SkyrimDiag_WER_LocalDumps_Hint.txt` (`EnableWerDumpFallbackHint=1`), written when a crash's dump could not be written, or when the game ended with a non-zero exit code and no crash on record (not when the game appears to have been closed while frozen or quitting)
- Manual capture:
  - `Ctrl+Shift+Backspace` (`ManualCaptureHotkey` in `SkyrimDiagHelper.ini`) writes a dump + WCT JSON (snapshot / capture evidence during a problematic moment).
  - Not `Ctrl+Shift+F12` (the default up to v0.2.68-rc3): Crash Logger polls those keys for its thread dump, which can deadlock the game, and fires on any chord that holds them all. The preflight check `CRASH_LOGGER_HOTKEY_COLLISION` warns when the configured hotkey does.
- Dump analysis (no WinDbg required):
  - Helper can auto-run analysis after a dump is written (`AutoAnalyzeDump=1` in `SkyrimDiagHelper.ini`).
  - Viewer auto-open policy is configured via `SkyrimDiagHelper.ini` (see `dist/SkyrimDiagHelper.ini` for defaults).

DumpTool language:
- Headless CLI: `SkyrimDiagDumpToolCli.exe --lang en|ko <dump> [--out-dir <dir>]`
- WinUI: `SkyrimDiagDumpToolWinUI.exe --lang en|ko <dump>`
  - Compatibility flags accepted and ignored (single layout): `--simple-ui`, `--advanced-ui`; the helper's `AutoOpenViewerBeginnerMode` key that selects them is deprecated

## Validate (Optional)

For in-game validation without waiting:
- In `SkyrimDiag.ini`, set `EnableTestHotkeys=1`
  - `Ctrl+Shift+F10` intentional crash (tests crash capture)
  - `Ctrl+Shift+F11` intentional hang on the main thread (tests hang detection + WCT/dump)

## CI (GitHub Actions)

- Local verification is the release source of truth for this repository.
- GitHub Actions is optional/reference only and should not be the sole release gate.
- Main workflow: `.github/workflows/ci.yml`
- Main workflow scope: Linux tests, Windows build/package/gate, complete Windows production clang-tidy coverage, extracted-package launcher smoke, and repo guard checks
- Main workflow triggers: pull requests, pushes to `main`, and `workflow_dispatch` for any other branch. A newer push to the same pull request cancels its in-flight run; every commit pushed to `main` keeps its own run.
- A pull request that only changes documentation (`*.md`, `docs/`, `doc/`) skips the Windows job (the `Detect docs-only PR` job decides; a rename counts both paths). Pushes to `main` and releases always run it.
- On a pull request the Windows clang-tidy step lints only the production `.cpp` files the PR changes, and the full set when a header, `CMakeLists.txt`, `.clang-tidy`, `vcpkg.json` or the runner itself changes (`scripts/run_clang_tidy.py --changed-since <base>`). Pushes to `main` and releases always lint the full set.
- The CI Windows job caches compiles with sccache (GitHub Actions cache; `mozilla-actions/sccache-action` pinned by commit). sccache cannot cache `/Zi`, so CI configures `-DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded` (`/Z7`); the linker still writes the same PDB files. A cache outage compiles without the cache (`SCCACHE_IGNORE_SERVER_IO_ERROR=1`). The release workflow and local builds do not use it and keep compiling with `/Zi`, so a `/Zi`-only problem (for example compiler PDB contention) first shows up there.
- Windows CI also caches the built `CommonLibSSE.lib`. The key covers the submodule commit, MSVC and SDK versions, Ninja commands, vcpkg port ABIs, triplet and hde64 inputs. On an exact hit CI verifies the archive's SHA-256 and uses it as input to the same CommonLibSSE target. A miss or a bad archive takes the ordinary source build with PCH enabled. Both Windows workflows run CTest with `--parallel 3 --output-on-failure --timeout 600`.
- The release workflow starts three jobs together. Linux runs unit tests, ASan+UBSan, clang-tidy and parser fuzzing. Windows tidy generates the analyzer header and lints all production sources. Build + Release compiles from source, builds WinUI, runs Windows tests, packages the ZIP and symbols, runs the hard gate including the launcher smoke, and resolves the release notes.
- On a version tag push, Build + Release uploads a draft and verifies the downloaded ZIP against the local artifact. Publish waits for all three jobs to succeed before making the draft public. Rerunning Build + Release for that tag replaces a leftover draft.
- To rehearse on a branch, dispatch `release.yml` and supply the release tag whose notes and package name should be checked, for example `gh workflow run release.yml --ref main -f tag=v0.2.82-rc3`. The rehearsal finishes after packaging the symbols. Draft creation, GitHub asset readback and publication run only on a tag push.
- Manual rerun of the same packaged WinUI smoke: `.github/workflows/winui-headless-smoke.yml`
- Manual smoke trigger: `workflow_dispatch`
- In-game checks of known causes: `tools/crash_tester` (built only with `-DSKYDIAG_CRASH_TESTER=ON`, never packaged) is an SKSE plugin that causes crashes and freezes of known cause, by hotkey or unattended through `CrashTester.ini`; see its README.
- Manual dump stress: `.github/workflows/dump-stress.yml` runs 16 shards (usually 16 runner hosts). Each prints its host details, optionally runs the whole Windows suite once (`full_suite_first`), then repeats selected tests (default: the helper smoke and crash dump context tests) until the first failure. It found the CI-only crash-dump failure (`0x800706F8`, earlier misread as `ERROR_PARTIAL_COPY`) on AMX hosts with Server 2022 dbghelp, fixed in v0.2.60-rc3. `io_trace` (default on) makes a failing dump report the failed file write. Run: `gh workflow run dump-stress.yml --ref main`. `-f defender_exclusion=true` excludes the workspace and test executables from Microsoft Defender.

### Local build paths

Run `python scripts/build_root.py` (or `python3` in WSL) from the checkout. If the drive has a top-level `skyrim-build` directory, the tools use its checkout-named subdirectory. Windows and the corresponding WSL mount resolve the same files. Without that shared folder the traditional checkout layout remains available for CI and standalone clones. An absolute `SKYDIAG_BUILD_ROOT` overrides both. Use distinct roots for checkouts of the same name and use the host's path syntax. WSL wrappers translate the override for Windows.

Builds, WinUI intermediates and the versioned ZIP go under that root. The two tracked INI templates still come from the source tree. Explicit CLI paths take precedence. Do not pass an old relative build directory to package a shared build.

Equivalent local commands:
```bash
out="$(python3 scripts/build_root.py)/build-linux-test"
cmake -S . -B "$out" -G Ninja
cmake --build "$out"
ctest --test-dir "$out" --output-on-failure --no-tests=error
```

The CI-only checks below are not part of the default build, so run them locally
before pushing changes to the analyzer sources:
```bash
# Fast Linux static-analysis subset. The printed list contains only production
# sources reachable in the Linux compile database; it is intentionally not the
# complete Windows product claim.
bash scripts/run_clang_tidy.sh "$(python3 scripts/build_root.py)/build-tidy"

# Parser fuzz smoke. The crash-log parsers read files written by other mods, so
# they take the least trusted input in the project.
cmake -S . -B build-fuzz -G Ninja -DSKYDIAG_FUZZ=ON -DCMAKE_CXX_COMPILER=clang++
cmake --build build-fuzz --target fuzz_crashlogger_parser fuzz_wct_parser
# The scratch directory goes first: libFuzzer writes new units into the first
# corpus argument, so this keeps the checked-in seeds curated.
mkdir -p /tmp/fuzz-crashlogger /tmp/fuzz-wct
./build-fuzz/bin/fuzz_crashlogger_parser /tmp/fuzz-crashlogger fuzz/corpus/crashlogger -max_total_time=90
./build-fuzz/bin/fuzz_wct_parser /tmp/fuzz-wct fuzz/corpus/wct -max_total_time=90
```

After `scripts\build-win.cmd` on Windows, require that the Ninja compile database
contains every production `.cpp` under `dump_tool/src`, `helper/src`, and
`plugin/src` (plus the generated SKSE metadata source), then lint that full set:

```powershell
python scripts/run_clang_tidy.py `
  --build-dir "$(python scripts/build_root.py)/build-win" `
  --clang-tidy "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\Llvm\x64\bin\clang-tidy.exe" `
  --jobs 4
```

## Local release verification

Run both test suites before packaging. The Windows suite covers the plugin, helper, dump writer and end-to-end analysis paths that Linux skips. The build scripts and ZIP gate do not run CTest for you.

From WSL, use the Windows CTest executable recorded by the native build. Run from the repository root and stop if any step fails.

```bash
out="$(python3 scripts/build_root.py)/build-linux-test"
cmake -S . -B "$out" -G Ninja
cmake --build "$out"
ctest --test-dir "$out" --output-on-failure --no-tests=error
bash scripts/build-win-from-wsl.sh
bash scripts/build-winui-from-wsl.sh
outputs="$(python3 scripts/build_root.py)"
win_ctest="$(sed -n 's/^CMAKE_CTEST_COMMAND:INTERNAL=//p' "$outputs/build-win/CMakeCache.txt" | tr -d '\r')"
"$(wslpath -u "$win_ctest")" --test-dir "$(wslpath -w "$outputs/build-win")" \
  -C RelWithDebInfo --parallel 3 --output-on-failure --timeout 600 --no-tests=error
python3 scripts/package.py --config RelWithDebInfo --no-pdb
bash scripts/verify_release_gate.sh
```

For native Windows builds, use the [Windows build and test commands](#build-windows) below, then run the package and gate steps from Git Bash with Windows Python.

With no third argument, the gate resolves exactly
`dist/Tullius_ctd_loger_v<project-version>.zip`; it never chooses the newest
matching file by mtime. For an RC name, pass the exact ZIP path as argument 3.

The hard gate rejects PDBs and non-x64 key executables, requires the self-contained
Windows App SDK runtime files, reads the actual PE `FileVersion`/`ProductVersion`
and SKSE `PluginDeclaration` from the ZIP, and verifies byte-for-byte identity
against one exact native configuration and the flat `build-winui` output.
It also validates commit-bound native, WinUI, and package provenance before
extracting the ZIP to a fresh directory and analyzing a valid Windows minidump
through the packaged top-level WinUI launcher with `--headless`. Exit 0 plus an
identity-matched report/Summary pair is required. Check the interactive viewer
and in-game capture separately with the [MO2 checklist](MO2_WINUI_SMOKE_TEST_CHECKLIST.md).

For local diagnosis, both builds must match the same source state, including
untracked files that Git does not ignore. Rebuild both after changing that
state, even if only the commit ID changed. For public artifacts, use a clean
checkout and verify the exact ZIP with clean provenance enabled.

```bash
SKYDIAG_REQUIRE_CLEAN_PROVENANCE=1 \
SKYDIAG_RELEASE_CONFIG=RelWithDebInfo \
bash scripts/verify_release_gate.sh "$PWD" "$PWD" "$outputs/dist/Tullius_ctd_loger_v<version-or-rc>.zip"
```

Windows-only synthetic helper runtime trigger checks:
- Purpose: verify that CTD and freeze paths trigger the helper, and that normal exit / weak crash paths do not misfire.
- Scope: game-off helper/runtime behavior only. This is not an analysis-quality regression suite.
- To repeat just these three tests after a successful `build-win`, run them sequentially.

```powershell
$bin = Join-Path (python scripts/build_root.py) 'build-win\bin'
& "$bin\skydiag_helper_runtime_smoke_tests.exe"
& "$bin\skydiag_helper_false_positive_runtime_tests.exe"
& "$bin\skydiag_helper_hang_runtime_tests.exe"
```

If launching from WSL, prefer Windows PowerShell `Start-Process -Wait -PassThru` and run them one at a time:

```bash
WSLENV="SKYDIAG_OUTPUT/p:${WSLENV:-}" SKYDIAG_OUTPUT="$(python3 scripts/build_root.py)" /mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe -NoProfile -ExecutionPolicy Bypass -Command '$tests = @(
  (Join-Path $env:SKYDIAG_OUTPUT "build-win\bin\skydiag_helper_runtime_smoke_tests.exe"),
  (Join-Path $env:SKYDIAG_OUTPUT "build-win\bin\skydiag_helper_false_positive_runtime_tests.exe"),
  (Join-Path $env:SKYDIAG_OUTPUT "build-win\bin\skydiag_helper_hang_runtime_tests.exe")
); foreach ($test in $tests) { $p = Start-Process -FilePath $test -Wait -PassThru -NoNewWindow; if ($p.ExitCode -ne 0) { exit $p.ExitCode } }'
```

## Analysis Quality Corpus Gate

**Synthetic regression checks.** The build produces `skydiag_quality_corpus_runner`. CTest runs its [hand-authored signal scenarios](../tests/data/quality_corpus/README.md) through the production `BuildCandidateConsensus()` implementation and scores only the temporary summaries generated by that run. These checks detect changes to the expected decisions.

**Reviewed incidents.** Release gate step 8 reads existing `*_SkyrimDiagSummary.json` files. Regenerate them with the analyzer being evaluated and keep the reviewed copies in a private directory. Record an independently confirmed cause in `triage.ground_truth_mod`. After verifying that a failure occurred during actual use, set `triage.origin` to `"incident"` in the corpus copy. The viewer saves the diagnosis but does not classify its origin. An existing top-level `origin` is also accepted if the labels agree.

The gate passes `--require-current-incidents` to check every file before deduplication. Unreadable summaries, missing or different `analyzer_build` values, synthetic or controlled cases, unknown origins and weak identities fail the gate. The report lists `unknown_origin_files`, `identity_kinds` and `weak_identity_files`. Without this flag the script can still inspect older files and run synthetic regression checks.

Both scorers count copies with the same `dump_identity.sha256` once, even across renamed files and redacted paths. The analyzer's verified `incident.root_incident_id` connects an original dump and a recapture with different hashes. A recapture needs this link for the release gate. When both observations have attribution labels, the original takes precedence. The bucket report tracks changed predictions on recapture separately. Conflicting ground truth, inconsistent roots for one hash or conflicting predictions for the same observation fail a configured gate.

The viewer and scorer use [`candidate_rows`](adr/0047-candidate-rows.md) in display order. The scorer ignores rows marked `stack_context` because they describe stack frames without identifying a candidate. For older summaries, the tools reconstruct the list from the available fields. The [accuracy benchmark](#accuracy-benchmark-confirmed-incidents) measures the quick answer separately.

```powershell
python scripts/analyze_bucket_quality.py `
  --root <reviewed-summary-directory> `
  --require-current-incidents `
  --out-json build/analysis-quality.json `
  --min-ground-truth <required-sample-count> `
  --min-high-confidence-predictions <required-high-sample-count> `
  --min-top1-accuracy <0-to-1> `
  --min-top3-recall <0-to-1> `
  --min-high-confidence-precision <0-to-1> `
  --max-abstention-rate <0-to-1>
```

The command exits with code `2` when a configured threshold is missed or when a requested metric has no eligible samples. Do not publish an accuracy percentage from synthetic fixtures or from an unreviewed corpus; choose release thresholds only after the corpus size and labeling policy have been recorded.

To attach a reviewed corpus to the release hard gate, configure the corpus and every threshold before running it:

```bash
export SKYDIAG_QUALITY_CORPUS=<reviewed-summary-directory>
export SKYDIAG_QUALITY_MIN_GROUND_TRUTH=<required-sample-count>
export SKYDIAG_QUALITY_MIN_HIGH_CONFIDENCE_PREDICTIONS=<required-high-sample-count>
export SKYDIAG_QUALITY_MIN_TOP1_ACCURACY=<0-to-1>
export SKYDIAG_QUALITY_MIN_TOP3_RECALL=<0-to-1>
export SKYDIAG_QUALITY_MIN_HIGH_CONFIDENCE_PRECISION=<0-to-1>
export SKYDIAG_QUALITY_MAX_ABSTENTION_RATE=<0-to-1>
bash scripts/verify_release_gate.sh
```

When `SKYDIAG_QUALITY_CORPUS` is not set, the gate reports this step as `SKIPPED (not measured)` rather than claiming that real-world accuracy passed. When a corpus is set, omitting any threshold is a hard failure.

## Accuracy Benchmark (confirmed incidents)

`scripts/accuracy_benchmark.py` measures how often the report names the right cause, against Crash Logger read on its own. The benchmark compares three views of each incident. Only independently reviewed fields contribute to accuracy.

- `tullius_only`: our analyzer with `--no-crash-logger`
- `tullius_with_crash_logger`: our analyzer with the paired Crash Logger log
- `crash_logger`: the first probable call-stack frame outside Windows, the C/C++ runtime and the game EXE, which is what a reader of the log alone would check

These three score the candidate ranking: what the analysis behind the report decides. Two more views score the quick answer, the first lines a player reads, apart from it:

- `tullius_only_quick_answer`, `tullius_with_crash_logger_quick_answer`: the mod the quick answer names, or none (a forced close, a clean exit, a snapshot, a damaged save, or a known cause with its own fix, which is checked against `--expect-known-cause`)

The two groups answer different questions and are reported apart (`view_groups` in the JSON, two tables in the output). A forced close whose candidates still name the plugin that called freed code is a wrong lead in the ranking but a correct "names no mod" in the quick answer; neither number is a misdiagnosis rate on its own.

Ground truth is the module(s) or mod(s) at fault, or `--expect-none` when no plugin caused it (then naming none is correct); `--expect-known-cause` also checks the signature. Metrics: top-1 accuracy, wrong-lead rate, abstain rate, top-3 recall (ranking only), known-cause rate.

The release gate's reviewed-corpus step (`scripts/analyze_bucket_quality.py`, above) grades the candidate ranking too, not the quick answer.

```bash
python scripts/accuracy_benchmark.py add-case --corpus <corpus> --id <id> --kind ctd --origin incident \
  --dump <SkyrimDiag_Crash_*.dmp> --crash-logger-log <crash-*.log> \
  --expect-module <SomeMod.dll> --note "<how the cause was confirmed>" \
  --cli "$(python3 scripts/build_root.py)/build-win/bin/SkyrimDiagDumpToolCli.exe"
python scripts/accuracy_benchmark.py add-case --corpus <corpus> --id <id> --kind freeze --origin controlled \
  --dump <SkyrimDiag_Hang_*.dmp> --expect-quick-case engine_lock_deadlock \
  --note "<how the cycle was reproduced>" --cli "$(python3 scripts/build_root.py)/build-win/bin/SkyrimDiagDumpToolCli.exe"
python scripts/accuracy_benchmark.py score --corpus <corpus> --out-json <corpus>/report.json
```

Set `--origin incident` for a real failure and `--origin controlled` for a deliberately triggered one. The default is `unclassified`. Old manifests without this field use the original `real:` and `crash test` note prefixes. The console and JSON `by_origin` keep these groups separate. JSON retains `overall` for compatibility. Check `matches_current_analyzer` and `analyzer_builds` before interpreting results. Build counts refer to summaries, two per stored case.

Use `--unlabelled` for coverage alone. When the dump and the original log agree on the faulting DLL and offset, `--fault-site-module <file.dll>` records that observation separately from a causal label. `fault_site_lead` counts agreement, disagreement and absent leads. A different lead may correctly identify a caller. Reserve `--expect-module` for reviewed attribution.

### Checking the caller and the fault site

`EvidenceBuilderInputOrigin.cpp` uses the exception thread's walked modules. A neighboring DLL may appear in `quick_answer.context_note` while the ranking stays unchanged. Reordering requires an unconflicted pair, a decoded read through a zero base register, and consecutive frames of the potential input provider within the shallow call path. A weak outer frame or a separate reference to the same spell plugin can remain in the list. History can record both participants. A repeated sighting or a recent resource alone does not settle attribution. Two cases can change the first check.

- `event_caller` requires a null form conversion called by a symbolized event handler directly or through one recognized source check on that handler, with the calling DLL immediately outside the handler.
- `spell_source` requires a casting function and a spell in an argument register with one source plugin. A same-stem DLL must occur on the path, possibly across game or known hook frames. The register may have been reused. The DLL's presence does not establish a direct call or a malformed spell.

The optional `crash_logger.dump_match` records the common prefix of the probable stack and the dump walk. It requires a high-confidence pair, matching PID, exception TID and fault address, and at least two consecutive matching module names and instruction addresses. Stack scans cannot fill gaps. For a caller DLL the matched path must reach both frames of the proposed origin. Disagreement on the handler, spell form or owner blocks that inference. When instruction bytes are missing, only a simple log read that agrees with the dump's access type, fault address and zero base register can supply the null-read clue. Count both observations as one event.

Only pairs that pass that same two-frame check supply register files or module build comparisons. A null fault address, short walk or disagreement suppresses these hints. When a log PID is available, `dump_match_status` gives a reason for missing links. This prevents nearby or conflicting logs from naming a file in another crash.

`register_files` records bounded relative PEX, NIF and DDS paths per register separately from recent file accesses. Both these rows and `resources` keep loose MO2 files in `providers`. Each `archive_providers` entry gives a mod name (or overwrite or game Data) and a BSA filename for an exact, case-insensitive member path. If the mod name was shortened, `mod_folder` preserves the original folder. An archive match never changes loose-file conflicts or suspect scores.

The analyzer batches paths for one pass over named BSA 104/105 indexes without decompressing assets. The captured mod list, when available, selects the mod directories. MO2 directory priority selects one copy of each archive. The current profile's Skyrim.ini archive lists (or stock names in archives.txt), Skyrim.ccc and starred plugins.txt entries identify candidate archives, including plugin texture companions. Later plugins appear first. This is an analysis-time hint, not a record of the copy used by the game. A missing profile, removed mod, nonstandard loader or changed configuration can leave gaps.

`mo2.bsa` reports indexed and skipped counts, lookup limits and `incomplete_folders`. Limits include 64 MiB per index, 256 MiB total, 8,192 archives and eight matches per path. An unreadable or malformed archive contributes no matches. A redirected or inaccessible mod directory stops lookup in lower-priority folders. Missing or unreadable mod folders also suppress the single-provider effect mesh answer. To check a replay, compare the full internal path and the owning mod, including any loose override. Separately compare quick answers, ranked candidates and conflict flags against the same dump and paired log.

With no object owner in the paired log, two high-confidence engine mechanisms can put a low-confidence data source ahead of weak outer DLL frames. `casting_spell` requires a null read at cast completion, a caster and a single spell with one mod plugin in the dump's registers. `effect_mesh` requires a culling overflow, a null write, a shape in the register naming the mesh, that same file in the blackbox and one provider in the captured profile. Keep the actual folder and mesh names even if the benchmark lists only an ESP. Never infer an ESP from a directory.

`papyrus_call` marks a crash inside a native function that a Papyrus script called. It requires a decoded null access in a DLL, the game's `BSScript::NF_util::NativeFunctionBase::Call` directly below that DLL's frames, and either the symbolized `MarshallAndDispatch` or a function object the DLL registered (an RTTI name starting with `?$NativeFunction` in `dump_objects`). The symbolized method decides when both exist, because an earlier call can leave its object on the stack. With several different objects and no symbols the argument types are left out. The engine function is named from the bundled address table, so a missing PDB does not hide the call. The frame alone is not enough, because a DLL that hooks the engine function runs in the same place. A signature without an object argument excludes the case, since a script cannot pass None there.

The suspect, its likelihood and the candidate order stay as they were. Only the explanation, the action and one evidence item change. When another file leads the answer or the first candidates conflict, the call is added as context and the existing advice stays. The dumps checked so far (six crashes of 2026-12-17 and 18 with one cause) hold neither the argument values nor the calling script, so None remains a possibility in the wording.

The function's name comes from the function object. The helper adds the two registered names, function and declaring script, to the dump (`shared/SkyrimDiagNativeFunction.h`), and the analyzer shows them as the object's name. Older dumps lack the text. There the C++ name on the call path is used when symbols show one that is not an export or a library helper.

With a name, the analyzer reads the installed scripts, loose and in BSAs, in the order of the captured mod list. `script_callers` lists the mods whose scripts contain a call to the function. A static call (`callstatic`, opcode 25) names the declaring script as well. A call on an object (`callmethod`, 23) does not, so there the script must mention the declaring script somewhere. The function's name alone matches unrelated mods: on one large list `GetVersion` occurs in 113 other mods that do not call the native in question. Without a registered name, a script of the DLL's own mod that contains the function counts as the declaring one. That mod's own scripts and the game's `Data` folder are not listed. The result names what to check first. It is not a suspect and does not enter the candidates, because the search cannot tell which script ran. It shares the limits of the script loader search below.

### Script loader evidence and missing Crash Logger files

The optional PEX1 suffix follows the unchanged v4 shared layout. It holds the last 64 successful loose PEX opens separately from the sampled resource ring. Each entry carries its own commit sequence, thread and time. Older mappings and dumps remain valid. The analyzer resolves current providers for `recent_scripts`. BSA membership is a lookup on disk. The loose hook cannot tell which scripts the engine opened inside archives. Recency alone never ranks a script.

Only a Papyrus loader signature with a text-overwritten index and a matching one-byte invalid write in the game enables PEX inspection. The analyzer reads 4 KiB immediately below the exception stack pointer from the dump. It compares the length, eight bytes at offset 4096 and additional fragments against the current winning script string tables. A unique direct match gives a medium-confidence `script_source` lead. Two distinct identifier prefixes unique to the same file, including at least one full identifier, give a low-confidence lead when the long string is absent. The game Data folder is excluded from these identifier-only leads. No new stack text or script contents are exported. Inspect `script_evidence.partial` for missing folders and skipped files. A changed installation can only suggest a file to check.

Loose files take priority over archives. The search reads at most 100,000 winning names, 250,000 loose directory entries, 4 MiB per member and 768 MiB of combined stored and decoded bytes. The scan checks a 20-second deadline between files. A limit or tied best match suppresses the lead. SE v105 compressed script members use LZ4 frames. Compressed v104 members are skipped. Other crashes only inspect BSA indexes.

The pairing inventory retains physical copies for cache invalidation. A timestamped report identical in name, time and full contents to the selected one does not count as a competitor. Matching prefixes and renamed files remain separate.

On successful report publication, verified high-confidence pairs can leave a local `CrashLoggerEvidence.json` in the dump's identity directory under `.skydiag-analysis`. Its checksum detects accidental edits. It is local diagnostic data, with no authentication guarantee. The evidence contains the original log digest, matched symbols and role indices, the verified null base, relative register asset paths and bounded plugin and form references. It omits raw register values, absolute addresses, object names and full log text. Reanalysis requires the same dump identity, PID, exception thread, fault and recovered frame prefix. A current candidate or `--no-crash-logger` prevents fallback. Check `crash_logger.dump_match.source` for `live` or `recorded`. A saved record does not recreate a full report. Deleting the evidence file removes the fallback for subsequent fresh analyses.

`previous_same_bucket` compares PE timestamps and image sizes for DLLs on both matched paths against the preceding, distinct capture of the same bucket. The optional `captured_plugin_dlls` inventory contains basenames under SKSE/Plugins in the dump. When both inventories are available, a plugin on either matched path may be marked `current_only` or `previous_only`. This describes what was loaded in the two processes. It cannot prove an install or uninstall. Tied times suppress comparison. Reopening the same dump without a log preserves its build data. Earlier history files remain readable.

A repeat of the same low-confidence outer frame carries no independent evidence of bad input. A second spell argument or a modification chain precludes identifying a single source. A conflicting second frame on the same thread and fault address also blocks input attribution. Keep specific engine recommendations alongside the data source check.

Both checks retain the faulting module, raw suspect order and scores. The actionable order and quick answer give the input provider low confidence. Read `candidate_rows` in order without sorting by score. Verify both views against the same reviewed labels with and without the paired log. Track previously correct, wrong and abstained answers separately, and group repeated incidents by underlying defect. Treat logs used to design the rule as development cases.

For a head-to-head comparison read `comparison.<origin>.<kind>.paired_metrics`. Every view there uses the same verified incidents. `paired_by_fault_site` and `paired_by_attribution` expose concentration on a single DLL or diagnosis. A missing log counts as unavailable in the standalone Crash Logger view. Its absence can neither award a correct abstention nor penalize a missed lead. A verified log without a usable stack can still yield an empty lead.

The CLI locates the Crash Logger log independently. If it pairs a log, supply the same file or a byte-identical copy with `--crash-logger-log`. The benchmark hashes the exact bytes it parses and compares the result with `crash_logger.log_sha256`. A different directory is fine. Editing line endings changes the hash. A missing hash, a mismatch or rejected evidence stops registration before any existing case is replaced.

When the analyzer isolates one report in a combined log, the benchmark also checks `crash_logger.report_sha256`. Exactly one section starting with a `CRASH TIME:` line must match. Only that section supplies the Crash Logger ranking.

Inspect `cases_scored`, `excluded_cases` and each case's `log_verification` in the score report. Old pairs without both hashes remain visible as `unverified` and do not contribute to the metrics. Rebuild them with `add-case --replace` and the current CLI. A genuine `no_log` case can still be scored. Duplicate observations remain in `cases` with a `duplicate_of` reference. Resolve conflicting origins and labels before using that incident.

When only the mechanism is verified, specify its quick-answer case without a module label. Such cases count toward guidance and stay out of the mod attribution scores. Use `--expect-none` only when independent evidence rules out a plugin cause.

Keep the corpus outside the repo: the summaries carry mod lists and local paths. Add a case only when the cause is confirmed (the crash stopped after removing the mod, a crash test, a known fix); re-run `add-case --replace` for every case after an analyzer change so all views come from the same build. Crash tests are cases whose answer we chose, so report them apart from real incidents, and do not publish a percentage until real incidents dominate the corpus. Crash Logger writes no log for freezes, so its view abstains on them.

## Comparing Two Builds on Real Dumps

`scripts/compare_analyses.py` shows what an analyzer change did to the output of dumps you keep locally. It runs a baseline and a changed `SkyrimDiagDumpToolCli.exe` on every dump (Korean and English by default) and lists, per dump and language, what a reader would see change: the conclusion, freeze state and confidence, bucket, known signature, quick answer, suspects, actionable candidates, recommendations and their groups, the faulting instruction, and summary keys that appeared or went. Evidence details, events, paths and history counts move with every run and are left out.

```bash
python scripts/compare_analyses.py --dumps <folder of .dmp or files> \
  --base-cli <baseline build>/SkyrimDiagDumpToolCli.exe \
  --new-cli "$(python3 scripts/build_root.py)/build-win/bin/SkyrimDiagDumpToolCli.exe" --jobs 3 --out <short folder outside the repo>
```

A released zip makes a convenient baseline (its `SKSE/Plugins/SkyrimDiagDumpToolCli.exe`). Each analysis maps a whole dump, so keep `--jobs` low. The summaries stay in `--out` (default: a new temp folder) for a closer look; remove it afterwards. `--fail-on-diff` exits with 1 when anything changed. Dumps and their summaries carry mod lists and local paths: never commit them.

## Issue Reporting / Troubleshooting

- Issue reporting guide: `docs/BETA_TESTING.md`
- MO2 WinUI smoke test checklist: `docs/MO2_WINUI_SMOKE_TEST_CHECKLIST.md`

## Package (zip)

After building on Windows, create an MO2-friendly zip:
```powershell
python scripts/package.py --no-pdb
```

The packager requires self-contained WinUI publish output from `build-winui` (override path with `--winui-dir`) and includes a top-level WinUI launcher plus the real WinUI app/runtime under `SKSE/Plugins/SkyrimDiagWinUI/app/`.
Because the WinUI viewer is self-contained, the zip intentionally includes many .NET and Windows App SDK sidecar files under the `app` subfolder.
It also packages `dump_tool/data` recursively (for both plugin path and WinUI path), so newly added data files do not require manual script edits.
`scripts\build-win.cmd` and `scripts\build-winui.cmd` write build provenance
manifests containing HEAD, dirty state, a source-tree fingerprint, exact
configuration, and artifact hashes. `package.py` refuses stale/mismatched
manifests and records a package manifest covering every ZIP payload file.
`build-winui.cmd` publishes into one freshly cleared staging directory, validates
that directory only, writes provenance there, and replaces `build-winui`; it
does not search older `bin/.../publish` candidates.

## Release (GitHub)

Policy:
- GitHub Release patch notes are written in **Korean (required)**.
- English is optional, but put Korean first.
- Use the canonical prerelease notes template:
  - `docs/release/PRERELEASE_NOTES_TEMPLATE.md`

Suggested checklist:
1) Update the version and changelog. Prepare the versioned release notes from the template.
2) Confirm compatibility preflight is enabled by default (`EnableCompatibilityPreflight=1` in `dist/SkyrimDiagHelper.ini`).
3) Run [local release verification](#local-release-verification) on the release commit, including both Linux and Windows CTest. Do not block prerelease solely on GitHub Actions.
4) Confirm the exact ZIP packaged with `--no-pdb` passes the hard gate with `SKYDIAG_REQUIRE_CLEAN_PROVENANCE=1`.
5) Push the version tag to start the workflow. It attaches `dist/Tullius_ctd_loger_v<version>.zip` and the symbols to a draft with the resolved notes.
6) Check the Publish job and the published stable or prerelease state.

Nexus Mods 정식 릴리스 배포

- 선행 0 없는 정식 태그 `vX.Y.Z`를 푸시하면 GitHub 릴리스 검증과 공개 게시가 끝난 뒤 `nexus-upload.yml`이 실행됩니다. 내려받은 ZIP과 GitHub API digest가 모두 `release` 작업에서 검증한 SHA-256과 일치해야 Nexus Mods에 올립니다. RC와 `release.yml` 리허설에서는 실행을 건너뜁니다.
- `servaltullius/Tullius_ctd_loger`의 `nexus` Environment는 `main` 브랜치와 `v*` 태그만 허용합니다. 관리자는 `gh secret set NEXUSMODS_API_KEY --env nexus --repo servaltullius/Tullius_ctd_loger`로 앞뒤 공백 없이 키를 등록합니다. 같은 이름의 저장소 수준 Secret은 두지 않습니다. Secret이 비어 있으면 자동 배포는 경고 후 건너뛰고 수동 실행은 실패합니다.
- 수동 dry run은 `--ref main`을 지정해 `nexus` Environment의 키를 받습니다. 첫 실행에는 `gh workflow run nexus-upload.yml --ref main -f tag=v0.2.83 -f dry_run=true`를 사용합니다. Job summary에서 파일 그룹 ID, 이름, 최신 버전, changelog 상태와 업로드 입력값을 확인합니다. 수동 실행은 기본적으로 dry run이며 ZIP의 SHA-256을 GitHub API digest와 대조합니다. 확인한 GitHub 릴리스를 수동으로 올릴 때는 `dry_run=false`를 지정합니다.
- `file_id`는 현재 `main` 버전이 있는 파일 그룹 하나를 조회해 정합니다. MAIN 파일을 다른 그룹으로 옮기거나 새 MAIN 그룹을 만들면 기존 그룹과 새 그룹의 카테고리를 정리하고 `dry_run`으로 대상 그룹이 맞는지 확인합니다.
- 업로드 작업은 모드 단위로 직렬화됩니다. MAIN 그룹의 버전은 `v`·`V` 접두사와 끝의 `.0`을 무시하고 숫자로 비교합니다. 삭제된 버전은 비교와 최신 버전 표기에서 제외합니다. 더 높은 버전이 있거나 숫자로 비교할 수 없으면 실패합니다.
- 같은 버전의 파일과 changelog가 이미 있으면 실제 실행은 조회에서 끝납니다. 파일만 게시된 상태라면 Nexus Mods에서 해당 버전의 changelog를 직접 추가합니다. changelog만 이미 있는 버전은 파일만 올립니다. 새 changelog 요약은 UTF-8 BOM을 제외한 초안 첫 줄 `# v<버전> — <요약>`에서 가져옵니다. 초안이나 요약이 없으면 경고를 남기고 `Tullius CTD Logger <버전>`을 사용합니다.

Suggested release-notes flow:
```bash
mkdir -p docs/release/drafts
cp docs/release/PRERELEASE_NOTES_TEMPLATE.md docs/release/drafts/v0.2.42-rcN.md
# edit docs/release/drafts/v0.2.42-rcN.md

# To update the notes on an already published prerelease
gh release edit v0.2.42-rcN \
  --title "v0.2.42-rcN — <요약 제목>" \
  --notes-file docs/release/drafts/v0.2.42-rcN.md
```

Release hard-gate quick checks:
```bash
# one-shot gate script (recommended)
bash scripts/verify_release_gate.sh

# 0) compatibility preflight default must stay enabled
grep -E '^EnableCompatibilityPreflight=1$' dist/SkyrimDiagHelper.ini

# 1) scripts sync (WSL repo <-> Windows mirror)
# Compare the WSL repo copy against the Windows-side mirror (adjust paths as needed)
sha256sum scripts/build-winui.cmd /mnt/c/Users/$USER/Tullius_ctd_loger/scripts/build-winui.cmd
sha256sum scripts/package.py /mnt/c/Users/$USER/Tullius_ctd_loger/scripts/package.py

# 2) required WinUI outputs
ls build-winui/{SkyrimDiagDumpToolWinUI.exe,SkyrimDiagDumpToolWinUI.pri,App.xbf,MainWindow.xbf}

# 3) zip required entries (authoritative list: scripts/release_contract.py)
python3 - <<'PY'
import subprocess
import sys

sys.path.insert(0, "scripts")
from release_contract import REQUIRED_ZIP_ENTRIES

zip_path = "dist/Tullius_ctd_loger_v<version>.zip"
entries = set(subprocess.check_output(["unzip", "-Z1", zip_path], text=True).splitlines())
missing = [entry for entry in REQUIRED_ZIP_ENTRIES if entry not in entries]
if missing:
    raise SystemExit("missing zip entries: " + ", ".join(missing))
print("zip required entries: OK")
PY

# 4) zip size guard (guide: self-contained WinUI release zips are normally tens of MB; hard gate is 100MB)
ls -lh dist/Tullius_ctd_loger_v<version>.zip

# 5) nested-path guard (must be empty; regex from scripts/release_contract.py)
python3 - <<'PY'
import re
import subprocess
import sys

sys.path.insert(0, "scripts")
from release_contract import nested_winui_path_regex

zip_path = "dist/Tullius_ctd_loger_v<version>.zip"
pattern = re.compile(nested_winui_path_regex())
bad = [line for line in subprocess.check_output(["unzip", "-Z1", zip_path], text=True).splitlines() if pattern.match(line)]
if bad:
    raise SystemExit("nested winui output detected: " + ", ".join(bad))
print("nested-path guard: OK")
PY
```

## Build (Windows)

Prereqs:
- Visual Studio with the Desktop development with C++ workload, CMake and Ninja
- Python 3 and the .NET 8 SDK for the viewer and test harnesses
- The build uses Visual Studio's bundled vcpkg unless `VCPKG_ROOT` points to another installation.
- The CommonLibSSE-NG submodule: `git submodule update --init extern/CommonLibSSE-NG` (not `--recursive`; its openvr submodule is only for VR, which this build turns off)

CommonLibSSE-NG is pinned to a release tag in `extern/` and built from source (SE + AE). Its vcpkg dependencies use the `x64-windows-static-md` triplet (set in the root `CMakeLists.txt`) so `SkyrimDiag.dll` needs no `spdlog.dll`/`fmt.dll` next to it. A build directory configured before that change keeps `x64-windows` in its cache; reconfigure it from scratch. To move to a newer CommonLibSSE-NG, check out the new tag in the submodule and raise the vcpkg baseline to at least that tag's `builtin-baseline`.

Run the native build, publish the self-contained viewer and run the full Windows test suite from the repository root. Use a Developer PowerShell session with CMake on `PATH`. If `ctest` is unavailable, use the `ctest.exe` path recorded as `CMAKE_CTEST_COMMAND` in `build-win/CMakeCache.txt`.

```powershell
.\scripts\build-win.cmd
.\scripts\build-winui.cmd
$build = Join-Path (python scripts/build_root.py) 'build-win'
$ctest = (Select-String -LiteralPath "$build\CMakeCache.txt" -Pattern '^CMAKE_CTEST_COMMAND:INTERNAL=').Line.Split('=', 2)[1]
& $ctest --test-dir "$build" -C RelWithDebInfo --parallel 3 --output-on-failure --timeout 600 --no-tests=error
```

WSL entry points:
```bash
bash scripts/build-win-from-wsl.sh
bash scripts/build-winui-from-wsl.sh
```

Notes:
- The WSL wrappers convert the sibling batch path with `wslpath -w` and invoke Windows PowerShell with an absolute Windows path.
- Relative launches such as `cmd.exe /c scripts\\build-win.cmd` are not supported from WSL because `cmd.exe` falls back from the UNC current directory before it can resolve the relative script path.

- The plugin build can copy files to the game or a mod folder when these environment variables are set.
  - `SKYRIM_FOLDER` copies `SkyrimDiag.dll` + `SkyrimDiag.ini` into `Data/SKSE/Plugins`
  - `SKYRIM_MODS_FOLDER` copies into `<mods>/SkyrimDiag/SKSE/Plugins`

## Game Function Names (address DB)

`dump_tool/data/address_db/skyrimse_functions.json` names SkyrimSE.exe frames (ADR-0014). It is generated; do not edit it by hand. Regenerate it after adding a game version or moving to another MIT CommonLibSSE-NG revision (the alandtse fork is GPL from 2026-08-20; stay on a revision whose LICENSE is MIT):

```bash
python scripts/generate_game_function_names.py \
  --commonlib <CommonLibSSE-NG source at the MIT revision> \
  --commonlib-ref alandtse/CommonLibSSE-NG@e34246283a75fdd7009108476f0c646038f71f3c \
  --bin 1.5.97.0=<Address Library>/version-1-5-97-0.bin \
  --bin 1.6.640.0=<Address Library>/versionlib-1-6-640-0.bin \
  --bin 1.6.1170.0=<Address Library>/versionlib-1-6-1170-0.bin \
  --bin 1.7.104.0=<Address Library>/versionlib-1-7-104-0.bin \
  --exe 1.6.1170.0=<1.6.1170 game folder>/SkyrimSE.exe \
  --exe 1.7.104.0=<1.7.104 game folder>/SkyrimSE.exe
```

`--exe` keeps only IDs that start a function in that build's `.pdata`; without it data addresses stay in the table (harmless, since the analyzer matches exact function starts, but noisy). Do not commit Address Library files.

## Dependency Refresh (Recommended)

For stability on new Skyrim runtimes, run a periodic dependency refresh cycle (for example, monthly):

1) Update vcpkg baselines in `vcpkg-configuration.json` and dependency versions in `vcpkg.json`.
2) Follow [local release verification](#local-release-verification) to rebuild, test on both platforms and verify the package before shipping.
