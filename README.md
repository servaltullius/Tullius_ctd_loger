# Tullius CTD Logger (SkyrimDiag)

[![Latest Release](https://img.shields.io/github/v/release/servaltullius/Tullius_ctd_loger)](https://github.com/servaltullius/Tullius_ctd_loger/releases/latest)

> [**한국어 안내 →**](docs/README_KO.md)

A best-effort diagnostics tool for **Skyrim SE / AE** that captures **CTD, freezes, and infinite loading screens**, then produces a report that starts with a plain-language **quick answer** (what happened, the suspected mod and how likely it is, one thing to try, and for an access violation how it crashed), with the details below it (summary + evidence + checklist) — no WinDbg required.

- **Not a crash-prevention mod.** It records signals and captures evidence; it does not swallow exceptions or attempt to keep playing.
- **No uploads / telemetry.** All output is local. Online symbol downloads are OFF by default (`AllowOnlineSymbols=0`).
- **Game frames with Address Library IDs** — the dump carries the game version's Address Library file, so a crash call stack (shown from its top frame) reads `SkyrimSE.exe+0x49fb54 (ID 29895+0xe4)` for mod authors to look up. A stack cut in a mod's hook code says so and names the next jump recorded in that code.
- **CrashLoggerSSE integration** — auto-detects timestamped `crash-*.log` / `threaddump-*.log` artifacts (checked against logs up to v1.27), and surfaces top callstack modules (crash logs only; a thread dump's all-thread module tally is not used), C++ exception blocks, and CrashLogger version. A normal runtime `CrashLogger.log` without a `Callstack:` section is not treated as crash evidence.

## Components

| Component | File | Role |
|-----------|------|------|
| SKSE Plugin | `SkyrimDiag.dll` | Black-box event/state recording, heartbeat, optional resource (.nif/.hkx/.tri) logging |
| Helper | `SkyrimDiagHelper.exe` | Out-of-proc — attaches to game, detects freeze/ILS, captures dump + WCT |
| Analysis engine (internal) | `SkyrimDiagDumpToolCli.exe` | Runs without a window; the Helper starts it to write the report after a capture. You do not need to run it |
| WinUI Viewer | `SkyrimDiagWinUI/SkyrimDiagDumpToolWinUI.exe` | Easy-to-find launcher for the interactive viewer |
| WinUI App Runtime | `SkyrimDiagWinUI/app/` | Self-contained viewer app, runtime files, native analyzer, and data |

## Requirements

- **Skyrim SE / AE** (Windows): 1.5.97, 1.6.x and 1.7.104 (`v0.2.62+`; VR is not supported)
- [SKSE64](https://skse.silverlock.org/) matching the game (1.7.104 needs SKSE 2.3.1)
- [Address Library for SKSE Plugins](https://www.nexusmods.com/skyrimspecialedition/mods/32444) (1.7.104 needs the v13 All in One)
- WinUI viewer runtime:
  - The release zip includes a self-contained WinUI viewer (`v0.2.52+`), so users do **not** need to install .NET Desktop Runtime 8 or Windows App Runtime 1.8 separately.
  - The many files under `SkyrimDiagWinUI\\app` are the bundled .NET / Windows App SDK runtime. Do **not** delete individual files or copy only the viewer EXE. When updating, remove the old `SkyrimDiagWinUI` folder and install the complete release zip.
  - [Visual C++ Redistributable 2015-2022 (x64)](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist)
- Optional (recommended): [Crash Logger SSE AE VR — PDB support](https://www.nexusmods.com/skyrimspecialedition/mods/59818)

## Quick Start

1. Install the requirements above
2. Download the latest release zip and install it as a mod in **MO2 / Vortex**
3. Launch Skyrim via **SKSE**
4. After a crash, freeze or infinite loading screen, look for a dump (`.dmp`) and report in the [output folder](#output-location).
5. To analyze a dump manually, open `SkyrimDiagDumpToolWinUI.exe`. On **Dashboard**, click **Select dump**, choose the `.dmp`, then click **Analyze now**. Read **Analysis results** first. **Raw Data** contains the callstack and full report.
   - Or launch it from a command line: `SkyrimDiagDumpToolWinUI.exe "path\\to\\dump.dmp"`
   - In `v0.2.53+`, use the top-level launcher in `SkyrimDiagWinUI`; the many self-contained runtime files are kept under `SkyrimDiagWinUI\\app`.

**Manual snapshot hotkey:** `Ctrl+Shift+Backspace` (change it with `ManualCaptureHotkey=` in `SkyrimDiagHelper.ini`)
> Snapshots taken during normal gameplay may have low confidence. Best used when the game is already stuck (freeze / ILS) or right before a CTD.
> A snapshot taken while the game has not responded for 5 seconds or more, with its window in front or no longer answering (Windows shows "Not Responding"), is analyzed as a freeze (an endless loading screen stays far below the 600 s loading threshold of the automatic capture). With the game in the background and its window still answering it stays a snapshot, since a paused game looks the same.
>
> Up to v0.2.68-rc3 the hotkey was `Ctrl+Shift+F12`. Crash Logger 1.25 uses those keys for its thread dump, which suspends the game's threads one at a time and can freeze the game, so pressing `Ctrl+Shift+F12` still starts Crash Logger's thread dump (not a Tullius snapshot). Do not set `ManualCaptureHotkey` to a chord that holds all of Crash Logger's keys; the startup preflight warns about it (`CRASH_LOGGER_HOTKEY_COLLISION`).

## Reading Results Safely

Tullius complements CrashLogger rather than replacing it. There is no reviewed real-incident corpus large enough to claim higher measured root-cause accuracy than another crash logger.

- **Stronger evidence:** the dump fault module and an eligible CrashLogger frame point to the same non-system DLL. This is a priority for source review or isolation, not automatic proof of root cause.
- **Possible victim location:** `CrashLogger.dll`, a hook framework, the game EXE, or a system DLL can be where corrupted state is finally observed. `v0.2.57+` preserves an already captured original exception from later CrashLogger-internal faults and cautiously prefers an eligible non-hook frame candidate when the paired log supports it.
- **Crash while handling an earlier exception:** when the crash happened inside an exception handler that was handling an earlier exception on the same thread (for example the vectored handler of a DLL that sees every exception first), the analyzer reads that earlier exception from the thread's stack (ADR-0039). Its module is suspected first, at Medium at most, and the handler's module after it at Low; the conclusion, the quick answer and the report say both. When the call stack is cut short in the handler, for example in a hook of Mod Organizer 2's `usvfs_x64.dll`, the analyzer looks for the earlier exception in what Windows left on the stack (ADR-0051).
- **Jump into freed code:** the module that called it only used the address. While the game runs, the Helper records the hook jump code in the game's executable memory every 30 seconds (ADR-0024), so when the freed code was such a hook, the report names whose hook it was: Medium when a recorded jump started at that address, Low when only that memory's other jumps point to the module.
- **Crash inside a function a script called (v0.2.85):** when a Papyrus script calls a function in an SKSE plugin and the plugin crashes on an empty value, the report says so. With MO2, and when the dump holds the function's name, it also names the installed mods whose scripts call that function. Check those mods first. The dump does not record which script made the call, so the report does not list them as suspects.
- **Freeze on the GPU (v0.2.86):** when the game froze while it waited for the GPU or was inside the graphics driver, the report points to the graphics driver and not to the plugins further down the stack. The lead is Low, or Medium when the driver logged an error within 60 seconds of the game's last response. The report cannot tell whether the driver, the GPU or a graphics mod such as an upscaler caused that error. A plugin that made the graphics call itself stays a suspect.
- **Crash inside a console command (v0.2.86):** the report names the command, for example `coc`, when the PC that analyzes the dump has the same `SkyrimSE.exe`. Mods that only passed the command on are listed in the evidence and are not suspects. If a mod ran the command at a bad moment, the dump cannot show that.
- **The same save failing to load:** the plugin records which save a load started with (ADR-0025). When the game crashes while loading a save that already failed to load before in another place, and no other save failed to load since or in the day before, the report suspects that save's data first (Medium) and asks you to load an earlier save. One failed load, or the same place again, keeps the usual candidates.
- **Context only:** referenced ESP/ESM records, recently loaded resources, and resource providers show correlation around the incident. They must not be treated as the culprit without an independent stack, reproduction, or source-level match.
- When several Crash Logger logs could match or the timestamps are far apart, the analyzer lowers confidence. That log alone cannot raise a candidate to High. If both process IDs are known and differ, the analyzer excludes that log's evidence, including its ESP references.

## Output Location

- By default (`OutputDir=` left blank): MO2 `overwrite\SKSE\Plugins\Tullius Ctd Logs\`
- To redirect: set `OutputDir=` in `SkyrimDiagHelper.ini`
  Leaving it blank uses the default `Tullius Ctd Logs` subfolder. Explicit values should be plain paths without quotes. Absolute paths work; relative paths are resolved from the helper folder.
- Startup compatibility snapshot: `SkyrimDiag_Preflight.json` (`EnableCompatibilityPreflight=1`)
- WER LocalDumps hint: `SkyrimDiag_WER_LocalDumps_Hint.txt` (`EnableWerDumpFallbackHint=1`). Written when a crash was recorded but its dump could not be written, and when the game ended with a non-zero exit code and no crash on record. Not written when the game appears to have been closed while frozen or quitting.
- When the game ends with a non-zero exit code, no crash was recorded, and the helper finds Windows Error Reporting's event for that exit (Application log, event 1000), `SkyrimDiagHelper.log` also gets one line with its exception code, module, version and offset. Not for `0xCFFFFFFF` (Windows closed the game as not responding). That is where the process ended, not necessarily where the problem began (ADR-0038).

## Mod Organizer 2: Nothing Appears After a Crash

### The output folder itself is missing

The output folder is created every time the game starts, even without a crash. If `overwrite\SKSE\Plugins\Tullius Ctd Logs\` is not there, the helper did not start or the folder was created somewhere else. Open `Documents\My Games\Skyrim Special Edition\SKSE\SkyrimDiag.log` to tell the two apart.

- **No log, or an old date:** the plugin was not loaded. Check that MO2 starts the game through SKSE, that the mod is enabled, and that SKSE64 and Address Library match the game version.
- **`helper started`:** the folder may be somewhere else. If "Create files in mod instead of overwrite" is on for the executable in MO2, it is inside that mod's folder. Without MO2 it is the game's `Data\SKSE\Plugins\Tullius Ctd Logs\`. If that folder is not writable, it is `%LOCALAPPDATA%\SkyrimDiag\Tullius Ctd Logs\`. If you set `OutputDir`, look there.
- **`failed to start helper` or `helper path does not exist`:** security software blocked `SkyrimDiagHelper.exe`, or files are missing. Install the whole ZIP again and check what your security software blocked.

### The folder is there, but there is no dump or report

MO2 runs Skyrim inside its USVFS virtual file system. The plugin starts `SkyrimDiagHelper.exe` from the game process, so the helper normally runs from the virtual copy of the mod files. MO2 users have reported that, with a mod-only install, the steps the helper performs after the game exits can fail silently: no new dump or report, or the viewer never opens ([#4](https://github.com/servaltullius/Tullius_ctd_loger/issues/4)).

If that happens, first open `SkyrimDiagHelper.log` in the output folder (`overwrite\SKSE\Plugins\Tullius Ctd Logs\` by default) and check whether anything was logged after the crash (if the game was started again since, the crashed session's log is `SkyrimDiagHelper.previous.log`, or `SkyrimDiagHelper.previous.2.log` and so on for older sessions; the first line of each names its start time; when the helper finishes, each dump it wrote also gets a copy of that session's log beside it as `<dump name>_HelperLog.txt`; the plugin's own `Documents\My Games\Skyrim Special Edition\SKSE\SkyrimDiag.log` keeps its five earlier sessions the same way, from `SkyrimDiag.previous.log`). If the log stops at the crash, users report that deploying the files physically restores the post-crash steps:

1. Copy the whole `SKSE\Plugins\` contents of the release zip into the real game `Data\SKSE\Plugins\` folder: `SkyrimDiag.dll`, `SkyrimDiag.ini`, `SkyrimDiagHelper.exe`, `SkyrimDiagHelper.ini`, `SkyrimDiagDumpToolCli.exe`, the `data\` folder, and the complete `SkyrimDiagWinUI\` folder including `app\`.
2. Disable the Tullius mod in MO2, so MO2 does not overlay its copy on top of the real files and only one version is installed.
3. Set `OutputDir=` in the real `SkyrimDiagHelper.ini` to an absolute folder outside the game and MO2 folders (for example `C:\SkyrimDiag`), so reports land in one predictable place.
4. When updating, replace the physical copy as a whole. Remove the old `SkyrimDiagWinUI` folder first; do not mix files from different releases.

This is a workaround reported by users, not a behavior the helper detects yet. Include `SkyrimDiagHelper.log` when reporting the problem.

## Linux (Wine / Proton)

Capture and the text report work under Wine/Proton; the WinUI viewer does not ([#5](https://github.com/servaltullius/Tullius_ctd_loger/issues/5)). The viewer needs the Windows App Runtime, which Wine does not provide and winetricks cannot install.

- The SKSE plugin and `SkyrimDiagHelper.exe` capture crash, freeze, and manual dumps as usual. Each capture also gets `*_SkyrimDiagReport.txt` and `*_SkyrimDiagSummary.json` in the output folder; read the `.txt` report.
- Starting with v0.2.59, the helper detects Wine and turns viewer auto-open off, so every capture gets a report. Opening `SkyrimDiagDumpToolWinUI.exe` under Wine shows this note; when given a dump, it writes that dump's report and offers to open it.
- On earlier versions, set `AutoOpenViewerOnCrash=0` and `AutoOpenViewerOnHang=0` in `SkyrimDiagHelper.ini`. Otherwise a crash that ends the game quickly can leave only the dump, because the helper waits for a viewer that never starts.
- To analyze a dump by hand, pass it to the viewer launcher: `wine SkyrimDiagWinUI\SkyrimDiagDumpToolWinUI.exe "path\to\dump.dmp"`. As above, it writes that dump's report and offers to open it.
- Under Wine, WCT wait chains are unavailable (Wine does not implement them) and symbol/source-line detail may be reduced.

## Capture Methods

| Situation | Dump file pattern | Trigger |
|-----------|------------------|---------|
| CTD (game crash) | `*_Crash_*.dmp` | Automatic |
| Freeze / ILS | `*_Hang_*.dmp` | Automatic (threshold-based) |
| Manual snapshot | `*_Manual_*.dmp` | `Ctrl+Shift+Backspace` (`ManualCaptureHotkey=`) |

If another fatal exception reaches the plugin's top-level filter while the helper is checking the first one, the helper may record a **second fault**. This works with or without Crash Logger. With the default settings, the helper can interrupt the recovery check to write the original dump first. If the game is still running and there is time, the helper can also save `SkyrimDiag_SecondFault_*.dmp`. Choose **Open second-fault dump** in the viewer when available. If the helper could not capture the second dump, check the `reason` field in `SkyrimDiag_SecondFault_*.json`.

**Grass cache generation (v0.2.84).** With `SuppressDuringGrassCaching=1` (default) and a `PrecacheGrass.txt` file beside SkyrimSE.exe, the helper waits for SKSE to finish loading plugins. A leftover file alone no longer disables capture when no generator is found. With NGIO present, starting a save load or a new game resumes capture. Deleting the file alone does not end suppression because the generator can remove it just before exiting. Keep the plugin and helper together. The older v0.2.83 suppresses the whole session if that file is present. Move it aside after generation finishes, never while you still need to resume generation.

**Low memory (v0.2.85).** The helper sets aside 64 MB when it starts watching the game and releases it when a capture starts. This memory counts toward the Windows commit limit but uses no RAM. When the PC runs out of memory, the helper can then often still write the dump and the text report. It can fail when the game takes the released memory first, when there was no room to set it aside, or within a minute of another capture. If the viewer crashes within 30 seconds of starting, a message shows the error code and offers to open the text report when there is one.

**Open Shaders.** Versions 2.24.0 through 2.26.0 disable themselves if SkyrimDiag.dll is present. [Open Shaders 2.27.0](https://github.com/alandtse/open-shaders/releases/tag/v2.27.0) allows a readable SkyrimDiag.dll file version of 0.2.83.0 or newer.

Hang detection thresholds are configurable in `SkyrimDiagHelper.ini`:
- `HangThresholdInGameSec` / `HangThresholdLoadingSec`
- `HangThresholdInMenuSec` (default 30): with a menu open, including while quitting from a menu
- `EnableAdaptiveLoadingThreshold=1` (recommended — auto-learns loading times)

### Repeated freezes and shutdowns

- The quick answer shows how often the same freeze pattern has appeared in this output folder, including the current episode. Matching wait sites may have different causes. The count uses earlier captures in the last 100 history entries analyzed with this feature. If you analyze an older dump later, reopen the newer report to refresh its count. Reopening a dump, copying it, or taking multiple dumps at the same stopped heartbeat does not add another occurrence.
- For an engine deadlock, follow the waiters and owners in the report. Read ownership can be inferred from a function holding a read lock. A nearby object is a clue from one or both threads. Its address alone cannot establish which object contains the lock or which mod caused the freeze.
- A large load order can take longer than the menu threshold to quit. The helper skips capture when the game is down to its last thread. A menu freeze normally waits for recovery or exit before analysis. When the game is still stalled at a normal exit, the helper removes a likely shutdown dump unless `KeepSlowShutdownHangDumps=1`.
- A visible game dialog or a close request **after the freeze threshold** protects that dump. An earlier game quit flag still takes precedence over later close attempts. A window close or Alt+F4 alone cannot establish that the game was already quitting.
- During play, a freeze is normally analyzed immediately and its dump stays. Opening the viewer at capture time (`AutoOpenViewerOnHang=1` and `AutoOpenHangAfterProcessExit=0`) also keeps the dump.

## Checking saved results

- With the default settings the helper starts the CLI first. If the viewer does not open, check for `*_SkyrimDiagSummary.json` and `*_SkyrimDiagReport.txt` beside the dump. Look up its filename in `SkyrimDiagHelper.log` for the stage and any Windows or process exit code.
- If you get a Crash Logger `.log` or `.txt` later, place the original beside the dump and reopen it. The viewer compares nearby logs, incident records and analysis settings. Select **Analyze again** for changes confined to custom or MO2-only folders. The viewer checks the original log by content before opening it.
- Logs from other processes and combined reports with no unique match are excluded from attribution. For a positively identified non-game dump the viewer keeps the exception and stack, and the analyzer skips Skyrim crash history.
- A crash takes priority over a simultaneous manual capture. After a transient freeze dump failure the helper can retry twice during the same stall. Look for `Hang dump attempt failed` to see the attempt, error and retry status.
- Automatic crash recapture is off by default. When enabled, check `recapture_evaluation` in `SkyrimDiag_Incident_*.json` for `status=written` and the `dump` filename. The initial report may predate the decision. Manual and freeze captures do not schedule a second dump.
- Crash history counts byte-identical copies once, including after an mtime change. The original dump and a verified automatic recapture also count as one incident.

## Language

The WinUI viewer follows your Windows UI language by default. Override via command line:
```
SkyrimDiagDumpToolWinUI.exe --lang ko   # Korean
SkyrimDiagDumpToolWinUI.exe --lang en   # English
```

## Performance

Designed with minimal overhead — **event recording + on-demand dump capture**, not continuous FPS measurement or constant stack walking.

Options that may have marginal impact on heavy modpacks:

| Option | Default | Note |
|--------|---------|------|
| `EnableResourceLog` | `1` | Hooks loose file opens (.nif/.hkx/.tri). Disable first if you suspect overhead. |
| `EnableAdaptiveResourceLogThrottle` | `1` | Samples resource events during heavy loose-file bursts to reduce hook overhead. |
| `ResourceLogThrottleHighWatermarkPerSec` | `1500` | Per-second event threshold that starts adaptive sampling. |
| `ResourceLogThrottleMaxSampleDivisor` | `8` | Maximum sampling divisor under burst load (higher = lower overhead, less detail). |
| `EnablePerfHitchLog` | `1` | Logs main-thread stalls (lightweight). |
| `EnableCloseRequestLog` | `1` | Logs Alt+F4 / window close / Quit, so a crash while the game closes is not reported as a CTD. |
| `CrashHookMode` | `1` | **Keep at 1.** Mode 2 (all exceptions) is not recommended. |
| `UnhandledCrashHoldMs` | `5000` | On a real crash, the longest the crashing thread is held (ms) while the helper writes the dump. `0` = never hold. |
| `AllowOnlineSymbols` | `0` | Offline/local cache analysis by default. |

The plugin starts the helper again when it goes away. If the helper keeps exiting within a minute of starting (security software ending `SkyrimDiagHelper.exe` does this), the plugin stops after five failed starts in a row and says so in `SkyrimDiag.log` (`Documents\My Games\Skyrim Special Edition\SKSE\`); crashes and freezes are then not captured until the game is restarted.

To avoid pausing the game for a dump when a mod handles an exception itself, the helper can check for recovery **from the first occurrence**. With the default settings, this applies to faults such as an access violation once the plugin's exception filter and second-fault reporting are ready. If the main thread keeps responding, the helper skips the dump. If the plugin reports an unhandled exception or the game stays stuck, the helper tries to write it. If the game exits abnormally during the check, only `SkyrimDiag_PostExitCrashEvidence_*.json` may remain.

For new faults, the recovery check depends on settings in both files.

- In `SkyrimDiag.ini`, use `CrashHookMode=1`, `UnhandledCrashHoldMs` of at least 2000 ms and `HeartbeatIntervalMs` of at most 500 ms.
- In `SkyrimDiagHelper.ini`, use `CheckRecoveryBeforeCrashDump=1` and `PreserveFilteredCrashDumps=0`.

Otherwise the helper normally writes the dump first, as it does for stack overflows and heap corruption. Setting `CheckRecoveryBeforeCrashDump=0` also stops a second fault from interrupting a recovery check. A separate rule still checks for recovery first after the same exception code at the same instruction address has been handled twice in one session.

Helper diagnostics options (`SkyrimDiagHelper.ini`):

| Option | Default | Note |
|--------|---------|------|
| `EnableCompatibilityPreflight` | `1` | Writes startup compatibility checks to `SkyrimDiag_Preflight.json`. |
| `EnableWerDumpFallbackHint` | `1` | Writes `SkyrimDiag_WER_LocalDumps_Hint.txt` (how to turn on WER LocalDumps) when a crash's dump could not be written, or when the game ended with a non-zero exit code and no crash on record. Not when the game appears to have been closed while frozen or quitting. |
| `DumpAllModuleCode` | `0` | With `DumpMode=1` a dump holds the game executable's code whole and, of other modules, the code the threads' stacks point at (an estimated 50–100 MB a dump on a large load order). `1` writes every module's code and, in crash dumps, every module's headers and resources, as up to v0.2.71 (0.5–0.9 GB), for reverse-engineering tools that read only the dump. |

## Retention / Disk Cleanup

Helper auto-cleans old dumps and artifacts via `SkyrimDiagHelper.ini`:
- `MaxCrashDumps`, `MaxHangDumps`, `MaxManualDumps`, `MaxEtwTraces` (0 = unlimited)
- `MaxForcedCloseCrashDumps` (default 3, 0 = unlimited): crash dumps of an error while the game was being closed (Alt+F4, the quit menu) are counted apart from `MaxCrashDumps`, so an error at every quit does not push real crash dumps out
- `MaxSecondFaultDumps` (default 3, range 0–20) counts each second-fault dump and its record as one capture. A record without a dump also takes one slot. **Setting it to 0 disables new supplemental dumps and removes existing ones during cleanup.** The helper still keeps up to three records without dumps.
- `MaxTotalDumpGB` (default 5, 0 = unlimited) limits the total size of managed dumps. Supplemental dumps go first. The newest crash, hang or manual capture stays, as does the newest of each of those kinds for one day. With `DumpAllModuleCode=1` a dump of a large load order takes 0.5–0.9 GB. With `DumpMode=2` or crash recapture a single dump can take several GB.
- `MaxHelperLogBytes`, `MaxHelperLogFiles` (log rotation), `MaxHelperSessionLogs` (earlier sessions' logs kept, default 20)
- Cleanup matches the logger's exact dump and companion names. Second and millisecond timestamps are distinct. Use a separate name such as `_my_notes.txt` for personal notes.
- Old analysis copies under `.skydiag-analysis/` and empty managed locks under `.skydiag-locks/` become eligible for cleanup after a day when their dump is gone. A remaining dump of the same size protects the analysis copy. Extra files and review state under `.skydiag-triage/` are preserved.

## Issue Reporting

See [`docs/BETA_TESTING.md`](docs/BETA_TESTING.md) for the full guide.

**Minimum attachments:**
- The `.dmp` file
- `*_SkyrimDiagReport.txt` and `*_SkyrimDiagSummary.json`
- `SkyrimDiag_Incident_*.json`
- (if available) `*_SkyrimDiagNativeException.log`, `*_SkyrimDiagBlackbox.jsonl`, `SkyrimDiag_WCT_*.json`, ETL traces
- (if available) CrashLogger `crash-*.log` / `threaddump-*.log`

You do not need to attach every file in the output directory. Start with the files from the same incident timestamp; add Blackbox, WCT, ETL, and external CrashLogger logs only when they exist and are relevant.

> **Privacy:** Dumps and external logs may contain PC paths (drive letters, usernames). Review/mask before public upload.

## License

GPL-3.0-or-later ([`COPYING`](COPYING)). `SkyrimDiag.dll` links [CommonLibSSE-NG](https://github.com/alandtse/CommonLibSSE-NG) (GPL-3.0-or-later with modding exceptions); third-party notices are in [`NOTICE`](NOTICE). The release zip carries both as `SKSE/Plugins/SkyrimDiag-LICENSE.txt`.

## Development

See [`docs/DEVELOPMENT.md`](docs/DEVELOPMENT.md).
