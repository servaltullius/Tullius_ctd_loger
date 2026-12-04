#include <Windows.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "CrashCapture.h"
#include "HangCapture.h"
#include "HelperLog.h"
#include "HelperMainInternal.h"
#include "HelperRuntimeTestUtils.h"
#include "WerExitEvent.h"

namespace {

using skydiag::helper::AttachedProcess;
using skydiag::helper::LoadStats;
using skydiag::helper::internal::BuildWerFallbackHintText;
using skydiag::helper::internal::ClearLog;
using skydiag::helper::internal::HandleCrashEventTick;
using skydiag::helper::internal::HandleHangTick;
using skydiag::helper::internal::HandleProcessExitTick;
using skydiag::helper::internal::HelperLoopState;
using skydiag::helper::internal::NoteRecoveredFault;
using skydiag::helper::internal::RunHelperLoop;
using skydiag::helper::internal::SetWerExitEventLineLookupOverrideForTests;
using skydiag::helper::internal::WerFallbackReason;
using namespace skydiag::tests::runtime;

constexpr wchar_t kHintName[] = L"SkyrimDiag_WER_LocalDumps_Hint.txt";

std::uint64_t QpcNow()
{
  LARGE_INTEGER now{};
  QueryPerformanceCounter(&now);
  return static_cast<std::uint64_t>(now.QuadPart);
}

void SetHeartbeatAge(skydiag::SharedHeader& header, std::uint32_t seconds)
{
  // Supply a synthetic frequency so the age does not depend on system uptime.
  header.last_heartbeat_qpc = 1u;
  header.qpc_freq = (QpcNow() - 1u) / seconds;
}

struct ExitedChild
{
  explicit ExitedChild(DWORD exitCode)
  {
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    Require(length > 0u && length < MAX_PATH, "GetModuleFileNameW failed");
    std::wstring command = L"\"" + std::wstring(path) + L"\" --sleep";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    Require(
      CreateProcessW(path, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child.pi),
      "CreateProcessW failed");
    Require(TerminateProcess(child.pi.hProcess, exitCode), "TerminateProcess failed");
    Require(WaitForSingleObject(child.pi.hProcess, 5000) == WAIT_OBJECT_0, "Child did not exit");
  }

  ~ExitedChild()
  {
    CloseHandle(child.pi.hThread);
    CloseHandle(child.pi.hProcess);
  }

  ChildProcess child{};
};

void TestDialogSurvivesHigherLoadingThreshold()
{
  const auto outBase = MakeTempDir(L"hang_dialog_loading");
  auto shared = MakeSharedLayout();
  SetHeartbeatAge(shared->header, 60u);
  shared->header.state_flags = skydiag::kState_Loading;
  AttachedProcess proc{};
  proc.shm = shared.get();
  auto cfg = MakeTestConfig();
  cfg.hangThresholdInGameSec = 10;
  cfg.hangThresholdLoadingSec = 600;
  auto adaptiveThreshold = cfg.hangThresholdLoadingSec;
  LoadStats stats;
  HelperLoopState state{};
  auto& hang = state.hangState;
  hang.modalDialogSeenThisEpisode = true;
  hang.modalDialogHeartbeatQpc = shared->header.last_heartbeat_qpc;
  hang.hangSuppressionState.suppressedHeartbeatQpc = shared->header.last_heartbeat_qpc;
  hang.hangSuppressionState.foregroundResumeQpc = QpcNow();
  hang.hangSuppressedNotForegroundThisEpisode = true;
  hang.hangSuppressedForegroundGraceThisEpisode = true;
  hang.hangSuppressedForegroundResponsiveThisEpisode = true;
  hang.hangSuppressionLiftedForDialogThisEpisode = true;

  const auto hangTick = [&] {
    HandleHangTick(
      cfg, proc, outBase, &stats, outBase / L"loads.json", &adaptiveThreshold, QpcNow(),
      &state.pendingHangViewerDumpPath, &hang);
  };
  hangTick();
  Require(hang.modalDialogSeenThisEpisode, "A higher loading threshold must preserve the dialog sighting");
  Require(
    hang.hangSuppressionState.suppressedHeartbeatQpc == 0u && hang.hangSuppressionState.foregroundResumeQpc == 0u,
    "A higher loading threshold must reset the Alt-Tab suppression state");
  Require(
    !hang.hangSuppressedNotForegroundThisEpisode && !hang.hangSuppressedForegroundGraceThisEpisode &&
      !hang.hangSuppressedForegroundResponsiveThisEpisode && !hang.hangSuppressionLiftedForDialogThisEpisode,
    "A higher loading threshold must clear all suppression flags");
  Require(
    hang.modalDialogHeartbeatQpc == shared->header.last_heartbeat_qpc,
    "The retained dialog must keep its heartbeat");
  hangTick();
  Require(hang.modalDialogSeenThisEpisode, "The unchanged heartbeat must keep the dialog on subsequent ticks");

  shared->header.last_heartbeat_qpc = QpcNow();
  hangTick();
  Require(
    !hang.modalDialogSeenThisEpisode && hang.modalDialogHeartbeatQpc == 0u,
    "An advancing heartbeat must clear the dialog and its heartbeat on recovery");
  std::filesystem::remove_all(outBase);
}

void TestExitHintWriteFailure()
{
  const auto outBase = MakeTempDir(L"abnormal_exit_hint_failure");
  ClearLog(outBase);
  const auto hintPath = outBase / kHintName;
  Require(std::filesystem::create_directory(hintPath), "Create directory at hint path");
  WriteAllTextUtf8(hintPath / L"blocker.txt", "The hint path is occupied");
  const ExitedChild exited(3u);
  const auto proc = MakeAttachedProcessForChild(exited.child, nullptr);
  auto cfg = MakeTestConfig();
  cfg.enableWerDumpFallbackHint = true;
  HelperLoopState state{};
  Require(HandleProcessExitTick(cfg, proc, outBase, &state), "Process exit handled");
  const auto log = ReadAllTextUtf8(outBase / L"SkyrimDiagHelper.log");
  Require(log.find("wrote WER LocalDumps fallback guidance") == std::string::npos, "Exit log must not claim a failed write");
  AssertContains(log, "could not write WER LocalDumps fallback guidance", "Exit log must report the write failure");
  Require(std::filesystem::is_directory(hintPath), "The colliding directory must remain");
  std::filesystem::remove_all(outBase);
}

void TestCrashHintWriteFailure()
{
  enum class HintMode { kWrite, kRemoved, kLocked, kDisabled };
  for (const auto mode : { HintMode::kWrite, HintMode::kRemoved, HintMode::kLocked, HintMode::kDisabled }) {
    const bool expectWrite = mode == HintMode::kWrite || mode == HintMode::kRemoved;
    const bool expectFailure = mode == HintMode::kLocked;
    const auto outBase = MakeTempDir(L"crash_hint_write_failure");
    ClearLog(outBase);
    const auto hintPath = outBase / kHintName;
    constexpr std::string_view oldHint = "A hint from an earlier session";
    WriteAllTextUtf8(hintPath, oldHint);
    HANDLE readLock = nullptr;
    if (expectFailure) {
      readLock = CreateFileW(hintPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
      Require(readLock != INVALID_HANDLE_VALUE, "Lock the existing hint against replacement");
    }

    const ExitedChild exited(1u);
    auto shared = MakeSharedLayout();
    shared->header.state_flags = skydiag::kState_Frozen;
    shared->header.crash_seq = 6u;
    shared->header.crash.exception_code = 0xC0000005u;
    shared->header.crash.exception_addr = 0x7FF7055F9999ull;
    auto proc = MakeAttachedProcessForChild(exited.child, shared.get());
    proc.crashEvent = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    Require(proc.crashEvent != nullptr, "Create crash event");
    auto cfg = MakeTestConfig();
    cfg.enableWerDumpFallbackHint = mode != HintMode::kDisabled;
    HelperLoopState state{};
    // The repeated-fault check observes the process is already gone before the dump.
    for (int i = 0; i < 2; ++i) {
      NoteRecoveredFault(
        &state.crashCaptured.recoveredFaults, shared->header.crash.exception_code, shared->header.crash.exception_addr);
    }
    Require(
      HandleCrashEventTick(
        cfg, proc, outBase, 0, &state.crashCaptured, &state.pendingCrashEtw, &state.pendingCrashAnalysis,
        &state.capturedCrashDumpPath, &state.pendingHangViewerDumpPath, &state.pendingCrashViewerDumpPath),
      "Crash event handled");
    Require(state.crashCaptured.dumpWriteFailedCrashSeq == 6u, "Crash capture recorded the dump failure");
    if (readLock) {
      CloseHandle(readLock);
    }
    const auto hint = ReadAllTextUtf8(hintPath);
    Require((hint != oldHint) == expectWrite, "The dump-failure hint changes only on a successful write");
    if (mode == HintMode::kRemoved) {
      Require(std::filesystem::remove(hintPath), "Remove the successfully written hint before the exit tick");
    }
    Require(HandleProcessExitTick(cfg, proc, outBase, &state), "Crash process exit handled");
    CloseHandle(proc.crashEvent);

    const auto log = ReadAllTextUtf8(outBase / L"SkyrimDiagHelper.log");
    Require(
      (log.find("Wrote WER LocalDumps fallback hint") != std::string::npos) == expectWrite,
      "Crash capture should claim a successful hint write only when written");
    Require(
      (log.find("Could not write WER LocalDumps fallback hint") != std::string::npos) == expectFailure,
      "Crash capture should report a failed hint write only after an attempt");
    Require(
      (log.find("keeping its WER LocalDumps hint") != std::string::npos) == (mode == HintMode::kWrite),
      "The exit may claim to keep the hint only if the write succeeded and the file still exists");
    std::filesystem::remove_all(outBase);
  }
}

void TestAdaptiveLoadingAtExit(bool releasedCrash)
{
  for (const bool shortLoads : { true, false }) {
    const auto outBase = MakeTempDir(releasedCrash ? L"released_adaptive_exit" : L"unrecorded_adaptive_exit");
    ClearLog(outBase);
    auto shared = MakeSharedLayout();
    SetHeartbeatAge(shared->header, 60u);
    shared->header.state_flags = skydiag::kState_Loading;
    const ExitedChild exited(1u);
    auto proc = MakeAttachedProcessForChild(exited.child, shared.get());
    auto cfg = MakeTestConfig();
    cfg.enableAdaptiveLoadingThreshold = true;
    cfg.enableWerDumpFallbackHint = true;
    cfg.hangThresholdLoadingSec = shortLoads ? 600u : 20u;
    cfg.adaptiveLoadingMinSec = 10u;
    cfg.adaptiveLoadingMinExtraSec = 5u;
    cfg.adaptiveLoadingMaxSec = 900u;
    LoadStats stats;
    stats.AddLoadingSampleSeconds(shortLoads ? 10u : 200u);
    auto adaptiveThreshold = stats.SuggestedLoadingThresholdSec(cfg);
    HelperLoopState state{};
    if (releasedCrash) {
      shared->header.crash_seq = 2u;
      shared->header.crash.exception_code = 0xC0000005u;
      state.crashCaptured.releasedCrashSeq = 2u;
      state.crashCaptured.releasedOnBriefHeartbeat = true;
      state.crashCaptured.releasedCrashTick64 = GetTickCount64();
    }
    RunHelperLoop(cfg, proc, outBase, &stats, outBase / L"loads.json", &adaptiveThreshold, QpcNow(), &state);

    if (releasedCrash) {
      Require((state.postExitEvidenceSeq == 2u) == !shortLoads, "Released fault may be reported if the game did not freeze");
    } else {
      Require(FileExists(outBase / kHintName) == !shortLoads, "Hint eligibility must use the adaptive loading threshold");
    }
    std::filesystem::remove_all(outBase);
  }
}

void TestHeldDumpUsesThresholdAtCapture()
{
  const auto outBase = MakeTempDir(L"held_dump_threshold");
  const auto dumpPath = outBase / L"SkyrimDiag_Hang_20261110_120000_001.dmp";
  WriteAllTextUtf8(dumpPath, "held hang dump");
  auto shared = MakeSharedLayout();
  SetHeartbeatAge(shared->header, 60u);
  shared->header.state_flags = skydiag::kState_Loading;
  const ExitedChild exited(0u);
  auto proc = MakeAttachedProcessForChild(exited.child, shared.get());
  auto cfg = MakeTestConfig();
  cfg.enableAdaptiveLoadingThreshold = true;
  cfg.keepSlowShutdownHangDumps = false;
  cfg.adaptiveLoadingMinSec = 10u;
  cfg.adaptiveLoadingMinExtraSec = 5u;
  LoadStats stats;
  stats.AddLoadingSampleSeconds(10u);
  auto adaptiveThreshold = stats.SuggestedLoadingThresholdSec(cfg);
  HelperLoopState state{};
  state.hangState.hangCapturedThisEpisode = true;
  state.hangState.captureMayBeSlowShutdownThisEpisode = true;
  state.hangState.captureThresholdSecThisEpisode = 120u;
  state.hangState.heldDump.dumpPath = dumpPath.wstring();
  RunHelperLoop(cfg, proc, outBase, &stats, outBase / L"loads.json", &adaptiveThreshold, QpcNow(), &state);
  Require(!state.slowShutdownAtExit && FileExists(dumpPath), "Slow shutdown must still use the threshold at capture");
  std::filesystem::remove_all(outBase);
}

void TestExitCodeThreeOmitsCrashLoggerGuidance()
{
  for (const bool closing : { false, true }) {
    const auto outBase = MakeTempDir(L"code_three");
    ClearLog(outBase);
    const ExitedChild exited(3u);
    const auto proc = MakeAttachedProcessForChild(exited.child, nullptr);
    auto cfg = MakeTestConfig();
    cfg.enableWerDumpFallbackHint = true;
    HelperLoopState state{};
    state.hangState.hangSkippedAsClosingThisEpisode = closing;
    state.hangState.hangCapturedThisEpisode = !closing;
    Require(HandleProcessExitTick(cfg, proc, outBase, &state), "Exit code 3 handled");
    const auto log = ReadAllTextUtf8(outBase / L"SkyrimDiagHelper.log");
    Require(log.find("Crash Logger") == std::string::npos, "Exit code 3 must not suggest a Crash Logger log");
    AssertContains(log, "No WER LocalDumps hint", "Exit log should still explain why no hint was written");
    Require(!FileExists(outBase / kHintName), "Exit classification must still skip the hint for a stalled game");
    std::filesystem::remove_all(outBase);
  }
}

void TestThreadDumpWindowExitGuidance()
{
  for (const DWORD exitCode : { 1u, 3u }) {
    const auto outBase = MakeTempDir(L"thread_dump_exit_guidance");
    ClearLog(outBase);
    const ExitedChild exited(exitCode);
    auto shared = MakeSharedLayout();
    shared->header.last_heartbeat_qpc = QpcNow();
    shared->header.crash_seq = 2u;
    shared->header.crash.exception_code = 0xE06D7363u;
    const auto proc = MakeAttachedProcessForChild(exited.child, shared.get());
    const auto cfg = MakeTestConfig();
    HelperLoopState state{};
    state.crashCaptured.releasedCrashSeq = 2u;
    state.crashCaptured.releasedOnBriefHeartbeat = true;
    state.crashCaptured.releasedInThreadDumpWindow = true;
    state.crashCaptured.releasedCrashTick64 = GetTickCount64();
    Require(HandleProcessExitTick(cfg, proc, outBase, &state), "Thread-dump window exit handled");
    const auto log = ReadAllTextUtf8(outBase / L"SkyrimDiagHelper.log");
    AssertContains(log, "but no Crash Logger crash log (crash-*.log) written since was found", "Missing crash evidence is logged");
    Require(state.postExitEvidenceSeq == 0u, "An exit without a matching crash log must still skip the released record");
    Require(
      (log.find("If the game crashed instead, Crash Logger's crash-*.log from this time has the details.") !=
       std::string::npos) == (exitCode == 1u),
      "Only code 1 should prompt users to look for a Crash Logger crash log");
    std::filesystem::remove_all(outBase);
  }
}

void TestWerHintExplainsExitCode()
{
  struct HintCase
  {
    DWORD exitCode;
    std::string_view expected;
    std::string_view nextStep;
    bool suggestsIntentionalExit = false;
  };
  constexpr HintCase cases[] = {
    { 0xC0000409u, "Windows error status", "fail-fast crash" },
    { 0xCFFFFFFFu, "Windows closed the game because it was not responding", "the plugin's own log first" },
    { 0xFFFFFFFFu, "PowerShell Stop-Process or .NET Process.Kill", "Code in the game can also exit with -1" },
    { 3u, "the game was ended on purpose", "If you ended the game yourself, you can ignore this file", true },
    { skydiag::kStatusControlCExit, "the game was ended on purpose", "If you ended the game yourself, you can ignore this file", true },
    { skydiag::kStatusBreakpoint, "usually means the game crashed on an unhandled breakpoint", "can capture the next one" },
  };
  for (const auto& test : cases) {
    const auto hint = BuildWerFallbackHintText(WerFallbackReason::kAbnormalExitWithoutCrash, test.exitCode);
    Require(hint.find(test.expected) != std::string::npos, test.expected);
    Require(hint.find(test.nextStep) != std::string::npos, test.nextStep);
    Require(
      (hint.find("ended on purpose") != std::string::npos) == test.suggestsIntentionalExit,
      "Only the generic hint should suggest the game was ended on purpose");
    AssertContains(hint, "This is not a failed capture.", "The hint explains why there is no dump");
    AssertContains(hint, "LocalDumps\\SkyrimSE.exe", "The hint keeps the registry path");
  }
}

}  // namespace

int main(int argc, char* argv[])
{
  Require(argc == 2, "Pass a test case name");
  const std::string_view name(argv[1]);
  if (name == "--sleep") {
    Sleep(30000);
    return 0;
  }
  SetWerExitEventLineLookupOverrideForTests(
    [](HANDLE, std::uint32_t, std::uint32_t) -> std::optional<std::wstring> { return std::nullopt; });
  const struct {
    std::string_view name;
    void (*run)();
  } tests[] = {
    { "hang_dialog", TestDialogSurvivesHigherLoadingThreshold },
    { "exit_hint_write_failure", TestExitHintWriteFailure },
    { "crash_hint_write_failure", TestCrashHintWriteFailure },
    { "adaptive_loading", [] { TestAdaptiveLoadingAtExit(false); } },
    { "adaptive_released_crash", [] { TestAdaptiveLoadingAtExit(true); } },
    { "held_dump_threshold", TestHeldDumpUsesThresholdAtCapture },
    { "exit_code_three", [] {
        TestExitCodeThreeOmitsCrashLoggerGuidance();
        TestThreadDumpWindowExitGuidance();
      } },
    { "hint_text", TestWerHintExplainsExitCode },
  };
  for (const auto& test : tests) {
    if (test.name == name) {
      RunTest(argv[1], test.run);
      return 0;
    }
  }
  Require(false, "Unknown test case");
  return 1;
}
