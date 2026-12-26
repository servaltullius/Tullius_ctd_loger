#include "HangCapture.h"
#include "HangCaptureInternal.h"

#include <Windows.h>

#include <cmath>
#include <filesystem>
#include <iostream>
#include <string>

#include "CaptureCommon.h"
#include "CrashCapture.h"
#include "ExceptionInHandler.h"
#include "FreezeCapture.h"
#include "HelperLog.h"
#include "SkyrimDiagHelper/Config.h"
#include "SkyrimDiagHelper/HangDetect.h"
#include "SkyrimDiagHelper/LoadStats.h"
#include "SkyrimDiagHelper/ModalDialogProbe.h"
#include "SkyrimDiagShared.h"

namespace skydiag::helper::internal {

namespace {

void RecordLoadingSample(
  const skydiag::helper::HelperConfig& cfg,
  const skydiag::helper::AttachedProcess& proc,
  const std::filesystem::path& outBase,
  skydiag::helper::LoadStats* loadStats,
  const std::filesystem::path& loadStatsPath,
  std::uint32_t* adaptiveLoadingThresholdSec,
  const LARGE_INTEGER& now,
  std::uint32_t stateFlags,
  HangCaptureState* state)
{
  if (cfg.enableAdaptiveLoadingThreshold) {
    const bool isLoading = (stateFlags & skydiag::kState_Loading) != 0u;
    if (!state->wasLoading && isLoading) {
      state->loadStartQpc = static_cast<std::uint64_t>(now.QuadPart);
    } else if (state->wasLoading && !isLoading && state->loadStartQpc != 0 && proc.shm->header.qpc_freq != 0) {
      const auto deltaQpc = static_cast<std::uint64_t>(now.QuadPart) - state->loadStartQpc;
      const double seconds = static_cast<double>(deltaQpc) / static_cast<double>(proc.shm->header.qpc_freq);
      const auto secRounded = static_cast<std::uint32_t>(std::lround(seconds));
      if (secRounded > 0) {
        loadStats->AddLoadingSampleSeconds(secRounded);
        const bool statsPersisted = loadStats->SaveToFile(loadStatsPath);
        *adaptiveLoadingThresholdSec = loadStats->SuggestedLoadingThresholdSec(cfg);
        if (!statsPersisted) {
          // The observation is still valid for this live helper session. Keep
          // it in memory, but surface that the next run will resume from the
          // last atomically preserved on-disk state.
          const std::wstring warning =
            L"Warning: failed to persist adaptive loading statistics; "
            L"using the new sample in memory for this helper session while preserving the prior file: "
            + loadStatsPath.wstring();
          AppendLogLine(outBase, warning);
          std::wcerr << L"[SkyrimDiagHelper] " << warning << L"\n";
        }
        std::wcout << L"[SkyrimDiagHelper] Observed loading duration=" << secRounded
                   << L"s -> new adaptive threshold=" << *adaptiveLoadingThresholdSec << L"s\n";
      }
      state->loadStartQpc = 0;
    }
    state->wasLoading = isLoading;
  }
}

void WarnHeartbeatNotInitializedOnce(
  const skydiag::helper::AttachedProcess& proc,
  const std::filesystem::path& outBase,
  const LARGE_INTEGER& now,
  std::uint64_t attachNowQpc,
  HangCaptureState* state)
{
  // Warn after kHeartbeatInitWarnDelaySec so that the plugin has enough time
  // to register its SKSE task-queue callback and send the first heartbeat.
  // 10s is generous; typical init is < 3s even with heavy mod lists.
  constexpr double kHeartbeatInitWarnDelaySec = 10.0;
  if (!state->warnedHeartbeatNotInitialized && proc.shm->header.qpc_freq != 0) {
    const std::uint64_t deltaQpc = static_cast<std::uint64_t>(now.QuadPart) - attachNowQpc;
    const double secondsSinceAttach = static_cast<double>(deltaQpc) / static_cast<double>(proc.shm->header.qpc_freq);
    if (secondsSinceAttach >= kHeartbeatInitWarnDelaySec) {
      state->warnedHeartbeatNotInitialized = true;
      AppendLogLine(outBase, L"Warning: plugin heartbeat not initialized (last_heartbeat_qpc=0); "
        L"auto hang capture unavailable until heartbeat starts.");
    }
  }
}

// ADR-0055: a load or a menu may stop the heartbeat for longer than the game
// does otherwise, so their thresholds are higher. When the thread of the last
// released exception is still in its handler the game stopped there, and the
// in-game threshold counts. A captured one has its dump already. True when it
// changed the decision.
bool JudgeStopInHandler(
  const skydiag::helper::HelperConfig& cfg,
  const skydiag::helper::AttachedProcess& proc,
  std::uint32_t releasedCrashSeq,
  skydiag::helper::HangDecision* decision)
{
  const auto& header = proc.shm->header;
  if (decision->isHang || decision->secondsSinceHeartbeat < static_cast<double>(cfg.hangThresholdInGameSec) ||
      releasedCrashSeq == 0u || header.crash_seq != releasedCrashSeq ||
      !IsThreadHandlingException(
        proc.process, header.crash.faulting_tid, header.crash.exception_code, header.crash.exception_addr)) {
    return false;
  }
  decision->thresholdSec = cfg.hangThresholdInGameSec;
  decision->isHang = true;
  return true;
}

}  // namespace

HangTickResult HandleHangTick(
  const skydiag::helper::HelperConfig& cfg,
  const skydiag::helper::AttachedProcess& proc,
  const std::filesystem::path& outBase,
  skydiag::helper::LoadStats* loadStats,
  const std::filesystem::path& loadStatsPath,
  std::uint32_t* adaptiveLoadingThresholdSec,
  std::uint64_t attachNowQpc,
  std::wstring* pendingHangViewerDumpPath,
  HangCaptureState* state,
  std::uint32_t releasedCrashSeq)
{

  if (!state || !adaptiveLoadingThresholdSec || !loadStats) {
    // Helper should always have these; keep behavior safe if wiring is wrong.
    return HangTickResult::kContinue;
  }

  LARGE_INTEGER now{};
  QueryPerformanceCounter(&now);

  const auto stateFlags = proc.shm->header.state_flags;

  RecordLoadingSample(
    cfg, proc, outBase, loadStats, loadStatsPath, adaptiveLoadingThresholdSec, now, stateFlags, state);

  // Check plugin heartbeat initialization: if last_heartbeat_qpc is still 0,
  // the plugin hasn't started its heartbeat scheduler yet.  Auto hang capture
  // is unreliable without a working heartbeat, so skip until it initializes.
  if (proc.shm->header.last_heartbeat_qpc == 0) {
    WarnHeartbeatNotInitializedOnce(proc, outBase, now, attachNowQpc, state);
    return HangTickResult::kContinue;
  }

  auto [decision, heartbeatQpc] = skydiag::helper::EvaluateHangHeartbeat(
    cfg, proc.shm->header, static_cast<std::uint64_t>(now.QuadPart),
    stateFlags, loadStats->HasSamples(), *adaptiveLoadingThresholdSec);
  (void)JudgeStopInHandler(cfg, proc, releasedCrashSeq, &decision);

  if (state->hangCaptureFailedThisEpisode && state->episodeHeartbeatQpc != heartbeatQpc) {
    ResetHangCaptureEpisode(state, heartbeatQpc);
  }

  if (!decision.isHang) {
    // Under the threshold, but is that a recovery? The threshold follows the
    // game's flags, which can change while the heartbeat stays stopped (a
    // load flag makes it 600 s). A captured or skipped episode is over only
    // when the heartbeat has moved; otherwise it would be released as
    // "recovered" and the exit would no longer see it.
    const bool episodeOpen = state->HangCaptureAttempted() || state->hangSkippedAsClosingThisEpisode;
    if (episodeOpen && state->episodeHeartbeatQpc != 0u &&
        proc.shm->header.last_heartbeat_qpc == state->episodeHeartbeatQpc) {
      NoteGameClosingAfterCapture(proc, outBase, state);
      return HangTickResult::kContinue;
    }
    // A freeze the game came back from: not a slow shutdown.
    ReleaseHeldHangDump(cfg, outBase, L"the game recovered", state);
    ResetHangCaptureEpisode(state, proc.shm->header.last_heartbeat_qpc);
    return HangTickResult::kContinue;
  }

  if (state->hangCapturedThisEpisode || state->hangSkippedAsClosingThisEpisode) {
    // A captured hang that turns into the game's exit was a slow shutdown.
    NoteGameClosingAfterCapture(proc, outBase, state);
    return HangTickResult::kContinue;
  }

  if (state->hangCaptureFailedThisEpisode) {
    const bool quitting = state->quitRequests.Seen() && !state->quitRequests.CloseAfterStall(
      proc.shm, state->episodeHeartbeatQpc, state->captureThresholdSecThisEpisode);
    if (quitting || !proc.process || WaitForSingleObject(proc.process, 0) != WAIT_TIMEOUT ||
        CrashSignalPending(proc)) {
      state->nextHangRetryTick64 = 0;
    }
    if (!state->nextHangRetryTick64 || GetTickCount64() < state->nextHangRetryTick64) {
      NoteGameClosingAfterCapture(proc, outBase, state);
      return HangTickResult::kContinue;
    }
  }

  // Common case: users Alt-Tab away while Skyrim is intentionally paused.
  // In that state, the heartbeat can stop, but it is not actionable to create a hang dump.
  // Default: suppress auto hang dumps while Skyrim is not the foreground process.
  // With SuppressHangWhenNotForeground=0 nothing is suppressed, a background pause included
  // (the ini says so: "may increase false positives").
  if (SuppressHangAndLogIfNeeded(
        cfg,
        proc,
        outBase,
        decision,
        stateFlags,
        static_cast<std::uint64_t>(now.QuadPart),
        /*confirmedPhase=*/false,
        state)) {
    return HangTickResult::kContinue;
  }

  // Avoid generating hang dumps during normal shutdown or transient stalls:
  // Re-check after a short grace period. If the process exits or heartbeats recover, skip capture.
  // A crash published meanwhile, or the process exit, is left to the helper
  // loop's next iteration: the crash capture comes first, and the exit tick
  // drains the crash record, classifies the exit and opens deferred viewers.
  if (proc.process && !state->hangCaptureFailedThisEpisode) {
    // The user may dismiss a plugin's error dialog and the game may exit
    // before the capture can see it.
    if (!state->modalDialogSeenThisEpisode && !skydiag::helper::CaptureModalDialogs(proc.pid).empty()) {
      NoteHangModalDialog(*state, proc.shm->header.last_heartbeat_qpc);
    }
    const DWORD w = WaitForCrashOrProcess(proc.crashEvent, proc.process, 1500);
    if (w == WAIT_OBJECT_0 && proc.crashEvent) {
      AppendLogLine(outBase, L"Hang detected but a crash event arrived during the grace period; handling the crash first.");
      return HangTickResult::kContinue;
    }
    if (w == WAIT_OBJECT_0 + 1u) {
      AppendLogLine(outBase, L"Hang detected but target process exited during grace period; skipping hang dump.");
      return HangTickResult::kContinue;
    }
    if (w == WAIT_FAILED) {
      const DWORD le = GetLastError();
      std::wcerr << L"[SkyrimDiagHelper] Hang grace wait failed (err=" << le << L").\n";
      AppendLogLine(outBase, L"Hang grace wait failed: " + std::to_wstring(le) + L"; skipping hang dump this tick.");
      return HangTickResult::kContinue;
    }
  }

  LARGE_INTEGER now2{};
  QueryPerformanceCounter(&now2);
  const auto stateFlags2 = proc.shm->header.state_flags;
  auto [decision2, heartbeatQpc2] = skydiag::helper::EvaluateHangHeartbeat(
    cfg, proc.shm->header, static_cast<std::uint64_t>(now2.QuadPart),
    stateFlags2, loadStats->HasSamples(), *adaptiveLoadingThresholdSec);
  if (JudgeStopInHandler(cfg, proc, releasedCrashSeq, &decision2)) {
    AppendLogLine(outBase, L"The heartbeat stopped, and thread "
      + std::to_wstring(proc.shm->header.crash.faulting_tid)
      + L" is still in the handler of the exception released earlier; the in-game hang threshold counts.");
  }
  if (!decision2.isHang || (state->hangCaptureFailedThisEpisode && heartbeatQpc2 != heartbeatQpc)) {
    AppendLogLine(
      outBase,
      heartbeatQpc2 > heartbeatQpc
        ? L"Hang detected but recovered during grace period; skipping hang dump."
        : L"Heartbeat did not advance during the grace period, but the stall is below the hang threshold; "
          L"skipping hang dump.");
    ResetHangCaptureEpisode(state, proc.shm->header.last_heartbeat_qpc);
    return HangTickResult::kContinue;
  }

  // A shutdown that outlasts the grace wait: the game is tearing down, not
  // frozen, and its dump would fail part way.
  if (SkipHangIfGameIsClosing(proc, outBase, decision2, state)) {
    state->nextHangRetryTick64 = 0;
    return HangTickResult::kContinue;
  }

  if (SuppressHangAndLogIfNeeded(
        cfg,
        proc,
        outBase,
        decision2,
        stateFlags2,
        static_cast<std::uint64_t>(now2.QuadPart),
        /*confirmedPhase=*/true,
        state)) {
    return HangTickResult::kContinue;
  }

  // The suppression check above can take a moment (a window probe); a crash
  // published by then is captured first.
  if (CrashSignalPending(proc)) {
    state->nextHangRetryTick64 = 0;
    AppendLogLine(outBase, L"Hang confirmed but a crash event arrived; handling the crash first.");
    return HangTickResult::kContinue;
  }

  if (state->hangCaptureFailedThisEpisode &&
      (heartbeatQpc2 != proc.shm->header.last_heartbeat_qpc || WaitForSingleObject(proc.process, 0) != WAIT_TIMEOUT)) {
    state->nextHangRetryTick64 = 0;
    return HangTickResult::kContinue;
  }

  return ExecuteConfirmedHangCapture(
    cfg,
    proc,
    outBase,
    decision2,
    stateFlags2,
    pendingHangViewerDumpPath,
    state);
}

}  // namespace skydiag::helper::internal
