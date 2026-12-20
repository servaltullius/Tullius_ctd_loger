#include "AnalyzerPipeline.h"
#include "CrashLogger.h"

#include <Windows.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>

namespace {

using skydiag::dump_tool::AnalysisResult;
using skydiag::dump_tool::IntegrateCrashLoggerLog;
using skydiag::dump_tool::TryFindCrashLoggerLogForDump;
using skydiag::dump_tool::CrashLoggerPairingMetadata;
using skydiag::dump_tool::minidump::ModuleInfo;

constexpr const char* kCrashLogText =
  "CrashLoggerSSE v1.20.0\n"
  "CRASH TIME: 2097-07-13 12:00:00\n"
  "PROBABLE CALL STACK:\n"
  "  ExampleMod.dll+0x123\n";

constexpr const char* kThreadDumpText =
  "CrashLoggerSSE v1.20.0\n"
  "THREAD DUMP (Manual Trigger)\n"
  "TIME: 2097-07-13 12:00:00\n"
  "CALLSTACK:\n"
  "  ExampleMod.dll+0x123\n";

constexpr const char* kCrashLoggerRuntimeLogText =
  "[12:07:32.476] [41376] [I] CrashLogger v1-24-0-0\n"
  "[12:07:32.476] [41376] [I] installed crash handlers\n"
  "[12:07:32.476] [41376] [I] Thread dump hotkey monitoring started (Ctrl+Shift+F12)\n"
  "[12:07:32.476] [41376] [I] CrashLogger has finished loading.\n";

void Require(bool condition, const char* message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

class TempDirectory final
{
public:
  explicit TempDirectory(std::string_view caseName)
  {
    const auto nonce = std::chrono::high_resolution_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() /
      ("skydiag-crashlogger-search-" + std::to_string(GetCurrentProcessId()) + "-" +
       std::to_string(nonce) + "-" + std::string(caseName));
    std::error_code ec;
    Require(std::filesystem::create_directories(path_, ec) && !ec,
            "failed to create CrashLogger integration-test directory");
  }

  TempDirectory(const TempDirectory&) = delete;
  TempDirectory& operator=(const TempDirectory&) = delete;

  ~TempDirectory()
  {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }

  const std::filesystem::path& path() const noexcept { return path_; }

private:
  std::filesystem::path path_;
};

std::filesystem::path WriteFile(
  const std::filesystem::path& directory,
  std::wstring_view filename,
  std::string_view contents)
{
  const auto path = directory / std::filesystem::path(filename);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  Require(static_cast<bool>(out), "failed to create CrashLogger integration-test file");
  out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
  out.close();
  Require(static_cast<bool>(out), "failed to write CrashLogger integration-test file");
  return path;
}

void SetLastWriteTimeLocal(
  const std::filesystem::path& path,
  WORD year,
  WORD month,
  WORD day,
  WORD hour,
  WORD minute,
  WORD second)
{
  SYSTEMTIME local{};
  local.wYear = year;
  local.wMonth = month;
  local.wDay = day;
  local.wHour = hour;
  local.wMinute = minute;
  local.wSecond = second;

  SYSTEMTIME utc{};
  Require(TzSpecificLocalTimeToSystemTime(nullptr, &local, &utc) != FALSE,
          "failed to convert integration-test local time to UTC");

  FILETIME writeTime{};
  Require(SystemTimeToFileTime(&utc, &writeTime) != FALSE,
          "failed to convert integration-test UTC time to FILETIME");

  HANDLE file = CreateFileW(
    path.c_str(),
    FILE_WRITE_ATTRIBUTES,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL,
    nullptr);
  Require(file != INVALID_HANDLE_VALUE,
          "failed to open integration-test file for timestamp update");
  const BOOL updated = SetFileTime(file, nullptr, nullptr, &writeTime);
  CloseHandle(file);
  Require(updated != FALSE, "failed to update integration-test file timestamp");
}

std::optional<std::filesystem::path> Search(
  const std::filesystem::path& dumpPath,
  CrashLoggerPairingMetadata* metadata = nullptr)
{
  std::wstring error = L"not cleared";
  const auto found = TryFindCrashLoggerLogForDump(
    dumpPath,
    std::nullopt,
    nullptr,
    std::nullopt,
    &error,
    metadata);
  Require(error.empty(), "CrashLogger search unexpectedly returned an error");
  return found;
}

void RequireFoundFilename(
  const std::optional<std::filesystem::path>& found,
  std::wstring_view expectedFilename,
  const char* message)
{
  Require(found.has_value(), message);
  Require(found->filename() == std::filesystem::path(expectedFilename), message);
}

void TestTimestampDistanceWinsBeforeFilenameProvenance()
{
  TempDirectory temp("time-priority");
  const auto dump = WriteFile(temp.path(), L"Tullius_crash_20970713_120000.dmp", "dump");

  const auto renamed = WriteFile(temp.path(), L"renamed-diagnostic.log", kCrashLogText);
  SetLastWriteTimeLocal(renamed, 2097, 7, 13, 12, 0, 0);
  WriteFile(temp.path(), L"crash-2097-07-13-11-58-01.log", kCrashLogText);

  RequireFoundFilename(
    Search(dump),
    L"renamed-diagnostic.log",
    "an exact-time renamed log must beat a known crash log that is 119 seconds away");
}

void TestPairingWindowIncludesExactly120SecondsAndRejects121()
{
  TempDirectory temp("window-boundary");
  const auto dump = WriteFile(temp.path(), L"Tullius_crash_20970714_120000.dmp", "dump");
  const auto boundary =
    WriteFile(temp.path(), L"crash-2097-07-14-11-58-00.log", kCrashLogText);
  WriteFile(temp.path(), L"crash-2097-07-14-11-57-59.log", kCrashLogText);

  RequireFoundFilename(
    Search(dump),
    boundary.filename().wstring(),
    "a CrashLogger log exactly 120 seconds away must remain eligible");

  std::error_code ec;
  Require(std::filesystem::remove(boundary, ec) && !ec,
          "failed to remove the 120-second boundary fixture");
  Require(!Search(dump).has_value(),
          "a CrashLogger log 121 seconds away must be rejected");
}

void TestKnownCrashAndThreadDumpKindsCannotCrossPair()
{
  {
    TempDirectory temp("crash-kind-mismatch");
    const auto dump = WriteFile(temp.path(), L"Tullius_crash_20970715_120000.dmp", "dump");
    WriteFile(temp.path(), L"threaddump-2097-07-15-12-00-00.log", kThreadDumpText);
    WriteFile(temp.path(), L"crash-2097-07-15-12-00-01.log", kCrashLogText);

    RequireFoundFilename(
      Search(dump),
      L"crash-2097-07-15-12-00-01.log",
      "a crash dump must not pair with an exact-time thread dump");
  }

  {
    TempDirectory temp("thread-kind-mismatch");
    const auto dump = WriteFile(temp.path(), L"Tullius_hang_20970715_130000.dmp", "dump");
    WriteFile(temp.path(), L"crash-2097-07-15-13-00-00.log", kCrashLogText);
    WriteFile(temp.path(), L"threaddump-2097-07-15-13-00-01.log", kThreadDumpText);

    RequireFoundFilename(
      Search(dump),
      L"threaddump-2097-07-15-13-00-01.log",
      "a thread dump must not pair with an exact-time crash log");
  }
}

void TestEqualTimestampTieBreakIsDeterministic()
{
  TempDirectory temp("equal-time-tie");
  const auto dump = WriteFile(temp.path(), L"Tullius_crash_20970716_140000.dmp", "dump");

  WriteFile(temp.path(), L"renamed-2097-07-16-14-00-00.log", kCrashLogText);
  WriteFile(temp.path(), L"crash-2097-07-16-14-00-00-b.log", kCrashLogText);
  WriteFile(temp.path(), L"crash-2097-07-16-14-00-00-a.log", kCrashLogText);

  RequireFoundFilename(
    Search(dump),
    L"crash-2097-07-16-14-00-00-a.log",
    "equal-time pairing must prefer a known kind, then the stable path order");
}

void TestNearbyCompetingLogMarksPairingAmbiguous()
{
  TempDirectory temp("ambiguous-nearby-log");
  const auto dump = WriteFile(temp.path(), L"Tullius_crash_20970717_150000.dmp", "dump");
  WriteFile(temp.path(), L"crash-2097-07-17-15-00-00-a.log", kCrashLogText);
  WriteFile(temp.path(), L"crash-2097-07-17-15-00-01-b.log", kCrashLogText);

  CrashLoggerPairingMetadata metadata{};
  RequireFoundFilename(
    Search(dump, &metadata),
    L"crash-2097-07-17-15-00-00-a.log",
    "the exact-time log must remain the deterministic selection");
  Require(metadata.ambiguous, "a second valid log within two seconds must mark pairing ambiguous");
  Require(metadata.eligible_candidate_count == 2u, "pairing metadata must count eligible logs");
  Require(metadata.nearby_competitor_count == 1u, "pairing metadata must count nearby competitors");
  Require(metadata.time_delta_ms == 0u, "selected exact-time log must report zero delta");
  Require(metadata.runner_up_time_delta_ms == 1000u, "runner-up delta must be reported");
  Require(metadata.selected_kind == "crash", "selected artifact kind must be recorded");
}

void TestRuntimeLogHotkeyLineCannotBeatRealCrashLog()
{
  TempDirectory temp("runtime-log-hotkey");
  const auto dump = WriteFile(temp.path(), L"Tullius_crash_20970718_120006.dmp", "dump");
  const auto runtimeLog = WriteFile(temp.path(), L"CrashLogger.log", kCrashLoggerRuntimeLogText);
  SetLastWriteTimeLocal(runtimeLog, 2097, 7, 18, 12, 0, 4);
  WriteFile(temp.path(), L"crash-2097-07-18-12-00-00.log", kCrashLogText);

  CrashLoggerPairingMetadata metadata{};
  RequireFoundFilename(
    Search(dump, &metadata),
    L"crash-2097-07-18-12-00-00.log",
    "CrashLogger runtime log hotkey text must not outrank the real crash artifact");
  Require(metadata.eligible_candidate_count == 1u,
          "CrashLogger runtime log must not remain an eligible crash artifact");
  Require(metadata.selected_kind == "crash",
          "the selected artifact must retain crash provenance");
}

std::string Utf8(const std::filesystem::path& path)
{
  const auto u8 = path.u8string();
  return std::string(u8.begin(), u8.end());
}

// <root>\Game\Data\SKSE\Plugins\CrashLogger.ini with the given Crashlog
// Directory line; returns the game root to search with.
std::filesystem::path WriteGameWithCrashLoggerIni(const std::filesystem::path& root, std::string_view crashlogDirLine)
{
  const auto plugins = root / L"Game" / L"Data" / L"SKSE" / L"Plugins";
  std::error_code ec;
  std::filesystem::create_directories(plugins, ec);
  Require(!ec, "failed to create the game folder fixture");
  WriteFile(plugins, L"CrashLogger.ini", "[Debug]\r\n" + std::string(crashlogDirLine) + "\r\n");
  return root / L"Game";
}

std::optional<std::filesystem::path> SearchWithGameRoot(
  const std::filesystem::path& dumpPath,
  const std::filesystem::path& gameRoot,
  CrashLoggerPairingMetadata* metadata)
{
  std::wstring error = L"not cleared";
  const auto found = TryFindCrashLoggerLogForDump(dumpPath, std::nullopt, nullptr, gameRoot, &error, metadata);
  Require(error.empty(), "CrashLogger search unexpectedly returned an error");
  return found;
}

// Review L17: "Crashlog Directory=<dump folder>\" names the folder already
// searched next to the dump; the one log there must not compete with itself.
void TestIniFolderWithTrailingSeparatorIsSearchedOnce()
{
  TempDirectory temp("ini-trailing-separator");
  const auto logs = temp.path() / L"Logs";
  std::filesystem::create_directories(logs);
  const auto dump = WriteFile(logs, L"Tullius_crash_20970719_120000.dmp", "dump");
  WriteFile(logs, L"crash-2097-07-19-12-00-00.log", kCrashLogText);
  const auto game = WriteGameWithCrashLoggerIni(temp.path(), "Crashlog Directory=" + Utf8(logs) + "\\");

  CrashLoggerPairingMetadata metadata{};
  RequireFoundFilename(SearchWithGameRoot(dump, game, &metadata), L"crash-2097-07-19-12-00-00.log",
    "the log next to the dump is found");
  Require(metadata.eligible_candidate_count == 1u, "the same log is one candidate");
  Require(!metadata.ambiguous && metadata.nearby_competitor_count == 0u, "and does not make the pairing ambiguous");
}

void TestCopiedReportNeedsFullEquality()
{
  TempDirectory temp("log-copies");
  const auto dumps = temp.path() / L"Dumps";
  const auto logs = temp.path() / L"Logs";
  std::filesystem::create_directories(dumps);
  std::filesystem::create_directories(logs);
  const auto dump = WriteFile(dumps, L"Tullius_crash_20970720_120000.dmp", "dump");
  const auto game = WriteGameWithCrashLoggerIni(temp.path(), "Crashlog Directory = " + Utf8(logs));
  const auto leaf = L"crash-2097-07-20-12-00-00.log";
  auto body = std::string(kCrashLogText) + std::string(300000, 'x');
  const auto local = WriteFile(dumps, leaf, body);
  WriteFile(logs, leaf, body);
  CrashLoggerPairingMetadata first{};
  Require(SearchWithGameRoot(dump, game, &first) == local && !first.ambiguous &&
          first.eligible_candidate_count == 1 && first.candidates.size() == 2, "inventory retains both copies");
  body.back() = 'y';
  WriteFile(logs, leaf, body);
  CrashLoggerPairingMetadata second{};
  Require(SearchWithGameRoot(dump, game, &second) == local && second.ambiguous,
          "an equal prefix is not an equal report");
}

// Review M23: Crash Logger keeps a '#' inside the value as part of the
// folder name; the analyzer must look in the same folder.
void TestIniFolderNameWithHashIsKept()
{
  TempDirectory temp("ini-hash-folder");
  const auto dumps = temp.path() / L"Dumps";
  const auto logs = temp.path() / L"Skyrim #2" / L"CrashLogs";
  std::filesystem::create_directories(dumps);
  std::filesystem::create_directories(logs);
  const auto dump = WriteFile(dumps, L"Tullius_crash_20970720_120000.dmp", "dump");
  WriteFile(logs, L"crash-2097-07-20-12-00-00.log", kCrashLogText);
  const auto game = WriteGameWithCrashLoggerIni(temp.path(), "Crashlog Directory = " + Utf8(logs));

  CrashLoggerPairingMetadata metadata{};
  RequireFoundFilename(SearchWithGameRoot(dump, game, &metadata), L"crash-2097-07-20-12-00-00.log",
    "the log in the configured folder is found");
}

// Review M16 follow-up: the MO2 folder and game folder the analyzer searches
// for Crash Logger logs come from the dump's module paths. One that is not
// on a local fixed disk is not read (a crafted dump could name a UNC share);
// a "\\?\" path to a real local folder stands in for it here.
void TestDumpFoldersOffALocalFixedDiskAreNotSearched()
{
  TempDirectory temp("dump-folder-locality");
  const auto dumps = temp.path() / L"Dumps";
  const auto mo2 = temp.path() / L"MO2";
  const auto overwriteSkse = mo2 / L"overwrite" / L"SKSE";
  const auto gameLogs = temp.path() / L"GameLogs";
  for (const auto& dir : { dumps, overwriteSkse, mo2 / L"mods" / L"X", gameLogs }) {
    std::filesystem::create_directories(dir);
  }

  const auto mo2Dump = WriteFile(dumps, L"Tullius_crash_20970721_120000.dmp", "dump");
  WriteFile(overwriteSkse, L"crash-2097-07-21-12-00-00.log", kCrashLogText);
  const std::wstring moduleUnderMods = (mo2 / L"mods" / L"X" / L"x.dll").wstring();

  AnalysisResult localMo2{};
  IntegrateCrashLoggerLog(mo2Dump.wstring(), {}, { moduleUnderMods }, std::nullopt, localMo2);
  Require(std::filesystem::path(localMo2.crash_logger_log_path).filename() == L"crash-2097-07-21-12-00-00.log",
    "the overwrite folder of a local MO2 instance is searched");
  AnalysisResult otherMo2{};
  IntegrateCrashLoggerLog(mo2Dump.wstring(), {}, { L"\\\\?\\" + moduleUnderMods }, std::nullopt, otherMo2);
  Require(otherMo2.crash_logger_log_path.empty(), "an MO2 folder off a local fixed disk is not searched");

  const auto gameDump = WriteFile(dumps, L"Tullius_crash_20970722_120000.dmp", "dump");
  WriteFile(gameLogs, L"crash-2097-07-22-12-00-00.log", kCrashLogText);
  const auto game = WriteGameWithCrashLoggerIni(temp.path(), "Crashlog Directory=" + Utf8(gameLogs));
  ModuleInfo exe{};
  exe.filename = L"SkyrimSE.exe";
  exe.path = (game / L"SkyrimSE.exe").wstring();

  AnalysisResult localGame{};
  IntegrateCrashLoggerLog(gameDump.wstring(), { exe }, {}, std::nullopt, localGame);
  Require(std::filesystem::path(localGame.crash_logger_log_path).filename() == L"crash-2097-07-22-12-00-00.log",
    "CrashLogger.ini in a local game folder is read");
  exe.path = L"\\\\?\\" + exe.path;
  AnalysisResult otherGame{};
  IntegrateCrashLoggerLog(gameDump.wstring(), { exe }, {}, std::nullopt, otherGame);
  Require(otherGame.crash_logger_log_path.empty(), "a game folder off a local fixed disk is not read");
}

void TestAutomaticFreezeDumpCorroboratesWithoutPairing()
{
  TempDirectory temp("automatic-freeze");
  const auto dump = WriteFile(temp.path(), L"SkyrimDiag_Crash_20970713_120020_001.dmp", "");
  const auto freezeLog = WriteFile(temp.path(), L"freezedump-2097-07-13-12-00-00.log",
    "THREAD DUMP (Automatic Freeze Detection)\n"
    "TIME: 2097-07-13 12:00:00\n"
    "CrashLoggerSSE v1-29-0-0\n"
    "===== THREAD 5 (ID: 4321) [CURRENT THREAD] =====\n");
  SetLastWriteTimeLocal(freezeLog, 2097, 7, 13, 12, 0, 0);
  const auto crashLog = WriteFile(temp.path(), L"crash-2097-07-13-12-00-44.log", kCrashLogText);

  AnalysisResult realCrash{};
  realCrash.exc_code = EXCEPTION_ACCESS_VIOLATION;
  IntegrateCrashLoggerLog(dump.wstring(), {}, {}, std::nullopt, realCrash);
  Require(realCrash.crash_logger_log_path == crashLog.wstring() && !realCrash.crash_logger_freeze_dump_exception,
    "a nearby automatic freeze dump must not pair with or replace a real crash");

  AnalysisResult probe{};
  probe.exc_code = EXCEPTION_ACCESS_VIOLATION;
  probe.exc_tid = 4321u;
  IntegrateCrashLoggerLog(dump.wstring(), {}, {}, std::nullopt, probe, nullptr, nullptr, true);
  Require(probe.crash_logger_log_path.empty() && probe.crash_logger_freeze_dump_exception,
    "a matching stack and fresh automatic freeze dump should identify the probe without pairing a crash log");

  const auto later = WriteFile(temp.path(), L"SkyrimDiag_Crash_20970713_120031_001.dmp", "");
  AnalysisResult stale{};
  stale.exc_tid = 4321u;
  IntegrateCrashLoggerLog(later.wstring(), {}, {}, std::nullopt, stale, nullptr, nullptr, true);
  Require(!stale.crash_logger_freeze_dump_exception, "an old freeze dump must not corroborate a probe");

  const auto corroborates = [&](std::wstring_view name) {
    const auto sample = WriteFile(temp.path(), name, "");
    AnalysisResult result{};
    result.exc_code = EXCEPTION_ACCESS_VIOLATION;
    result.exc_tid = 4321u;
    IntegrateCrashLoggerLog(sample.wstring(), {}, {}, std::nullopt, result, nullptr, nullptr, true);
    return result.crash_logger_freeze_dump_exception;
  };
  Require(corroborates(L"SkyrimDiag_Crash_20970713_120030_001.dmp"), "start plus 30 seconds is inclusive");

  SetLastWriteTimeLocal(freezeLog, 2097, 7, 13, 12, 2, 40);
  Require(corroborates(L"SkyrimDiag_Crash_20970713_120250_001.dmp"), "last write can extend the window past 120 seconds");
  Require(!corroborates(L"SkyrimDiag_Crash_20970713_120251_001.dmp"), "last write plus 11 seconds is outside the window");

  SetLastWriteTimeLocal(freezeLog, 2097, 7, 13, 12, 5, 10);
  Require(!corroborates(L"SkyrimDiag_Crash_20970713_115959_001.dmp"), "a capture before the freeze dump started never matches");
  Require(corroborates(L"SkyrimDiag_Crash_20970713_120500_001.dmp"), "the 300 second cap is inclusive");
  Require(!corroborates(L"SkyrimDiag_Crash_20970713_120501_001.dmp"), "the cap applies even when the log is still being written");
}

void TestAutomaticFreezeDumpDefersToMatchingCrashReport()
{
  TempDirectory temp("automatic-freeze-crash-report");
  const auto dump = WriteFile(temp.path(), L"SkyrimDiag_Crash_20970713_120020_001.dmp", "");
  WriteFile(temp.path(), L"freezedump-2097-07-13-12-00-00.log",
    "THREAD DUMP (Automatic Freeze Detection)\n"
    "TIME: 2097-07-13 12:00:00\n"
    "CrashLoggerSSE v1-29-0-0\n"
    "===== THREAD 5 (ID: 4321) [CURRENT THREAD] =====\n");

  const auto analyze = [&](std::string_view crashLogEnd, AnalysisResult& result) {
    WriteFile(temp.path(), L"crash-2097-07-13-12-00-21.log", std::string(crashLogEnd) + kCrashLogText);
    result.exc_code = EXCEPTION_ACCESS_VIOLATION;
    result.exc_tid = 4321u;
    result.fault_module_filename = L"KERNELBASE.dll";
    result.fault_module_offset = 0xC569A;
    IntegrateCrashLoggerLog(dump.wstring(), {}, {}, std::nullopt, result, nullptr, nullptr, true);
  };
  AnalysisResult matching{};
  analyze("Unhandled exception \"EXCEPTION_ACCESS_VIOLATION\" at 0x7FFD6FE9569A KERNELBASE.dll+00C569A\n", matching);
  Require(!matching.crash_logger_freeze_dump_exception &&
    std::filesystem::path(matching.crash_logger_log_path).filename() == L"crash-2097-07-13-12-00-21.log" &&
    matching.crash_logger_exception_location == L"KERNELBASE.dll+00C569A",
    "a crash report at the fault location takes precedence over automatic freeze evidence");

  AnalysisResult otherThread{};
  analyze("Exception Thread ID: 1234\n"
          "Unhandled exception \"EXCEPTION_ACCESS_VIOLATION\" at 0x7FFD6FE9569A KERNELBASE.dll+00C569A\n", otherThread);
  Require(otherThread.crash_logger_freeze_dump_exception && otherThread.crash_logger_log_path.empty(),
    "a matching location on another thread does not override a freeze dump exception");

  AnalysisResult sameThread{};
  analyze("Exception Thread ID: 4321\n"
          "Unhandled exception \"EXCEPTION_ACCESS_VIOLATION\" at 0x7FFD6FE9569A KERNELBASE.dll+00C569A\n", sameThread);
  Require(!sameThread.crash_logger_freeze_dump_exception && sameThread.crash_logger_exception_tid == 4321u,
    "a crash report at the fault location on the same thread overrides the freeze dump exception");

  AnalysisResult different{};
  analyze("Unhandled exception \"EXCEPTION_ACCESS_VIOLATION\" at 0x7FFD6FE9569B KERNELBASE.dll+00C569B\n", different);
  Require(different.crash_logger_freeze_dump_exception && different.crash_logger_log_path.empty(),
    "a report at a different location does not override automatic freeze evidence");

  AnalysisResult noLocation{};
  analyze("print_exception: resource deadlock would occur\n", noLocation);
  Require(noLocation.crash_logger_freeze_dump_exception && noLocation.crash_logger_log_path.empty(),
    "a crash log without an exception location does not override automatic freeze evidence");
}

// ADR-0045, field case 2026-12-09 13:30: a hardware fault in Crash Logger's
// code on a worker of its automatic freeze dump. Its crash log of that fault
// stays paired; the fault is marked as Crash Logger's own.
void TestAutomaticFreezeDumpMarksCrashLoggerThreadFault()
{
  TempDirectory temp("automatic-freeze-thread-fault");
  const auto dump = WriteFile(temp.path(), L"SkyrimDiag_Crash_20970713_120020_001.dmp", "");
  constexpr std::string_view kHeader =
    "THREAD DUMP (Automatic Freeze Detection)\n"
    "TIME: 2097-07-13 12:00:00\n"
    "CrashLoggerSSE v1-29-0-0\n";
  WriteFile(temp.path(), L"freezedump-2097-07-13-12-00-00.log", std::string(kHeader) +
    "FREEZE DUMP (automatic): the main thread (id 0) has not run a queued task for 45 s\n"
    "===== THREAD 1 (ID: 1234) =====\n");
  const auto crashLog = WriteFile(temp.path(), L"crash-2097-07-13-12-00-22.log",
    "CRASH TIME: 2097-07-13 12:00:22\n"
    "CrashLoggerSSE v1-29-0-0\n"
    "\tprint_exception:\tresource deadlock would occur: resource deadlock would occur\n");

  ModuleInfo game{};
  game.base = 0x10000;
  game.end = 0x20000;
  game.filename = L"SkyrimSE.exe";
  ModuleInfo logger{};
  logger.base = 0x30000;
  logger.end = 0x40000;
  logger.filename = L"CrashLogger.dll";
  ModuleInfo ntdll{};
  ntdll.base = 0x50000;
  ntdll.end = 0x60000;
  ntdll.filename = L"ntdll.dll";
  const std::vector modules{game, logger, ntdll};
  const auto analyze = [&](std::uint32_t tid, std::uint64_t start, bool threadFault) {
    AnalysisResult result{};
    result.exc_code = EXCEPTION_ACCESS_VIOLATION;
    result.exc_tid = tid;
    IntegrateCrashLoggerLog(dump.wstring(), modules, {}, std::nullopt, result, nullptr, nullptr, false, start, false,
      threadFault);
    return result;
  };
  const auto worker = analyze(25280u, ntdll.base + 0x100u, true);
  Require(worker.crash_logger_freeze_dump_fault && !worker.crash_logger_freeze_dump_exception &&
    worker.crash_logger_log_path == crashLog.wstring(),
    "a pool worker's fault during an automatic freeze dump is Crash Logger's own, with its crash log kept");
  Require(analyze(25280u, logger.base + 0x100u, true).crash_logger_freeze_dump_fault,
    "a thread Crash Logger started");
  Require(!analyze(25280u, game.base + 0x100u, true).crash_logger_freeze_dump_fault,
    "a thread the game started is not Crash Logger's");
  const auto noStack = analyze(25280u, ntdll.base + 0x100u, false);
  Require(!noStack.crash_logger_freeze_dump_fault && !noStack.crash_logger_freeze_dump_exception &&
    noStack.crash_logger_log_path == crashLog.wstring(), "without its stack evidence the fault stays a crash");

  // A crash log of another crash: Crash Logger was reporting that one.
  WriteFile(temp.path(), L"crash-2097-07-13-12-00-22.log",
    "CRASH TIME: 2097-07-13 12:00:22\n"
    "CrashLoggerSSE v1-29-0-0\n"
    "Unhandled exception \"EXCEPTION_ACCESS_VIOLATION\" at 0x7FF600001234 BrokenMod.dll+0001234\n");
  AnalysisResult other{};
  other.exc_code = EXCEPTION_ACCESS_VIOLATION;
  other.exc_tid = 25280u;
  other.fault_module_filename = L"CrashLogger.dll";
  other.fault_module_offset = 0x98195u;
  IntegrateCrashLoggerLog(dump.wstring(), modules, {}, std::nullopt, other, nullptr, nullptr, false,
    ntdll.base + 0x100u, false, true);
  Require(!other.crash_logger_freeze_dump_fault && !other.crash_logger_freeze_dump_exception &&
    other.crash_logger_log_path.ends_with(L"crash-2097-07-13-12-00-22.log"),
    "a crash log of another crash keeps the fault as it was, with that log paired");
  // Its own fault in the crash log agrees.
  WriteFile(temp.path(), L"crash-2097-07-13-12-00-22.log",
    "CRASH TIME: 2097-07-13 12:00:22\n"
    "CrashLoggerSSE v1-29-0-0\n"
    "Unhandled exception \"EXCEPTION_ACCESS_VIOLATION\" at 0x7FFC87FD8195 CrashLogger.dll+0098195\n");
  AnalysisResult own{};
  own.exc_code = EXCEPTION_ACCESS_VIOLATION;
  own.exc_tid = 25280u;
  own.fault_module_filename = L"CrashLogger.dll";
  own.fault_module_offset = 0x98195u;
  IntegrateCrashLoggerLog(dump.wstring(), modules, {}, std::nullopt, own, nullptr, nullptr, false,
    ntdll.base + 0x100u, false, true);
  Require(own.crash_logger_freeze_dump_fault, "a crash log of this very fault agrees with it");

  // Reject the nearer report from a different process before applying
  // ADR-0045. Neither its fault location nor its PID may influence the verdict.
  for (const bool matchingLocation : {false, true}) {
    const auto location = matchingLocation ? "CrashLogger.dll+0098195" : "BrokenMod.dll+0001234";
    const auto nearerLog = WriteFile(temp.path(), L"crash-2097-07-13-12-00-21.log",
      std::string("CRASH TIME: 2097-07-13 12:00:21\n"
                  "CrashLoggerSSE v1-29-0-0\n"
                  "Unhandled exception \"EXCEPTION_ACCESS_VIOLATION\" at 0x7FFC87FD8195 ") + location +
      "\nException Thread ID: 25280\n\nPROCESS INFO:\n\tProcess ID: 786\n");
    const auto analyzeNearerLog = [&](bool hasSoftwareStack) {
      AnalysisResult result{};
      result.pid = 785u;
      result.exc_code = EXCEPTION_ACCESS_VIOLATION;
      result.exc_tid = 25280u;
      result.fault_module_filename = L"CrashLogger.dll";
      result.fault_module_offset = 0x98195u;
      IntegrateCrashLoggerLog(dump.wstring(), modules, {}, std::nullopt, result, nullptr, nullptr,
        hasSoftwareStack, logger.base + 0x100u, false, !hasSoftwareStack);
      return result;
    };
    const auto hardware = analyzeNearerLog(false);
    Require(!hardware.crash_logger_process_mismatch && hardware.crash_logger_log_path == crashLog.wstring() &&
      hardware.crash_logger_pairing_eligible_candidate_count == 1u,
      "the nearest conflicting PID cannot displace the compatible crash report");
    Require(hardware.crash_logger_freeze_dump_fault && !hardware.crash_logger_freeze_dump_exception,
      "ADR-0045 hardware fault verdict must follow the compatible report");
    const auto software = analyzeNearerLog(true);
    Require(!software.crash_logger_freeze_dump_fault && !software.crash_logger_freeze_dump_exception &&
      software.crash_logger_log_path == crashLog.wstring(),
      "ADR-0045 software exception verdict must follow the compatible report");
    std::filesystem::remove(nearerLog);
  }

  const auto later = WriteFile(temp.path(), L"SkyrimDiag_Crash_20970713_120531_001.dmp", "");
  AnalysisResult stale{};
  stale.exc_code = EXCEPTION_ACCESS_VIOLATION;
  stale.exc_tid = 25280u;
  IntegrateCrashLoggerLog(later.wstring(), modules, {}, std::nullopt, stale, nullptr, nullptr, false,
    ntdll.base + 0x100u, false, true);
  Require(!stale.crash_logger_freeze_dump_fault, "an old freeze dump does not mark a later fault");

  WriteFile(temp.path(), L"freezedump-2097-07-13-12-00-00.log", std::string(kHeader) +
    "FREEZE DUMP (automatic): the main thread (id 25280) has not run a queued task for 45 s\n");
  Require(!analyze(25280u, ntdll.base + 0x100u, true).crash_logger_freeze_dump_fault,
    "the log's main thread is not Crash Logger's");
}

// ADR-0045: the whole walk of the faulting thread confirms a fault on Crash
// Logger's own thread, or clears it (13:30 field dump modules).
void TestCrashLoggerFreezeDumpFaultNeedsTheWalkedStack()
{
  const auto confirm = [](std::wstring fault, std::vector<std::wstring> modules, bool reachedStart = true,
                          std::uint32_t walkedTid = 25280u) {
    AnalysisResult result{};
    result.exc_tid = 25280u;
    result.stackwalk_primary_tid = walkedTid;
    result.fault_module_filename = std::move(fault);
    result.stackwalk_primary_modules = std::move(modules);
    result.stackwalk_reached_thread_start = reachedStart;
    result.crash_logger_freeze_dump_fault = true;
    skydiag::dump_tool::ConfirmCrashLoggerFreezeDumpFault(result);
    return result.crash_logger_freeze_dump_fault;
  };
  const std::vector<std::wstring> poolWorker{
    L"CrashLogger.dll", L"CrashLogger.dll", L"CrashLogger.dll", L"CrashLogger.dll",
    L"ntdll.dll", L"ntdll.dll", L"kernel32.dll", L"ntdll.dll",
  };
  Require(confirm(L"CrashLogger.dll", poolWorker), "Crash Logger's pool callback is the outermost caller");
  auto memcpyFault = poolWorker;
  memcpyFault.insert(memcpyFault.begin(), L"VCRUNTIME140.dll");
  Require(confirm(L"VCRUNTIME140.dll", memcpyFault), "a C++ runtime fault Crash Logger called (13:22)");
  auto deep = poolWorker;
  deep.insert(deep.begin(), 30u, L"msdia140.dll");
  Require(confirm(L"msdia140.dll", deep), "a walk deeper than the shown window still confirms");

  const std::vector<std::wstring> gameWorker{
    L"VCRUNTIME140.dll", L"BrokenMod.dll", L"ucrtbase.dll", L"kernel32.dll", L"ntdll.dll",
  };
  Require(!confirm(L"VCRUNTIME140.dll", gameWorker), "a mod's worker is not Crash Logger's, whatever its stack holds");
  Require(!confirm(L"BrokenMod.dll", poolWorker), "a fault in a mod stays a crash");
  Require(!confirm(L"ntdll.dll", poolWorker), "a heap fault can come from any mod's corruption");
  Require(!confirm(L"CrashLogger.dll", poolWorker, false), "a walk that did not end at the thread start");
  auto cut = poolWorker;
  cut.resize(4);
  Require(!confirm(L"CrashLogger.dll", cut), "a walk whose last frame is not the thread start");
  auto unknown = poolWorker;
  unknown.insert(unknown.end() - 4, std::wstring{});
  Require(!confirm(L"CrashLogger.dll", unknown), "an outermost frame in no module");
  Require(!confirm(L"CrashLogger.dll", poolWorker, true, 1234u), "a walk of another thread confirms nothing");
}

void TestAutomaticFreezeDumpRequiresExceptionThreadEvidence()
{
  TempDirectory temp("automatic-freeze-thread");
  const auto dump = WriteFile(temp.path(), L"SkyrimDiag_Crash_20970713_120020_001.dmp", "");
  constexpr auto kFreezeLog = L"freezedump-2097-07-13-12-00-00.log";
  constexpr std::string_view kHeader =
    "THREAD DUMP (Automatic Freeze Detection)\n"
    "TIME: 2097-07-13 12:00:00\n"
    "CrashLoggerSSE v1-29-0-0\n";

  ModuleInfo game{};
  game.base = 0x10000;
  game.end = 0x20000;
  game.filename = L"SkyrimSE.exe";
  ModuleInfo logger{};
  logger.base = 0x30000;
  logger.end = 0x40000;
  logger.filename = L"CrashLoggerSSE.dll";
  const std::vector modules{game, logger};
  const auto corroborates = [&](std::uint32_t tid, std::uint64_t start, bool hasOuterFrame = false) {
    AnalysisResult result{};
    result.exc_code = EXCEPTION_ACCESS_VIOLATION;
    result.exc_tid = tid;
    // Simulate the stack scan finding a stale Crash Logger return on the main thread.
    IntegrateCrashLoggerLog(dump.wstring(), modules, {}, std::nullopt, result, nullptr, nullptr, true, start, hasOuterFrame);
    return result.crash_logger_freeze_dump_exception;
  };

  WriteFile(temp.path(), kFreezeLog, std::string(kHeader) +
    "===== THREAD 1 (ID: 1234) =====\n"
    "===== THREAD 5 (ID: 4321) [CURRENT THREAD] =====\n");
  Require(!corroborates(1234u, game.base), "a main thread crash with a stale return address stays a crash");
  Require(!corroborates(1234u, 0), "a different writer does not verify an unknown thread start");
  Require(corroborates(4321u, 0), "the current thread record verifies the freeze dump writer");

  WriteFile(temp.path(), kFreezeLog, std::string(kHeader) + "===== THREAD 1 (ID: 1234) =====\n");
  Require(!corroborates(1234u, 0), "a truncated log and missing start address cannot verify the thread");
  Require(corroborates(4321u, logger.base + 0x100u), "a Crash Logger thread start verifies an incomplete log");
  Require(corroborates(4321u, 0, true), "a Crash Logger frame near the stack base verifies an incomplete log");
  Require(!corroborates(4321u, game.base, true), "a game thread cannot be claimed by an outer frame");

  WriteFile(temp.path(), kFreezeLog, std::string(kHeader) +
    "FREEZE DUMP (automatic): the main thread (id 4321) has not run a queued task for 45 s\n"
    "===== THREAD 5 (ID: 4321) [CURRENT THREAD] =====\n");
  Require(!corroborates(4321u, 0), "the log's main thread cannot corroborate itself as a freeze probe");
  Require(!corroborates(4321u, 0, true), "an outer frame cannot override the log's main thread");
}

void TestExceptionStreamDoesNotOverrideManualLogPairing()
{
  TempDirectory temp("manual-exception");
  const auto dump = WriteFile(temp.path(), L"SkyrimDiag_Manual_20970713_120000_001.dmp", "");
  const auto threadLog = WriteFile(temp.path(), L"threaddump-2097-07-13-12-00-01.log", kThreadDumpText);
  WriteFile(temp.path(), L"crash-2097-07-13-12-00-00.log", kCrashLogText);
  AnalysisResult result{};
  result.exc_code = EXCEPTION_ACCESS_VIOLATION;
  IntegrateCrashLoggerLog(dump.wstring(), {}, {}, std::nullopt, result);
  Require(result.crash_logger_log_path == threadLog.wstring() && result.crash_logger_is_thread_dump,
    "an exception stream alone does not change a manual capture's log kind");
}

void TestReadWholeFileUtf8EnforcesSizeLimit()
{
  static_assert(skydiag::dump_tool::kMaxReadWholeFileBytes == std::uint64_t{ 64 } * 1024u * 1024u,
    "default ReadWholeFileUtf8 cap must remain 64 MiB");
  TempDirectory temp("read-whole-file-limit");
  const auto smallFile = WriteFile(temp.path(), L"small.log", "hello world");
  const auto exactFile = WriteFile(temp.path(), L"exact.log", std::string(64, 'x'));
  const auto oversizedFile = WriteFile(temp.path(), L"oversized.log", std::string(65, 'y'));

  std::wstring err = L"not cleared";
  const auto defaultRead = skydiag::dump_tool::ReadWholeFileUtf8(smallFile, &err);
  Require(defaultRead.has_value() && *defaultRead == "hello world" && err.empty(),
    "default 2-argument ReadWholeFileUtf8 must read normal files");

  err = L"not cleared";
  const auto smallRead = skydiag::dump_tool::ReadWholeFileUtf8(smallFile, &err, 64u);
  Require(smallRead.has_value() && *smallRead == "hello world" && err.empty(),
    "files below the size limit must read normally");

  err = L"not cleared";
  const auto exactRead = skydiag::dump_tool::ReadWholeFileUtf8(exactFile, &err, 64u);
  Require(exactRead.has_value() && exactRead->size() == 64u && err.empty(),
    "files at the exact size limit must read normally");

  err.clear();
  const auto oversizedRead = skydiag::dump_tool::ReadWholeFileUtf8(oversizedFile, &err, 64u);
  Require(!oversizedRead.has_value(), "files exceeding the size limit must be rejected");
  Require(err.find(L"size limit") != std::wstring::npos,
    "rejecting an oversized file must report a size-limit error");
}

}  // namespace

int main()
{
  try {
    TestTimestampDistanceWinsBeforeFilenameProvenance();
    TestPairingWindowIncludesExactly120SecondsAndRejects121();
    TestKnownCrashAndThreadDumpKindsCannotCrossPair();
    TestEqualTimestampTieBreakIsDeterministic();
    TestNearbyCompetingLogMarksPairingAmbiguous();
    TestRuntimeLogHotkeyLineCannotBeatRealCrashLog();
    TestIniFolderWithTrailingSeparatorIsSearchedOnce();
    TestCopiedReportNeedsFullEquality();
    TestIniFolderNameWithHashIsKept();
    TestDumpFoldersOffALocalFixedDiskAreNotSearched();
    TestAutomaticFreezeDumpCorroboratesWithoutPairing();
    TestAutomaticFreezeDumpDefersToMatchingCrashReport();
    TestAutomaticFreezeDumpMarksCrashLoggerThreadFault();
    TestCrashLoggerFreezeDumpFaultNeedsTheWalkedStack();
    TestAutomaticFreezeDumpRequiresExceptionThreadEvidence();
    TestExceptionStreamDoesNotOverrideManualLogPairing();
    TestReadWholeFileUtf8EnforcesSizeLimit();
    std::cout << "crashlogger search integration tests passed\n";
    return 0;
  } catch (const std::exception& ex) {
    std::cerr << "crashlogger search integration tests failed: " << ex.what() << '\n';
    return 1;
  }
}
