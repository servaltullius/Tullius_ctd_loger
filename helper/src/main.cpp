#include <Windows.h>
#include "SkyrimDiagHelperProgress.h"

#include <cstdint>
#include <cwchar>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include "SkyrimDiagHelper/Config.h"
#include "SkyrimDiagHelper/HeadlessAnalysisPolicy.h"
#include "SkyrimDiagHelper/LoadStats.h"
#include "SkyrimDiagHelper/ProcessAttach.h"
#include "SkyrimDiagShared.h"

#include "AddressLibraryFile.h"
#include "CaptureCommon.h"
#include "CaptureMemoryReserve.h"
#include "CompatibilityPreflight.h"
#include "DisplayChangeWatcher.h"
#include "HelperCommon.h"
#include "HelperMainInternal.h"
#include "HelperLog.h"
#include "RetentionWorker.h"

using skydiag::helper::internal::AppendLogLine;
using skydiag::helper::internal::ApplyRetentionFromConfig;
using skydiag::helper::internal::BuildCrashEventUnavailableMessage;
using skydiag::helper::internal::MakeOutputBase;
using skydiag::helper::internal::SetHelperLogRotation;
using skydiag::helper::internal::RunCompatibilityPreflight;
using skydiag::helper::internal::ShutdownRetentionWorker;

namespace {

std::wstring SessionStartTimeText()
{
  SYSTEMTIME st{};
  GetLocalTime(&st);
  wchar_t buf[32]{};
  swprintf_s(
    buf, L"%04u-%02u-%02u %02u:%02u:%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
  return buf;
}

}  // namespace

static int RunHelper(int argc, wchar_t** argv)
{
  // Keep helper overhead minimal vs. the game.
  SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);

  std::wstring err;
  auto cfg = skydiag::helper::LoadConfig(&err);
  // An exception before the session log starts (attaching, say) still gets
  // its line (wmain).
  skydiag::helper::internal::SetHelperPreSessionOutBase(skydiag::helper::internal::ConfiguredOutputBase(cfg));
  const bool runningUnderWine = skydiag::helper::internal::IsRunningUnderWine();
  const bool wineViewerPolicyApplied = skydiag::helper::ApplyWineViewerPolicy(&cfg, runningUnderWine);
  SetHelperLogRotation(cfg.maxHelperLogBytes, cfg.maxHelperLogFiles);
  skydiag::helper::internal::SetHelperSessionLogsToKeep(cfg.maxHelperSessionLogs);
  // Kept for the helper log: attaching reuses (and on success clears) err.
  const std::wstring configWarning = err;
  if (!err.empty()) {
    std::wcerr << L"[SkyrimDiagHelper] Config warning: " << err << L"\n";
  }

  skydiag::helper::AttachedProcess proc{};
  if (argc >= 3 && std::wstring_view(argv[1]) == L"--pid") {
    const auto pid = static_cast<std::uint32_t>(std::wcstoul(argv[2], nullptr, 10));
    if (!skydiag::helper::AttachByPid(pid, proc, &err)) {
      std::wcerr << L"[SkyrimDiagHelper] Attach failed: " << err << L"\n";
      return 2;
    }
  } else {
    if (!skydiag::helper::FindAndAttach(proc, &err)) {
      std::wcerr << L"[SkyrimDiagHelper] Attach failed: " << err << L"\n";
      return 2;
    }
  }

  if (!proc.shm || proc.shm->header.magic != skydiag::kMagic) {
    std::wcerr << L"[SkyrimDiagHelper] Shared memory invalid/missing.\n";
    skydiag::helper::Detach(proc);
    return 3;
  }
  if (proc.shm->header.version != skydiag::kVersion) {
    std::wcerr << L"[SkyrimDiagHelper] Shared memory version mismatch (got="
               << proc.shm->header.version << L", expected=" << skydiag::kVersion << L").\n";
    AppendLogLine(MakeOutputBase(cfg), L"Shared memory version mismatch (got=" + std::to_wstring(proc.shm->header.version) +
      L", expected=" + std::to_wstring(skydiag::kVersion) + L")");
    skydiag::helper::Detach(proc);
    return 3;
  }

  const auto outBase = MakeOutputBase(cfg);
  err.clear();

  HANDLE helperSingletonMutex = skydiag::helper::internal::AcquireHelperSingletonMutex(proc.pid, &err);
  if (helperSingletonMutex == INVALID_HANDLE_VALUE) {
    AppendLogLine(outBase, L"Another helper instance is already active for this pid; exiting duplicate helper.");
    skydiag::helper::Detach(proc);
    return 0;
  }
  if (!helperSingletonMutex) {
    const std::wstring singletonError =
      err.empty() ? L"CreateMutexW returned a null handle." : err;
    std::wcerr << L"[SkyrimDiagHelper] Singleton mutex failed: " << singletonError << L"\n";
    AppendLogLine(outBase, L"Fatal: helper singleton mutex unavailable: " + singletonError);
    skydiag::helper::Detach(proc);
    return 4;
  }

  skydiag::progress::Publisher progressChannel(proc.pid);
  // The session's start time tells the kept session logs apart.
  skydiag::helper::internal::SetHelperSessionLogMarker(
    L"Attached to pid=" + std::to_wstring(proc.pid) + L" at " + SessionStartTimeText());
  skydiag::helper::internal::StartHelperLogSession(outBase);
  if (!progressChannel.Available()) {
    AppendLogLine(outBase, L"Helper progress reporting unavailable. Capture remains enabled.");
  }
  std::wcout << L"[SkyrimDiagHelper] Attached to pid=" << proc.pid << L", output=" << outBase.wstring() << L"\n";
  if (!configWarning.empty()) {
    AppendLogLine(outBase, L"Config warning: " + configWarning);
  }
  if (runningUnderWine) {
    AppendLogLine(
      outBase,
      wineViewerPolicyApplied
        ? L"Wine/Proton detected: the WinUI viewer cannot start under Wine, so viewer auto-open is disabled and "
          L"captures get a headless *_SkyrimDiagReport.txt (set AutoOpenViewerUnderWine=1 to override)."
        : L"Wine/Proton detected.");
  }
  if (!proc.crashEvent) {
    AppendLogLine(
      outBase,
      BuildCrashEventUnavailableMessage(
        proc,
        L"Warning: crash event unavailable; helper is running in hang-only mode and will keep retrying."));
  } else {
    // ADR-0032. Without the crash event this is logged when it is opened.
    AppendLogLine(outBase, skydiag::helper::internal::DescribeUnhandledSignalState(proc));
  }

  RunCompatibilityPreflight(cfg, proc, outBase);

  // ADR-0027: read once now, not at the first crash; every dump carries it.
  {
    const auto addressLibrary = skydiag::helper::internal::GameAddressLibraryBytes(proc.pid);
    AppendLogLine(
      outBase,
      addressLibrary.empty()
        ? std::wstring(L"Address Library for dumps: not found in Data\\SKSE\\Plugins for this game version; game "
                       L"frames get no Address Library IDs.")
        : L"Address Library for dumps: " + std::to_wstring(addressLibrary.size()) + L" bytes.");
    // ADR-0033: parsed now too, so a crash does not wait for it.
    if (!addressLibrary.empty()) {
      const auto allForms = skydiag::helper::internal::GameAllFormsOffset(proc.pid);
      wchar_t offset[32]{};
      if (allForms) {
        swprintf_s(offset, L"+0x%llX", static_cast<unsigned long long>(*allForms));
      }
      AppendLogLine(
        outBase,
        allForms ? L"FormID lookup for crash dumps: TESForm::allForms at the game executable" + std::wstring(offset) + L"."
                 : std::wstring(L"FormID lookup for crash dumps: off (the Address Library has no TESForm::allForms)."));
    }
  }

  ApplyRetentionFromConfig(cfg, outBase);
  if (!skydiag::helper::internal::WaitForGrassCacheExit(cfg, proc, outBase)) {
    skydiag::helper::LoadStats loadStats;
    std::uint32_t adaptiveLoadingThresholdSec = cfg.hangThresholdLoadingSec;
    const auto loadStatsPath = outBase / L"SkyrimDiag_LoadStats.json";
    if (cfg.enableAdaptiveLoadingThreshold) {
      loadStats.LoadFromFile(loadStatsPath);
      adaptiveLoadingThresholdSec = loadStats.SuggestedLoadingThresholdSec(cfg);
      std::wcout << L"[SkyrimDiagHelper] Adaptive loading threshold: "
                 << adaptiveLoadingThresholdSec << L"s (fallback=" << cfg.hangThresholdLoadingSec << L"s)\n";
    }

    skydiag::helper::internal::RegisterManualCaptureHotkeyIfEnabled(cfg, proc, outBase);
    skydiag::helper::internal::DisplayChanges().Start();

    if (!skydiag::helper::internal::CaptureMemory().Hold()) {
      const DWORD error = GetLastError();
      try {
        AppendLogLine(
          outBase,
          L"Warning: could not set memory aside for a capture (error=" + std::to_wstring(error) +
            L"). The PC is nearly out of memory, so a dump may fail.");
      } catch (const std::exception&) {
        OutputDebugStringW(L"[SkyrimDiagHelper] No memory for a capture, nor for the warning.\n");
      }
    }

    LARGE_INTEGER attachNow{};
    QueryPerformanceCounter(&attachNow);
    const std::uint64_t attachNowQpc = static_cast<std::uint64_t>(attachNow.QuadPart);

    skydiag::helper::internal::HelperLoopState loopState{};
    skydiag::helper::internal::InitializeLoopState(proc, outBase, &loopState);
    // Only used to look for Crash Logger's crash log at exit: a failure here
    // must not keep the capture loop from starting.
    try {
      loopState.crashLoggerLogDirs = skydiag::helper::internal::ResolveCrashLoggerLogDirs(cfg, proc);
    } catch (const std::exception&) {
      loopState.crashLoggerLogDirs.clear();
      AppendLogLine(outBase, L"Warning: could not resolve Crash Logger's log folders; continuing without them.");
    }
    // A generation given up on (releasedByAbandonedRearm) was logged where it
    // was thawed, and an abnormal exit still reports it.
    if (loopState.crashCaptured.releasedCrashSeq != 0u && !loopState.crashCaptured.releasedByAbandonedRearm) {
      AppendLogLine(
        outBase,
        L"Committed crash_seq=" + std::to_wstring(loopState.crashCaptured.releasedCrashSeq)
          + L" was already acknowledged by an earlier helper (not frozen); it is not reported again at "
            L"process exit unless the game exits with its exception code.");
    }
    if (loopState.rearmedFrozenCrashSeq != 0u) {
      AppendLogLine(
        outBase,
        L"Committed crash_seq=" + std::to_wstring(loopState.rearmedFrozenCrashSeq)
          + L" is still frozen while the game runs, so the helper handling it is gone; signaled its crash event "
            L"again to handle it now.");
    }
    skydiag::helper::internal::RunHelperLoop(
      cfg,
      proc,
      outBase,
      &loadStats,
      loadStatsPath,
      &adaptiveLoadingThresholdSec,
      attachNowQpc,
      &loopState);
    skydiag::progress::Publish(skydiag::progress::Stage::Shutdown);
    skydiag::helper::internal::DisplayChanges().Stop();
    skydiag::helper::internal::ShutdownLoopState(cfg, proc, outBase, &loopState);
  }
  ShutdownRetentionWorker();
  skydiag::helper::internal::KeepSessionHelperLogBesideDumps(outBase);

  if (helperSingletonMutex && helperSingletonMutex != INVALID_HANDLE_VALUE) {
    CloseHandle(helperSingletonMutex);
  }
  skydiag::helper::Detach(proc);
  return 0;
}

// Nothing above RunHelperLoop caught an exception: an unexpected one (out of
// memory, a bug) ended the helper with no line in its log, as it runs with
// no console, and with the retention thread still joinable std::terminate
// followed. The cause now goes to the session log (before the session, to
// the configured OutputDir's log; only an exception reading the config has
// nowhere to go), and the process ends at once; the plugin starts a new
// helper, which picks up a frozen crash.
int wmain(int argc, wchar_t** argv)
{
  std::wstring cause;
  try {
    return RunHelper(argc, argv);
  } catch (const std::exception& ex) {
    cause = skydiag::helper::internal::AnsiExceptionText(ex);
  } catch (...) {
    cause = L"unknown exception";
  }
  try {
    const auto outBase = skydiag::helper::internal::HelperSessionOutBase();
    if (!outBase.empty()) {
      skydiag::helper::internal::AppendLogLine(outBase, L"Helper stopped by an unexpected error: " + cause);
    }
    std::wcerr << L"[SkyrimDiagHelper] Stopped by an unexpected error: " << cause << L"\n";
  } catch (...) {  // NOLINT(bugprone-empty-catch): logging failed too; nothing is left to report to
  }
  ExitProcess(3);
}
