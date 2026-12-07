#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <thread>

#include "SkyrimDiag/CrashHandler.h"

namespace skydiag::plugin::internal {

struct PluginConfig
{
  std::uint32_t heartbeatIntervalMs = 100;
  std::uint32_t crashHookMode = 1;
  std::uint32_t unhandledCrashHoldMs = skydiag::plugin::kDefaultUnhandledCrashHoldMs;
  bool logMenus = true;
  bool autoStartHelper = true;
  std::wstring helperExe = L"SkyrimDiagHelper.exe";
  bool enableTestHotkeys = false;
  bool enableResourceLog = true;
  bool enableAdaptiveResourceLogThrottle = true;
  std::uint32_t resourceLogThrottleHighWatermarkPerSec = 1500;
  std::uint32_t resourceLogThrottleMaxSampleDivisor = 8;
  bool enablePerfHitchLog = true;
  std::uint32_t perfHitchThresholdMs = 250;
  std::uint32_t perfHitchCooldownMs = 3000;
  bool enableCloseRequestLog = true;
};

PluginConfig LoadConfig();
bool SetupLog() noexcept;
std::filesystem::path GetThisModulePath();
std::string PathForLog(const std::filesystem::path& path);
bool StartHelperIfConfigured(const PluginConfig& cfg);
void StartHelperWatchdogIfConfigured(
  const PluginConfig& cfg,
  std::jthread*& watchdogThread,
  std::atomic_bool& watchdogStarted);

} // namespace skydiag::plugin::internal
