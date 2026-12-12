# MO2 WinUI Smoke Test Checklist

## Scope

Use this checklist on Windows to verify capture through MO2 and the interactive WinUI viewer. The release gate runs the packaged launcher with `--headless` and skips both of these checks.

Target build:
- `dist/Tullius_ctd_loger_v<version>.zip`

Target audience:
- Beginner Skyrim users who can install mods in MO2

## 1) Install + Basic Layout

1. Install `Tullius_ctd_loger_v<version>.zip` as a mod in MO2.
2. Confirm these files exist under the mod:
   - `SKSE/Plugins/SkyrimDiag.dll`
   - `SKSE/Plugins/SkyrimDiagHelper.exe`
   - `SKSE/Plugins/SkyrimDiagDumpToolCli.exe`
   - `SKSE/Plugins/SkyrimDiagWinUI/SkyrimDiagDumpToolWinUI.exe`
   - `SKSE/Plugins/SkyrimDiagWinUI/app/SkyrimDiagDumpToolWinUI.exe`
   - `SKSE/Plugins/SkyrimDiagWinUI/app/SkyrimDiagDumpToolNative.dll`
3. Confirm `SkyrimDiagHelper.ini` contains:
   - `DumpToolExe=SkyrimDiagWinUI\SkyrimDiagDumpToolWinUI.exe`

Expected:
- Mod installs cleanly.
- No missing-file warning from MO2.

## 2) Runtime Boot Check

1. Launch Skyrim via SKSE from MO2.
2. Wait until main menu.
3. Exit game normally.
4. Open `SkyrimDiagHelper.log` in the output folder. With `OutputDir=` blank, look in MO2's `overwrite\SKSE\Plugins\Tullius Ctd Logs\`. If you set `OutputDir`, use that folder throughout the checklist.

Expected:
- Helper starts and exits without repeated process launch failures.

## 3) CTD Auto-Open Path

1. Use a test session with no unsaved progress. Note the original `EnableTestHotkeys` value in `SkyrimDiag.ini` and set it to `1` for sections 3 and 4.
2. Launch Skyrim via SKSE and wait for the main menu.
3. Press `Ctrl+Shift+F10` (intentional crash).

Expected:
- A crash dump is created.
- WinUI viewer auto-opens for that dump.
- **Analysis results** shows the quick answer and a suggested next step. A specific mod may be unknown.

## 4) Hang Auto-Open Path

1. Launch Skyrim via SKSE, load a test save and close the menus. Keep the game in the foreground.
2. Press `Ctrl+Shift+F11` (intentional hang).
3. Allow time for the in-game threshold (10 seconds by default) and the dump write. Check for `Hang dump written` in `SkyrimDiagHelper.log` before closing the test game.
4. Restore the original `EnableTestHotkeys` value (default `0`) before starting another session, even if the test failed.

Expected:
- Hang dump and WCT are produced.
- Viewer opens after process exit (not during active hang).

## 5) Manual Capture Behavior

1. Launch Skyrim via SKSE.
2. Press `Ctrl+Shift+Backspace` (manual capture; `ManualCaptureHotkey` in `SkyrimDiagHelper.ini`).

Expected (default config):
- Dump is produced.
- Viewer does NOT auto-open (`AutoOpenViewerOnManualCapture=0`).

## 6) WinUI UX Sanity

1. Open `SKSE\Plugins\SkyrimDiagWinUI\SkyrimDiagDumpToolWinUI.exe` from the installed mod.
2. On **Dashboard**, click **Select dump** and choose the hang dump from section 4.
3. Click **Analyze now** and verify that **Analysis results** shows the selected incident.
4. Open **Raw Data** and check **Report & WCT · AI Source**, **Diagnostics & Evidence**, **Callstack** and **Resources & Events**. Some lists can be empty depending on what the dump captured.
5. Click **Open results folder**.

Expected:
- Analysis completes with status message.
- Advanced diagnostics are shown inside the same WinUI window.
- Output folder opens in Explorer.

## 7) Output Artifact Check

For at least one captured dump, verify:
- `<stem>_SkyrimDiagSummary.json`
- `<stem>_SkyrimDiagReport.txt`
- `<stem>_SkyrimDiagBlackbox.jsonl` (when available)
- `SkyrimDiag_WCT_<timestamp>.json` for a hang or `SkyrimDiag_WCT_Manual_<timestamp>.json` for a manual capture

Expected:
- JSON and text report files are generated and readable.
- If the WCT file is missing or reports `capture_failed`, check the helper log for `WCT write failed` or `WCT capture failed` and record the failure separately.

## 8) Pass/Fail Rule

Pass:
- All 7 sections pass without manual file surgery beyond test setup.

Fail:
- Any of:
  - viewer launch failure on CTD/hang
  - missing summary/report output

## 9) Bug Report Template (Quick)

If failed, report:
- Which checklist section failed
- Exact timestamp (local time)
- Helper log excerpt from the affected session, including `Target process exited (exit_code=...)` and `DumpTool viewer launch ...` when present. After restarting the game, check `SkyrimDiagHelper.previous.log` or the matching `<stem>_HelperLog.txt` beside the dump.
- Related dump/report filenames
- MO2 profile name + Skyrim SE/AE version

## Additional checks for capture and analysis changes

Use a disposable test profile and keep SE and AE observations separate. Record the runtime, build and capture timestamp for each trial.

- At the main menu, after loading, during regular play and after switching away and back, compare the helper log and the summary's `heartbeat` section with the WCT. Record the task and main thread IDs, sample interval, main thread CPU delta, window response, foreground status and repeated wait cycle when present. Mark absent fields as unknown. A different task thread ID alone is not a hang.
- Verify that a responsive background manual capture does not become a freeze solely because the heartbeat is old. Compare with a controlled hang in section 4 only in a test session. Record missed and unexpected captures separately.
- Reopen the same dump after adding its matching Crash Logger log beside it. Confirm that the new analysis uses that log and that **Open original log** opens the same bytes. Repeat with a different PID. Use copies of the test files.
- If recapture was enabled for a trial, inspect the final incident JSON for `recapture_evaluation.status` and the written filename. Check that the original and its verified recapture count as one incident.
- On exit, check the per-session helper log for analysis completion or a specific failure. Restore any settings changed for the test.
