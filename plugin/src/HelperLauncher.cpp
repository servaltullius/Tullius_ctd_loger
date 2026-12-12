#include "PluginMainInternal.h"

#include <Windows.h>

#include <vector>

#include <spdlog/spdlog.h>

#include "SkyrimDiag/HelperWatchdog.h"
#include "SkyrimDiag/SharedMemory.h"
#include "SkyrimDiagHelperProgress.h"
#include "SkyrimDiagProtocol.h"

namespace skydiag::plugin::internal {
namespace {

HMODULE GetThisModule() noexcept
{
  HMODULE mod{};
  GetModuleHandleExW(
    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
    reinterpret_cast<LPCWSTR>(&GetThisModule),
    &mod);
  return mod;
}

} // namespace

std::filesystem::path GetThisModulePath()
{
  std::vector<wchar_t> buf(32768, L'\0');
  const HMODULE mod = GetThisModule();
  const DWORD n = GetModuleFileNameW(mod, buf.data(), static_cast<DWORD>(buf.size()));
  if (n == 0 || n >= buf.size()) {
    return {};
  }
  return std::filesystem::path(buf.data(), buf.data() + n);
}

namespace {

using skydiag::protocol::MakeKernelName;

bool IsHelperSingletonPresent(std::uint32_t pid)
{
  thread_local std::uint32_t cachedPid = 0;
  thread_local std::wstring cachedMutexName;
  if (cachedPid != pid || cachedMutexName.empty()) {
    cachedMutexName = MakeKernelName(pid, skydiag::protocol::kKernelObjectSuffix_HelperMutex);
    cachedPid = pid;
  }
  HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, cachedMutexName.c_str());
  if (!h) {
    return false;
  }
  CloseHandle(h);
  return true;
}

std::filesystem::path ResolveHelperPath(const std::wstring& helperExe)
{
  const auto dllPath = GetThisModulePath();
  const auto dllDir = dllPath.parent_path();
  std::filesystem::path helperPath(helperExe);
  if (helperPath.is_relative()) {
    helperPath = dllDir / helperPath;
  }
  return helperPath;
}

bool StartHelperProcess(const std::filesystem::path& helperPath, std::uint32_t pid, DWORD* helperPidOut = nullptr)
{
  if (helperPidOut) {
    *helperPidOut = 0;
  }

  std::error_code pathEc;
  if (!std::filesystem::exists(helperPath, pathEc)) {
    spdlog::warn("SkyrimDiag: helper path does not exist: {}", PathForLog(helperPath));
    if (pathEc) {
      spdlog::warn("SkyrimDiag: helper path check error={} for {}", pathEc.value(), PathForLog(helperPath));
    }
    return false;
  }

  std::wstring cmd = L"\"";
  cmd += helperPath.wstring();
  cmd += L"\" --pid ";
  cmd += std::to_wstring(pid);

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};

  const BOOL ok = CreateProcessW(
    helperPath.c_str(),
    cmd.data(),
    nullptr,
    nullptr,
    FALSE,
    CREATE_NO_WINDOW,
    nullptr,
    helperPath.parent_path().c_str(),
    &si,
    &pi);

  if (!ok) {
    const DWORD le = GetLastError();
    spdlog::warn("SkyrimDiag: failed to start helper (err={})", le);
    return false;
  }

  if (helperPidOut) {
    *helperPidOut = pi.dwProcessId;
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return true;
}

} // namespace

bool StartHelperIfConfigured(const PluginConfig& cfg)
{
  if (!cfg.autoStartHelper) {
    return true;
  }

  const auto pid = GetCurrentProcessId();
  if (IsHelperSingletonPresent(pid)) {
    spdlog::info("SkyrimDiag: helper already active (pid={})", pid);
    return true;
  }

  DWORD helperPid = 0;
  const auto helperPath = ResolveHelperPath(cfg.helperExe);
  if (!StartHelperProcess(helperPath, pid, &helperPid)) {
    return false;
  }

  spdlog::info("SkyrimDiag: helper started (helperPid={})", helperPid);
  return true;
}

void StartHelperWatchdogIfConfigured(
  const PluginConfig& cfg,
  std::jthread*& watchdogThread,
  std::atomic_bool& watchdogStarted)
{
  if (!cfg.autoStartHelper) {
    return;
  }

  if (watchdogStarted.exchange(true)) {
    return;
  }

  try {
    watchdogThread = new std::jthread(
      [helperExe = cfg.helperExe](const std::stop_token &stopToken) noexcept {
        try {
          constexpr std::uint32_t kLoopSleepMs = 1000;
          constexpr int kHelperConfirmPollCount = 15;
          constexpr std::uint32_t kHelperConfirmPollSleepMs = 100;

          using skydiag::plugin::HelperWatchdogPolicy;
          const auto pid = GetCurrentProcessId();
          // When to start the helper again, and when to stop trying
          // (HelperWatchdog.h).
          HelperWatchdogPolicy policy(GetTickCount64());
          progress::Monitor activity;
          const auto progressName = MakeKernelName(pid, progress::kSuffix);
          const auto logPolicyEvent = [&policy]() {
            switch (policy.LastEvent()) {
              case HelperWatchdogPolicy::Event::kHelperExitedEarly:
                spdlog::warn(
                  "SkyrimDiag: helper exited {} ms after it started; retry in {} ms (failed start {} of {})",
                  policy.LastRunMs(), policy.RetryInMs(), policy.FailedStarts(),
                  HelperWatchdogPolicy::kMaxFailedStarts);
                break;
              case HelperWatchdogPolicy::Event::kStartFailed:
                spdlog::warn(
                  "SkyrimDiag: helper watchdog launch unconfirmed; retry in {} ms (failed start {} of {})",
                  policy.RetryInMs(), policy.FailedStarts(), HelperWatchdogPolicy::kMaxFailedStarts);
                break;
              case HelperWatchdogPolicy::Event::kGaveUp:
                spdlog::error(
                  "SkyrimDiag: the helper did not stay running after {} starts in a row; not starting it again "
                  "this session. Crashes and freezes are not captured until the game is restarted. "
                  "SkyrimDiagHelper.log in the output folder may say why it exits; security software that ends "
                  "SkyrimDiagHelper.exe does this too.",
                  policy.FailedStarts());
                break;
              default:
                break;
            }
          };

          while (!stopToken.stop_requested()) {
            try {
              const bool present = IsHelperSingletonPresent(pid);
              const auto action = policy.Tick(GetTickCount64(), present);
              const auto sample = present ? progress::Read(progressName.c_str()) : progress::Sample{};
              const auto now = GetTickCount64();
              const auto event = activity.Observe(now, sample);
              if (event != progress::Monitor::Event::None) {
                const bool delayed = event == progress::Monitor::Event::Delayed;
                if (auto* shm = GetShared()) {
                  auto* flags = reinterpret_cast<volatile LONG*>(&shm->header.state_flags);
                  if (delayed) InterlockedOr(flags, static_cast<LONG>(kState_HelperProgressDelayed));
                  else InterlockedAnd(flags, ~static_cast<LONG>(kState_HelperProgressDelayed));
                }
                if (delayed) {
                  spdlog::warn("SkyrimDiag: helper present but progress delayed (stage={}, elapsedMs={}). No restart.",
                               progress::Name(sample.stage), now - sample.tick);
                } else if (event == progress::Monitor::Event::Recovered) {
                  spdlog::info("SkyrimDiag: helper progress resumed (stage={})", progress::Name(sample.stage));
                }
              }
              logPolicyEvent();
              if (policy.GaveUp()) {
                break;
              }
              if (action == HelperWatchdogPolicy::Action::kLaunch) {
                DWORD helperPid = 0;
                bool confirmed = false;
                if (StartHelperProcess(ResolveHelperPath(helperExe), pid, &helperPid)) {
                  for (int i = 0; i < kHelperConfirmPollCount && !stopToken.stop_requested(); ++i) {
                    if (IsHelperSingletonPresent(pid)) {
                      confirmed = true;
                      break;
                    }
                    Sleep(kHelperConfirmPollSleepMs);
                  }
                }
                if (stopToken.stop_requested()) {
                  break;  // the game is closing: not a failed start
                }
                policy.NoteLaunch(GetTickCount64(), confirmed);
                if (confirmed) {
                  spdlog::info("SkyrimDiag: helper watchdog confirmed helper "
                               "running (helperPid={})",
                               helperPid);
                }
                logPolicyEvent();
                if (policy.GaveUp()) {
                  break;
                }
              }

              Sleep(kLoopSleepMs);
            } catch (...) {
              // A watchdog failure must not unwind across the thread entry
              // point or permanently disable helper recovery after one
              // transient exception. It counts as a failed start, so a
              // failure that repeats ends in the policy's stop, not a loop.
              policy.NoteLaunch(GetTickCount64(), /*confirmed=*/false);
              try {
                logPolicyEvent();
              } catch (...) {
                OutputDebugStringW(L"SkyrimDiag: helper watchdog could not log policy state.\n");
              }
              if (policy.GaveUp()) {
                break;
              }
              OutputDebugStringW(L"SkyrimDiag: helper watchdog iteration "
                                 L"failed; retry scheduled.\n");
              Sleep(kLoopSleepMs);
            }
          }
        } catch (...) {
          // Preserve the noexcept thread boundary even if an unexpected failure
          // occurs outside the per-iteration recovery scope.
          OutputDebugStringW(L"SkyrimDiag: helper watchdog stopped after an "
                             L"unexpected failure.\n");
        }
      });
  } catch (...) {
    watchdogStarted.store(false);
    throw;
  }
}

} // namespace skydiag::plugin::internal
