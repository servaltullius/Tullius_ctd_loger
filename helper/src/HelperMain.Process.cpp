#include "HelperMainInternal.h"
#include "SkyrimDiagLongPath.h"

#include <filesystem>
#include <string>

#include "CaptureCommon.h"
#include "CrashCapture.h"
#include "HelperLog.h"

namespace skydiag::helper::internal {

// Releases a latched crash capture that turned out not to be a CTD: the
// process exited with code 0, or it kept running (HandleLateRecoveryTick).
// `context` is the clean-exit evidence filter context; `logPrefix` names the
// trigger in SkyrimDiagHelper.log.
void CleanupFilteredCrashArtifacts(
  const HelperConfig& cfg,
  const AttachedProcess& proc,
  const std::filesystem::path& outBase,
  HelperLoopState* state,
  std::wstring_view context,
  std::wstring_view logPrefix,
  bool keepDump)
{
  if (!state) {
    return;
  }
  if (!state->crashCaptured.latched) {
    return;
  }

  if (state->capturedCrashDumpPath.empty() && !state->pendingCrashViewerDumpPath.empty()) {
    state->capturedCrashDumpPath = state->pendingCrashViewerDumpPath;
  }
  const std::filesystem::path capturedDumpPath(state->capturedCrashDumpPath);

  // Preserve the capture-time fault metadata before terminating analysis or
  // deleting any filtered artifacts. When deletion is intended, commit a
  // pending record first and finalize it only after observing the filesystem.
  const bool evidenceRequired = IsCleanExitEvidenceRequired(cfg, &state->crashCaptured);
  const bool preserveRequested = cfg.preserveFilteredCrashDumps || keepDump;
  bool preserveDump = preserveRequested;
  bool pendingDeleteRecorded = false;
  bool dumpDeletionFailed = false;
  if (evidenceRequired && capturedDumpPath.empty()) {
    (void)TryWriteCleanExitEvidenceRecord(
      cfg,
      outBase,
      &state->crashCaptured,
      L"process_exit_metadata_drain",
      {},
      CleanExitDumpState::kNotCaptured);
  } else if (evidenceRequired && preserveRequested) {
    (void)TryWriteCleanExitEvidenceRecord(
      cfg,
      outBase,
      &state->crashCaptured,
      context,
      capturedDumpPath,
      CleanExitDumpState::kPreserved);
  } else if (evidenceRequired) {
    pendingDeleteRecorded = TryWriteCleanExitEvidenceRecord(
      cfg,
      outBase,
      &state->crashCaptured,
      context,
      capturedDumpPath,
      CleanExitDumpState::kPendingDelete);
    // Without a durable pending record, keep the dump as the fail-safe.
    preserveDump = ShouldPreserveFilteredDump(preserveRequested, evidenceRequired, pendingDeleteRecorded);
  }

  if (state->pendingCrashAnalysis.active) {
    if (state->pendingCrashAnalysis.process) {
      if (!TerminateProcess(state->pendingCrashAnalysis.process, 1)) {
        AppendLogLine(
          outBase,
          std::wstring(logPrefix) + L" after crash capture; failed to terminate pending crash analysis process: "
            + std::to_wstring(GetLastError()));
      } else {
        AppendLogLine(outBase, std::wstring(logPrefix) + L" after crash capture; terminated pending crash analysis process.");
      }
    }
    ClearPendingCrashAnalysis(&state->pendingCrashAnalysis);
  }

  const std::filesystem::path crashEtwPath = state->pendingCrashEtw.etwPath;
  MaybeStopPendingCrashEtwCapture(cfg, proc, outBase, /*force=*/true, &state->pendingCrashEtw);
  const std::filesystem::path removableCrashEtwPath =
    state->pendingCrashEtw.active ? std::filesystem::path{} : crashEtwPath;
  if (state->pendingCrashEtw.active && !crashEtwPath.empty()) {
    AppendLogLine(
      outBase,
      L"Keeping ETW path out of artifact deletion because WPR cleanup is still unconfirmed: "
        + crashEtwPath.filename().wstring());
  }

  if (!state->capturedCrashDumpPath.empty()) {
    const auto removal = RemoveCrashArtifactsForDump(
      outBase,
      state->capturedCrashDumpPath,
      removableCrashEtwPath,
      preserveDump);
    if (!preserveDump && removal.dumpExistsAfter) {
      dumpDeletionFailed = true;
      preserveDump = true;
    }
    if (evidenceRequired && pendingDeleteRecorded) {
      const auto finalState = removal.dumpExistsAfter
        ? CleanExitDumpState::kDeleteFailed
        : CleanExitDumpState::kDiscarded;
      if (!TryWriteCleanExitEvidenceRecord(
            cfg,
            outBase,
            &state->crashCaptured,
            context,
            capturedDumpPath,
            finalState)) {
        AppendLogLine(
          outBase,
          L"Clean-exit evidence finalization failed; the durable pending_delete record "
          L"does not claim an unobserved dump state.");
      }
      preserveDump = removal.dumpExistsAfter;
    }
    if (preserveDump) {
      AppendLogLine(
        outBase,
        std::wstring(logPrefix)
          + (preserveRequested
               ? L" after filtered crash; dump file preserved, removed "
               : (dumpDeletionFailed
                    ? L" after filtered crash; dump deletion failed or was not verifiable, removed "
                    : L" clean-exit evidence write failed; dump preserved as a fail-safe, removed "))
          + std::to_wstring(removal.removedCount)
          + L" derived crash artifact(s), without keeping the crashCaptured latch "
          + (cfg.preserveFilteredCrashDumps ? L"(PreserveFilteredCrashDumps=1): "
                                            : (keepDump ? L"(kept for review): " : L": "))
          + std::filesystem::path(state->capturedCrashDumpPath).filename().wstring());
    } else {
      AppendLogLine(
        outBase,
        std::wstring(logPrefix) + L" after crash capture; removed "
          + std::to_wstring(removal.removedCount)
          + L" crash artifact(s): "
          + std::filesystem::path(state->capturedCrashDumpPath).filename().wstring());
    }
  }
  if (!state->crashRecapture.dump.empty()) {
    // Its own headless analysis is not tracked: a report it finishes after
    // this can still appear without its dump.
    const auto removal = RemoveCrashArtifactsForDump(
      outBase,
      state->crashRecapture.dump.wstring(),
      state->crashRecapture.manifest,
      preserveDump);
    AppendLogLine(
      outBase,
      std::wstring(logPrefix) + L" after filtered crash; "
        + (preserveDump ? L"recapture dump preserved, removed " : L"removed recapture dump and ")
        + std::to_wstring(removal.removedCount) + L" artifact(s): "
        + state->crashRecapture.dump.filename().wstring());
    state->crashRecapture = CrashRecaptureArtifacts{};
  }
  state->capturedCrashDumpPath.clear();
  state->pendingCrashViewerDumpPath.clear();
  state->crashCaptured.latched = false;
}

void CleanupCrashArtifactsAfterZeroExit(
  const HelperConfig& cfg,
  const AttachedProcess& proc,
  const std::filesystem::path& outBase,
  HelperLoopState* state)
{
  // ADR-0032: a crash whose late recovery was held back (the plugin reported
  // it as not handled) would have kept its dump had the recovery run; an exit
  // with code 0 after that keeps it too, whether or not the signal is still
  // set (DoesCapturedCrashOutliveZeroExit says why not the whole crash).
  const bool lateRecoveryWasWithheld = state && state->crashCaptured.latched &&
    IsLateRecoveryWithheld(
      state->crashCaptured.lateRecoveryWithheldCrashSeq, state->crashCaptured.capturedInfo.crashSeq);
  if (lateRecoveryWasWithheld) {
    state->crashCaptured.cleanExitUnhandledSignalLeftSet = true;
  }
  CleanupFilteredCrashArtifacts(
    cfg, proc, outBase, state, L"process_exit", L"exit_code=0", /*keepDump=*/lateRecoveryWasWithheld);
}

void ReleasePendingCrashAnalysisAtShutdown(const std::filesystem::path& outBase, HelperLoopState* state)
{
  if (!state || !state->pendingCrashAnalysis.active) {
    return;
  }
  // The game exited after a crash (the cleanup of a normal exit already
  // stopped the analyzer; a crash kept through an exit with code 0 comes here
  // as any other). Stopping it now would lose the report when no viewer runs
  // (AutoOpenViewerOnCrash=0): let it finish, unless the viewer opened at
  // exit is analyzing the same dump.
  if (state->crashViewerLaunchedAtExit) {
    AppendLogLine(outBase, L"Helper shutting down; the crash viewer analyzes the same dump, so the tracked analyzer is stopped.");
    ClearPendingCrashAnalysis(&state->pendingCrashAnalysis);
  } else {
    AppendLogLine(outBase, L"Helper shutting down while crash analysis is still running; leaving it to finish the report.");
    DetachPendingCrashAnalysis(&state->pendingCrashAnalysis);
  }
}

bool HandleLateRecoveryTick(
  const HelperConfig& cfg,
  const AttachedProcess& proc,
  const std::filesystem::path& outBase,
  HelperLoopState* state)
{
  if (!state || !state->crashCaptured.latched || !proc.process || !proc.shm) {
    return false;
  }
  if (WaitForSingleObject(proc.process, 0) != WAIT_TIMEOUT) {
    return false;  // the exit tick classifies an exited process
  }
  auto& crash = state->crashCaptured;
  const std::uint64_t nowTick64 = GetTickCount64();
  if (!AdvanceLateRecovery(&crash.lateRecovery, nowTick64, proc.shm->header.last_heartbeat_qpc)) {
    return false;
  }
  if (crash.capturedInfo.onCrashLoggerThread &&
      IsWithinCrashLoggerThreadFaultHold(crash.lateRecovery.latchedTick64, nowTick64)) {
    // ADR-0045: Crash Logger may still end the game over this fault; kept as
    // a crash until its handler's timeout has passed.
    if (crash.crashLoggerThreadHoldLoggedSeq != crash.capturedInfo.crashSeq) {
      crash.crashLoggerThreadHoldLoggedSeq = crash.capturedInfo.crashSeq;
      AppendLogLine(
        outBase,
        L"The game is running on with the heartbeat advancing, but the captured exception is on one of Crash "
        L"Logger's own threads; keeping it as a crash until "
          + std::to_wstring(kCrashLoggerThreadFaultHoldMs / 1000u)
          + L" s after the capture, as Crash Logger may still end the game over it.");
    }
    return false;
  }

  const std::uint32_t crashSeq = crash.capturedInfo.crashSeq;
  const bool unhandledSignalSet =
    IsUnhandledExceptionSignaled(UnhandledEventFor(proc, crash.capturedInfo, &crash));
  if (ShouldWithholdLateRecovery(unhandledSignalSet, crash.lateRecovery.latchedTick64, nowTick64)) {
    // ADR-0032: the heartbeat is the main thread's; the faulting thread is
    // still in the filters that end the process.
    if (crash.lateRecoveryWithheldCrashSeq != crashSeq) {
      crash.lateRecoveryWithheldCrashSeq = crashSeq;
      AppendLogLine(
        outBase,
        L"The game is still running with the heartbeat advancing, but the plugin reported this exception as not "
        L"handled and no filter has resumed it (crash_seq=" + std::to_wstring(crashSeq)
          + L"): a crash handler is still at work on the faulting thread. Keeping it as a crash (released if the "
            L"game is still running " + std::to_wstring(kLateRecoveryWithheldMaxMs / 1000u)
          + L" s after the capture).");
    }
    return false;
  }

  const auto keptForSec = crash.lateRecovery.lastSampleTick64 >= crash.lateRecovery.latchedTick64
    ? (crash.lateRecovery.lastSampleTick64 - crash.lateRecovery.latchedTick64) / 1000u
    : 0u;
  // ADR-0032, with the signal still set: it was held back as long as a crash
  // handler could be at work (kLateRecoveryWithheldMaxMs). The code that
  // handled this exception itself leaves the signal set each time, so the
  // signal is not used for this exception again (UnhandledEventFor), and this
  // release counts as its first handled occurrence (ADR-0031).
  bool signalDroppedForSession = false;
  if (unhandledSignalSet) {
    const auto& fault = crash.capturedInfo;
    NoteRecoveredFault(&crash.signalLeftSetFaults, fault.exceptionCode, fault.exceptionAddr);
    NoteRecoveredFault(&crash.recoveredFaults, fault.exceptionCode, fault.exceptionAddr);
    signalDroppedForSession =
      IsSignalLeftSetFault(crash.signalLeftSetFaults, fault.exceptionCode, fault.exceptionAddr);
    crash.cleanExitUnhandledSignalLeftSet = true;
  }
  AppendLogLine(
    outBase,
    L"Game kept running " + std::to_wstring(keptForSec)
      + L"s after a crash was captured, with the heartbeat advancing"
      + (unhandledSignalSet
           ? L". The plugin's report of this exception as not handled was never taken back, but nothing ended "
             L"the game in that time (crash_seq="
           : L"; the exception was handled (crash_seq=")
      + std::to_wstring(crashSeq)
      + (unhandledSignalSet
           ? (signalDroppedForSession
                ? L"): taking the report as left by code that handled the exception itself, and not using it "
                  L"for this exception again in this session. Releasing the capture."
                : L"): taking the report as left by code that handled the exception itself. Releasing the "
                  L"capture.")
           : L"). Releasing the capture."));
  // The heartbeat proves the main thread runs, not that the faulting thread
  // recovered: a worker blocked for a minute in a crash handler would look
  // the same. So the dump is kept (marked late_recovery) instead of deleted;
  // only the crash actions and the freeze are released.
  CleanupFilteredCrashArtifacts(cfg, proc, outBase, state, L"late_recovery", L"game kept running", /*keepDump=*/true);
  // A later exit must not re-report this released exception.
  NoteReleasedCrash(
    crash, crashSeq, ReleasedCrashOrigin::kOther,
    /*onBriefHeartbeat=*/false, ReleasedCrashWindow::kOutsideThreadDump);
  const bool thawed = ThawCrashCapture(proc, crashSeq);
  AppendLogLine(
    outBase,
    thawed
      ? L"Late-recovered exception thawed blackbox/resource capture for a later real CTD."
      : L"Late-recovered exception was not thawed because a newer crash record is already present.");
  crash.lateRecovery = LateRecoveryState{};
  return true;
}

void ExpireReleasedCrashDumpIfOutlived(
  const AttachedProcess& proc,
  const std::filesystem::path& outBase,
  HelperLoopState* state)
{
  if (!state || state->crashCaptured.releasedDumpPath.empty() || !proc.process || !proc.shm) {
    return;
  }
  if (WaitForSingleObject(proc.process, 0) != WAIT_TIMEOUT) {
    return;  // the exit tick settles it
  }
  if (state->crashCaptured.releasedOnCrashLoggerThread) {
    // ADR-0045: kept while Crash Logger may still end the game; past that, a
    // game still running settles it.
    if (!IsWithinCrashLoggerThreadFaultHold(state->crashCaptured.releasedCrashTick64, GetTickCount64())) {
      DiscardReleasedCrashDump(outBase, &state->crashCaptured,
        L"the game kept running past Crash Logger's timeout after an exception on its own thread");
    }
    return;
  }
  if (AdvanceLateRecovery(
        &state->crashCaptured.releasedDumpRecovery, GetTickCount64(), proc.shm->header.last_heartbeat_qpc)) {
    DiscardReleasedCrashDump(
      outBase, &state->crashCaptured, L"the game kept running for over a minute after its exception");
  }
}

void AppendExitClassificationLog(const std::filesystem::path& outBase, bool hadCapturedCrash)
{
  // Without a captured exception there is nothing to classify; the next
  // line already says the process exited.
  if (!hadCapturedCrash) {
    return;
  }
  AppendLogLine(
    outBase,
    L"Process exited normally (exit_code=0); treating the captured first-chance exception as handled "
    L"and suppressing crash viewer/deferred behavior.");
}

}  // namespace skydiag::helper::internal
