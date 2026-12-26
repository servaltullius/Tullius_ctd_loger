#include "HelperMainInternal.h"
#include "SkyrimDiagHelperProgress.h"

#include <ctime>
#include <filesystem>
#include <format>
#include <string>

#include "CaptureMemoryReserve.h"
#include "CrashCapture.h"
#include "DumpToolLaunch.h"
#include "FreezeCapture.h"
#include "HelperLog.h"
#include "HookPageRecord.h"
#include "ManualCapture.h"
#include "ManualCaptureKeyWatcher.h"
#include "SaveLoadRecord.h"

namespace {

constexpr std::uint64_t kCrashEventRetryIntervalMs = 2000;
constexpr std::uint64_t kCrashEventWarnIntervalMs = 30000;

}  // namespace

namespace skydiag::helper::internal {

bool TryTriggerManualCapture(
  const HelperConfig& cfg,
  const AttachedProcess& proc,
  const std::filesystem::path& outBase,
  const LoadStats& loadStats,
  std::uint32_t adaptiveLoadingThresholdSec,
  std::wstring_view source,
  ULONGLONG* lastManualCaptureTick)
{
  if (CrashSignalPending(proc) || (proc.process && WaitForSingleObject(proc.process, 0) != WAIT_TIMEOUT)) {
    return false;
  }
  if (lastManualCaptureTick && ShouldDebounceManualCapture(GetTickCount64(), *lastManualCaptureTick)) {
    return false;
  }

  DoManualCapture(cfg, proc, outBase, loadStats, adaptiveLoadingThresholdSec, source);
  // A capture takes seconds. Presses seen meanwhile, including the other
  // path's copy of the press that started this capture, must not start a
  // second one, so drop them and debounce from the end of the capture.
  ManualCaptureKeys().ConsumePress();
  MSG pendingHotkey{};
  while (PeekMessageW(&pendingHotkey, nullptr, WM_HOTKEY, WM_HOTKEY, PM_REMOVE)) {
  }
  if (lastManualCaptureTick) {
    *lastManualCaptureTick = GetTickCount64();
  }
  return true;
}

void PumpManualCaptureInputs(
  const HelperConfig& cfg,
  const AttachedProcess& proc,
  const std::filesystem::path& outBase,
  LoadStats* loadStats,
  std::uint32_t adaptiveLoadingThresholdSec)
{
  if (!loadStats) {
    return;
  }

  static ULONGLONG s_lastManualCaptureTick = 0;
  bool triggeredFromHotkeyMessage = false;

  MSG msg{};
  while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
    if (msg.message == WM_HOTKEY && static_cast<int>(msg.wParam) == kHotkeyId) {
      triggeredFromHotkeyMessage =
        TryTriggerManualCapture(
          cfg,
          proc,
          outBase,
          *loadStats,
          adaptiveLoadingThresholdSec,
          L"WM_HOTKEY",
          &s_lastManualCaptureTick) || triggeredFromHotkeyMessage;
    }
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  // Always consume the polled press so a press WM_HOTKEY already handled is
  // not replayed on a later pump.
  const bool polledPress = cfg.enableManualCaptureHotkey && ManualCaptureKeys().ConsumePress();
  if (polledPress && !triggeredFromHotkeyMessage) {
    TryTriggerManualCapture(
      cfg,
      proc,
      outBase,
      *loadStats,
      adaptiveLoadingThresholdSec,
      L"key-state poll",
      &s_lastManualCaptureTick);
  }

  // The old Ctrl+Shift+F12 (LegacyManualCaptureChordToWatch). Each press is
  // logged: it takes no snapshot, and when it also starts Crash Logger's
  // thread dump the line dates a freeze that follows.
  if (ManualCaptureKeys().ConsumeLegacyPress()) {
    AppendLogLine(outBase, LegacyManualCaptureHotkeyPressedMessage(cfg.manualCaptureHotkey));
  }
}

// ADR-0025 (2026-11-06): saves that finished loading, kept for a later failed
// load to say another save loads.
void RecordFinishedSaveLoads(const AttachedProcess& proc, const std::filesystem::path& outBase, SaveLoadWatcher* watcher)
{
  LARGE_INTEGER now{};
  QueryPerformanceCounter(&now);
  const auto loads =
    watcher->Poll(proc.shm, static_cast<std::uint64_t>(now.QuadPart), static_cast<std::uint64_t>(std::time(nullptr)));
  if (loads.empty()) {
    return;
  }
  const bool written = RecordLoadedSaves(outBase, loads);
  for (const auto& load : loads) {
    AppendLogLine(outBase, LoadedSaveLogLine(load, written));
  }
}

// ADR-0035: the quit flag explains subsequent stalls.
void NoteGameQuitRequest(
  const AttachedProcess& proc,
  const std::filesystem::path& outBase,
  HangCaptureState* hang)
{
  if (!hang->quitRequests.Poll(proc.shm)) {
    return;
  }
  AppendLogLine(
    outBase,
    std::wstring(L"The game was asked to quit (") + skydiag::CloseRequestKindLabel(hang->quitRequests.Kind())
      + L"). A stall that already crossed the hang threshold keeps its dump.");
}

void LogSkippedCrashLoggerExceptions(
  const AttachedProcess& proc, const std::filesystem::path& outBase, BlackboxCursor& cursor)
{
  if (!cursor.Begin(proc.shm)) {
    return;
  }
  skydiag::BlackboxEvent event{};
  std::uint32_t index = 0;
  while (cursor.Next(proc.shm, &event, &index)) {
    if (event.type == static_cast<std::uint16_t>(skydiag::EventType::kCrashLoggerSoftwareExceptionSkipped)) {
      const auto skipped = event.payload.c == 0 ? 1u : event.payload.c;
      AppendLogLine(outBase, std::format(
        L"No dump written: software exception 0x{:08X} at 0x{:016X} on tid {} "
        L"came from RaiseException with a Crash Logger caller (skipped since last event: {}).",
        event.payload.a, event.payload.b, event.tid, skipped));
    }
  }
}

void RunHelperLoop(
  const HelperConfig& cfg,
  AttachedProcess& proc,
  const std::filesystem::path& outBase,
  LoadStats* loadStats,
  const std::filesystem::path& loadStatsPath,
  std::uint32_t* adaptiveLoadingThresholdSec,
  std::uint64_t attachNowQpc,
  HelperLoopState* state)
{
  if (!loadStats || !adaptiveLoadingThresholdSec || !state) {
    return;
  }

  if (!StartSecondFaultSignal(proc, outBase)) {
    try {
      AppendLogLine(outBase, L"Second fault capture is unavailable (error=" +
        std::to_wstring(proc.secondFaultAttachError) + L").");
    } catch (...) {  // NOLINT(bugprone-empty-catch): the optional feature's log line must not stop capture
    }
  }

  for (;;) {
    skydiag::progress::Publish(skydiag::progress::Stage::Monitoring);
    // Drain a published crash record before polling process exit. The process
    // handle and crash event commonly become signaled in the same scheduler
    // slice; giving the event first chance preserves the live address space
    // for MiniDumpWriteDump whenever Windows has not torn it down yet.
    const bool handledCrash = HandleCrashEventTick(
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
    DrainSecondFault(cfg, proc, outBase, state->crashCaptured);
    if (handledCrash) {
      state->hangState.nextHangRetryTick64 = 0;
      continue;
    }
    if (state->crashCaptured.latched) {
      // Discard a simultaneous hotkey rather than replaying it on the
      // process held at the exception or as it exits.
      ManualCaptureKeys().ConsumePress();
      MSG pendingHotkey{};
      while (PeekMessageW(&pendingHotkey, nullptr, WM_HOTKEY, WM_HOTKEY, PM_REMOVE)) {
      }
    } else {
      PumpManualCaptureInputs(cfg, proc, outBase, loadStats, *adaptiveLoadingThresholdSec);
    }
    if (CrashSignalPending(proc)) {
      continue;
    }
    LogSkippedCrashLoggerExceptions(proc, outBase, state->skippedCrashLoggerExceptions);
    PollDumpToolProcesses();
    FinalizePendingCrashAnalysisIfReady(cfg, proc, outBase, &state->pendingCrashAnalysis, &state->crashRecapture);
    if (CrashSignalPending(proc)) {
      continue;
    }
    MaybeStopPendingCrashEtwCapture(cfg, proc, outBase, /*force=*/false, &state->pendingCrashEtw);
    // After the crash event's first chance: a wpr call here can block for a
    // while.
    MaybeFinalizePendingHangEtwCapture(cfg, outBase, /*force=*/false, &state->hangState.pendingEtw);

    (void)HandleLateRecoveryTick(cfg, proc, outBase, state);
    ExpireReleasedCrashDumpIfOutlived(proc, outBase, state);
    state->adaptiveLoadingThresholdSec = loadStats->HasSamples()
      ? std::optional{*adaptiveLoadingThresholdSec}
      : std::nullopt;
    if (HandleProcessExitTick(cfg, proc, outBase, state)) {
      break;
    }

    // ADR-0024: whose hook stubs the executable pages hold, for a later jump
    // into one of them after it is freed.
    const auto scanStart = GetTickCount64();
    if (MaybeRecordHookPages(proc.process, state->crashCaptured.latched, scanStart, &state->nextHookPageScanTick64)) {
      const auto pages = HookPages().PageCount();
      if (pages != state->loggedHookPageCount) {
        state->loggedHookPageCount = pages;
        AppendLogLine(
          outBase,
          L"Hook stub record: " + std::to_wstring(pages) + L" executable pages with jump stubs (scan " +
            std::to_wstring(HookPages().Scans()) + L", " + std::to_wstring(GetTickCount64() - scanStart) + L" ms).");
      }
    }

    // Not while a captured crash is on its way out: its analyzer and the
    // viewer come next.
    if (!state->crashCaptured.latched) {
      CaptureMemory().Retake(GetTickCount64());
    }
    RecordFinishedSaveLoads(proc, outBase, &state->saveLoads);
    NoteGameQuitRequest(proc, outBase, &state->hangState);

    if (!proc.crashEvent) {
      const auto nowTick = GetTickCount64();
      if (state->nextCrashEventRetryTick64 == 0 || nowTick >= state->nextCrashEventRetryTick64) {
        if (skydiag::helper::TryAttachCrashEvent(proc, nullptr)) {
          AppendLogLine(outBase, L"Crash event recovered; crash capture path is enabled.");
          AppendLogLine(outBase, DescribeUnhandledSignalState(proc));
          state->nextCrashEventWarnTick64 = 0;
          if (const auto rearmed = RearmFrozenCrashFromEarlierHelper(proc, outBase, &state->crashCaptured); rearmed != 0u) {
            AppendLogLine(
              outBase,
              L"Committed crash_seq=" + std::to_wstring(rearmed)
                + L" is still frozen with no helper handling it; signaled its crash event again.");
          }
        } else {
          state->nextCrashEventRetryTick64 = nowTick + kCrashEventRetryIntervalMs;
          if (state->nextCrashEventWarnTick64 == 0 || nowTick >= state->nextCrashEventWarnTick64) {
            AppendLogLine(
              outBase,
              BuildCrashEventUnavailableMessage(
                proc,
                L"Crash event still unavailable; helper continues in hang-only mode and will retry."));
            state->nextCrashEventWarnTick64 = nowTick + kCrashEventWarnIntervalMs;
          }
        }
      }
    } else {
      RetryUnhandledSignalAttachTick(proc, outBase, state);
    }

    const DWORD waitMs = 250;
    const bool handledCrashAfterWait = HandleCrashEventTick(
          cfg,
          proc,
          outBase,
          waitMs,
          &state->crashCaptured,
          &state->pendingCrashEtw,
          &state->pendingCrashAnalysis,
          &state->capturedCrashDumpPath,
          &state->pendingHangViewerDumpPath,
          &state->pendingCrashViewerDumpPath);
    DrainSecondFault(cfg, proc, outBase, state->crashCaptured);
    if (handledCrashAfterWait) {
      state->hangState.nextHangRetryTick64 = 0;
      continue;
    }
    if (proc.shm && ShouldHoldHangDetectionForCapturedCrash(
                      state->crashCaptured.latched,
                      state->crashCaptured.latchedHeartbeatQpc,
                      proc.shm->header.last_heartbeat_qpc)) {
      continue;
    }
    if (HandleHangTick(
          cfg,
          proc,
          outBase,
          loadStats,
          loadStatsPath,
          adaptiveLoadingThresholdSec,
          attachNowQpc,
          &state->pendingHangViewerDumpPath,
          &state->hangState,
          state->crashCaptured.releasedCrashSeq) == HangTickResult::kBreak) {
      break;
    }
  }
}

void ShutdownLoopState(
  const HelperConfig& cfg,
  const AttachedProcess& proc,
  const std::filesystem::path& outBase,
  HelperLoopState* state)
{
  if (!state) {
    return;
  }

  // ADR-0036: settle any B and stop answering for the feature, then settle a
  // B posted in between, which the plugin sees by the slot's state alone.
  DrainSecondFault(cfg, proc, outBase, state->crashCaptured, SecondFaultDrain::kHelperStopping);
  StopSecondFaultSignal(proc);
  DrainSecondFault(cfg, proc, outBase, state->crashCaptured, SecondFaultDrain::kHelperStopping);
  MaybeStopPendingCrashEtwCapture(cfg, proc, outBase, /*force=*/true, &state->pendingCrashEtw);
  MaybeFinalizePendingHangEtwCapture(cfg, outBase, /*force=*/true, &state->hangState.pendingEtw);
  // Left by a helper that stops before the game's exit settled it.
  ReleaseHeldHangDump(cfg, outBase, L"the helper is stopping", &state->hangState);
  UnregisterManualCaptureHotkeyIfEnabled(cfg);
  if (!state->crashCaptured.releasedDumpPath.empty()) {
    AppendLogLine(
      outBase,
      L"Keeping the dump of a released crash: the helper stopped before the game's exit settled it: "
        + std::filesystem::path(state->crashCaptured.releasedDumpPath).filename().wstring());
  }

  ReleasePendingCrashAnalysisAtShutdown(outBase, state);
  PollDumpToolProcesses(/*shutdown=*/true);
  // Its crash generations can no longer be signaled again once the game is
  // gone. A helper stopped while the game runs leaves them to a later helper
  // (and retention).
  if (proc.process && WaitForSingleObject(proc.process, 0) == WAIT_OBJECT_0) {
    RemoveFrozenCrashRearmMarkers(proc, outBase);
  }
}

}  // namespace skydiag::helper::internal
