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
    TestIniFolderNameWithHashIsKept();
    TestDumpFoldersOffALocalFixedDiskAreNotSearched();
    TestReadWholeFileUtf8EnforcesSizeLimit();
    std::cout << "crashlogger search integration tests passed\n";
    return 0;
  } catch (const std::exception& ex) {
    std::cerr << "crashlogger search integration tests failed: " << ex.what() << '\n';
    return 1;
  }
}
