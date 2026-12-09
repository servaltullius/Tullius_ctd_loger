#include "HelperMainInternal.h"
#include "SkyrimDiagLongPath.h"

#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include "CaptureCommon.h"
#include "CrashCapture.h"
#include "DumpToolLaunch.h"
#include "HelperCommon.h"
#include "HelperLog.h"
#include "IncidentManifest.h"
#include "SkyrimDiagHelper/HangDetect.h"
#include "SkyrimDiagHelper/HeadlessAnalysisPolicy.h"
#include "SkyrimDiagShared.h"

namespace skydiag::helper::internal {

// Whether the heartbeat had already stopped long enough to count as a hang
// when the exit was observed, with the same current thresholds as HandleHangTick.
HeartbeatAtExit ReadHeartbeatAtExit(
  const HelperConfig& cfg,
  const AttachedProcess& proc,
  std::optional<std::uint32_t> adaptiveLoadingThresholdSec)
{
  HeartbeatAtExit result{};
  if (!proc.shm || proc.shm->header.last_heartbeat_qpc == 0 || proc.shm->header.qpc_freq == 0) {
    return result;
  }
  LARGE_INTEGER now{};
  QueryPerformanceCounter(&now);
  const std::uint32_t stateFlags = proc.shm->header.state_flags;
  const auto decision = skydiag::helper::EvaluateHangHeartbeat(
    cfg, proc.shm->header, static_cast<std::uint64_t>(now.QuadPart), stateFlags,
    adaptiveLoadingThresholdSec.has_value(), adaptiveLoadingThresholdSec.value_or(0u)).decision;
  result.known = true;
  result.stalled = decision.isHang;
  result.secondsSince = decision.secondsSinceHeartbeat;
  return result;
}

namespace {

// Crash Logger writes a crash it reports to crash-<time>.log (a thread dump
// goes to threaddump-<time>.log) and only then ends the game, so the file is
// last written after the crash event it published. The first one in `dirs`
// last written at or after `sinceFileTimeUtc` (FILETIME, UTC).
std::optional<std::filesystem::path> FindCrashLoggerCrashLogWrittenSince(
  const std::vector<std::filesystem::path>& dirs,
  std::uint64_t sinceFileTimeUtc)
{
  for (const auto& dir : dirs) {
    WIN32_FIND_DATAW found{};
    const HANDLE find = FindFirstFileExW(
      (dir / L"crash-*.log").c_str(), FindExInfoBasic, &found, FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) {
      continue;
    }
    do {
      const std::uint64_t lastWrite =
        (static_cast<std::uint64_t>(found.ftLastWriteTime.dwHighDateTime) << 32) | found.ftLastWriteTime.dwLowDateTime;
      if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 && lastWrite >= sinceFileTimeUtc) {
        FindClose(find);
        return dir / found.cFileName;
      }
    } while (FindNextFileW(find, &found));
    FindClose(find);
  }
  return std::nullopt;
}

// Slack for the crash log's time check: file times and the event time come
// from the same clock, so this only absorbs timestamp granularity.
inline constexpr std::uint64_t kCrashLogTimeSlack100ns = 5ull * 10'000'000ull;

// A released crash that the exit path reports after all, whose dump was held
// since the release (CrashCaptureState::releasedDumpPath): that dump becomes
// the crash's dump, with the crash viewer or analysis a captured crash gets.
// False when no held dump is left.
bool PromoteReleasedCrashDump(
  const HelperConfig& cfg,
  const std::filesystem::path& outBase,
  const CrashEventInfo& info,
  HelperLoopState* state)
{
  auto& crash = state->crashCaptured;
  if (crash.releasedDumpPath.empty()) {
    return false;
  }
  std::wstring dumpPath = crash.releasedDumpPath;
  const auto releasedContext = std::move(crash.releasedDumpContext);
  ClearReleasedDump(crash);
  std::error_code ec;
  const bool exists = ExistsForIo(dumpPath, ec);
  if (ec) {
    // Held open or locked is not gone: report it, and the viewer says if it
    // cannot be read.
    AppendLogLine(
      outBase,
      L"Could not check the dump held since the release (error " + std::to_wstring(ec.value()) +
        L"); reporting it as it is: " + std::filesystem::path(dumpPath).filename().wstring());
  } else if (!exists) {
    AppendLogLine(outBase, L"The dump held since the release is gone: " + std::filesystem::path(dumpPath).filename().wstring());
    return false;
  }
  // Held as SkyrimDiag_Released_<ts>.dmp: it is a crash dump again.
  if (const std::wstring crashPath = CrashDumpPathForReleased(dumpPath); crashPath != dumpPath) {
    if (MoveFileExW(dumpPath.c_str(), crashPath.c_str(), 0)) {
      dumpPath = crashPath;
    } else {
      AppendLogLine(
        outBase,
        L"Could not give the released crash's dump its crash name (err=" + std::to_wstring(GetLastError())
          + L"); reporting it as it is.");
    }
  }

  crash.latched = true;
  crash.capturedInfo = info;
  state->capturedCrashDumpPath = dumpPath;
  AppendLogLine(
    outBase,
    L"Its dump was kept since the release; reporting it as the crash dump: "
      + std::filesystem::path(dumpPath).filename().wstring());
  // A crash dump carries no plugin stream; the analyzer reads the scan from
  // this file beside it (plugin list, missing masters, SKSE log, MO2 mods).
  // The game is gone now, so the scan uses what was read at the release.
  CrashDumpCompleteness dumpCompleteness{};
  if (releasedContext) {
    // The exit may be reporting a newer exception. Inspect the retained dump
    // for the thread of the event that actually produced it.
    dumpCompleteness = releasedContext->dumpCompleteness;
    CheckWrittenCrashDump(outBase, dumpPath, releasedContext->faultingTid, dumpCompleteness);
    const std::string pluginScanJson = CollectPluginScanJson(releasedContext->pluginScan, outBase);
    if (!pluginScanJson.empty()) {
      const std::filesystem::path dumpFs(dumpPath);
      const auto pluginScanPath = dumpFs.parent_path() / (dumpFs.stem().wstring() + L"_PluginScan.json");
      WriteTextFileUtf8(pluginScanPath, pluginScanJson);
      AppendLogLine(outBase, L"Plugin scan sidecar written: " + pluginScanPath.wstring());
    }
    // As a kept crash gets (ProcessValidCrashDump).
    WriteGpuDriverEventsSidecar(outBase, std::filesystem::path(dumpPath), releasedContext->pid);
  }
  // Its incident manifest, as a kept crash gets one: the analyzer reads the
  // capture profile from it. No ETW trace was started for a released
  // exception.
  if (cfg.enableIncidentManifest && releasedContext && !releasedContext->timestamp.empty()) {
    nlohmann::json ctx = nlohmann::json::object();
    ctx["reason"] = "released_exception_reported_at_exit";
    if (crash.releasedForcedClose.matched()) {
      // As ProcessValidCrashDump marks it, for retention.
      ctx["forced_close"] = true;
    }
    if (releasedContext->secondFault.is_object()) {
      // ADR-0036: the B kept from the release, as a kept crash records it.
      ctx["second_fault"] = releasedContext->secondFault;
    }
    const auto manifest = MakeIncidentManifestV1(
      "crash",
      releasedContext->timestamp,
      releasedContext->pid,
      std::filesystem::path(dumpPath),
      std::nullopt,
      std::nullopt,
      /*etwStatus=*/"disabled",
      releasedContext->stateFlags,
      ctx,
      &releasedContext->writtenProfile,
      /*recaptureDecision=*/nullptr,
      cfg,
      cfg.incidentManifestIncludeConfigSnapshot,
      &dumpCompleteness);
    const auto manifestPath = outBase / (L"SkyrimDiag_Incident_Crash_" + releasedContext->timestamp + L".json");
    WriteTextFileUtf8(manifestPath, DumpJsonForFile(manifest));
    AppendLogLine(outBase, L"Incident manifest written: " + manifestPath.wstring());
  }
  // The game has exited, so a queued viewer opens right after this
  // (LaunchDeferredViewersAfterExit) and analyzes the dump itself.
  // ADR-0022: no viewer for an error while the game was being closed.
  if (cfg.autoOpenViewerOnCrash && crash.releasedForcedClose.matched()) {
    AppendLogLine(outBase, L"Skipped viewer auto-open: " + DescribeForcedCloseForLog(crash.releasedForcedClose) + L".");
  }
  const bool viewerQueued = cfg.autoOpenViewerOnCrash && !crash.releasedForcedClose.matched() &&
    QueueDeferredCrashViewer(dumpPath, &state->pendingCrashViewerDumpPath);
  if (ShouldRunHeadlessDumpAnalysis(cfg, viewerQueued, /*analysisRequired=*/false)) {
    std::wstring analyzeErr;
    if (StartPendingCrashAnalysisTask(cfg, dumpPath, outBase, &state->pendingCrashAnalysis, &analyzeErr)) {
      AppendLogLine(outBase, L"Crash headless analysis queued for the released crash's dump.");
    } else {
      AppendLogLine(outBase, L"Crash headless analysis queue failed: " + analyzeErr);
    }
  } else if (viewerQueued) {
    // Nothing else analyzes it: LaunchDeferredViewersAfterExit starts the
    // analysis itself when the viewer does not open.
    state->promotedDumpAwaitsViewer = true;
    AppendLogLine(outBase, L"Queued the released crash's dump for the crash viewer.");
  }
  return true;
}

}  // namespace

bool DrainCrashEventBeforeExit(
  const HelperConfig& cfg,
  const AttachedProcess& proc,
  const std::filesystem::path& outBase,
  DWORD exitCode,
  HelperLoopState* state,
  bool* releasedCrashPromotedOnUnhandledSignal)
{
  if (releasedCrashPromotedOnUnhandledSignal) {
    *releasedCrashPromotedOnUnhandledSignal = false;
  }
  if (!state) {
    return false;
  }

  const bool processExited =
    proc.process && WaitForSingleObject(proc.process, 0) == WAIT_OBJECT_0;
  if (!processExited) {
    HandleCrashEventTick(
      cfg,
      proc,
      outBase,
      /*waitMs=*/0,
      &state->crashCaptured,
      &state->pendingCrashEtw,
      &state->pendingCrashAnalysis,
      &state->capturedCrashDumpPath,
      &state->pendingHangViewerDumpPath,
      &state->pendingCrashViewerDumpPath);
    return false;
  }

  if (proc.crashEvent && WaitForSingleObject(proc.crashEvent, 0) == WAIT_OBJECT_0) {
    if (!ResetEvent(proc.crashEvent)) {
      AppendLogLine(
        outBase,
        L"Failed to reset post-exit crash event: " + std::to_wstring(GetLastError()));
    }
  }
  if (state->crashCaptured.latched) {
    return true;
  }

  CrashEventInfo info{};
  if (!TryCaptureCommittedCrashInfo(proc.shm ? &proc.shm->header : nullptr, &info)) {
    return false;
  }
  // A released generation keeps its committed record. Decide whether the
  // exit warrants reporting it using the reason it was released.
  if (state->crashCaptured.releasedCrashSeq == info.crashSeq) {
    const auto& crash = state->crashCaptured;
    const std::uint64_t nowTick64 = GetTickCount64();
    const bool abandonedRearm = crash.releasedByAbandonedRearm;
    // A frozen game that was closed, not a crash handler that ended it.
    const bool frozeAfterRelease = !abandonedRearm &&
      (state->hangState.hangCapturedThisEpisode || exitCode == kExitCodeClosedAsNotResponding ||
       ReadHeartbeatAtExit(cfg, proc, state->adaptiveLoadingThresholdSec).stalled);
    // ADR-0032: the plugin reported it as not handled after the release.
    const bool reportedUnhandled = !abandonedRearm && ShouldReportReleasedCrashOnUnhandledSignal(
      IsUnhandledExceptionSignaled(UnhandledEventFor(proc, info, &crash)), crash.releasedCrashTick64, nowTick64);
    // ADR-0045: Crash Logger ends the game up to its handler timeout after a
    // fault on one of its own threads, later than the exit below allows. Such
    // an exit is recorded only with Crash Logger's crash log, at any time in
    // the hold, as in Crash Logger's thread dump window.
    const bool crashLoggerThreadExit = !abandonedRearm && !reportedUnhandled && crash.releasedOnCrashLoggerThread &&
      IsExitWithinCrashLoggerThreadFaultHold(exitCode, crash.releasedCrashTick64, nowTick64) &&
      exitCode != info.exceptionCode;
    if (!reportedUnhandled && !crashLoggerThreadExit &&
        (abandonedRearm
           ? exitCode == 0u
           : !ShouldReportReleasedCrashAtExit(
               exitCode,
               info.exceptionCode,
               crash.releasedOnBriefHeartbeat,
               frozeAfterRelease,
               crash.releasedCrashTick64,
               nowTick64))) {
      AppendLogLine(
        outBase,
        L"Committed crash_seq=" + std::to_wstring(info.crashSeq)
          + (abandonedRearm
               ? L" was left uncaptured when crash rearm was abandoned and the game exited normally (exit_code="
               : L" was already released as a handled exception; not re-reporting it at process exit (exit_code=")
          + std::to_wstring(exitCode)
          + (frozeAfterRelease ? L", the game had stopped responding since" : L"") + L").");
      DiscardReleasedCrashDump(outBase, &state->crashCaptured, L"the exit did not report its exception");
      return false;
    }
    const auto secondsSinceRelease =
      nowTick64 >= crash.releasedCrashTick64 ? (nowTick64 - crash.releasedCrashTick64) / 1000u : 0u;
    // Released early in Crash Logger's thread dump window: a thread dump of a
    // soft-locked game (its main loop still ticking) that was then ended in
    // Task Manager (exit code 1, as Crash Logger's) looks the same in
    // heartbeat and exit code as a worker's crash that Crash Logger ended.
    // Only Crash Logger's crash log tells them apart, or the plugin's report
    // (ADR-0032): a thread dump's probes are caught, so they never reach the
    // top-level filter.
    std::wstring crashLogEvidence;
    if (crashLoggerThreadExit) {
      const std::uint64_t since = crash.releasedCrashEventFileTimeUtc > kCrashLogTimeSlack100ns
        ? crash.releasedCrashEventFileTimeUtc - kCrashLogTimeSlack100ns
        : 0u;
      const auto crashLog = FindCrashLoggerCrashLogWrittenSince(state->crashLoggerLogDirs, since);
      if (!crashLog) {
        AppendLogLine(
          outBase,
          L"Committed crash_seq=" + std::to_wstring(info.crashSeq)
            + L" was an exception on one of Crash Logger's own threads, released as handled, and the game then "
              L"exited (exit_code="
            + std::to_wstring(exitCode) + L", " + std::to_wstring(secondsSinceRelease)
            + L" s after the release), but no Crash Logger crash log (crash-*.log) written since was found; not "
              L"recording it.");
        return false;
      }
      crashLogEvidence = L", and Crash Logger wrote " + crashLog->filename().wstring()
        + L" after an exception on one of its own threads";
    } else if (!reportedUnhandled && crash.releasedInThreadDumpWindow && exitCode != info.exceptionCode) {
      const std::uint64_t since = crash.releasedCrashEventFileTimeUtc > kCrashLogTimeSlack100ns
        ? crash.releasedCrashEventFileTimeUtc - kCrashLogTimeSlack100ns
        : 0u;
      const auto crashLog = FindCrashLoggerCrashLogWrittenSince(state->crashLoggerLogDirs, since);
      if (!crashLog) {
        AppendLogLine(
          outBase,
          L"Committed crash_seq=" + std::to_wstring(info.crashSeq)
            + L" was released in Crash Logger's thread dump window, and the game then exited (exit_code="
            + std::to_wstring(exitCode) + L", " + std::to_wstring(secondsSinceRelease)
            + L" s after the release), but no Crash Logger crash log (crash-*.log) written since was found; not "
              L"recording it. This is most likely a thread dump of a stuck game that was then ended."
            + (exitCode == 1u
                 ? L" If the game crashed instead, Crash Logger's crash-*.log from this time has the details."
                 : L""));
        return false;
      }
      crashLogEvidence = L", and Crash Logger wrote " + crashLog->filename().wstring();
    }
    AppendLogLine(
      outBase,
      L"Committed crash_seq=" + std::to_wstring(info.crashSeq)
        + (abandonedRearm ? L" was left uncaptured when crash rearm was abandoned, and "
                          : L" was released as a handled exception, but ")
        + (reportedUnhandled ? L"the plugin then reported it as not handled and the game exited (exit_code="
                             : L"the game then exited abnormally (exit_code=")
        + std::to_wstring(exitCode) + L", " + std::to_wstring(secondsSinceRelease) + L" s after the release"
        + crashLogEvidence + L"); recording it after all.");
    if (PromoteReleasedCrashDump(cfg, outBase, info, state)) {
      // The exit tick must not undo it for an exit code of 0.
      if (releasedCrashPromotedOnUnhandledSignal) {
        *releasedCrashPromotedOnUnhandledSignal = reportedUnhandled;
      }
      return true;
    }
    if (state->postExitEvidenceSeq != info.crashSeq &&
        TryWritePostExitCrashEvidenceRecord(
          outBase,
          info,
          exitCode,
          reportedUnhandled ? PostExitEvidenceReason::kReleasedFaultReportedUnhandled
                            : PostExitEvidenceReason::kReleasedFaultFollowedByAbnormalExit)) {
      state->postExitEvidenceSeq = info.crashSeq;
    }
    return true;
  }

  const bool sameCapturedSequence =
    state->crashCaptured.capturedInfo.crashSeq == info.crashSeq;
  if (exitCode == 0u) {
    if (!info.isStrong) {
      return false;
    }
    const bool priorEvidenceAttempt =
      state->crashCaptured.cleanExitEvidenceWritten ||
      state->crashCaptured.cleanExitEvidenceFinalized ||
      !state->crashCaptured.cleanExitEvidencePath.empty();
    if (sameCapturedSequence && priorEvidenceAttempt) {
      AppendLogLine(
        outBase,
        L"Preserving the existing clean-exit evidence attempt for crash_seq="
          + std::to_wstring(info.crashSeq)
          + L"; post-exit drain will not relabel it as not_captured.");
      return true;
    }

    state->crashCaptured.latched = true;
    state->crashCaptured.capturedInfo = info;
    ResetCleanExitEvidence(state->crashCaptured);
    state->crashCaptured.cleanExitFilterContext = L"process_exit_metadata_drain";
    state->crashCaptured.cleanExitUnhandledSignalLeftSet = false;
    AppendLogLine(
      outBase,
      L"Drained committed strong-fault metadata after process exit (exit_code=0, crash_seq="
        + std::to_wstring(info.crashSeq)
        + L"); the process address space is already gone, so dump capture was not attempted.");
    return true;
  }

  auto& crashState = state->crashCaptured;
  const std::uint64_t exitTick64 = GetTickCount64();
  // The dump of this exception could not be written while the game was
  // alive, and the game then ran on for a minute or more: it handled the
  // exception, as with one the filters release. Its record is still the
  // newest at the exit, but this exit is not its crash.
  if (crashState.dumpWriteFailedCrashSeq == info.crashSeq && !crashState.dumpWriteFailedProcessExited &&
      crashState.dumpWriteFailedTick64 != 0u && exitTick64 >= crashState.dumpWriteFailedTick64 &&
      exitTick64 - crashState.dumpWriteFailedTick64 >= kLateRecoveryMinAliveMs) {
    AppendLogLine(
      outBase,
      L"Committed crash_seq=" + std::to_wstring(info.crashSeq) + L", whose dump could not be written, is "
        + std::to_wstring((exitTick64 - crashState.dumpWriteFailedTick64) / 1000u)
        + L" s old and the game kept running after it; not reporting it at process exit (exit_code="
        + std::to_wstring(exitCode) + L").");
    crashState.dumpWriteFailedCrashSeq = 0u;
    return false;
  }
  // The newest crash has no dump (its write failed), but an exception this
  // game raised moments before left one, held since it was released on a few
  // seconds of heartbeat: the same dying game, and the only dump of it.
  // ADR-0045: one released on Crash Logger's own thread is held longer, and
  // past the minute it stands in only with Crash Logger's crash log written
  // since, as at the exit.
  const auto rescueElapsed = exitTick64 >= crashState.releasedCrashTick64
    ? exitTick64 - crashState.releasedCrashTick64
    : std::uint64_t{0};
  const bool rescueWithinMinute = exitTick64 >= crashState.releasedCrashTick64 &&
    rescueElapsed < kLateRecoveryMinAliveMs;
  const bool rescueWithinCrashLoggerHold = !rescueWithinMinute && crashState.releasedOnCrashLoggerThread &&
    exitTick64 >= crashState.releasedCrashTick64 && rescueElapsed < kCrashLoggerThreadFaultHoldMs &&
    FindCrashLoggerCrashLogWrittenSince(state->crashLoggerLogDirs,
      crashState.releasedCrashEventFileTimeUtc > kCrashLogTimeSlack100ns
        ? crashState.releasedCrashEventFileTimeUtc - kCrashLogTimeSlack100ns
        : 0u).has_value();
  if (crashState.dumpWriteFailedCrashSeq == info.crashSeq && !crashState.releasedDumpPath.empty() &&
      (rescueWithinMinute || rescueWithinCrashLoggerHold)) {
    AppendLogLine(
      outBase,
      L"The dump of crash_seq=" + std::to_wstring(info.crashSeq) + L" could not be written; reporting the dump kept "
        L"from the exception released " + std::to_wstring((exitTick64 - crashState.releasedCrashTick64) / 1000u)
        + L" s earlier (crash_seq=" + std::to_wstring(crashState.releasedCrashSeq) + L") as this crash's.");
    (void)PromoteReleasedCrashDump(cfg, outBase, info, state);
  }

  if (state->postExitEvidenceSeq == info.crashSeq) {
    return true;
  }
  auto reason = PostExitEvidenceReason::kPublishedAfterFinalLivePoll;
  if (state->crashCaptured.dumpWriteFailedCrashSeq == info.crashSeq) {
    reason = state->crashCaptured.dumpWriteFailedProcessExited
      ? PostExitEvidenceReason::kDumpWriteFailedProcessExited
      : PostExitEvidenceReason::kDumpWriteFailed;
  }
  if (TryWritePostExitCrashEvidenceRecord(outBase, info, exitCode, reason)) {
    state->postExitEvidenceSeq = info.crashSeq;
  }
  return true;
}

}  // namespace skydiag::helper::internal
