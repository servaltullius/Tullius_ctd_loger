// CommonLibSSE-NG must come before any Windows API header (REX/W32/BASE.h).
#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>
#include <SKSE/Version.h>

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "PluginMainInternal.h"
#include "SkyrimDiag/Blackbox.h"
#include "SkyrimDiag/CloseRequestHooks.h"
#include "SkyrimDiag/CrashHandler.h"
#include "SkyrimDiag/EventSinks.h"
#include "SkyrimDiag/PluginRegistration.h"
#include "SkyrimDiag/Heartbeat.h"
#include "SkyrimDiag/ResourceLog.h"
#include "SkyrimDiag/SharedMemory.h"
#include "SkyrimDiag/OwnedJThread.h"

namespace {

using skydiag::plugin::internal::LoadConfig;
using skydiag::plugin::internal::PluginConfig;
using skydiag::plugin::internal::SetupLog;
using skydiag::plugin::internal::StartHelperIfConfigured;
using skydiag::plugin::internal::StartHelperWatchdogIfConfigured;

PluginConfig g_cfg{};

skydiag::plugin::HeartbeatConfig HeartbeatConfigFrom(const PluginConfig& cfg) noexcept
{
  return {
    cfg.heartbeatIntervalMs,
    cfg.enablePerfHitchLog,
    cfg.perfHitchThresholdMs,
    cfg.perfHitchCooldownMs,
  };
}

void SetSessionFlag(std::uint32_t flag) noexcept
{
  if (auto* shm = skydiag::plugin::GetShared()) {
    InterlockedOr(reinterpret_cast<volatile LONG*>(&shm->header.state_flags), static_cast<LONG>(flag));
  }
}

void OnDataLoaded(const PluginConfig& cfg)
{
  static skydiag::plugin::DataLoadedGate gate;
  if (!gate.Enter()) return;
  // Register menu sinks before checking LoadingMenu so a LoadingMenu open
  // right around kDataLoaded cannot slip between the check and registration.
  const bool menuSinkReady = skydiag::plugin::RegisterEventSinks(cfg.logMenus);
  if (!menuSinkReady) {
    SetSessionFlag(skydiag::kState_MenuSinkUnavailable);
    spdlog::warn("SkyrimDiag: menu event registration failed (UI unavailable). Loading and menu tracking are limited.");
  }

  // If we're no longer in the loading menu, clear the initial loading flag.
  if (auto* shm = skydiag::plugin::GetShared()) {
    auto* ui = RE::UI::GetSingleton();
    if (!ui || !ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) {
      InterlockedAnd(
        reinterpret_cast<volatile LONG*>(&shm->header.state_flags),
        ~static_cast<LONG>(skydiag::kState_Loading));
    }
  }

  skydiag::plugin::StartHeartbeatScheduler(HeartbeatConfigFrom(cfg));

  // ADR-0022: the game window exists by now. This runs on the loader thread,
  // so the window hooks wait for the heartbeat task on the window's thread.
  if (cfg.enableCloseRequestLog) {
    if (skydiag::plugin::StartCloseRequestLog()) {
      spdlog::info("SkyrimDiag: close request log on (key sampler, quit flag; window hooks from the game window's thread)");
    } else {
      spdlog::warn("SkyrimDiag: close request log off (game window not found, err={})", GetLastError());
    }
  }

  spdlog::info("SkyrimDiag: data loaded; heartbeat={}ms crashHookMode={} unhandledCrashHoldMs={} logMenus={} menuSink={}",
               cfg.heartbeatIntervalMs,
               cfg.crashHookMode,
               cfg.unhandledCrashHoldMs,
               cfg.logMenus,
               menuSinkReady ? "ready" : "unavailable");
}

void OnSkseMessage(SKSE::MessagingInterface::Message* message)
{
  if (!message) {
    return;
  }
  // CrashLogger is itself an SKSE plugin and may load after us, in which case
  // InstallCrashHandler saw no module image to cache. Re-check at each
  // lifecycle stage so nested-fault suppression covers late loads too; the
  // ranges publish at most once, so repeating this is cheap and idempotent.
  if (message->type == SKSE::MessagingInterface::kPostLoad ||
      message->type == SKSE::MessagingInterface::kPostPostLoad ||
      message->type == SKSE::MessagingInterface::kInputLoaded ||
      message->type == SKSE::MessagingInterface::kDataLoaded) {
    skydiag::plugin::RefreshCrashLoggerModuleRanges();
    // ADR-0036: every SKSE plugin is loaded by now, so the ranges are final.
    skydiag::plugin::NoteCrashLoggerModuleRangesFinal();
    SetSessionFlag(skydiag::kState_SksePluginsLoaded);
  }
  if (message->type == SKSE::MessagingInterface::kPostLoad ||
      message->type == SKSE::MessagingInterface::kPostPostLoad ||
      message->type == SKSE::MessagingInterface::kInputLoaded ||
      message->type == SKSE::MessagingInterface::kDataLoaded ||
      message->type == SKSE::MessagingInterface::kPostLoadGame ||
      message->type == SKSE::MessagingInterface::kNewGame) {
    // ADR-0037: keep the stack-overflow front guard ahead of VEH handlers
    // registered by modules loaded after SkyrimDiag.
    const auto moveResult = skydiag::plugin::MoveStackOverflowGuardToFront();
    const bool reclaimMoved = skydiag::plugin::MoveReclaimTopLevelFilterToEnd();
    if (message->type == SKSE::MessagingInterface::kDataLoaded) {
      if (g_cfg.crashHookMode == 1 && !reclaimMoved) {
        spdlog::warn("SkyrimDiag: failed to move filter reclaim VEH to the end; recovery-first hold unavailable");
      } else {
        spdlog::info("SkyrimDiag: filter reclaim VEH move {}", reclaimMoved ? "succeeded" : "disabled");
      }
      switch (moveResult) {
        case skydiag::plugin::StackOverflowGuardMoveResult::kMoved:
          spdlog::info("SkyrimDiag: stack overflow front guard moved to front");
          break;
        case skydiag::plugin::StackOverflowGuardMoveResult::kSkippedBusy:
          spdlog::info("SkyrimDiag: stack overflow front guard move skipped (guard active)");
          break;
        case skydiag::plugin::StackOverflowGuardMoveResult::kFailed:
          spdlog::warn("SkyrimDiag: failed to move stack overflow front guard to front");
          break;
        case skydiag::plugin::StackOverflowGuardMoveResult::kNotInstalled:
          if (g_cfg.crashHookMode != 0) {
            spdlog::info("SkyrimDiag: stack overflow front guard move skipped (guard not installed)");
          }
          break;
      }
    } else if (moveResult == skydiag::plugin::StackOverflowGuardMoveResult::kFailed) {
      spdlog::warn("SkyrimDiag: failed to move stack overflow front guard to front");
    }
  }
  if (message->type == SKSE::MessagingInterface::kDataLoaded) {
    OnDataLoaded(g_cfg);
  }
  if (message->type == SKSE::MessagingInterface::kPreLoadGame ||
      message->type == SKSE::MessagingInterface::kNewGame ||
      message->type == SKSE::MessagingInterface::kPostLoadGame) {
    // NGIO generates at the main menu. Resume capture when a save starts
    // loading, even if the progress file is still there.
    SetSessionFlag(skydiag::kState_PlayRequested);
  }
  // ADR-0025: which save a load started with, so a crash before it finished
  // can be matched with earlier crashes loading the same save. SKSE passes the
  // save's file path (data) and its length (dataLen); PostLoadGame's data is
  // the result. A new game leaves no save in play.
  if (message->type == SKSE::MessagingInterface::kPreLoadGame) {
    std::string_view path;
    if (const auto* text = static_cast<const char*>(message->data)) {
      const std::size_t maxLen = std::min<std::size_t>(message->dataLen, 512u);
      std::size_t len = 0;
      while (len < maxLen && text[len] != '\0') {
        ++len;
      }
      path = std::string_view(text, len);
    }
    skydiag::plugin::PushSaveLoadStartEvent(path);
    // The name only: a folder would carry the Windows user name into the log.
    spdlog::info("SkyrimDiag: loading save {}", skydiag::SaveNameForEvent(path));
  }
  if (message->type == SKSE::MessagingInterface::kPostLoadGame) {
    const bool loaded = message->data != nullptr;
    skydiag::plugin::PushSaveLoadEndEvent(loaded ? skydiag::SaveLoadResult::kLoaded : skydiag::SaveLoadResult::kFailed);
    spdlog::info("SkyrimDiag: save load {}", loaded ? "finished" : "failed");
  }
  if (message->type == SKSE::MessagingInterface::kNewGame) {
    skydiag::plugin::PushSaveLoadEndEvent(skydiag::SaveLoadResult::kNewGame);
    spdlog::info("SkyrimDiag: new game started");
  }
}

bool PinThisModuleForWorkerLifetime() noexcept
{
  HMODULE pinnedModule{};
  return GetModuleHandleExW(
           GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
             GET_MODULE_HANDLE_EX_FLAG_PIN,
           reinterpret_cast<LPCWSTR>(&PinThisModuleForWorkerLifetime),
           &pinnedModule) != FALSE;
}

// These workers are heap-owned so CRT detach never joins them while holding the
// loader lock. The module is pinned before any worker starts. The exported
// shutdown entry point joins and deletes them only when called from a normal
// thread outside DllMain.
static std::jthread* g_watchdogThread = nullptr;
static std::jthread* g_testHotkeysThread = nullptr;
static std::jthread* g_topLevelFilterKeeperThread = nullptr;
static std::atomic_bool g_watchdogStarted{ false };
static std::atomic_bool g_testHotkeysStarted{ false };
static std::atomic_bool g_topLevelFilterKeeperStarted{ false };

// "Module.dll+0x1234" for a code address, for the log.
std::string DescribeCodeAddressForLog(std::uintptr_t address)
{
  char text[MAX_PATH * 3 + 32]{};
  HMODULE module = nullptr;
  if (!GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(address), &module) ||
      !module) {
    std::snprintf(text, sizeof(text), "an address outside every module (0x%llX)",
      static_cast<unsigned long long>(address));
    return text;
  }
  wchar_t path[MAX_PATH]{};
  const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
  const std::wstring_view full(path, length);
  const auto slash = full.find_last_of(L"\\/");
  const auto start = slash == std::wstring_view::npos ? 0u : slash + 1u;
  char nameUtf8[MAX_PATH * 3]{};
  if (start < full.size()) {
    WideCharToMultiByte(
      CP_UTF8, 0, path + start, static_cast<int>(full.size() - start), nameUtf8, static_cast<int>(sizeof(nameUtf8)) - 1,
      nullptr, nullptr);
  }
  std::snprintf(text, sizeof(text), "%s+0x%llX", nameUtf8,
    static_cast<unsigned long long>(address - reinterpret_cast<std::uintptr_t>(module)));
  return text;
}

// ADR-0032: keeps the plugin's filter the process's top-level exception
// filter. The crash handler takes the slot back while a fatal-code exception
// is dispatched; this covers what takes it at any other time, so that an
// unhandled C++ throw or breakpoint still reaches the plugin's filter when no
// CrashLogger reports it. Logs who held the slot, a few times at most.
//
// With CrashLogger there is nothing for it to do: CrashLogger registers its
// own filter again on every exception and reports such a crash itself. So the
// thread ends the first time the filter it displaced is CrashLogger's (ours
// then stays in front of CrashLogger's until the next exception, as after any
// fatal-code exception).
void StartTopLevelFilterKeeper()
{
  if (g_topLevelFilterKeeperStarted.exchange(true)) {
    return;
  }
  try {
    g_topLevelFilterKeeperThread = new std::jthread([](const std::stop_token& stopToken) noexcept {
      constexpr auto kPeriod = std::chrono::milliseconds(1000);
      constexpr std::size_t kMaxLoggedHolders = 4;
      std::uintptr_t loggedHolders[kMaxLoggedHolders]{};
      std::size_t loggedCount = 0;
      try {
        std::mutex waitMutex;
        std::condition_variable_any stopOrPeriod;
        while (!stopToken.stop_requested()) {
          const std::uintptr_t displaced = skydiag::plugin::ReclaimTopLevelFilter();
          const bool crashLoggerHolds = displaced != 0u && skydiag::plugin::IsCrashLoggerCodeAddress(displaced);
          // A log line that cannot be written must not end the keeping.
          try {
            if (crashLoggerHolds) {
              spdlog::info(
                "SkyrimDiag: Crash Logger holds the top-level exception filter ({}) and sets it again on every "
                "exception; the once-a-second check of that filter is not needed and has stopped",
                DescribeCodeAddressForLog(displaced));
            } else if (displaced != 0u && loggedCount < kMaxLoggedHolders &&
                       std::find(loggedHolders, loggedHolders + loggedCount, displaced) ==
                         loggedHolders + loggedCount) {
              loggedHolders[loggedCount++] = displaced;
              spdlog::info(
                "SkyrimDiag: took the top-level exception filter back from {} (it is called after ours)",
                DescribeCodeAddressForLog(displaced));
            }
          } catch (...) {
            OutputDebugStringW(L"SkyrimDiag: could not log the displaced top-level exception filter.\n");
          }
          if (crashLoggerHolds) {
            return;
          }
          // Sleeps the whole period; a stop request ends the wait at once.
          std::unique_lock lock(waitMutex);
          stopOrPeriod.wait_for(lock, stopToken, kPeriod, [] { return false; });
        }
      } catch (...) {
        // The wait itself failed: the filter is still taken back for fatal
        // codes.
        OutputDebugStringW(L"SkyrimDiag: the top-level exception filter keeper stopped on an error.\n");
      }
    });
  } catch (...) {
    // Without the keeper the filter is still taken back for fatal codes.
    g_topLevelFilterKeeperStarted.store(false);
    spdlog::warn("SkyrimDiag: could not start the top-level exception filter keeper");
  }
}

void StartTestHotkeysIfEnabled(const PluginConfig& cfg)
{
  if (!cfg.enableTestHotkeys) {
    return;
  }

  if (g_testHotkeysStarted.exchange(true)) {
    return;
  }

  try {
    g_testHotkeysThread = new std::jthread([](const std::stop_token& stopToken) {
      bool crashTriggered = false;
      bool hangTriggered = false;

      while (!stopToken.stop_requested()) {
        const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;

        if (ctrl && shift && ((GetAsyncKeyState(VK_F10) & 1) != 0) && !crashTriggered) {
          crashTriggered = true;
          spdlog::warn("SkyrimDiag: test hotkey -> intentional crash");
          skydiag::plugin::Note(/*tag=*/0x544553545F435241ull);  // "TEST_CRA"
          if (auto* ti = SKSE::GetTaskInterface()) {
            try {
              ti->AddUITask([]() {
                *reinterpret_cast<volatile int*>(0) = 0;
              });
            } catch (...) {
              spdlog::warn("SkyrimDiag: failed to enqueue crash hotkey UI task");
            }
          }
        }

        if (ctrl && shift && ((GetAsyncKeyState(VK_F11) & 1) != 0) && !hangTriggered) {
          hangTriggered = true;
          spdlog::warn("SkyrimDiag: test hotkey -> intentional hang (main thread)");
          skydiag::plugin::Note(/*tag=*/0x544553545F48414Eull);  // "TEST_HAN"
          if (auto* ti = SKSE::GetTaskInterface()) {
            try {
              ti->AddUITask([]() {
                for (;;) {
                  Sleep(1000);
                }
              });
            } catch (...) {
              spdlog::warn("SkyrimDiag: failed to enqueue hang hotkey UI task");
            }
          }
        }

        Sleep(50);
      }
    });
  } catch (...) {
    g_testHotkeysStarted.store(false);
    throw;
  }
}

void StopOwnedWorker(std::jthread*& worker) noexcept
{
  skydiag::plugin::StopOwnedJThread(
    worker, L"SkyrimDiag: background worker shutdown failed; pinned module will retain it.\n");
}

void StopPluginBackgroundWorkers() noexcept
{
  StopOwnedWorker(g_testHotkeysThread);
  StopOwnedWorker(g_watchdogThread);
  StopOwnedWorker(g_topLevelFilterKeeperThread);
  g_testHotkeysStarted.store(false);
  g_watchdogStarted.store(false);
  g_topLevelFilterKeeperStarted.store(false);
}

} // namespace

extern "C" __declspec(dllexport) void SkyrimDiagShutdownWorkers() noexcept
{
  StopPluginBackgroundWorkers();
  skydiag::plugin::StopHeartbeatScheduler();
}

SKSEPluginLoad(const SKSE::LoadInterface *skse) {
  bool skseInitialized = false;
  try {
    // Without CommonLib's own log: it opens SkyrimDiag.log truncated before
    // SetupLog can keep the last session's (2026-10-31: no previous log in
    // game, as KeepSessionLog leaves an empty log alone).
    SKSE::Init(skse, false);
    skseInitialized = true;
    if (!SetupLog()) {
      OutputDebugStringW(
          L"SkyrimDiag: continuing plugin load without a file logger.\n");
    }

    g_cfg = LoadConfig();

    skydiag::plugin::SetUnhandledCrashHoldMs(g_cfg.unhandledCrashHoldMs);
    if (!skydiag::plugin::InitSharedMemory(g_cfg.crashHookMode, g_cfg.heartbeatIntervalMs)) {
      spdlog::warn("SkyrimDiag: shared memory init failed; plugin stays loaded "
                   "but diagnostics disabled");
      return true;
    }

    if (!PinThisModuleForWorkerLifetime()) {
      spdlog::error("SkyrimDiag: failed to pin plugin module before starting "
                    "background workers");
      return false;
    }

    skydiag::plugin::Note(
        /*tag=*/0x53455353494F4E31ull); // "SESSION1" (tag only)

    // The task queue heartbeat can run before kDataLoaded. Its scheduler
    // is independent of SKSE messaging registration below.
    skydiag::plugin::StartHeartbeatScheduler(HeartbeatConfigFrom(g_cfg));

    StartHelperIfConfigured(g_cfg);
    StartHelperWatchdogIfConfigured(g_cfg, g_watchdogThread, g_watchdogStarted);
    StartTestHotkeysIfEnabled(g_cfg);
    if (g_cfg.enableResourceLog) {
      skydiag::plugin::ConfigureResourceLogThrottle(
          g_cfg.enableAdaptiveResourceLogThrottle,
          g_cfg.resourceLogThrottleHighWatermarkPerSec,
          g_cfg.resourceLogThrottleMaxSampleDivisor);
      if (!skydiag::plugin::InstallResourceHooks()) {
        spdlog::warn("SkyrimDiag: resource hook install failed (resource "
                     "logging disabled)");
      } else {
        spdlog::info("SkyrimDiag: resource log throttle adaptive={} "
                     "highWatermarkPerSec={} maxDivisor={}",
                     g_cfg.enableAdaptiveResourceLogThrottle ? 1 : 0,
                     g_cfg.resourceLogThrottleHighWatermarkPerSec,
                     g_cfg.resourceLogThrottleMaxSampleDivisor);
      }
    }

    if (g_cfg.crashHookMode != 0) {
      if (!skydiag::plugin::InstallCrashHandler(g_cfg.crashHookMode)) {
        spdlog::warn("SkyrimDiag: crash handler install failed");
      } else if (g_cfg.crashHookMode == 1) {
        StartTopLevelFilterKeeper();
      }
    }

    using skydiag::plugin::MessagingStatus;
    const auto messaging = skydiag::plugin::RegisterMessaging(SKSE::GetMessagingInterface(), OnSkseMessage);
    if (messaging != MessagingStatus::Registered) {
      const bool missing = messaging == MessagingStatus::NoInterface;
      SetSessionFlag(missing ? skydiag::kState_MessagingMissing : skydiag::kState_ListenerRejected);
      spdlog::warn("SkyrimDiag: {}. Game lifecycle messages and menu/save-load events unavailable. Heartbeat tasks use a separate interface.",
                   missing ? "SKSE messaging interface unavailable" : "SKSE RegisterListener failed");
    }

    spdlog::info("SkyrimDiag: loaded (v{}, messaging={})", SKSE::GetPluginVersion().string("."),
                 messaging == MessagingStatus::Registered ? "ready" : "degraded");
    return true;
  } catch (...) {
    // Never unwind through the SKSE C ABI. Once SKSE initialization completed,
    // keep the DLL resident because hooks or worker threads may already exist.
    OutputDebugStringW(L"SkyrimDiag: unexpected plugin initialization failure; "
                       L"keeping any initialized components resident.\n");
    return skseInitialized;
  }
}
