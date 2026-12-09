#include "HelperMainInternal.h"
#include "SkyrimDiagLongPath.h"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>
#include <unordered_map>

#include "CaptureCommon.h"
#include "CrashCapture.h"
#include "DumpToolLaunch.h"
#include "HelperCommon.h"
#include "HelperLog.h"
#include "IncidentManifest.h"
#include "SkyrimDiagHelper/HangDetect.h"
#include "SkyrimDiagHelper/HeadlessAnalysisPolicy.h"
#include "SkyrimDiagHelper/Retention.h"
#include "SkyrimDiagShared.h"
#include "WerExitEvent.h"

namespace skydiag::helper::internal {
namespace {

// What may have ended a game that had stopped responding (`wasClosing`: in its
// exit) with no crash on record, for the helper log. Crash Logger ends a crash
// it reports with exit code 1, also one SkyrimDiag does not record.
const wchar_t* DescribeUnrecordedExit(DWORD exitCode, bool wasClosing)
{
  if (exitCode == kExitCodeMinusOne) {
    return L"Most likely another program or a script ended it: PowerShell Stop-Process and .NET Process.Kill leave "
           L"this exit code. Code inside the game that exits with -1 leaves the same one. No WER LocalDumps hint, "
           L"since WER cannot capture a game that is ended this way.";
  }
  if (exitCode == kExitCodeClosedAsNotResponding) {
    return L"It was closed by Windows as not responding. No WER LocalDumps hint, since WER cannot capture a frozen "
           L"game that is ended.";
  }
  if (exitCode != 1u) {
    return wasClosing
      ? L"The exit code alone does not identify the cause. No WER LocalDumps hint for this apparent stalled shutdown."
      : L"The exit code alone does not identify the cause. No WER LocalDumps hint because the game appeared to have "
        L"been closed while unresponsive.";
  }
  if (wasClosing) {
    return L"Either it was ended during a stalled exit (Task Manager or a watchdog), or a crash handler ended a "
           L"crash in the exit: Crash Logger ends a crash it reports with exit code 1. Check for a Crash Logger "
           L"crash-*.log from this time. Not a freeze during play; no WER LocalDumps hint, since WER captures neither case.";
  }
  return L"Either it was closed (Task Manager or a watchdog), or a crash handler ended it: Crash Logger ends a crash "
         L"it reports with exit code 1, also an exception SkyrimDiag does not record. Check for a Crash Logger "
         L"crash-*.log from this time. No WER LocalDumps hint, since WER captures neither case.";
}


// A hang viewer queued for the game's exit (AutoOpenHangAfterProcessExit).
bool HangViewerQueuedForExit(const HelperConfig& cfg, const HelperLoopState& state)
{
  return !state.pendingHangViewerDumpPath.empty() && cfg.autoOpenViewerOnHang && cfg.autoOpenHangAfterProcessExit;
}

// Whether LaunchDeferredViewersAfterExit opens the queued hang viewer: not for
// a slow shutdown. The one place that decides it, so a held dump left to the
// viewer is never left to one that does not open.
bool HangViewerOpensAtExit(const HelperConfig& cfg, const HelperLoopState& state)
{
  return HangViewerQueuedForExit(cfg, state) && !state.slowShutdownAtExit;
}

// HeldHangDump at the game's exit. A slow shutdown (IsSlowShutdownAtExit,
// state->slowShutdownAtExit): its dump goes, with what was written
// for it, before any analysis puts it in crash_history.json. Any other held
// dump is analyzed, by the exit viewer when one opens for it.
void SettleHeldHangDumpAtExit(
  const HelperConfig& cfg,
  const std::filesystem::path& outBase,
  HelperLoopState* state)
{
  auto& hang = state->hangState;
  if (hang.heldDump.dumpPath.empty()) {
    return;
  }
  if (state->slowShutdownAtExit && !cfg.keepSlowShutdownHangDumps) {
    // Its ETW trace is written now, so it is removed with the dump.
    MaybeFinalizePendingHangEtwCapture(cfg, outBase, /*force=*/true, &hang.pendingEtw);
    const std::filesystem::path dump(hang.heldDump.dumpPath);
    hang.heldDump = HeldHangDump{};
    if (state->pendingHangViewerDumpPath == dump.wstring()) {
      state->pendingHangViewerDumpPath.clear();
    }
    const std::string name = PathPartUtf8(dump.filename());
    const auto ts = TryExtractTimestampToken(name);
    bool removed = false;
    if (ts) {
      std::unordered_map<std::string, std::uint32_t> tsRefs{ { *ts, 1u } };
      RemoveDumpAndArtifacts(
        dump.parent_path(), DatedFile{ dump, *ts }, kHangDumpFiles.prefix, tsRefs, kHangDumpFiles.deleteWctForTimestamp,
        kHangDumpFiles.deleteManualWctForTimestamp, kHangDumpFiles.deleteEtlForStem);
      std::error_code ec;
      removed = !ExistsForIo(dump, ec) && !ec;
    }
    AppendLogLine(
      outBase,
      removed
        ? L"Removed the hang dump of a slow shutdown: the game was still not responding when it exited normally "
          L"(exit_code=0), so it was closing, not frozen (KeepSlowShutdownHangDumps=1 keeps it): "
            + dump.filename().wstring()
        : L"Could not remove the hang dump of a slow shutdown (exit_code=0); it stays unanalyzed: "
            + dump.filename().wstring());
    return;
  }
  if (HangViewerOpensAtExit(cfg, *state) && state->pendingHangViewerDumpPath == hang.heldDump.dumpPath) {
    return;  // LaunchDeferredViewersAfterExit hands it to the viewer
  }
  ReleaseHeldHangDump(
    cfg, outBase,
    state->slowShutdownAtExit ? L"a slow shutdown, KeepSlowShutdownHangDumps=1" : L"the game exited", &hang);
}

}  // namespace

void SettleHeldHangDumpAfterExitViewer(
  const HelperConfig& cfg,
  const std::filesystem::path& outBase,
  bool viewerLaunched,
  HelperLoopState* state)
{
  if (!state || state->hangState.heldDump.dumpPath.empty() ||
      state->hangState.heldDump.dumpPath != state->pendingHangViewerDumpPath) {
    return;
  }
  if (viewerLaunched) {
    state->hangState.heldDump = HeldHangDump{};  // the viewer analyzes it
    return;
  }
  ReleaseHeldHangDump(cfg, outBase, L"the hang viewer did not open", &state->hangState);
}

void LaunchDeferredViewersAfterExit(
  const HelperConfig& cfg,
  const std::filesystem::path& outBase,
  DWORD exitCode,
  bool crashOutlivesZeroExit,
  HelperLoopState* state)
{
  if (!state) {
    return;
  }

  // ADR-0032: a crash kept through an exit with code 0 gets its viewer too.
  const bool normalExit = IsNormalExitForCapturedCrash(exitCode, crashOutlivesZeroExit);
  if (!state->pendingCrashViewerDumpPath.empty() &&
      cfg.autoOpenViewerOnCrash &&
      !normalExit) {
    const std::wstring deferredDumpPath = state->pendingCrashViewerDumpPath;
    const auto launch = StartDumpToolViewer(
      cfg,
      deferredDumpPath,
      outBase,
      L"crash_deferred_exit");
    state->crashViewerLaunchedAtExit = launch == DumpToolViewerLaunchResult::kLaunched;
    if (launch != DumpToolViewerLaunchResult::kLaunched && state->promotedDumpAwaitsViewer) {
      // A promoted dump was left to this viewer; without it there would be no report.
      AppendLogLine(outBase, L"The crash viewer did not open; starting the analysis of the released crash's dump.");
      StartDumpToolHeadlessIfConfigured(cfg, deferredDumpPath, outBase);
    }
    state->promotedDumpAwaitsViewer = false;
    if (launch == DumpToolViewerLaunchResult::kLaunched) {
      AppendLogLine(
        outBase,
        L"Deferred crash viewer launched after process exit (exit_code="
          + std::to_wstring(exitCode)
          + L", dump="
          + std::filesystem::path(deferredDumpPath).filename().wstring()
          + L").");
    } else {
      AppendLogLine(
        outBase,
        L"Deferred crash viewer launch failed after process exit (exit_code="
          + std::to_wstring(exitCode)
          + L", dump="
          + std::filesystem::path(deferredDumpPath).filename().wstring()
          + L").");
    }
    state->pendingCrashViewerDumpPath.clear();
  } else if (!state->pendingCrashViewerDumpPath.empty() && cfg.autoOpenViewerOnCrash && normalExit) {
    AppendLogLine(
      outBase,
      L"Suppressed deferred crash viewer launch on normal process exit (exit_code=0, dump="
        + std::filesystem::path(state->pendingCrashViewerDumpPath).filename().wstring()
        + L").");
    state->pendingCrashViewerDumpPath.clear();
  }

  if (HangViewerQueuedForExit(cfg, *state) && !HangViewerOpensAtExit(cfg, *state)) {
    AppendLogLine(
      outBase,
      L"Suppressed hang viewer launch: the game was still not responding when it exited normally (exit_code=0), "
      L"a slow shutdown rather than a freeze; the hang dump is kept: "
        + std::filesystem::path(state->pendingHangViewerDumpPath).filename().wstring());
  } else if (HangViewerOpensAtExit(cfg, *state)) {
    const DWORD delayMs = static_cast<DWORD>(std::min<std::uint32_t>(cfg.autoOpenHangDelayMs, 10000u));
    if (delayMs > 0) {
      Sleep(delayMs);
    }
    const auto launch = StartDumpToolViewer(cfg, state->pendingHangViewerDumpPath, outBase, L"hang_exit");
    const bool launched = launch == DumpToolViewerLaunchResult::kLaunched;
    AppendLogLine(
      outBase,
      launched ? L"Auto-opened DumpTool viewer for latest hang dump after process exit."
               : L"Hang viewer auto-open attempt failed after process exit.");
    SettleHeldHangDumpAfterExitViewer(cfg, outBase, launched, state);
  }
}

void HandleProcessWaitFailed(
  const HelperConfig& cfg,
  const AttachedProcess& proc,
  const std::filesystem::path& outBase,
  DWORD waitError,
  HelperLoopState* state)
{
  if (!state) {
    return;
  }
  DrainCrashEventBeforeExit(cfg, proc, outBase, STILL_ACTIVE, state);
  MaybeStopPendingCrashEtwCapture(cfg, proc, outBase, /*force=*/true, &state->pendingCrashEtw);
  std::wcerr << L"[SkyrimDiagHelper] Target process wait failed (err=" << waitError << L").\n";
  AppendLogLine(outBase, L"Target process wait failed: " + std::to_wstring(waitError));
}

bool HandleProcessExitTick(
  const HelperConfig& cfg,
  const AttachedProcess& proc,
  const std::filesystem::path& outBase,
  HelperLoopState* state)
{
  if (!state || !proc.process) {
    return false;
  }

  auto& pendingCrashEtw = state->pendingCrashEtw;

  const DWORD w = WaitForSingleObject(proc.process, 0);
  if (w == WAIT_OBJECT_0) {
    LogSkippedCrashLoggerExceptions(proc, outBase, state->skippedCrashLoggerExceptions);
    DWORD exitCode = STILL_ACTIVE;
    if (!GetExitCodeProcess(proc.process, &exitCode)) {
      AppendLogLine(
        outBase,
        L"GetExitCodeProcess failed after process signal (error="
          + std::to_wstring(GetLastError())
          + L"); treating exit code as unavailable/non-zero.");
      exitCode = STILL_ACTIVE;
    }
    // ADR-0032: read before the drain, which latches a record nobody captured.
    // A captured crash the plugin still reports as not handled stays a crash
    // whatever the exit code is, unless its late recovery was held back.
    const bool capturedCrashOutlivesZeroExit = DoesCapturedCrashOutliveZeroExit(
      state->crashCaptured.latched,
      IsUnhandledExceptionSignaled(
        UnhandledEventFor(proc, state->crashCaptured.capturedInfo, &state->crashCaptured)),
      IsLateRecoveryWithheld(
        state->crashCaptured.lateRecoveryWithheldCrashSeq, state->crashCaptured.capturedInfo.crashSeq));
    // Always drain the committed crash generation after observing process exit.
    // This is metadata-only because MiniDumpWriteDump cannot read a dead process.
    bool releasedCrashPromotedOnUnhandledSignal = false;
    const bool crashOnRecord =
      DrainCrashEventBeforeExit(cfg, proc, outBase, exitCode, state, &releasedCrashPromotedOnUnhandledSignal);
    DrainSecondFault(cfg, proc, outBase, state->crashCaptured, SecondFaultDrain::kProcessExited);
    // So does a released crash the drain just made the crash on that report.
    const bool crashOutlivesZeroExit = capturedCrashOutlivesZeroExit || releasedCrashPromotedOnUnhandledSignal;
    // A dump held for a released crash that the drain did not report (or
    // whose record is gone) is not needed any more.
    DiscardReleasedCrashDump(outBase, &state->crashCaptured, L"the game exited without reporting its exception");
    if (exitCode != 0 && !state->crashCaptured.latched) {
      const auto& crash = state->crashCaptured;
      const auto& hang = state->hangState;
      const auto heartbeat = ReadHeartbeatAtExit(cfg, proc, state->adaptiveLoadingThresholdSec);
      if (crash.dumpWriteFailedCrashSeq != 0u) {
        if (cfg.enableWerDumpFallbackHint) {
          // A failed replacement can leave a hint from an earlier session.
          const bool keepingHint = !crash.dumpFailureWerHintWriteFailed &&
                                   IsRegularFileForIo(outBase / kWerFallbackHintFilename);
          AppendLogLine(
            outBase,
            L"Abnormal process exit (exit_code=" + std::to_wstring(exitCode) + L") after crash_seq="
              + std::to_wstring(crash.dumpWriteFailedCrashSeq)
              + (keepingHint
                   ? L", whose dump could not be written; keeping its WER LocalDumps hint."
                   : L", whose dump could not be written; its WER LocalDumps hint is unavailable."));
        }
      } else if (crashOnRecord) {
        // The drain just recorded a fault as post-exit metadata, so the hint
        // for an exit without a recorded exception does not apply.
        if (cfg.enableWerDumpFallbackHint) {
          AppendLogLine(
            outBase,
            L"Abnormal process exit (exit_code=" + std::to_wstring(exitCode)
              + L") with a crash on record as post-exit metadata; no abnormal-exit WER LocalDumps hint.");
        }
      } else if (hang.hangSkippedAsClosingThisEpisode && !hang.modalDialogSeenThisEpisode &&
                 !IsNtStatusErrorExitCode(exitCode)) {
        // The hang check had seen the game in its exit (IsGameProcessClosing),
        // so this was no freeze during play. An exit after a dialog was seen
        // (a plugin's error message) and an NTSTATUS exit code (a crash WER can
        // capture) still get the hint below.
        std::wstring evidence;
        if (heartbeat.known) {
          evidence += L", no heartbeat for " + std::to_wstring(static_cast<std::uint64_t>(heartbeat.secondsSince)) + L" s";
        }
        AppendLogLine(
          outBase,
          L"The game exited while it was still closing (exit_code=" + std::to_wstring(exitCode) + evidence
            + L"; the hang check had seen one thread left). " + DescribeUnrecordedExit(exitCode, /*wasClosing=*/true));
      } else if (IsCloseOfUnresponsiveGame(
                   exitCode,
                   crashOnRecord,
                   hang.hangCapturedThisEpisode,
                   hang.modalDialogSeenThisEpisode,
                   heartbeat.stalled,
                   // Each suppression saw the window answering (the grace one
                   // only follows a not-foreground suppression).
                   hang.hangSuppressedNotForegroundThisEpisode || hang.hangSuppressedForegroundGraceThisEpisode ||
                     hang.hangSuppressedForegroundResponsiveThisEpisode)) {
        std::wstring evidence;
        if (heartbeat.known) {
          evidence += L", no heartbeat for "
            + std::to_wstring(static_cast<std::uint64_t>(heartbeat.secondsSince)) + L" s";
        }
        if (hang.hangCapturedThisEpisode) {
          evidence += hang.hangCaptureFailedThisEpisode ? L", hang capture failed" : L", hang captured";
        }
        if (exitCode == kExitCodeClosedAsNotResponding) {
          evidence += L", closed by Windows as not responding";
          AppendLogLine(
            outBase,
            L"The game was closed while not responding (exit_code=" + std::to_wstring(exitCode) + evidence
              + L") with no unhandled crash on record; no WER LocalDumps hint, since WER cannot capture a "
                L"frozen game that is ended.");
        } else {
          AppendLogLine(
            outBase,
            L"The game stopped responding and then exited (exit_code=" + std::to_wstring(exitCode) + evidence
              + L") with no crash SkyrimDiag recorded. " + DescribeUnrecordedExit(exitCode, /*wasClosing=*/false));
        }
      } else {
        if (cfg.enableWerDumpFallbackHint) {
          const bool hintWritten = WriteWerFallbackHint(outBase, WerFallbackReason::kAbnormalExitWithoutCrash, exitCode);
          AppendLogLine(
            outBase,
            std::wstring(L"Abnormal process exit without a recorded crash (no crash dump was attempted); ")
              + (hintWritten ? L"wrote WER LocalDumps fallback guidance: " : L"could not write WER LocalDumps fallback guidance: ")
              + (outBase / kWerFallbackHintFilename).wstring());
        }
      }
      // ADR-0038: when the exit had no crash on record (and was not Windows'
      // not-responding close), copy the matching Application Error event 1000
      // fault location into the helper log, independent of EnableWerDumpFallbackHint.
      if (ShouldQueryWerExitEvent(exitCode, state->crashCaptured.latched, crash.dumpWriteFailedCrashSeq, crashOnRecord)) {
        if (const auto werLine = QueryWerExitEventLineForProcess(proc.process, proc.pid, exitCode);
            werLine && !werLine->empty()) {
          AppendLogLine(outBase, *werLine);
        }
      }
    }
    if (IsNormalExitForCapturedCrash(exitCode, crashOutlivesZeroExit)) {
      const bool hadCapturedCrash = state->crashCaptured.latched;
      CleanupCrashArtifactsAfterZeroExit(cfg, proc, outBase, state);
      AppendExitClassificationLog(outBase, hadCapturedCrash);
    } else if (exitCode == 0 && capturedCrashOutlivesZeroExit) {
      // (The drain has logged a released crash it reported.)
      AppendLogLine(
        outBase,
        L"The game exited with exit_code=0, but the plugin had reported the captured exception as not handled and "
        L"no filter resumed it (crash_seq=" + std::to_wstring(state->crashCaptured.capturedInfo.crashSeq)
          + L"): a filter, or the game closing on another thread, ended the process with that code while the "
            L"faulting thread was in the exception filters. Keeping it as a crash.");
    }
    MaybeStopPendingCrashEtwCapture(cfg, proc, outBase, /*force=*/true, &pendingCrashEtw);
    std::wcerr << L"[SkyrimDiagHelper] Target process exited (exit_code=" << exitCode << L").\n";
    AppendLogLine(outBase, L"Target process exited (exit_code=" + std::to_wstring(exitCode) + L").");
    {
      // Stalled by the threshold the hang was captured at.
      const auto& hang = state->hangState;
      const auto heartbeat = ReadHeartbeatAtExit(cfg, proc, state->adaptiveLoadingThresholdSec);
      const bool stalledSinceCapture = heartbeat.known && hang.captureThresholdSecThisEpisode != 0u &&
        heartbeat.secondsSince >= static_cast<double>(hang.captureThresholdSecThisEpisode);
      state->slowShutdownAtExit = IsSlowShutdownAtExit(
        exitCode,
        hang.hangCapturedThisEpisode,
        hang.captureMayBeSlowShutdownThisEpisode || hang.closingSeenAfterCaptureThisEpisode,
        stalledSinceCapture,
        hang.modalDialogSeenThisEpisode);
    }
    SettleHeldHangDumpAtExit(cfg, outBase, state);
    LaunchDeferredViewersAfterExit(cfg, outBase, exitCode, crashOutlivesZeroExit, state);
    return true;
  }
  if (w == WAIT_FAILED) {
    const DWORD le = GetLastError();
    HandleProcessWaitFailed(cfg, proc, outBase, le, state);
    return true;
  }
  return false;
}

}  // namespace skydiag::helper::internal
