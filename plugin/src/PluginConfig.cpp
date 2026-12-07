#include "PluginMainInternal.h"

#include <fstream>

#include <spdlog/spdlog.h>

#include "SkyrimDiag/CrashHookConfig.h"
#include "SkyrimDiagIniText.h"
#include "SkyrimDiagLongPath.h"
#include "SkyrimDiagUtf.h"

namespace skydiag::plugin::internal {
namespace {

std::filesystem::path ResolvePluginIniPath()
{
  const auto dllPath = GetThisModulePath();
  if (!dllPath.empty()) {
    return dllPath.parent_path() / L"SkyrimDiag.ini";
  }
  return std::filesystem::path(L"Data\\SKSE\\Plugins\\SkyrimDiag.ini");
}

skydiag::ini::IniDocument LoadIniDocument(const std::filesystem::path& path, bool* outLoaded)
{
  if (outLoaded) {
    *outLoaded = false;
  }
  std::ifstream in(skydiag::PathForIo(path), std::ios::binary);
  if (!in) {
    return {};
  }
  const auto bytes = skydiag::ini::ReadIniBytes(in);
  if (outLoaded) {
    *outLoaded = true;
  }
  return skydiag::ini::IniDocument::Parse(skydiag::ini::DecodeIniBytes(bytes, &skydiag::utf::AnsiToWide));
}

using skydiag::ini::ReadIniString;

using skydiag::ini::ReadIniUint32Clamped;

} // namespace

PluginConfig LoadConfig()
{
  PluginConfig cfg{};

  // Read beside SkyrimDiag.dll (not relative to CWD) through IniDocument so
  // UTF-8 BOM, non-ASCII paths and MO2 long paths work without silently
  // falling back to defaults.
  const auto iniPath = ResolvePluginIniPath();
  bool iniLoaded = false;
  const auto ini = LoadIniDocument(iniPath, &iniLoaded);
  if (iniLoaded) {
    spdlog::info("SkyrimDiag: loaded config from {}", PathForLog(iniPath));
  } else {
    spdlog::info("SkyrimDiag: config not found at {}; using defaults", PathForLog(iniPath));
  }

  cfg.heartbeatIntervalMs = ReadIniUint32Clamped(
    ini, L"SkyrimDiag", L"HeartbeatIntervalMs", 100, 10, 5000);

  {
    // Read as text: numeric INI reads turn "abc" into 0 (the crash hook off)
    // and 3 or 99 used to become mode 2 without its consent setting.
    const auto modeText = ReadIniString(ini, L"SkyrimDiag", L"CrashHookMode", L"");
    const auto consentText = ReadIniString(ini, L"SkyrimDiag", L"EnableUnsafeCrashHookMode2", L"");
    const auto setting = skydiag::plugin::ResolveCrashHookMode(modeText, consentText);
    cfg.crashHookMode = setting.mode;
    if (setting.invalid_value) {
      spdlog::warn("SkyrimDiag: CrashHookMode is not 0, 1 or 2; using 1 (fatal exceptions)");
    } else if (setting.mode2_refused) {
      spdlog::warn("SkyrimDiag: CrashHookMode=2 needs EnableUnsafeCrashHookMode2=1; using 1 (fatal exceptions)");
    }
  }
  cfg.unhandledCrashHoldMs = ReadIniUint32Clamped(
    ini,
    L"SkyrimDiag",
    L"UnhandledCrashHoldMs",
    static_cast<int>(skydiag::plugin::kDefaultUnhandledCrashHoldMs),
    0,
    skydiag::plugin::kMaxUnhandledCrashHoldMs);
  cfg.logMenus = skydiag::ini::ReadIniProfileInt(ini, L"SkyrimDiag", L"LogMenus", 1) != 0;
  cfg.autoStartHelper = skydiag::ini::ReadIniProfileInt(ini, L"SkyrimDiag", L"AutoStartHelper", 1) != 0;
  cfg.helperExe = ReadIniString(ini, L"SkyrimDiag", L"HelperExe", L"SkyrimDiagHelper.exe");
  cfg.enableTestHotkeys = skydiag::ini::ReadIniProfileInt(ini, L"SkyrimDiag", L"EnableTestHotkeys", 0) != 0;
  cfg.enableResourceLog = skydiag::ini::ReadIniProfileInt(ini, L"SkyrimDiag", L"EnableResourceLog", 1) != 0;
  cfg.enableAdaptiveResourceLogThrottle =
    skydiag::ini::ReadIniProfileInt(ini, L"SkyrimDiag", L"EnableAdaptiveResourceLogThrottle", 1) != 0;
  cfg.resourceLogThrottleHighWatermarkPerSec = ReadIniUint32Clamped(
    ini, L"SkyrimDiag", L"ResourceLogThrottleHighWatermarkPerSec", 1500, 1, 100000);
  cfg.resourceLogThrottleMaxSampleDivisor = ReadIniUint32Clamped(
    ini, L"SkyrimDiag", L"ResourceLogThrottleMaxSampleDivisor", 8, 1, 64);
  cfg.enablePerfHitchLog = skydiag::ini::ReadIniProfileInt(ini, L"SkyrimDiag", L"EnablePerfHitchLog", 1) != 0;
  cfg.perfHitchThresholdMs = ReadIniUint32Clamped(
    ini, L"SkyrimDiag", L"PerfHitchThresholdMs", 250, 1, 10000);
  cfg.perfHitchCooldownMs = ReadIniUint32Clamped(
    ini, L"SkyrimDiag", L"PerfHitchCooldownMs", 3000, 0, 60000);
  cfg.enableCloseRequestLog = skydiag::ini::ReadIniProfileInt(ini, L"SkyrimDiag", L"EnableCloseRequestLog", 1) != 0;

  return cfg;
}

} // namespace skydiag::plugin::internal
