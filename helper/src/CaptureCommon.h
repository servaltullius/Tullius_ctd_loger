#pragma once

#include <cstdint>
#include <ctime>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "CrashDumpDiagnostics.h"
#include "GpuDriverEvents.h"
#include "HelperCommon.h"
#include "HelperLog.h"
#include "SkyrimDiagHelper/Config.h"
#include "SkyrimDiagHelper/DumpProfile.h"
#include "SkyrimDiagHelper/DumpWriter.h"
#include "SkyrimDiagHelper/PluginScanner.h"
#include "SkyrimDiagHelper/ProcessAttach.h"
#include "SkyrimDiagHelper/Retention.h"
#include "RetentionWorker.h"

namespace skydiag::helper::internal {

inline void ApplyRetentionFromConfig(const skydiag::helper::HelperConfig& cfg, const std::filesystem::path& outBase)
{
  QueueRetentionSweep(outBase, skydiag::helper::RetentionLimitsFromConfig(cfg));
}

// ADR-0023: what the stack code added to a dump in place of every module's
// code (nothing for dumps that write every module's code).
inline void LogDumpCodeMemory(const std::filesystem::path& outBase, const skydiag::helper::DumpCodeMemoryStats& code)
{
  if (code.all_modules_fallback) {
    AppendLogLine(outBase, L"Code memory: the game executable was not found; every module's code was written.");
    return;
  }
  if (!code.collected) {
    return;
  }
  AppendLogLine(outBase,
    L"Code memory: threads=" + std::to_wstring(code.threads) + L" values=" + std::to_wstring(code.values) +
      L" ranges=" + std::to_wstring(code.code_ranges) + L" bytes=" + std::to_wstring(code.code_bytes) +
      L" modules=" + std::to_wstring(code.modules) + L" module_bytes=" + std::to_wstring(code.module_bytes) +
      L" time_us=" + std::to_wstring(code.elapsed_us) + (code.budget_reached ? L" (budget reached)" : L""));
}

// The capture profile a dump was written with: from a PSS snapshot, or when
// the game executable was not found, every module's code went in (ADR-0023).
inline skydiag::helper::DumpProfile WrittenDumpProfile(
  skydiag::helper::DumpProfile profile,
  const skydiag::helper::DumpObjectMemoryStats& stats)
{
  profile.gameAndStackCodeOnly = profile.gameAndStackCodeOnly && stats.code.collected;
  return profile;
}

// One line per freeze or manual dump: what the object memory added to it.
inline void LogDumpObjectMemory(const std::filesystem::path& outBase, const skydiag::helper::DumpObjectMemoryStats& stats)
{
  LogDumpCodeMemory(outBase, stats.code);
  if (stats.threads_selected != 0u) {
    AppendLogLine(outBase,
      L"Object memory: threads=" + std::to_wstring(stats.threads_read) + L"/" + std::to_wstring(stats.threads_selected) +
        L" ranges=" + std::to_wstring(stats.ranges) + L" bytes=" + std::to_wstring(stats.bytes) +
        L" time_us=" + std::to_wstring(stats.elapsed_us) + (stats.budget_reached ? L" (budget reached)" : L""));
  }
  // ADR-0021: the engine-lock windows (only when the game's delay stub matched ours).
  if (stats.lock_enabled) {
    AppendLogLine(outBase,
      L"Lock memory: threads=" + std::to_wstring(stats.lock_threads) + L" pointers=" +
        std::to_wstring(stats.lock_pointers) + L" ranges=" + std::to_wstring(stats.lock_ranges) + L" bytes=" +
        std::to_wstring(stats.lock_bytes) + L" time_us=" + std::to_wstring(stats.lock_elapsed_us) +
        (stats.lock_budget_reached ? L" (budget reached)" : L"") +
        L" heap_threads=" + std::to_wstring(stats.heap_threads) +
        L" heap_windows=" + std::to_wstring(stats.heap_windows) +
        L" heap_queries=" + std::to_wstring(stats.heap_queries));
  }
}

// What the plugin scan needs from the live game process. The exe path and the
// module list can only be read while the process exists, so a crash capture
// collects them right after the dump write: by the time the crash is confirmed
// the game has usually exited.
struct PluginScanInputs
{
  bool gameExeDirResolved = false;
  std::filesystem::path gameExeDir;
  std::vector<std::wstring> moduleNames;
  std::vector<std::wstring> modulePaths;
  // Identifies the session in skse64.log, which keeps no timestamps.
  std::uint64_t gameImageBase = 0;
  // A skse64.log written before this is from an earlier launch.
  std::optional<std::filesystem::file_time_type> gameProcessStart;
};

// ADR-0026, ADR-0029: the display drivers' errors since the game started,
// beside a crash dump as <stem>_GpuDriverEvents.json. A freeze or manual dump
// carries them as a stream, but a crash dump is written while the game is
// still there to read, so it does not wait for the event log: they are read
// after it, here. Nothing is written when the log cannot be read or the
// game's start time is not known (the analyzer then says nothing of it).
inline void WriteGpuDriverEventsSidecar(
  const std::filesystem::path& outBase,
  const std::filesystem::path& dumpPath,
  std::uint32_t pid)
{
  try {
    const auto now = static_cast<std::uint64_t>(std::time(nullptr));
    const auto log = QueryGpuDriverEvents(ProcessStartUnix(pid), now);
    const std::string json = GpuDriverEventsJson(log);
    if (json.empty()) {
      return;
    }
    const auto path = dumpPath.parent_path() / (dumpPath.stem().wstring() + L"_GpuDriverEvents.json");
    if (!WriteTextFileUtf8(path, json)) {
      AppendLogLine(outBase, L"Graphics driver events sidecar write failed: " + path.wstring());
      return;
    }
    AppendLogLine(
      outBase,
      L"Graphics driver events since the game started: " + std::to_wstring(log.total) +
        (log.complete ? L"" : L" (the log could not be read to the end)") + L"; written beside the crash dump.");
  } catch (const std::exception& ex) {
    AppendLogLine(outBase, L"Graphics driver events could not be read; capture continues without them: " + AnsiExceptionText(ex));
  } catch (...) {
    AppendLogLine(outBase, L"Graphics driver events could not be read; capture continues without them.");
  }
}

// What the dump of a released crash needs when the exit reports that crash
// after all (PromoteReleasedCrashDump): the game is gone by then, so this is
// kept from the release. The plugin scan's inputs, and for the incident
// manifest the capture's timestamp, the game's pid, the crash event's state
// flags, original faulting thread, profile and process observation at write time.
struct ReleasedDumpContext
{
  PluginScanInputs pluginScan;
  std::wstring timestamp;
  DWORD pid = 0;
  std::uint32_t stateFlags = 0;
  std::uint32_t faultingTid = 0;
  skydiag::helper::DumpProfile writtenProfile{};
  // ADR-0036: the crash incident's "second_fault", null without one.
  nlohmann::json secondFault;
  CrashDumpCompleteness dumpCompleteness;
};

inline PluginScanInputs CollectPluginScanInputs(const skydiag::helper::AttachedProcess& proc)
{
  PluginScanInputs inputs{};
  inputs.gameExeDirResolved = skydiag::helper::TryResolveGameExeDir(proc.process, inputs.gameExeDir);
  if (inputs.gameExeDirResolved) {
    auto snap = skydiag::helper::CollectProcessModulesSnapshotBestEffort(proc.pid);
    inputs.moduleNames = std::move(snap.filenames);
    inputs.modulePaths = std::move(snap.paths);
    inputs.gameImageBase = snap.main_module_base;
    inputs.gameProcessStart = skydiag::helper::QueryProcessStartTimeBestEffort(proc.process);
  }
  return inputs;
}

inline constexpr std::wstring_view kPluginScanResolveFailureMessage =
  L"PluginScanner skipped: failed to resolve game exe directory.";

inline std::string CollectPluginScanJson(
  const PluginScanInputs& inputs,
  const std::filesystem::path& outBase,
  std::wstring_view resolveFailureMessage = kPluginScanResolveFailureMessage)
{
  if (!inputs.gameExeDirResolved) {
    AppendLogLine(outBase, resolveFailureMessage);
    return {};
  }

  // The scan is context for the dump, never a reason to lose it: a hang dump
  // is written after this, so an exception here must not escape.
  try {
    auto scanResult = skydiag::helper::ScanPlugins(inputs.gameExeDir, inputs.moduleNames, &inputs.modulePaths);
    if (const auto& mo2 = scanResult.mo2; !mo2.status.empty()) {
      AppendLogLine(outBase,
        L"MO2 capture: " + std::wstring(mo2.status.begin(), mo2.status.end()) +
        L" (enabled mods=" + std::to_wstring(mo2.enabled_mods.size()) + L")");
    }
    // A failure while reading skse64.log keeps the finished plugin scan.
    try {
      scanResult.skse_log = skydiag::helper::CollectSkseLogBestEffort(inputs.gameImageBase, inputs.gameProcessStart);
    } catch (const std::exception& ex) {
      scanResult.skse_log = {};
      scanResult.skse_log.status = "error";
      AppendLogLine(outBase, L"SKSE log scan failed: " + AnsiExceptionText(ex));
    }
    const auto& skseLog = scanResult.skse_log;
    std::wstring skseLine = L"SKSE log: " + std::wstring(skseLog.status.begin(), skseLog.status.end());
    if (skseLog.status == "matched") {
      skseLine += L" (checked=" + std::to_wstring(skseLog.summary.checked_count) +
        L", loaded=" + std::to_wstring(skseLog.summary.loaded_count) +
        L", not_loaded=" + std::to_wstring(skseLog.summary.issues.size()) +
        (skseLog.time_checked ? L", written after the game started)" : L", start time unknown)");
    }
    AppendLogLine(outBase, skseLine);
    return skydiag::helper::SerializePluginScanResult(scanResult);
  } catch (const std::exception& ex) {
    AppendLogLine(outBase, L"PluginScanner failed; capture continues without it: " + AnsiExceptionText(ex));
  } catch (...) {
    AppendLogLine(outBase, L"PluginScanner failed; capture continues without it.");
  }
  return {};
}

inline std::string CollectPluginScanJson(
  const skydiag::helper::AttachedProcess& proc,
  const std::filesystem::path& outBase,
  std::wstring_view resolveFailureMessage = kPluginScanResolveFailureMessage)
{
  return CollectPluginScanJson(CollectPluginScanInputs(proc), outBase, resolveFailureMessage);
}

}  // namespace skydiag::helper::internal
