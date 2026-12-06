#include <Windows.h>

#include <cstdio>
#include <cstdint>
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
#include "SkyrimDiagHandle.h"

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
