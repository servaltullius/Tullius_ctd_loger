#include <Windows.h>

#include <charconv>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <iostream>
#include <limits>
#include <regex>
#include <string>
#include <string_view>

#include "CrashCapture.h"
#include "CrashDumpDiagnostics.h"
#include "DumpWriterInternal.h"
#include "HelperRuntimeTestUtils.h"
#include "IncidentManifest.h"
#include "SkyrimDiagHandle.h"
#include "SourceGuardTestUtils.h"

namespace {

using namespace skydiag::helper::internal;
using namespace skydiag::tests::runtime;

void TestTimingText()
{
  constexpr auto maxMs = std::numeric_limits<std::uint64_t>::max();
  struct Case {
    int attempt;
    CrashDumpAttemptTiming timing;
    std::wstring_view received;
    std::wstring_view started;
    std::wstring_view written;
    std::wstring_view failed;
    std::wstring_view finalFailure;
  };
  constexpr Case cases[] = {
    {
      1, {{.wHour = 0, .wMinute = 0, .wSecond = 0, .wMilliseconds = 0}, 0, 17},
      L" Received at 00:00:00.000.",
      L"Crash dump attempt 1 started at 00:00:00.000 (0 ms after the crash event).",
      L"Crash dump attempt 1 written in 17 ms (started 00:00:00.000, 0 ms after the crash event).",
      L"Crash dump attempt 1 failed: Write error (started 00:00:00.000, 0 ms after the crash event, took 17 ms).",
      L"Crash dump failed: Write error (0 ms after the crash event).",
    },
    {
      3, {{.wHour = 23, .wMinute = 9, .wSecond = 59, .wMilliseconds = 7}, maxMs, maxMs - 1},
      L" Received at 23:09:59.007.",
      L"Crash dump attempt 3 started at 23:09:59.007 (18446744073709551615 ms after the crash event).",
      L"Crash dump attempt 3 written in 18446744073709551614 ms "
        L"(started 23:09:59.007, 18446744073709551615 ms after the crash event).",
      L"Crash dump attempt 3 failed: Write error (started 23:09:59.007, 18446744073709551615 ms after the crash event, "
        L"took 18446744073709551614 ms).",
      L"Crash dump failed: Write error (18446744073709551615 ms after the crash event).",
    },
    {
      2, {{.wHour = 12, .wMinute = 34, .wSecond = 56, .wMilliseconds = 789}, 42, 0},
      L" Received at 12:34:56.789.",
      L"Crash dump attempt 2 started at 12:34:56.789 (42 ms after the crash event).",
      L"Crash dump attempt 2 written in 0 ms (started 12:34:56.789, 42 ms after the crash event).",
      L"Crash dump attempt 2 failed: Write error (started 12:34:56.789, 42 ms after the crash event, took 0 ms).",
      L"Crash dump failed: Write error (42 ms after the crash event).",
    },
  };
  for (const auto& c : cases) {
    Require(FormatCrashEventReceived(c.timing.startedAt) == c.received, "Crash receipt time format");
    Require(FormatCrashDumpAttemptStarted(c.attempt, c.timing) == c.started, "Attempt start format");
    Require(FormatCrashDumpAttemptWritten(c.attempt, c.timing) == c.written, "Successful attempt format");
    Require(FormatCrashDumpAttemptFailure(c.attempt, L"Write error", c.timing) == c.failed, "Failed attempt format");
    Require(FormatCrashDumpFailure(L"Write error", c.timing.afterEventMs) == c.finalFailure, "Final failure format");
  }
}

void TestDumpRetryFailureText()
{
  struct Case {
    std::optional<DumpWriteFailure> firstFailure;
    std::wstring_view expected;
  };
  constexpr Case cases[] = {
    {std::nullopt, L""},
    {DumpWriteFailure{ERROR_PARTIAL_COPY, {.lastCallbackType = 9}},
      L"; first try failed with 299 (0x12B, last callback type=9, memory read failures=0)"
      L" and was retried with MiniDumpIgnoreInaccessibleMemory"},
    {DumpWriteFailure{0x8007012Bu, {.lastCallbackType = 15, .readFailureCount = 2,
        .firstFailedReadOffset = 0x1234, .firstFailedReadBytes = 8, .firstFailedReadStatus = E_ACCESSDENIED}},
      L"; first try failed with 2147942699 (0x8007012B, last callback type=15, memory read failures=2 "
      L"(first at 0x1234 size=8 status=0x80070005)) and was retried with MiniDumpIgnoreInaccessibleMemory"},
  };
  for (const auto& c : cases) {
    Require(FormatDumpRetryFailure(c.firstFailure) == c.expected, "First MiniDumpWriteDump failure format");
  }
}

void TestFailureStateText()
{
  using Signal = CrashDumpSignalState;
  using Process = CrashDumpProcessState;
  struct Case {
    CrashDumpFailureState state;
    std::wstring_view expected;
  };
  constexpr Case cases[] = {
    {{Signal::kSet, Process::kRunningMemoryReadable, {}, 47},
      L"unhandled-exception signal set; game process running, memory readable; threads=47."},
    {{Signal::kNotSet, Process::kRunningMemoryNotReadable, 299, 1},
      L"unhandled-exception signal not set; game process running, memory not readable (error 299); threads=1."},
    {{Signal::kNotAvailable, Process::kRunningMemoryNotChecked, {}, {}},
      L"unhandled-exception signal not available; game process running, memory not checked; threads=unknown."},
    {{Signal::kNotAvailable, Process::kExited, 0, 0},
      L"unhandled-exception signal not available; game process exited (exit code 0); threads=0."},
    {{Signal::kSet, Process::kExited, 1, 0},
      L"unhandled-exception signal set; game process exited (exit code 1); threads=0."},
    {{Signal::kSet, Process::kExited, 0xFFFFFFFFu, {}},
      L"unhandled-exception signal set; game process exited (exit code 4294967295); threads=unknown."},
    {{Signal::kNotSet, Process::kExited, {}, {}},
      L"unhandled-exception signal not set; game process exited (exit code unknown); threads=unknown."},
    {{Signal::kNotAvailable, Process::kUnknown, {}, {}},
      L"unhandled-exception signal not available; game process unknown; threads=unknown."},
  };
  for (const auto& c : cases) {
    Require(FormatCrashDumpFailureState(2, c.state) == L"State after crash dump attempt 2: " + std::wstring(c.expected),
      "Failed attempt state format");
  }
}

std::size_t FindLogLineStart(std::string_view log, std::string_view prefix)
{
  for (auto start = log.find(prefix); start != std::string_view::npos; start = log.find(prefix, start + 1)) {
    if (start == 0 || log[start - 1] == '\n') {
      return start;
    }
  }
  return std::string_view::npos;
}

std::string_view LogLineStartingWith(std::string_view log, std::string_view prefix)
{
  const auto start = FindLogLineStart(log, prefix);
  Require(start != std::string_view::npos, prefix);
  const auto end = log.find("\r\n", start);
  Require(end != std::string_view::npos, "Helper log line is complete");
  return log.substr(start, end - start);
}

std::uint64_t AttemptStartElapsedMs(std::string_view line)
{
  const std::regex startTime(
    R"(Crash dump attempt [1-3] started at [0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]{3} \(([0-9]+) ms after the crash event\)\.)");
  std::match_results<std::string_view::const_iterator> match;
  Require(std::regex_match(line.begin(), line.end(), match, startTime), "Timed attempt start");
  return std::stoull(match[1].str());
}

void CheckFinalFailureTime(std::string_view line)
{
  const auto finalTimingStart = line.rfind(" (");
  Require(finalTimingStart != std::string_view::npos, "The final failure has an elapsed time");
  const auto finalTiming = line.substr(finalTimingStart);
  const std::regex finalTime(R"( \([0-9]+ ms after the crash event\)\.)");
  Require(std::regex_match(finalTiming.begin(), finalTiming.end(), finalTime), "Timed final failure");
}

constexpr std::string_view kChildMode = "--dump-diagnostics-child";

std::wstring ChildReadyEventName(DWORD parentPid)
{
  return L"Local\\SkyrimDiagDumpDiagnosticsChildReady_" + std::to_wstring(parentPid);
}

int RunDiagnosticsChild(DWORD parentPid)
{
  const skydiag::UniqueHandle parent(OpenProcess(SYNCHRONIZE, FALSE, parentPid));
  const skydiag::UniqueHandle ready(OpenEventW(EVENT_MODIFY_STATE, FALSE, ChildReadyEventName(parentPid).c_str()));
  if (!parent || !ready || !SetEvent(ready.get())) {
    return 1;
  }
  // The child exits even when a test assertion ends the parent directly.
  return WaitForSingleObject(parent.get(), INFINITE) == WAIT_OBJECT_0 ? 0 : 1;
}

struct DiagnosticsChild
{
  DiagnosticsChild()
  {
    const DWORD parentPid = GetCurrentProcessId();
    const skydiag::UniqueHandle ready(
      CreateEventW(nullptr, TRUE, FALSE, ChildReadyEventName(parentPid).c_str()));
    Require(ready != nullptr, "CreateEventW for child readiness failed");

    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    Require(length > 0 && length < MAX_PATH, "GetModuleFileNameW failed");
    std::wstring command = L"\"" + std::wstring(path) + L"\" --dump-diagnostics-child " + std::to_wstring(parentPid);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    Require(
      CreateProcessW(path, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child.pi),
      "CreateProcessW failed");
    const skydiag::UniqueHandle thread(child.pi.hThread);
    child.pi.hThread = nullptr;
    const HANDLE handles[] = {ready.get(), child.pi.hProcess};
    Require(WaitForMultipleObjects(2, handles, FALSE, 5000) == WAIT_OBJECT_0, "The test child did not signal readiness");
  }

  DiagnosticsChild(const DiagnosticsChild&) = delete;
  DiagnosticsChild& operator=(const DiagnosticsChild&) = delete;

  ~DiagnosticsChild() { TerminateChildProcess(&child); }

  void Exit(DWORD exitCode) const
  {
    Require(TerminateProcess(child.pi.hProcess, exitCode) != FALSE, "TerminateProcess failed");
    Require(WaitForSingleObject(child.pi.hProcess, 5000) == WAIT_OBJECT_0, "The test process did not exit");
    std::cout << "Dump diagnostics child PID " << child.pi.dwProcessId << " exited.\n";
  }

  ChildProcess child{};
};

void TestWrittenCrashDumpCompleteness()
{
  const auto outBase = MakeTempDir(L"skydiag_dump_completeness");
  const DiagnosticsChild child;
  const auto proc = MakeAttachedProcessForChild(child.child, nullptr);
  const auto cfg = MakeTestConfig();
  const auto profile = skydiag::helper::ResolveDumpProfile(
    cfg.dumpMode, skydiag::helper::CaptureKind::Crash, cfg.dumpAllModuleCode);

  const auto dumpPath = outBase / L"child.dmp";
  constexpr DWORD absentTid = 0xFFFFFFFFu;
  std::wstring error;
  skydiag::helper::DumpObjectMemoryStats dumpMemory{};
  CrashDumpCompleteness completeness;
  Require(WriteCrashDumpWithRetries(
    proc, outBase, dumpPath.wstring(), nullptr, 0, profile, false, GetTickCount64(), nullptr, &error, &dumpMemory,
    &completeness), "Write a live child's crash dump");
  Require(completeness.attempt == 1 && !completeness.threads, "The writer records the attempt and leaves the file unchecked");
  Require(completeness.process.exited == false && !completeness.process.exitCode, "The dumped child is still running");

  completeness.threads = CheckCrashDumpThreads(dumpPath, absentTid, error);
  Require(completeness.threads && completeness.threads->count > 0 && !completeness.threads->hasCrashThread,
    "The missing tid is absent from the dump");
  // Read the same dump through an ordinary path longer than MAX_PATH.
  const auto longPath = outBase / std::wstring(128, L'a') / std::wstring(128, L'b') / dumpPath.filename();
  std::error_code ec;
  skydiag::CreateDirectoriesForIo(longPath.parent_path(), ec);
  Require(!ec && longPath.native().size() >= MAX_PATH, "Create long dump path");
  Require(CopyFileW(dumpPath.c_str(), skydiag::PathForIo(longPath).c_str(), TRUE) != FALSE, "Copy to long dump path");
  const auto found = CheckCrashDumpThreads(longPath, child.child.pi.dwThreadId, error);
  Require(found && found->hasCrashThread && found->count == completeness.threads->count,
    "The minidump contains the child's primary thread");
  const skydiag::UniqueHandle waitOnly(OpenProcess(SYNCHRONIZE, FALSE, proc.pid));
  Require(waitOnly != nullptr, "Open the child with wait permission only");
  // An exit code of STILL_ACTIVE is valid when the process handle is signaled.
  child.Exit(STILL_ACTIVE);
  completeness.process = ObserveProcessExitAfterDump(proc.process);
  Require(completeness.process.exited == true && completeness.process.exitCode == STILL_ACTIVE,
    "A signaled process returns its exact exit code");
  const auto queryFailure = ObserveProcessExitAfterDump(waitOnly.get());
  Require(queryFailure.exited == true && !queryFailure.exitCode && queryFailure.error == ERROR_ACCESS_DENIED,
    "An exit code query failure preserves the signaled observation and the error code");
  const auto waitFailure = ObserveProcessExitAfterDump(nullptr);
  Require(!waitFailure.exited && !waitFailure.exitCode && waitFailure.error == ERROR_INVALID_HANDLE,
    "A failed wait preserves its error code");

  const auto manifest = MakeIncidentManifestV1(
    "crash", L"20261207_205307_000", proc.pid, dumpPath, std::nullopt, std::nullopt, "", 0,
    nlohmann::json::object(), &profile, nullptr, cfg, false, &completeness);
  const auto& diagnostics = manifest.at("dump_diagnostics");
  Require(diagnostics.at("process_exited_during_dump") == true &&
    diagnostics.at("exit_code_after_dump") == STILL_ACTIVE &&
    diagnostics.at("dump_thread_count") == found->count &&
    diagnostics.at("checked_thread_id") == absentTid &&
    diagnostics.at("dump_has_crash_thread") == false, "The manifest preserves the process and thread observations");

  const auto invalidDump = outBase / L"invalid.dmp";
  WriteAllTextUtf8(invalidDump, "not a dump");
  Require(!CheckCrashDumpThreads(invalidDump, absentTid, error) &&
    error == L"ReadFile returned short data for the minidump header (error 38)",
    "A truncated file gives the ReadFile stage and the EOF error code");
  skydiag::RemoveAllForIo(skydiag::ExtendedLengthPath(outBase), ec);
  Require(!ec, "Remove long test directory");
}

void TestMalformedDumpThreadLists()
{
  const auto outBase = MakeTempDir(L"skydiag_malformed_thread_list");
  const auto dumpPath = outBase / L"malformed.dmp";
  constexpr RVA directoryStart = sizeof(MINIDUMP_HEADER) + 2 * sizeof(ULONG32);
  constexpr RVA streamStart = directoryStart + sizeof(MINIDUMP_DIRECTORY);
  constexpr ULONG32 countSize = sizeof(ULONG32);
  constexpr ULONG32 fileSize = streamStart + countSize;

  struct Case {
    RVA directoryRva;
    RVA streamRva;
    ULONG32 streamBytes;
    ULONG32 count;
    std::wstring_view error;
  };
  const Case cases[] = {
    {fileSize + 1, streamStart, countSize, 0, L"the minidump stream directory is truncated (error 38)"},
    {directoryStart, fileSize + 1, countSize, 0, L"ThreadListStream is truncated (error 38)"},
    {directoryStart, streamStart, 2 * countSize, 0, L"ThreadListStream is truncated (error 38)"},
    {directoryStart, sizeof(MINIDUMP_HEADER), 3 * countSize, 0, L"ThreadListStream overlaps the stream directory (error 11)"},
    {directoryStart, sizeof(MINIDUMP_HEADER) - countSize, countSize, 0, L"ThreadListStream overlaps the minidump header (error 11)"},
    {directoryStart, streamStart, countSize, 1, L"ThreadListStream entries are truncated (error 38)"},
    // The list may end exactly where the directory begins.
    {directoryStart, directoryStart - countSize, countSize, 0, L""},
  };
  for (const auto& test : cases) {
    MINIDUMP_HEADER header{};
    header.Signature = MINIDUMP_SIGNATURE;
    header.Version = MINIDUMP_VERSION;
    header.NumberOfStreams = 1u;
    header.StreamDirectoryRva = test.directoryRva;
    const MINIDUMP_DIRECTORY directory{ThreadListStream, {test.streamBytes, test.streamRva}};
    std::string bytes(fileSize, '\0');
    if (test.streamRva <= fileSize - countSize) {
      std::memcpy(bytes.data() + test.streamRva, &test.count, sizeof(test.count));
    }
    std::memcpy(bytes.data(), &header, sizeof(header));
    std::memcpy(bytes.data() + directoryStart, &directory, sizeof(directory));
    WriteAllTextUtf8(dumpPath, bytes);

    std::wstring error;
    const auto threads = CheckCrashDumpThreads(dumpPath, 42u, error);
    if (test.error.empty()) {
      Require(threads && threads->count == 0 && !threads->hasCrashThread && error.empty(),
        "A list adjacent to the directory can be read");
    } else {
      Require(!threads && error == test.error, "Malformed thread data returns its validation error");
    }
  }
  std::filesystem::remove_all(outBase);
}

void TestCompletenessRunsAfterSettlement()
{
  namespace guard = skydiag::tests::source_guard;
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const auto source = guard::ReadAllText(repoRoot / "helper" / "src" / "CrashCapture.cpp");
  const auto write = guard::ExtractFunctionBody(source, "bool WriteCrashDumpWithRetries(");
  guard::AssertOrdered(write, "WriteDumpWithStreams(", "ObserveProcessExitAfterDump(",
    "The process is sampled after writing the dump");
  guard::AssertOrdered(write, "ObserveProcessExitAfterDump(", "FormatCrashDumpAttemptWritten(",
    "The process is sampled before the written log");
  Require(write.find("CheckWrittenCrashDump(") == std::string::npos, "The writer never reads the dump for completeness");
  const auto tick = guard::ExtractFunctionBody(source, "bool HandleCrashEventTick(");
  guard::AssertOrdered(tick, "ProcessSecondFault(proc, outBase, info, dumpOk", "SetEvent(proc.dumpSettledEvent)",
    "A posted B is settled before the A signal");
  guard::AssertOrdered(tick, "SetEvent(proc.dumpSettledEvent)", "CheckWrittenCrashDump(",
    "The dump is read after the A signal");
  guard::AssertOrdered(tick, "FilterShutdownException(", "CheckWrittenCrashDump(",
    "The shutdown verdict precedes the file check");
  guard::AssertOrdered(tick, "FilterFirstChanceException(", "CheckWrittenCrashDump(",
    "The first-chance verdict precedes the file check");
  const auto lastSecondFault = tick.rfind("ProcessSecondFault(");
  const auto check = tick.find("CheckWrittenCrashDump(");
  Require(lastSecondFault != std::string::npos && lastSecondFault < check,
    "The file check follows the final B handling");
  const auto keep = guard::ExtractFunctionBody(tick, "if (verdict == FilterVerdict::kKeepDump) {");
  guard::AssertContains(keep, "CheckWrittenCrashDump(", "Only the keep branch reads the written dump");
  Require(check != std::string::npos && tick.find("CheckWrittenCrashDump(", check + 1) == std::string::npos,
    "No other crash-event branch checks the file");
  for (const auto* function : {"void ReleaseFilteredCrashDump(", "bool ThawCrashCapture("}) {
    const auto release = guard::ExtractFunctionBody(source, function);
    Require(release.find("CheckWrittenCrashDump(") == std::string::npos &&
          release.find("CheckCrashDumpThreads(") == std::string::npos,
      "The release and thaw paths leave the dump unread");
  }
  guard::AssertOrdered(tick, "CheckWrittenCrashDump(", "ReleaseFilteredCrashDump(",
    "A's observations are available before retaining it for promotion");
  guard::AssertOrdered(tick, "CheckWrittenCrashDump(", "ProcessValidCrashDump(",
    "A's observations are available before the crash manifest is written");
}

std::optional<std::uint32_t> ParseDumpThreadId(std::string_view text)
{
  int base = 10;
  if (text.starts_with("0x") || text.starts_with("0X")) {
    base = 16;
    text.remove_prefix(2);
  }
  if (text.empty()) {
    return std::nullopt;
  }
  std::uint32_t tid = 0;
  const auto* end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, tid, base);
  if (parsed.ec != std::errc{} || parsed.ptr != end) {
    return std::nullopt;
  }
  return tid;
}

void TestDumpThreadIdArguments()
{
  Require(ParseDumpThreadId("113812") == 113812u && ParseDumpThreadId("0x1bc94") == 113812u &&
    ParseDumpThreadId("0XFFFFFFFF") == 0xFFFFFFFFu, "Decimal and hexadecimal tids");
  for (std::string_view invalid : {"", "0x", "44junk", "0x42zz", "-1", "4294967296", "0x100000000"}) {
    Require(!ParseDumpThreadId(invalid), "Reject invalid, partial, and overflowing tids");
  }
}

int CheckDumpFile(const std::filesystem::path& path, std::uint32_t tid)
{
  std::wstring error;
  const auto result = CheckCrashDumpThreads(path, tid, error);
  if (!result) {
    std::wcerr << error << L'\n';
    return 1;
  }
  std::cout << "tid=" << tid << " dump_thread_count=" << result->count
            << " dump_has_crash_thread=" << std::boolalpha << result->hasCrashThread << '\n';
  return 0;
}

void TestExitedProcessDumpFailureLog()
{
  const auto outBase = MakeTempDir(L"skydiag_crash_dump_diagnostics");
  const DiagnosticsChild child;
  child.Exit(1);

  auto shared = MakeSharedLayout();
  shared->header.crash_seq = 2;
  shared->header.crash.exception_code = 0xC0000005u;
  auto proc = MakeAttachedProcessForChild(child.child, shared.get());
  const skydiag::UniqueHandle crashEvent(CreateEventW(nullptr, TRUE, TRUE, nullptr));
  const skydiag::UniqueHandle unhandledEvent(CreateEventW(nullptr, TRUE, TRUE, nullptr));
  Require(crashEvent && unhandledEvent, "CreateEventW failed");
  proc.crashEvent = crashEvent.get();
  proc.unhandledEvent = unhandledEvent.get();

  auto cfg = MakeTestConfig();
  cfg.enableWerDumpFallbackHint = false;
  cfg.checkRecoveryBeforeCrashDump = false;
  CrashCaptureState state{};
  const bool handled = HandleCrashEventTick(
    cfg, proc, outBase, 0, &state, nullptr, nullptr, nullptr, nullptr, nullptr);
  Require(handled && state.dumpWriteFailedCrashSeq == 2, "HandleCrashEventTick recorded a dump failure");

  const std::string log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  constexpr std::string_view receiptPrefix =
    "Crash event signaled (exception_code=0xC0000005, exception_addr=0x0000000000000000, tid=0, crash_seq=2).";
  const auto receipt = LogLineStartingWith(log, receiptPrefix);
  const std::regex receiptTime(R"( Received at [0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]{3}\.)");
  Require(std::regex_match(receipt.begin() + receiptPrefix.size(), receipt.end(), receiptTime), "Timed receipt");

  const auto started = LogLineStartingWith(log, "Crash dump attempt 1 started at ");
  const auto failure = LogLineStartingWith(log, "Crash dump attempt 1 failed: MiniDumpWriteDump failed:");
  (void)AttemptStartElapsedMs(started);
  Require(receipt.data() < started.data() && started.data() < failure.data(),
    "The attempt start follows the receipt and precedes the failure");
  for (const int attempt : {2, 3}) {
    const std::string prefix = "Crash dump attempt " + std::to_string(attempt);
    Require(FindLogLineStart(log, prefix + " started at ") == std::string_view::npos, "The retry did not start");
    Require(FindLogLineStart(log, prefix + " failed: ") == std::string_view::npos, "The retry did not fail");
  }
  const auto timingStart = failure.rfind(" (started ");
  Require(timingStart != std::string_view::npos, "A failed attempt has a start time");
  const auto timing = failure.substr(timingStart);
  const std::regex attemptTime(
    R"( \(started [0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]{3}, [0-9]+ ms after the crash event, took [0-9]+ ms\)\.)");
  Require(std::regex_match(timing.begin(), timing.end(), attemptTime), "Timed failed attempt");

  constexpr auto stateLine =
    "State after crash dump attempt 1: unhandled-exception signal set; game process exited (exit code 1); threads=0.";
  AssertContains(log, std::string(failure) + "\r\n" + stateLine + "\r\n", "State follows the failed attempt");
  AssertContains(log, "Skipping remaining crash dump retries because the game process already exited;",
    "The exited process did not get another attempt");

  const auto finalFailure = LogLineStartingWith(log, "Crash dump failed: MiniDumpWriteDump failed:");
  CheckFinalFailureTime(finalFailure);
  std::cout << receipt << '\n' << started << '\n' << failure << '\n' << stateLine << '\n' << finalFailure << '\n';
  std::filesystem::remove_all(outBase);
}

void TestRunningProcessDumpRetries()
{
  const auto outBase = MakeTempDir(L"skydiag_crash_dump_retries");
  const auto dumpPath = (outBase / L"blocked.dmp").wstring();
  // The writer cannot open a directory as a dump and retry cleanup cannot remove it while it contains a file.
  WriteAllTextUtf8(std::filesystem::path(dumpPath) / L"keep.txt", "Keep the directory in place for all three attempts.");

  const DiagnosticsChild child;
  const auto proc = MakeAttachedProcessForChild(child.child, nullptr);
  auto cfg = MakeTestConfig();
  cfg.enableWerDumpFallbackHint = false;
  const auto profile = skydiag::helper::ResolveDumpProfile(
    cfg.dumpMode, skydiag::helper::CaptureKind::Crash, cfg.dumpAllModuleCode);
  const auto crashReceivedTick = GetTickCount64();
  std::wstring dumpError;
  skydiag::helper::DumpObjectMemoryStats dumpMemory{};
  Require(!WriteCrashDumpWithRetries(
    proc, outBase, dumpPath, nullptr, 0, profile, false, crashReceivedTick, nullptr, &dumpError, &dumpMemory),
    "The blocked path prevents writing the dump");
  HandleCrashDumpWriteFailure(cfg, proc, outBase, dumpPath, dumpError, {}, crashReceivedTick, nullptr, nullptr);
  Require(WaitForSingleObject(proc.process, 0) == WAIT_TIMEOUT, "The child stayed alive during the dump retries");
  child.Exit(0);

  const std::string log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  const std::regex runningState(
    R"(unhandled-exception signal not available; game process running, memory readable; threads=[1-9][0-9]*\.)");
  std::uint64_t previousStartMs = 0;
  const char* previousStateEnd = log.data();
  for (int attempt = 1; attempt <= 3; ++attempt) {
    const std::string number = std::to_string(attempt);
    const std::string prefix = "Crash dump attempt " + number;
    const std::string statePrefix = "State after crash dump attempt " + number + ": ";
    const auto started = LogLineStartingWith(log, prefix + " started at ");
    const auto failure = LogLineStartingWith(log, prefix + " failed: CreateFileW failed:");
    const auto state = LogLineStartingWith(log, statePrefix);
    Require(previousStateEnd <= started.data() && started.data() < failure.data() && failure.data() < state.data(),
      "Start, failure and state appear in order for each attempt");
    Require(std::regex_match(state.begin() + statePrefix.size(), state.end(), runningState),
      "The live child's executable base is readable and its threads were counted");
    const auto startMs = AttemptStartElapsedMs(started);
    // Leave room for GetTickCount64 granularity and scheduling around the 250 ms backoff.
    Require(attempt == 1 || startMs >= previousStartMs + 200, "Retries are separated by the dump backoff");
    previousStartMs = startMs;
    previousStateEnd = state.data() + state.size();
    std::cout << started << '\n' << failure << '\n' << state << '\n';
  }
  const auto finalFailure = LogLineStartingWith(log, "Crash dump failed: CreateFileW failed:");
  Require(previousStateEnd <= finalFailure.data(), "The final failure follows the last attempt");
  CheckFinalFailureTime(finalFailure);
  std::cout << finalFailure << '\n';
  std::filesystem::remove_all(outBase);
}

}  // namespace

int main(int argc, char* argv[])
{
  try {
    if (argc == 3 && std::string_view(argv[1]) == kChildMode) {
      return RunDiagnosticsChild(std::stoul(argv[2]));
    }
    if (argc == 2 && std::string_view(argv[1]) == "--check-completeness") {
      SKYDIAG_RUN_TEST(TestWrittenCrashDumpCompleteness);
      SKYDIAG_RUN_TEST(TestMalformedDumpThreadLists);
      SKYDIAG_RUN_TEST(TestCompletenessRunsAfterSettlement);
      SKYDIAG_RUN_TEST(TestDumpThreadIdArguments);
      return 0;
    }
    if (argc == 4 && std::string_view(argv[1]) == "--check-dump") {
      if (const auto tid = ParseDumpThreadId(argv[3])) {
        return CheckDumpFile(argv[2], *tid);
      }
      std::fputs("Invalid tid: expected a decimal or 0x-prefixed 32-bit thread ID.\n", stderr);
      return 2;
    }
    SKYDIAG_RUN_TEST(TestTimingText);
    SKYDIAG_RUN_TEST(TestDumpRetryFailureText);
    SKYDIAG_RUN_TEST(TestFailureStateText);
    SKYDIAG_RUN_TEST(TestExitedProcessDumpFailureLog);
    SKYDIAG_RUN_TEST(TestRunningProcessDumpRetries);
  } catch (const std::exception& error) {
    std::fprintf(stderr, "Crash dump diagnostics test failed: %s\n", error.what());
    return 1;
  } catch (...) {
    std::fputs("Crash dump diagnostics test failed with an unexpected exception.\n", stderr);
    return 1;
  }
}
