#include <cassert>
#include <filesystem>
#include <string>
#include <utility>

#include "SkyrimDiag/CrashHandler.h"
#include "SkyrimDiag/PluginRegistration.h"
#include "SkyrimDiag/CrashHookConfig.h"
#include "SkyrimDiag/CrashLoggerSkipLog.h"
#include "SkyrimDiagCrashLoggerDumpFault.h"
#include "SkyrimDiagHelperProgress.h"
#ifdef _WIN32
#include "SkyrimDiagThreadActivity.h"
#endif
#include "SourceGuardTestUtils.h"

using skydiag::tests::source_guard::AssertContains;
using skydiag::tests::source_guard::AssertOrdered;
using skydiag::tests::source_guard::ExtractFunctionBody;
using skydiag::tests::source_guard::ReadAllText;
using skydiag::tests::source_guard::ReadSplitAwareText;

void TestCrashLoggerReservedStackMargin()
{
  using skydiag::plugin::HasRoomForCrashLoggerProbe;
  constexpr std::uintptr_t low = 0x10000u;
  constexpr std::uintptr_t defaultReserve = 0x4400u;
  static_assert(!HasRoomForCrashLoggerProbe(low - 1u, low, 0));
  static_assert(!HasRoomForCrashLoggerProbe(low + defaultReserve - 1u, low, 0));
  static_assert(HasRoomForCrashLoggerProbe(low + defaultReserve, low, 0));
  static_assert(!HasRoomForCrashLoggerProbe(low + defaultReserve, 0, 0));
  constexpr std::uint32_t largerGuarantee = 0x8000u;
  static_assert(!HasRoomForCrashLoggerProbe(low + 0x9fffu, low, largerGuarantee));
  static_assert(HasRoomForCrashLoggerProbe(low + 0xa000u, low, largerGuarantee));
}

void TestRegistrationOutcomes()
{
  using namespace skydiag::plugin;
  struct FakeMessaging {
    int calls = 0;
    bool enabled = false;
    bool RegisterListener(void (*)()) { ++calls; return enabled; }
  } api;
  void (*listener)() = [] {};
  assert(RegisterMessaging(static_cast<FakeMessaging*>(nullptr), listener) == MessagingStatus::NoInterface);
  assert(RegisterMessaging(&api, listener) == MessagingStatus::Rejected && api.calls == 1);
  api.enabled = true;
  assert(RegisterMessaging(&api, listener) == MessagingStatus::Registered && api.calls == 2);
  DataLoadedGate gate;
  assert(gate.Enter());
  assert(!gate.Enter());
}

void TestProgressReporting()
{
  using namespace skydiag::progress;
  using Event = Monitor::Event;
  Monitor monitor;
  assert(monitor.Observe(100000, {}) == Event::None);
  for (const auto stage : {Stage::Starting, Stage::Monitoring, Stage::Dump, Stage::Trace,
                           Stage::Shutdown, Stage::GrassCache}) {
    const auto limit = TimeoutMs(stage) + 100;
    const Sample sample{stage, 100};
    assert(monitor.Observe(limit - 1, sample) == Event::None);
    assert(monitor.Observe(limit, sample) == Event::None);
    assert(monitor.Observe(limit + 2000, sample) == Event::Delayed);
    assert(monitor.Observe(limit + 5000, sample) == Event::None);
    assert(monitor.Observe(limit + 5001, {stage, limit + 5000}) == Event::Recovered);
  }
  static_assert(TimeoutMs(Stage::Dump) > TimeoutMs(Stage::Monitoring));
  static_assert(TimeoutMs(Stage::Trace) > TimeoutMs(Stage::Monitoring));
#ifdef _WIN32
  const auto pid = GetCurrentProcessId();
  assert(skydiag::ThreadCpu100ns(pid, GetCurrentThreadId()).has_value());
  assert(!skydiag::ThreadCpu100ns(pid + 1, GetCurrentThreadId()));
  assert(!skydiag::ThreadCpu100ns(pid, 0));
  const auto name = skydiag::protocol::MakeKernelName(pid, kSuffix);
  {
    Publisher reporting(pid);
    assert(reporting.Available() && Read(name.c_str()).stage == Stage::Starting);
    Publish(Stage::Monitoring);
    {
      const ScopedStage dump(Stage::Dump);
      assert(Read(name.c_str()).stage == Stage::Dump);
      {
        const ScopedStage trace(Stage::Trace);
        assert(Read(name.c_str()).stage == Stage::Trace);
      }
      assert(Read(name.c_str()).stage == Stage::Dump);
    }
    assert(Read(name.c_str()).stage == Stage::Monitoring);
    Publish(Stage::Shutdown);
    assert(Read(name.c_str()).stage == Stage::Shutdown);
  }
  assert(Read(name.c_str()).stage == Stage::Unknown);
#endif
}

int main()
{
  TestRegistrationOutcomes();
  TestProgressReporting();
  TestCrashLoggerReservedStackMargin();
  {
    using skydiag::plugin::CrashLoggerSkipLog;
    CrashLoggerSkipLog skips;
    const auto first = skips.Note(0);
    assert(first == 1);
    for (std::uint64_t tick = 1; tick <= 500; ++tick) {
      assert(skips.Note(tick) == 0);
    }
    assert(skips.Note(CrashLoggerSkipLog::kIntervalMs - 1) == 0);
    const auto second = skips.Note(CrashLoggerSkipLog::kIntervalMs);
    assert(first + second == 503);
    assert(skips.Note(CrashLoggerSkipLog::kIntervalMs + 1) == 0);
    assert(skips.Note(2 * CrashLoggerSkipLog::kIntervalMs) == 2);
  }

  using skydiag::crashlogger_dump_fault::IsProbe;
  constexpr auto kRaised = skydiag::crashlogger_dump_fault::kSoftwareOrigin;
  static_assert(IsProbe(0xC0000005u, kRaised, true, true));
  static_assert(IsProbe(skydiag::kStatusCppException, kRaised | 1u, true, true));
  static_assert(!IsProbe(0xC0000005u, 0u, true, true));
  static_assert(!IsProbe(0xC0000005u, kRaised, false, true));
  static_assert(!IsProbe(0xC0000005u, kRaised, true, false));
  static_assert(!IsProbe(0xC000001Du, kRaised, true, true));
  using skydiag::plugin::CrashHandlerModuleRange;
  using skydiag::plugin::IsInCrashLoggerModule;

  // CrashHookMode in SkyrimDiag.ini: only 0, 1 and 2 are modes, a typo is the
  // default 1 (never off or mode 2), and mode 2 needs its consent setting = 1.
  {
    using skydiag::plugin::ResolveCrashHookMode;
    constexpr auto mode = [](std::wstring_view m, std::wstring_view c) { return ResolveCrashHookMode(m, c).mode; };
    static_assert(mode(L"", L"") == 1u && !ResolveCrashHookMode(L"", L"").invalid_value);
    static_assert(mode(L"1", L"") == 1u && mode(L" 0 ", L"") == 0u && mode(L"0 ; off", L"") == 0u);
    static_assert(mode(L"2", L"1") == 2u && mode(L"2", L"1 ; I know") == 2u);
    static_assert(mode(L"2", L"") == 1u && ResolveCrashHookMode(L"2", L"").mode2_refused);
    static_assert(mode(L"2", L"2") == 1u && mode(L"2", L"yes") == 1u && mode(L"2", L"0") == 1u);
    static_assert(mode(L"3", L"1") == 1u && ResolveCrashHookMode(L"3", L"1").invalid_value);
    static_assert(mode(L"99", L"1") == 1u && mode(L"-1", L"") == 1u);
    static_assert(mode(L"abc", L"") == 1u && ResolveCrashHookMode(L"abc", L"").invalid_value);
    static_assert(mode(L"1x", L"") == 1u && mode(L"2 3", L"1") == 1u);
  }

  constexpr CrashHandlerModuleRange crashLoggerRange{0x1000u, 0x2000u};
  constexpr CrashHandlerModuleRange crashLoggerSseRange{0x3000u, 0x4000u};
  static_assert(IsInCrashLoggerModule(0x1800u, crashLoggerRange, crashLoggerSseRange));
  static_assert(IsInCrashLoggerModule(0x3800u, crashLoggerRange, crashLoggerSseRange));
  static_assert(!IsInCrashLoggerModule(0x2000u, crashLoggerRange, crashLoggerSseRange));
  static_assert(!IsInCrashLoggerModule(0x5000u, crashLoggerRange, crashLoggerSseRange));

  // An unhandled assert breakpoint or C++ throw is reported by CrashLogger,
  // whose own probe faults must not become the recorded crash.
  using skydiag::plugin::kCrashHandlerBreakpointCode;
  using skydiag::plugin::kCrashHandlerCppExceptionCode;
  using skydiag::plugin::ShouldKeepUnrecordedException;
  using skydiag::plugin::ClassifyCrashLoggerFault;
  using skydiag::plugin::CrashLoggerFaultAction;
  using skydiag::plugin::ShouldReplaceKeptException;
  static_assert(ShouldKeepUnrecordedException(
    kCrashHandlerBreakpointCode, 1u, 0u, crashLoggerRange, crashLoggerSseRange));
  static_assert(ShouldKeepUnrecordedException(
    kCrashHandlerCppExceptionCode, 4u, 0x9000u, crashLoggerRange, crashLoggerSseRange));
  static_assert(!ShouldKeepUnrecordedException(
    kCrashHandlerCppExceptionCode, 4u, 0x1000u, crashLoggerRange, crashLoggerSseRange));
  static_assert(!ShouldKeepUnrecordedException(
    0x406D1388u, 0u, 0u, crashLoggerRange, crashLoggerSseRange));
  static_assert(!ShouldKeepUnrecordedException(
    0xC0000005u, 2u, 0u, crashLoggerRange, crashLoggerSseRange));

  static_assert(ShouldReplaceKeptException(
    false, false, false, false, 0u, kCrashHandlerCppExceptionCode));
  static_assert(!ShouldReplaceKeptException(
    true, true, true, true, kCrashHandlerBreakpointCode, kCrashHandlerCppExceptionCode));
  static_assert(ShouldReplaceKeptException(
    true, true, true, false, kCrashHandlerBreakpointCode, kCrashHandlerCppExceptionCode),
    "a breakpoint that was handled gives way to a later throw");
  static_assert(ShouldReplaceKeptException(
    true, true, true, true, kCrashHandlerBreakpointCode, kCrashHandlerBreakpointCode));
  static_assert(ShouldReplaceKeptException(
    true, true, true, true, kCrashHandlerCppExceptionCode, kCrashHandlerBreakpointCode));
  static_assert(ShouldReplaceKeptException(
    true, false, true, true, kCrashHandlerBreakpointCode, kCrashHandlerCppExceptionCode));
  static_assert(ShouldReplaceKeptException(
    true, true, false, true, kCrashHandlerBreakpointCode, kCrashHandlerCppExceptionCode));

  // One kept-exception slot per thread: a caught throw on another thread
  // does not take the slot of the one CrashLogger is reporting (review #5).
  using skydiag::plugin::KeptExceptionSlotView;
  using skydiag::plugin::SelectKeptExceptionSlot;
  constexpr std::uint64_t kAge = 600;
  constexpr KeptExceptionSlotView kSlots[3] = { { 11u, 900u }, { 0u, 0u }, { 33u, 950u } };
  static_assert(SelectKeptExceptionSlot(kSlots, 3, 33u, 1000u, kAge) == 2u, "a thread reuses its own slot");
  static_assert(SelectKeptExceptionSlot(kSlots, 3, 44u, 1000u, kAge) == 1u, "another thread takes a free slot");
  constexpr KeptExceptionSlotView kFull[3] = { { 11u, 900u }, { 22u, 100u }, { 33u, 950u } };
  static_assert(SelectKeptExceptionSlot(kFull, 3, 44u, 1000u, kAge) == 1u, "or a stale one");
  constexpr KeptExceptionSlotView kBusy[3] = { { 11u, 900u }, { 22u, 800u }, { 33u, 950u } };
  static_assert(SelectKeptExceptionSlot(kBusy, 3, 44u, 1000u, kAge) == 1u, "or the oldest");

  static_assert(ClassifyCrashLoggerFault(
    false, 0x1800u, crashLoggerRange, crashLoggerSseRange, true, true, true) ==
    CrashLoggerFaultAction::kRecordKeptException);
  static_assert(ClassifyCrashLoggerFault(
    false, 0x3800u, crashLoggerRange, crashLoggerSseRange, true, true, true) ==
    CrashLoggerFaultAction::kRecordKeptException);
  static_assert(ClassifyCrashLoggerFault(
    false, 0x5000u, crashLoggerRange, crashLoggerSseRange, true, true, true) ==
    CrashLoggerFaultAction::kNotInCrashLogger);
  // Already frozen, nothing kept, kept on another thread, or kept too long
  // ago: CrashLogger's own probe is ignored. The "nothing kept" case is the
  // CrashLogger 1.25 thread-dump hotkey seen in the field (v0.2.59-rc4).
  static_assert(ClassifyCrashLoggerFault(
    true, 0x1800u, crashLoggerRange, crashLoggerSseRange, true, true, true) ==
    CrashLoggerFaultAction::kIgnore);
  static_assert(ClassifyCrashLoggerFault(
    false, 0x1800u, crashLoggerRange, crashLoggerSseRange, false, true, true) ==
    CrashLoggerFaultAction::kIgnore);
  static_assert(ClassifyCrashLoggerFault(
    false, 0x1800u, crashLoggerRange, crashLoggerSseRange, true, false, true) ==
    CrashLoggerFaultAction::kIgnore);
  static_assert(ClassifyCrashLoggerFault(
    false, 0x1800u, crashLoggerRange, crashLoggerSseRange, true, true, false) ==
    CrashLoggerFaultAction::kIgnore);

  // ADR-0032: the top-level filter says "not handled" only about the
  // exception the crash record is of.
  using skydiag::plugin::IsCrashRecordOfException;
  static_assert(IsCrashRecordOfException(true, 6u, 6u, 77u, 0xC0000005u, 0x1234u, 77u, 0xC0000005u, 0x1234u));
  static_assert(
    !IsCrashRecordOfException(false, 6u, 6u, 77u, 0xC0000005u, 0x1234u, 77u, 0xC0000005u, 0x1234u),
    "an incident the helper already let go of is not this exception's");
  static_assert(
    !IsCrashRecordOfException(true, 0u, 0u, 77u, 0xC0000005u, 0x1234u, 77u, 0xC0000005u, 0x1234u),
    "no record was published yet");
  static_assert(
    !IsCrashRecordOfException(true, 5u, 5u, 77u, 0xC0000005u, 0x1234u, 77u, 0xC0000005u, 0x1234u),
    "an odd sequence is a record being written");
  static_assert(
    !IsCrashRecordOfException(true, 4u, 6u, 77u, 0xC0000005u, 0x1234u, 77u, 0xC0000005u, 0x1234u),
    "the record changed while it was read");
  static_assert(
    !IsCrashRecordOfException(true, 6u, 6u, 78u, 0xC0000005u, 0x1234u, 77u, 0xC0000005u, 0x1234u),
    "another thread's exception holds the incident (ADR-0017)");
  static_assert(!IsCrashRecordOfException(true, 6u, 6u, 77u, 0xC0000005u, 0x1234u, 77u, 0xE06D7363u, 0x1234u));
  static_assert(!IsCrashRecordOfException(true, 6u, 6u, 77u, 0xC0000005u, 0x1234u, 77u, 0xC0000005u, 0x5678u));

  // ADR-0032: one answer per thread from the top-level filter.
  using skydiag::plugin::ClassifyTopLevelFilterEntry;
  using skydiag::plugin::TopLevelFilterEntry;
  constexpr auto classifyEntry = [](const std::uint32_t* slots, std::size_t count, std::uint32_t tid) constexpr {
    std::size_t slot = count;
    const auto entry = ClassifyTopLevelFilterEntry(slots, count, tid, &slot);
    return std::pair{ entry, slot };
  };
  constexpr std::uint32_t kNoThreads[3] = { 0u, 0u, 0u };
  static_assert(classifyEntry(kNoThreads, 3, 77u) == std::pair{ TopLevelFilterEntry::kEntered, std::size_t{ 0 } });
  constexpr std::uint32_t kOneInside[3] = { 55u, 0u, 0u };
  static_assert(
    classifyEntry(kOneInside, 3, 77u) == std::pair{ TopLevelFilterEntry::kEntered, std::size_t{ 1 } },
    "another crashing thread takes the next free slot");
  static_assert(
    classifyEntry(kOneInside, 3, 55u).first == TopLevelFilterEntry::kReentered,
    "a filter under ours that calls ours again is not answered twice");
  constexpr std::uint32_t kFullOfOthers[3] = { 55u, 66u, 88u };
  static_assert(classifyEntry(kFullOfOthers, 3, 77u).first == TopLevelFilterEntry::kNoSlot);
  constexpr std::uint32_t kOwnAfterFree[3] = { 0u, 77u, 0u };
  static_assert(
    classifyEntry(kOwnAfterFree, 3, 77u) == std::pair{ TopLevelFilterEntry::kReentered, std::size_t{ 1 } },
    "a free slot before the thread's own does not hide the re-entry, and the thread gets its own slot back");

  // ADR-0032: which filter the plugin's filter calls. First the one it last
  // displaced; called again from inside (that filter had kept ours as its
  // previous), the one that was there when the plugin loaded; then none.
  using skydiag::plugin::SelectFilterUnderOurs;
  static_assert(SelectFilterUnderOurs(0xB000u, 0xA000u, 0u) == 0xB000u);
  static_assert(
    SelectFilterUnderOurs(0xB000u, 0xA000u, 1u) == 0xA000u,
    "the filter present at install must not drop out of the chain when the slot was taken back");
  static_assert(SelectFilterUnderOurs(0xB000u, 0xA000u, 2u) == 0u, "a further call ends the chain");
  static_assert(
    SelectFilterUnderOurs(0xA000u, 0xA000u, 1u) == 0u,
    "a filter that calls the top-level filter itself is not called twice");
  static_assert(SelectFilterUnderOurs(0u, 0u, 0u) == 0u);

  // ADR-0032: the threads whose fatal-code exception could not be recorded.
  using skydiag::plugin::SelectUnrecordedFaultThreadSlot;
  constexpr std::uint32_t kNotedThreads[3] = { 55u, 0u, 66u };
  static_assert(SelectUnrecordedFaultThreadSlot(kNotedThreads, 3, 66u, 7u) == 2u, "a thread keeps its slot");
  static_assert(SelectUnrecordedFaultThreadSlot(kNotedThreads, 3, 77u, 7u) == 1u, "else the first free one");
  constexpr std::uint32_t kAllNoted[3] = { 55u, 44u, 66u };
  static_assert(SelectUnrecordedFaultThreadSlot(kAllNoted, 3, 77u, 7u) == 1u, "else the fallback, inside the table");

  // ADR-0037: the stack-overflow front guard hold cap is clamped at 5,000 ms.
  using skydiag::plugin::ComputeStackOverflowGuardHoldMs;
  using skydiag::plugin::kMaxStackOverflowGuardHoldMs;
  using skydiag::plugin::kMaxUnhandledCrashHoldMs;
  static_assert(kMaxStackOverflowGuardHoldMs == 5000u);
  static_assert(ComputeStackOverflowGuardHoldMs(0u) == 0u);
  static_assert(ComputeStackOverflowGuardHoldMs(400u) == 400u);
  static_assert(ComputeStackOverflowGuardHoldMs(5000u) == 5000u);
  static_assert(ComputeStackOverflowGuardHoldMs(15000u) == 5000u);
  static_assert(ComputeStackOverflowGuardHoldMs(kMaxUnhandledCrashHoldMs) == 5000u);

  // ADR-0045: a caller frame counts toward Crash Logger's own thread only
  // when it is outer than the exception and within 4 KiB of the stack base.
  using skydiag::plugin::IsCrashLoggerThreadOuterFrame;
  using skydiag::plugin::kCrashLoggerThreadOuterScanBytes;
  static_assert(IsCrashLoggerThreadOuterFrame(0x3FB10u, 0x30000u, 0x40000u, kCrashLoggerThreadOuterScanBytes),
    "a frame 0x4F0 below the base, as Crash Logger's pool callback in the field dump");
  static_assert(IsCrashLoggerThreadOuterFrame(0x3F000u, 0x30000u, 0x40000u, kCrashLoggerThreadOuterScanBytes),
    "exactly 4 KiB below the base");
  static_assert(!IsCrashLoggerThreadOuterFrame(0x3EFF8u, 0x30000u, 0x40000u, kCrashLoggerThreadOuterScanBytes),
    "deeper than 4 KiB");
  static_assert(!IsCrashLoggerThreadOuterFrame(0x3FB10u, 0x3FB10u, 0x40000u, kCrashLoggerThreadOuterScanBytes),
    "not outer than the exception");
  static_assert(!IsCrashLoggerThreadOuterFrame(0x3FB10u, 0x3FC00u, 0x40000u, kCrashLoggerThreadOuterScanBytes),
    "a handler frame inside the exception");
  static_assert(!IsCrashLoggerThreadOuterFrame(0x40000u, 0x30000u, 0x40000u, kCrashLoggerThreadOuterScanBytes),
    "past the stack base");

  // A fault outside CrashLogger is checked for CrashLogger frames only between
  // it and the kept exception's dispatch CONTEXT, on this thread's stack.
  using skydiag::plugin::SelectCrashLoggerStackScanWindow;
  constexpr std::uintptr_t kStackLow = 0x10000u;
  constexpr std::uintptr_t kStackHigh = 0x40000u;
  constexpr std::uintptr_t kScanMax = 0x10000u;
  constexpr auto kNested = SelectCrashLoggerStackScanWindow(0x20004u, 0x22000u, kStackLow, kStackHigh, kScanMax);
  static_assert(kNested.begin == 0x20008u && kNested.end == 0x22000u, "aligned window from the fault up");
  constexpr auto kDeep = SelectCrashLoggerStackScanWindow(0x20000u, 0x3F000u, kStackLow, kStackHigh, kScanMax);
  static_assert(kDeep.begin == 0x20000u && kDeep.end == 0x30000u, "bounded scan");
  static_assert(
    SelectCrashLoggerStackScanWindow(0x22000u, 0x20000u, kStackLow, kStackHigh, kScanMax).begin == 0u,
    "a fault above the kept exception is not nested in its dispatch");
  static_assert(
    SelectCrashLoggerStackScanWindow(0x8000u, 0x22000u, kStackLow, kStackHigh, kScanMax).begin == 0u,
    "a stack pointer below the thread's stack is not scanned");
  static_assert(
    SelectCrashLoggerStackScanWindow(0x20000u, 0x48000u, kStackLow, kStackHigh, kScanMax).begin == 0u,
    "a kept exception from another stack is not scanned");
  static_assert(
    SelectCrashLoggerStackScanWindow(0x20000u, 0u, kStackLow, kStackHigh, kScanMax).begin == 0u,
    "no window without a kept exception");

  const std::filesystem::path repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const auto heartbeatPath = repoRoot / "plugin" / "src" / "Heartbeat.cpp";
  const auto resourceHooksPath = repoRoot / "plugin" / "src" / "ResourceHooks.cpp";
  const auto pluginMainPath = repoRoot / "plugin" / "src" / "PluginMain.cpp";
  const auto sharedMemoryPath = repoRoot / "plugin" / "src" / "SharedMemory.cpp";
  const auto crashHandlerPath = repoRoot / "plugin" / "src" / "CrashHandler.cpp";
  const auto sharedProtocolPath = repoRoot / "shared" / "SkyrimDiagShared.h";
  const auto eventSinksPath = repoRoot / "plugin" / "src" / "EventSinks.cpp";
  const auto closeRequestHooksPath = repoRoot / "plugin" / "src" / "CloseRequestHooks.cpp";

  assert(std::filesystem::exists(heartbeatPath) && "plugin/src/Heartbeat.cpp not found");
  assert(std::filesystem::exists(resourceHooksPath) && "plugin/src/ResourceHooks.cpp not found");
  assert(std::filesystem::exists(pluginMainPath) && "plugin/src/PluginMain.cpp not found");
  assert(std::filesystem::exists(sharedMemoryPath) && "plugin/src/SharedMemory.cpp not found");
  assert(std::filesystem::exists(crashHandlerPath) && "plugin/src/CrashHandler.cpp not found");
  assert(std::filesystem::exists(sharedProtocolPath) && "shared/SkyrimDiagShared.h not found");
  assert(std::filesystem::exists(eventSinksPath) && "plugin/src/EventSinks.cpp not found");
  assert(std::filesystem::exists(closeRequestHooksPath) && "plugin/src/CloseRequestHooks.cpp not found");

  const std::string heartbeat = ReadAllText(heartbeatPath);
  const std::string resourceHooks = ReadAllText(resourceHooksPath);
  const std::string pluginMain = ReadSplitAwareText(pluginMainPath);
  {
    const std::string loadConfigBody = ExtractFunctionBody(pluginMain, "PluginConfig LoadConfig()");
    AssertContains(loadConfigBody, "skydiag::plugin::ResolveCrashHookMode(modeText, consentText)",
      "CrashHookMode must go through ResolveCrashHookMode.");
    assert(loadConfigBody.find("GetPrivateProfileIntW(L\"SkyrimDiag\", L\"CrashHookMode\"") == std::string::npos &&
           "GetPrivateProfileIntW reads a typo in CrashHookMode as 0 (the crash hook off).");
  }
  const std::string sharedMemory = ReadAllText(sharedMemoryPath);
  const std::string crashHandler = ReadAllText(crashHandlerPath);
  const std::string sharedProtocol = ReadAllText(sharedProtocolPath);
  const std::string eventSinks = ReadAllText(eventSinksPath);
  const std::string closeRequestHooks = ReadAllText(closeRequestHooksPath);

  const std::string queueHeartbeatTaskBody = ExtractFunctionBody(heartbeat, "void QueueHeartbeatTask() noexcept");
  AssertContains(
    queueHeartbeatTaskBody,
    "g_taskPending.compare_exchange_strong",
    "Heartbeat scheduler must gate task queueing with pending compare-exchange.");

  AssertContains(
    queueHeartbeatTaskBody,
    "ti->AddUITask",
    "Heartbeat scheduler must enqueue UI-thread heartbeat task.");

  AssertContains(
    queueHeartbeatTaskBody,
    "catch (...)",
    "Heartbeat scheduler must catch enqueue failures to avoid scheduler deadlock.");

  AssertContains(
    queueHeartbeatTaskBody,
    "g_taskPending.store(false);",
    "Heartbeat scheduler must clear pending flag if task enqueue throws.");

  AssertOrdered(
    queueHeartbeatTaskBody,
    "g_taskPending.compare_exchange_strong",
    "ti->AddUITask",
    "Heartbeat scheduler must check/set pending state before queueing UI task.");

  AssertContains(
    heartbeat,
    "kLifecyclePollIntervalMs = 1000",
    "Lifecycle module/thread enumeration must use a slower cadence than the heartbeat.");
  const std::string schedulerLoopBody = ExtractFunctionBody(heartbeat, "void SchedulerLoop(");
  AssertContains(
    schedulerLoopBody,
    "catch (...)",
    "Optional lifecycle polling failures must not terminate the heartbeat scheduler.");

  const std::string looseFileOpenHookBody = ExtractFunctionBody(resourceHooks, "ErrorCode LooseFileDoOpen_Hook(");
  AssertContains(
    looseFileOpenHookBody,
    "IsInterestingResourceName",
    "Resource hook must pre-filter filename extensions before full path assembly.");

  AssertContains(
    looseFileOpenHookBody,
    "NoteResourceOpen(",
    "Resource hook must record interesting resource opens.");

  AssertOrdered(
    looseFileOpenHookBody,
    "if (!IsInterestingResourceName(fileName))",
    "char buf[512]{};",
    "Resource hook must filter before path assembly for hot-path performance.");

  // v0.2.62/v0.2.63 crashed 1.5.97 at startup reading the names at the AE
  // offset, and on AE every release hooked VTABLE[0] slot 1, which there is
  // the next vtable's RTTI pointer. The layout is the running game's, and the
  // vtable is checked by RTTI before it is patched.
  AssertContains(
    looseFileOpenHookBody,
    "NamesOf(self)",
    "Resource hook must read the stream names through the runtime-aware NamesOf.");
  const std::string installBody = ExtractFunctionBody(resourceHooks, "bool InstallResourceHooks(");
  AssertContains(installBody, "REL::Module::IsAE() ? kLayoutAE : kLayoutSE",
    "Resource hook must pick the SE or AE layout at run time.");
  AssertContains(installBody, "VTABLE_BSResource____LooseFileStream[g_layout.vtableIndex]",
    "Resource hook must patch the Stream subobject's vtable of the running layout.");
  AssertOrdered(installBody, "IsLooseFileStreamVtable(", "write_vfunc(",
    "Resource hook must verify the vtable by RTTI before patching it.");
  AssertContains(resourceHooks, "constexpr LooseFileStreamLayout kLayoutAE{ 1, 0x30, 0x08 };",
    "AE: Stream at 0x30 (VTABLE[1]), names at 0x08 (1.6.1170 and 1.7.104 RTTI and DoOpen).");
  AssertContains(resourceHooks, "constexpr LooseFileStreamLayout kLayoutSE{ 0, 0x00, 0x10 };",
    "SE: Stream at 0 (VTABLE[0]), names at 0x10.");
  assert(looseFileOpenHookBody.find("self->fileName") == std::string::npos &&
         looseFileOpenHookBody.find("self->prefix") == std::string::npos &&
         looseFileOpenHookBody.find("self->dirName") == std::string::npos &&
         "Resource hook must not read LooseFileStream members at their compile-time (AE) offsets.");

  const std::string onDataLoadedBody = ExtractFunctionBody(pluginMain, "void OnDataLoaded(");
  AssertOrdered(onDataLoadedBody, "gate.Enter()", "RegisterEventSinks(", "one registration per process");
  AssertContains(onDataLoadedBody, "SetSessionFlag(skydiag::kState_MenuSinkUnavailable)", "menu failure in dump");
  AssertOrdered(pluginMain, "NoteCrashLoggerModuleRangesFinal();", "SetSessionFlag(skydiag::kState_SksePluginsLoaded)",
    "Only a complete SKSE load can rule out a late-loading generator.");
  AssertOrdered(pluginMain, "SetSessionFlag(skydiag::kState_PlayRequested)", "PushSaveLoadStartEvent(",
    "Resume capture before loading a save.");
  AssertContains(pluginMain, "kState_MessagingMissing", "missing messaging diagnostic");
  AssertContains(pluginMain, "kState_ListenerRejected", "rejected listener diagnostic");
  AssertContains(
    onDataLoadedBody,
    "RegisterEventSinks(",
    "Plugin data-loaded path must register event sinks.");

  AssertContains(
    onDataLoadedBody,
    "StartHeartbeatScheduler(",
    "Plugin data-loaded path must start heartbeat scheduler.");

  // ADR-0022: a hook goes away with the thread that set it, and kDataLoaded
  // runs on the loader thread, which exits after the main menu opens
  // (2026-10-29: no in-game test ever saw the window hooks fire).
  AssertContains(
    onDataLoadedBody,
    "StartCloseRequestLog()",
    "Plugin data-loaded path must start the close request log.");
  const std::string startCloseRequestLogBody =
    ExtractFunctionBody(closeRequestHooks, "bool StartCloseRequestLog() noexcept");
  assert(
    onDataLoadedBody.find("SetWindowsHookEx") == std::string::npos &&
    startCloseRequestLogBody.find("SetWindowsHookEx") == std::string::npos &&
    "Window hooks must not be set on the loader thread that runs kDataLoaded.");
  const std::string setWindowHooksBody =
    ExtractFunctionBody(closeRequestHooks, "void SetWindowHooksOnWindowThread(HWND window) noexcept");
  AssertOrdered(
    setWindowHooksBody,
    "if (thisThread != windowThread) {",
    "SetWindowsHookExW(WH_GETMESSAGE",
    "Window hooks must be set only by the game window's own thread.");
  AssertOrdered(
    setWindowHooksBody,
    "if (thisThread != windowThread) {",
    "SetWindowsHookExW(WH_CALLWNDPROC",
    "Window hooks must be set only by the game window's own thread.");
  AssertContains(
    ExtractFunctionBody(setWindowHooksBody, "if (thisThread != windowThread)"),
    "return;",
    "Another thread must wait, not fall through to setting the hooks.");
  for (const char* hook : {
         "SetWindowsHookExW(WH_GETMESSAGE, GetMessageHook, nullptr, thisThread)",
         "SetWindowsHookExW(WH_CALLWNDPROC, CallWndProcHook, nullptr, thisThread)",
       }) {
    AssertContains(setWindowHooksBody, hook, "The game window's thread must hook itself.");
  }
  AssertContains(
    setWindowHooksBody,
    "windowThread == g_hookedThread.load(",
    "Window hooks must follow the game window to a new thread, once per thread.");
  // Inside the hooks: the window the heartbeat last saw, not Main (gone at
  // shutdown while the window still gets messages), only the hooked thread,
  // and closes only for the game window itself.
  const std::string observeBody = ExtractFunctionBody(closeRequestHooks, "void Observe(HWND hwnd,");
  const std::string isGameWindowOrChildBody =
    ExtractFunctionBody(closeRequestHooks, "bool IsGameWindowOrChild(HWND hwnd) noexcept");
  const std::string knownGameWindowBody = ExtractFunctionBody(closeRequestHooks, "HWND KnownGameWindow() noexcept");
  const auto count = [](const std::string& text, const char* needle) {
    std::size_t n = 0;
    for (auto pos = text.find(needle); pos != std::string::npos; pos = text.find(needle, pos + 1)) {
      ++n;
    }
    return n;
  };
  for (const std::string* body : { &observeBody, &isGameWindowOrChildBody, &knownGameWindowBody }) {
    assert(body->find("RE::Main") == std::string::npos && "Window hooks must not read Main.");
    // GameWindow() reads Main; KnownGameWindow() does not.
    assert(count(*body, "GameWindow(") == count(*body, "KnownGameWindow(") && "Window hooks must not read Main.");
  }
  AssertContains(
    observeBody,
    "GetCurrentThreadId() != g_hookedThread.load(",
    "Window hooks must ignore threads whose hooks are no longer current.");
  AssertContains(
    observeBody,
    "hwnd != KnownGameWindow()",
    "A close must be for the game window itself, not a child window.");
  AssertContains(
    ExtractFunctionBody(closeRequestHooks, "void PollGameQuitRequest() noexcept"),
    "SetWindowHooksOnWindowThread(",
    "The heartbeat task must set the window hooks once it runs on the game window's thread.");
  AssertContains(
    ExtractFunctionBody(closeRequestHooks, "LRESULT CALLBACK GetMessageHook("),
    "(wParam & PM_REMOVE) != 0u",
    "WH_GETMESSAGE must test the PM_REMOVE bit: PM_REMOVE | PM_NOYIELD arrives as 3.");

  // kState_InMenu selects the helper's longer menu hang threshold. It must
  // follow menus that take over the game, not HUD visibility: the old
  // IsShowingMenus() check never cleared it during gameplay.
  assert(
    eventSinks.find("->IsShowingMenus(") == std::string::npos &&
    eventSinks.find(".IsShowingMenus(") == std::string::npos &&
    "In-menu flag must not be cleared by HUD visibility (UI::IsShowingMenus).");
  const std::string storeInMenuFlagBody = ExtractFunctionBody(eventSinks, "void StoreInMenuFlag(");
  for (const char* counter : {"GameIsPaused()", "IsModalMenuOpen()", "IsApplicationMenuOpen()", "IsItemMenuOpen()"}) {
    AssertContains(
      storeInMenuFlagBody,
      counter,
      "In-menu flag must be derived from the UI counters of menus that take over the game.");
  }
  AssertOrdered(
    storeInMenuFlagBody,
    "!ui.closingAllMenus",
    "InterlockedAnd(",
    "In-menu flag must not be cleared while the game closes every menu at once.");
  const std::string menuTakesOverGameBody = ExtractFunctionBody(eventSinks, "bool MenuTakesOverGame(");
  AssertContains(
    menuTakesOverGameBody,
    "PausesGame()",
    "An opening menu must count by its own flags before the UI counters include it.");
  const std::string heartbeatTaskBody = ExtractFunctionBody(heartbeat, "void HeartbeatTaskOnMainThread()");
  AssertOrdered(
    heartbeatTaskBody,
    "RefreshInMenuFlag();",
    "shm->header.last_heartbeat_qpc = now;",
    "Each heartbeat must refresh the in-menu flag before publishing the heartbeat.");

  assert(
    pluginMain.find("static std::jthread g_testHotkeysThread;") == std::string::npos &&
    pluginMain.find("static std::jthread g_watchdogThread;") == std::string::npos &&
    heartbeat.find("std::jthread g_scheduler;") == std::string::npos &&
    "Joining jthread value destructors must never run during DLL detach under loader lock.");

  AssertContains(
    pluginMain,
    "GET_MODULE_HANDLE_EX_FLAG_PIN",
    "Plugin module must be pinned before background workers can outlive a FreeLibrary request.");
  const std::string shutdownWorkersBody = ExtractFunctionBody(
    pluginMain,
    "SkyrimDiagShutdownWorkers() noexcept");
  AssertContains(
    shutdownWorkersBody,
    "StopPluginBackgroundWorkers()",
    "Explicit shutdown must join plugin-owned workers outside DllMain.");
  AssertContains(
    shutdownWorkersBody,
    "StopHeartbeatScheduler()",
    "Explicit shutdown must join the heartbeat worker outside DllMain.");
  const std::string stopHeartbeatBody = ExtractFunctionBody(
    heartbeat,
    "void StopHeartbeatScheduler() noexcept");
  AssertContains(
    stopHeartbeatBody,
    "StopOwnedJThread(\n"
    "    g_scheduler, L\"SkyrimDiag: heartbeat worker shutdown failed; pinned module will retain it.\\n\");",
    "Heartbeat shutdown must stop its scheduler and use the heartbeat failure note.");
  const auto stopOwnedWorkerBody = ExtractFunctionBody(pluginMain, "void StopOwnedWorker(std::jthread*& worker) noexcept");
  AssertContains(
    stopOwnedWorkerBody,
    "skydiag::plugin::StopOwnedJThread(\n"
    "    worker, L\"SkyrimDiag: background worker shutdown failed; pinned module will retain it.\\n\");",
    "Background worker shutdown must forward its worker and use the background worker failure note.");
  const auto ownedThread = ReadAllText(repoRoot / "plugin" / "include" / "SkyrimDiag" / "OwnedJThread.h");
  const auto stopThreadBody = ExtractFunctionBody(ownedThread, "inline void StopOwnedJThread(");
  AssertContains(
    stopThreadBody,
    "request_stop()",
    "Heartbeat shutdown must request cooperative worker termination.");
  AssertContains(
    stopThreadBody,
    "join()",
    "Heartbeat shutdown must join before deleting its heap-owned jthread.");

  AssertContains(
    pluginMain,
    "stop_requested()",
    "Test hotkey worker must observe stop requests instead of spinning forever.");

  assert(
    pluginMain.find("}).detach();") == std::string::npos &&
    "Test hotkey worker must not detach because detached DLL threads outlive unload.");

  const std::string initSharedMemoryBody = ExtractFunctionBody(sharedMemory, "bool InitSharedMemory(");
  AssertOrdered(initSharedMemoryBody, "kKernelObjectSuffix_UnhandledHold", "g_crashEvent = CreateEventW(",
    "Hold capability must exist before the helper opens the crash event.");
  AssertOrdered(pluginMain, "SetUnhandledCrashHoldMs(g_cfg.unhandledCrashHoldMs)", "InitSharedMemory(g_cfg.crashHookMode",
    "Configure the hold before creating its event.");
  const auto reclaimMove = ExtractFunctionBody(crashHandler, "bool MoveReclaimTopLevelFilterToEnd()");
  AssertOrdered(reclaimMove, "AddVectoredExceptionHandler(", "RemoveVectoredExceptionHandler(g_reclaimHandler)",
    "Register the new tail handler before removing the old one.");
  AssertOrdered(reclaimMove, "RemoveVectoredExceptionHandler(g_reclaimHandler)", "SetUnhandledHoldReady(g_crashLoggerLookupsFinal.load(",
    "Publish readiness only after moving the reclaim handler and checking final lookups.");
  assert(ExtractFunctionBody(crashHandler, "bool InstallCrashHandler(").find("SetUnhandledHoldReady(") == std::string::npos);
  AssertContains(
    initSharedMemoryBody,
    "g_crashEvent = CreateEventW(",
    "Shared memory init must create crash event.");

  AssertContains(
    initSharedMemoryBody,
    "if (!g_crashEvent)",
    "Shared memory init must fail fast when crash event creation fails.");

  AssertContains(
    initSharedMemoryBody,
    "UnmapViewOfFile(g_shared);",
    "Crash event failure branch must unmap shared memory view.");

  AssertContains(
    initSharedMemoryBody,
    "CloseHandle(g_mapping);",
    "Crash event failure branch must close mapping handle.");

  AssertOrdered(
    initSharedMemoryBody,
    "g_crashEvent = CreateEventW(",
    "if (!g_crashEvent)",
    "Crash event failure branch must appear after event creation.");

  const std::string handleVectoredBody = ExtractFunctionBody(crashHandler, "LONG HandleVectoredException(");
  assert(crashHandler.find("thread_local") == std::string::npos && "Exception handlers must not depend on TLS.");
  AssertContains(crashHandler, "__declspec(noinline) bool IsCrashLoggerSoftwareException(",
    "Keep the software exception check out of the stack overflow handler frame.");
  AssertContains(crashHandler, "__declspec(noinline) bool HasCrashLoggerCaller(",
    "Keep the unwind context out of the software exception check frame.");
  const auto inspection = ExtractFunctionBody(crashHandler, "bool IsCrashLoggerSoftwareException(");
  AssertOrdered(inspection, "getStackLimits(&reservedLow, &stackBase)", "SetThreadStackGuarantee(&guarantee)",
    "Use the reserved stack limit and the thread's existing guarantee.");
  const auto install = ExtractFunctionBody(crashHandler, "bool InstallCrashHandler(");
  AssertOrdered(install, "GetCurrentThreadStackLimits", "AddVectoredExceptionHandler(",
    "Resolve the stack limits API before installing the VEH.");
  AssertOrdered(inspection, "HasRoomForCrashLoggerProbe(returnSlot, reservedLow, guarantee)", "HasCrashLoggerCaller(",
    "Require spare live stack before consulting unwind metadata.");
  for (const auto* entry : { "LONG CALLBACK VectoredHandler(", "LONG CALLBACK ReclaimTopLevelFilterHandler(",
                             "LONG CALLBACK StackOverflowFrontGuard(" }) {
    AssertContains(ExtractFunctionBody(crashHandler, entry), "IsInspectingProbeStack()",
      "An exception raised by the inspection must bypass every SkyrimDiag VEH.");
  }
  const auto secondFault = ExtractFunctionBody(crashHandler, "std::uint32_t PublishSecondFaultAndHold(");
  AssertOrdered(secondFault,
    "if (IsInCrashLoggerModule(address, g_crashLoggerRange.Load(), g_crashLoggerSseRange.Load()))",
    "g_secondFaultCandidates.Take(", "ADR-0036 excludes Crash Logger image faults from the second fault slot.");
  AssertContains(
    handleVectoredBody,
    "ShouldRecordException(code)",
    "Crash handler must filter exceptions according to hook mode.");

  AssertContains(
    handleVectoredBody,
    "IsInCrashLoggerModule(exceptionAddress",
    "CrashLogger's own probe exceptions must be handled before the normal crash record.");

  AssertContains(
    handleVectoredBody,
    "TryPublishCrashRecord(shm, ep, code)",
    "Crash handler must publish a stable fixed-size crash record before signaling the helper.");

  AssertContains(
    handleVectoredBody,
    "SetEvent(ev)",
    "Crash handler must signal crash event after recording crash snapshot.");

  AssertOrdered(
    handleVectoredBody,
    "IsInCrashLoggerModule(exceptionAddress",
    "TryPublishCrashRecord(shm, ep, code)",
    "CrashLogger probe handling must run before publishing a crash record.");

  AssertOrdered(
    handleVectoredBody,
    "TryPublishCrashRecord(shm, ep, code)",
    "SetEvent(ev)",
    "Crash record publication must precede helper signaling.");

  AssertOrdered(
    handleVectoredBody,
    "TryPublishKeptExceptionForCrashLoggerFault(",
    "TryPublishCrashRecord(shm, ep, code)",
    "A CrashLogger fault must first record the exception CrashLogger is reporting.");

  AssertOrdered(
    handleVectoredBody,
    "SetEvent(ev)",
    "KeepUnrecordedException(shm, ep)",
    "Only exceptions the fatal filter let through may be kept for a later CrashLogger fault.");

  AssertOrdered(
    handleVectoredBody,
    "SetEvent(ev)",
    "ShouldEmitFirstChanceTelemetry(ep->ExceptionRecord)",
    "Fatal capture must return after signaling before dynamic first-chance telemetry can execute.");

  // ADR-0037: VectoredHandler delegates to HandleVectoredException and skips
  // stack overflow whenever the dedicated front guard is installed.
  const std::string vectoredHandlerBody = ExtractFunctionBody(crashHandler, "LONG CALLBACK VectoredHandler(");
  AssertOrdered(
    vectoredHandlerBody,
    "ExceptionCode == EXCEPTION_STACK_OVERFLOW",
    "HandleVectoredException(ep)",
    "VectoredHandler must skip stack overflow before calling HandleVectoredException when the front guard is installed.");
  AssertContains(
    vectoredHandlerBody,
    "g_stackOverflowGuardInstalled.load(",
    "VectoredHandler must only skip stack overflow when the front guard is installed.");
  AssertContains(
    vectoredHandlerBody,
    "return EXCEPTION_CONTINUE_SEARCH;",
    "VectoredHandler must return EXCEPTION_CONTINUE_SEARCH when skipping stack overflow for the guard.");

  // ADR-0037: StackOverflowFrontGuard fast-path, hold contract, and stack-safe restrictions.
  const std::string stackOverflowGuardBody =
    ExtractFunctionBody(crashHandler, "LONG CALLBACK StackOverflowFrontGuard(");
  // The guard reads the crash record through this helper on the same overflowed
  // stack, so the helper is held to the guard's restrictions below.
  const std::string crashRecordSnapshotBody =
    ExtractFunctionBody(crashHandler, "CrashRecordSnapshot ReadCrashRecordSnapshot(");
  AssertContains(
    stackOverflowGuardBody,
    "ReadCrashRecordSnapshot(shm)",
    "The guard must read the crash record through ReadCrashRecordSnapshot.");
  AssertOrdered(
    crashRecordSnapshotBody,
    "shm->header.crash.exception_addr",
    "MemoryBarrier();",
    "The crash record fields must be read before the barrier.");
  AssertOrdered(
    crashRecordSnapshotBody,
    "MemoryBarrier();",
    "shm->header.crash_seq",
    "crash_seq must be read again after the barrier.");
  const std::string stackOverflowScanBody = stackOverflowGuardBody + crashRecordSnapshotBody;
  AssertOrdered(
    stackOverflowGuardBody,
    "StackOverflowGuardActiveScope",
    "ExceptionCode != EXCEPTION_STACK_OVERFLOW",
    "The guard must increment its active counter before inspecting the exception.");
  AssertOrdered(
    stackOverflowGuardBody,
    "ExceptionCode != EXCEPTION_STACK_OVERFLOW",
    "GetShared()",
    "Non-stack-overflow exceptions must return before touching shared memory.");
  AssertOrdered(
    stackOverflowGuardBody,
    "seqBeforeCall = shm ? shm->header.crash_seq : 0u",
    "HandleVectoredException(ep)",
    "The guard must snapshot crash_seq before calling HandleVectoredException.");
  AssertOrdered(
    stackOverflowGuardBody,
    "HandleVectoredException(ep)",
    "if (sequenceBefore == seqBeforeCall)",
    "The guard must compare post-call crash_seq against pre-call crash_seq so non-writing calls never hold.");
  AssertContains(
    ExtractFunctionBody(stackOverflowGuardBody, "if (sequenceBefore == seqBeforeCall)"),
    "return result;",
    "When crash_seq did not change, the guard must return immediately without holding.");
  AssertOrdered(
    stackOverflowGuardBody,
    "if (sequenceBefore == seqBeforeCall)",
    "IsCrashRecordOfException(",
    "The guard must reject unchanged crash_seq before matching the frozen crash record.");
  AssertOrdered(
    stackOverflowGuardBody,
    "IsCrashRecordOfException(",
    "OpenEventW(SYNCHRONIZE, FALSE, settledName)",
    "The guard must only open DUMP_SETTLED when this call wrote the crash record.");
  AssertOrdered(
    stackOverflowGuardBody,
    "OpenEventW(SYNCHRONIZE, FALSE, settledName)",
    "WaitForSingleObject(settled, holdMs)",
    "The guard must wait on the opened DUMP_SETTLED handle.");
  AssertOrdered(
    stackOverflowGuardBody,
    "WaitForSingleObject(settled, holdMs)",
    "CloseHandle(settled)",
    "The guard must close its DUMP_SETTLED handle immediately so helper liveness stays intact.");
  AssertContains(
    stackOverflowGuardBody,
    "ComputeStackOverflowGuardHoldMs(",
    "The guard must clamp its hold duration to 5 seconds.");
  assert(
    stackOverflowScanBody.find("std::string") == std::string::npos &&
    stackOverflowScanBody.find("std::wstring") == std::string::npos &&
    stackOverflowScanBody.find("std::vector") == std::string::npos &&
    stackOverflowScanBody.find(" new ") == std::string::npos &&
    stackOverflowScanBody.find("malloc(") == std::string::npos &&
    stackOverflowScanBody.find("calloc(") == std::string::npos &&
    stackOverflowScanBody.find("realloc(") == std::string::npos &&
    stackOverflowScanBody.find("SetUnhandledExceptionFilter") == std::string::npos &&
    stackOverflowScanBody.find("RecordCloseRequestAtCrash") == std::string::npos &&
    stackOverflowScanBody.find("GetModuleHandleW") == std::string::npos &&
    stackOverflowScanBody.find("GetModuleHandleExW") == std::string::npos &&
    stackOverflowScanBody.find("GetModuleFileNameW") == std::string::npos &&
    stackOverflowScanBody.find("spdlog::") == std::string::npos &&
    stackOverflowScanBody.find("OutputDebugString") == std::string::npos &&
    stackOverflowScanBody.find("GetUnhandledEvent") == std::string::npos &&
    stackOverflowScanBody.find("SetEvent(") == std::string::npos &&
    "StackOverflowFrontGuard must not use heap allocations, SetUnhandledExceptionFilter, RecordCloseRequestAtCrash, "
    "GetModuleHandleW, logging, or unhandledEvent signaling on an overflowed stack.");

  const std::string moveGuardBody =
    ExtractFunctionBody(crashHandler, "StackOverflowGuardMoveResult MoveStackOverflowGuardToFrontImpl(");
  AssertContains(
    moveGuardBody,
    "std::lock_guard<std::mutex>",
    "Re-fronting the guard must serialize under a mutex.");
  AssertOrdered(
    moveGuardBody,
    "g_stackOverflowGuardActiveCount.load(",
    "SwitchToThread();",
    "Re-fronting the guard should yield briefly while another thread is transiently passing through the guard.");
  AssertOrdered(
    moveGuardBody,
    "SwitchToThread();",
    "AddVectoredExceptionHandler(/*First=*/1, StackOverflowFrontGuard)",
    "Re-fronting the guard must confirm the active count is zero before adding a new registration.");
  AssertOrdered(
    moveGuardBody,
    "AddVectoredExceptionHandler(/*First=*/1, StackOverflowFrontGuard)",
    "RemoveVectoredExceptionHandler(oldHandle)",
    "Re-fronting the guard must add the new registration before removing the old one.");
  AssertOrdered(
    moveGuardBody,
    "if (!newHandle)",
    "RemoveVectoredExceptionHandler(oldHandle)",
    "If re-registration fails, the previous guard registration must be kept.");

  const std::string refreshCrashLoggerRangesBody = ExtractFunctionBody(
    crashHandler,
    "void RefreshCrashLoggerModuleRanges() noexcept");
  AssertContains(
    refreshCrashLoggerRangesBody,
    "QueryLoadedModuleRange(L\"CrashLogger.dll\")",
    "Crash handler must cache the current CrashLogger module image range.");
  AssertContains(
    refreshCrashLoggerRangesBody,
    "QueryLoadedModuleRange(L\"CrashLoggerSSE.dll\")",
    "Crash handler must also cache the legacy CrashLoggerSSE module image range.");
  AssertContains(
    refreshCrashLoggerRangesBody,
    "PublishOnce(",
    "CrashLogger ranges must publish through the write-once helper so the crash handler "
    "never observes a torn range.");

  const std::string installCrashHandlerBody = ExtractFunctionBody(
    crashHandler,
    "bool InstallCrashHandler(");
  AssertContains(
    installCrashHandlerBody,
    "RefreshCrashLoggerModuleRanges()",
    "Crash handler install must cache the CrashLogger module image ranges.");
  AssertOrdered(
    installCrashHandlerBody,
    "RefreshCrashLoggerModuleRanges()",
    "AddVectoredExceptionHandler(",
    "CrashLogger module ranges must be cached before the vectored handler can run.");
  AssertOrdered(
    installCrashHandlerBody,
    "AddVectoredExceptionHandler(/*First=*/1, VectoredHandler)",
    "AddVectoredExceptionHandler(/*First=*/1, StackOverflowFrontGuard)",
    "The stack-overflow front guard must be registered with First=1 after VectoredHandler so it runs in front.");
  AssertContains(
    installCrashHandlerBody,
    "crashHookMode == 1 || crashHookMode == 2",
    "The stack-overflow front guard must be installed only for CrashHookMode 1 and 2.");
  AssertContains(
    installCrashHandlerBody,
    "SetUnhandledExceptionFilter(UnhandledExceptionFilterHook)",
    "Fatal-only mode must record an unhandled C++ throw or breakpoint that no CrashLogger fault reports.");
  AssertContains(
    installCrashHandlerBody,
    "std::signal(SIGABRT, AbortSignalHandler)",
    "Fatal-only mode must record a throw that terminate() ends the process for.");
  const std::string unhandledFilterBody =
    ExtractFunctionBody(crashHandler, "LONG WINAPI UnhandledExceptionFilterHook(");
  AssertOrdered(
    unhandledFilterBody,
    "g_skippedCrashLoggerFaults.Take(tid, ep->ExceptionRecord)",
    "TryPublishCrashRecord(shm, ep, code)",
    "The top-level filter may publish a probe identified by the vectored handler.");
  assert(unhandledFilterBody.find("IsCrashLoggerSoftwareException(") == std::string::npos &&
    "Never inspect the fault's stack again from the top-level filter.");
  AssertContains(crashHandler, "kProbeStackInspectionSlots = 32", "Allow 32 simultaneous inspections.");
  using skydiag::plugin::IsProbeStackInspectionOwner;
  static_assert(IsProbeStackInspectionOwner(13, 0x10000, 13, 0x10000));
  static_assert(!IsProbeStackInspectionOwner(13, 0x10000, 13, 0x20000));
  static_assert(!IsProbeStackInspectionOwner(13, 0x10000, 14, 0x10000));
  AssertContains(
    unhandledFilterBody,
    "previous(ep)",
    "The top-level filter must chain the filter it replaced.");
  AssertContains(
    ExtractFunctionBody(crashHandler, "void __cdecl AbortSignalHandler("),
    "previous(signalNumber)",
    "The SIGABRT handler must chain the handler it replaced.");

  // ADR-0032.
  AssertContains(
    installCrashHandlerBody,
    "AddVectoredExceptionHandler(/*First=*/0, ReclaimTopLevelFilterHandler)",
    "The handler that takes the top-level filter back must be last in the vectored chain, after CrashLogger's.");
  const std::string reclaimBody =
    ExtractFunctionBody(crashHandler, "LONG CALLBACK ReclaimTopLevelFilterHandler(");
  AssertContains(
    reclaimBody,
    "displaced != UnhandledExceptionFilterHook",
    "Taking the filter back must not make the filter chain to itself.");
  AssertOrdered(
    reclaimBody,
    "!ShouldRecordException(code) || code == EXCEPTION_STACK_OVERFLOW",
    "SetUnhandledExceptionFilter(UnhandledExceptionFilterHook)",
    "The filter is taken back only for the codes recorded at first chance, and never with a stack overflow's "
    "little stack: a caught C++ throw must not pay for it.");
  AssertContains(
    reclaimBody,
    "return EXCEPTION_CONTINUE_SEARCH;",
    "The reclaiming handler must never consume an exception.");
  AssertOrdered(
    unhandledFilterBody,
    "++g_topLevelFilterDepth[slot]",
    "SelectFilterUnderOurs(lastDisplaced, presentAtInstall, depth)",
    "A re-entry into the top-level filter must go on down the chain by its depth, never back to the same filter.");
  AssertOrdered(
    unhandledFilterBody,
    "return reenteredResult;",
    "SignalUnhandledAndHold(shm, ep->ExceptionRecord)",
    "A re-entry must return before anything is recorded or reported a second time.");
  AssertOrdered(
    unhandledFilterBody,
    "Sleep(kTopLevelFilterSlotWaitMs);",
    "SelectFilterUnderOurs(",
    "A thread that finds every slot taken must wait for one before any filter is called: without a slot there is "
    "no re-entry guard.");
  AssertContains(
    unhandledFilterBody,
    "escapedCrashLoggerFault ? publishedHere : !(ShouldRecordException(code) && unrecorded)",
    "Fatal-code exceptions and escaped CrashLogger probes still marked unrecorded must not signal another fault's record.");
  AssertOrdered(
    unhandledFilterBody,
    "result == EXCEPTION_CONTINUE_EXECUTION",
    "ResetEvent(unhandled)",
    "When a filter under ours resumes the thread, the signal must be taken back.");
  AssertOrdered(
    handleVectoredBody,
    "NoteFaultRecorded(false, ep->ExceptionRecord);",
    "NoteFaultRecorded(true, ep->ExceptionRecord);",
    "The vectored handler must note whether this thread's fatal-code exception was recorded.");
  AssertContains(
    installCrashHandlerBody,
    "g_installTimeUnhandledExceptionFilter.store(presentAtInstall",
    "The filter present at install must be remembered apart from the one last displaced.");
  AssertOrdered(
    unhandledFilterBody,
    "SignalUnhandledAndHold(shm, ep->ExceptionRecord)",
    "previous(ep)",
    "The helper must be told, and the dump waited for, before the filter under ours ends the process.");
  AssertOrdered(
    unhandledFilterBody,
    "code != EXCEPTION_STACK_OVERFLOW",
    "SignalUnhandledAndHold(shm, ep->ExceptionRecord)",
    "A stack overflow must not be held: the stack left belongs to the filters that end the process.");
  // The filter is also taken back outside exceptions, once a second.
  const std::string reclaimNowBody =
    ExtractFunctionBody(crashHandler, "std::uintptr_t ReclaimTopLevelFilter() noexcept");
  AssertOrdered(
    reclaimNowBody,
    "!g_topLevelFilterInstalled.load(",
    "SetUnhandledExceptionFilter(UnhandledExceptionFilterHook)",
    "The reclaim must do nothing when the plugin's filter was never installed (mode 0 or 2).");
  AssertContains(
    reclaimNowBody,
    "displaced == UnhandledExceptionFilterHook",
    "The reclaim must not make the filter chain to itself.");
  const std::string keeperBody = ExtractFunctionBody(pluginMain, "void StartTopLevelFilterKeeper()");
  AssertContains(
    keeperBody,
    "skydiag::plugin::ReclaimTopLevelFilter()",
    "The keeper thread must take the top-level filter back.");
  AssertContains(
    keeperBody,
    "stopToken.stop_requested()",
    "The keeper thread must stop with the plugin's other workers.");
  AssertOrdered(
    keeperBody,
    "skydiag::plugin::IsCrashLoggerCodeAddress(displaced)",
    "return;",
    "The keeper thread must end once it finds CrashLogger holding the filter: CrashLogger sets it again on every "
    "exception, so there is nothing to keep.");
  AssertContains(
    keeperBody,
    "stopOrPeriod.wait_for(lock, stopToken, kPeriod",
    "The keeper thread must sleep its whole period and wake on a stop request.");
  if (keeperBody.find("Sleep(") != std::string::npos) {
    std::fprintf(stderr, "The keeper thread must not poll for its stop request.\n");
    std::abort();
  }
  AssertContains(
    pluginMain,
    "StopOwnedWorker(g_topLevelFilterKeeperThread);",
    "The keeper thread must be stopped at shutdown.");
  AssertOrdered(
    pluginMain,
    "skydiag::plugin::InstallCrashHandler(g_cfg.crashHookMode)",
    "StartTopLevelFilterKeeper();",
    "The keeper starts only after the crash handler installed the filter.");

  const std::string signalAndHoldBody =
    ExtractFunctionBody(crashHandler, "bool SignalUnhandledAndHold(");
  AssertOrdered(
    signalAndHoldBody,
    "IsCrashRecordOfException(",
    "SetEvent(unhandled)",
    "Only the exception the crash record is of may be reported as unhandled.");
  AssertOrdered(
    signalAndHoldBody,
    "OpenEventW(SYNCHRONIZE, FALSE, settledName)",
    "SetEvent(unhandled)",
    "The helper's event must be opened before the signal, so a settle that follows at once is not missed.");
  AssertContains(
    signalAndHoldBody,
    "WaitForSingleObject(settled, holdMs)",
    "The hold must be bounded.");
  AssertOrdered(
    sharedMemory,
    "kKernelObjectSuffix_UnhandledEvent",
    "g_crashEvent = CreateEventW(",
    "The unhandled event must exist before the crash event, which is what the helper waits for to attach.");

  // CrashLogger is an SKSE plugin and can load after us, leaving the install-time
  // lookup empty. Without a lifecycle refresh, nested-fault suppression would be
  // permanently disabled for those load orders.
  const std::string onSkseMessageBody = ExtractFunctionBody(
    pluginMain,
    "void OnSkseMessage(SKSE::MessagingInterface::Message* message)");
  AssertContains(
    onSkseMessageBody,
    "RefreshCrashLoggerModuleRanges()",
    "SKSE lifecycle must refresh CrashLogger module ranges so late-loaded builds are covered.");
  AssertContains(
    onSkseMessageBody,
    "kPostLoad",
    "CrashLogger range refresh must start at the earliest post-load lifecycle stage.");
  // ADR-0037: re-front the stack-overflow guard at every lifecycle stage.
  // Slice only the condition block between NoteCrashLoggerModuleRangesFinal()
  // and MoveStackOverflowGuardToFront() so constants from other blocks cannot
  // mask missing message types.
  const auto guardBlockStart = onSkseMessageBody.find("NoteCrashLoggerModuleRangesFinal();");
  const auto guardCallPos = onSkseMessageBody.find("MoveStackOverflowGuardToFront()");
  AssertOrdered(onSkseMessageBody, "NoteCrashLoggerModuleRangesFinal();", "MoveReclaimTopLevelFilterToEnd();",
    "Only publish readiness at the post-load lifecycle stage.");
  assert(
    guardBlockStart != std::string::npos &&
    guardCallPos != std::string::npos &&
    guardBlockStart < guardCallPos &&
    "OnSkseMessage must call MoveStackOverflowGuardToFront() after NoteCrashLoggerModuleRangesFinal().");
  const std::string guardConditionSlice =
    onSkseMessageBody.substr(guardBlockStart, guardCallPos - guardBlockStart);
  for (const char* msgType : {
         "SKSE::MessagingInterface::kPostLoad",
         "SKSE::MessagingInterface::kPostPostLoad",
         "SKSE::MessagingInterface::kInputLoaded",
         "SKSE::MessagingInterface::kDataLoaded",
         "SKSE::MessagingInterface::kPostLoadGame",
         "SKSE::MessagingInterface::kNewGame",
       }) {
    AssertContains(
      guardConditionSlice,
      msgType,
      "The MoveStackOverflowGuardToFront() condition in OnSkseMessage must cover all six ADR-0037 SKSE messages.");
  }
  // ADR-0025: the save a load starts with, and the end of that load.
  AssertOrdered(
    onSkseMessageBody,
    "SKSE::MessagingInterface::kPreLoadGame",
    "PushSaveLoadStartEvent(path)",
    "PreLoadGame must record the save being loaded.");
  AssertContains(
    onSkseMessageBody,
    "spdlog::info(\"SkyrimDiag: loading save {}\", skydiag::SaveNameForEvent(path))",
    "The log names the save only: a folder would carry the Windows user name.");
  AssertOrdered(
    onSkseMessageBody,
    "SKSE::MessagingInterface::kPostLoadGame",
    "PushSaveLoadEndEvent(loaded ? skydiag::SaveLoadResult::kLoaded : skydiag::SaveLoadResult::kFailed)",
    "PostLoadGame must record the end of the load.");
  AssertOrdered(
    onSkseMessageBody,
    "SKSE::MessagingInterface::kNewGame",
    "PushSaveLoadEndEvent(skydiag::SaveLoadResult::kNewGame)",
    "A new game must clear the save in play.");

  AssertContains(
    handleVectoredBody,
    "PushFirstChanceExceptionEvent(code, addressBucket, {});",
    "VEH first-chance telemetry must record only the numeric address bucket.");
  assert(
    crashHandler.find("ResolveExceptionModuleBasenameUtf8") == std::string::npos &&
    handleVectoredBody.find("GetModuleHandleExW") == std::string::npos &&
    handleVectoredBody.find("GetModuleFileNameW") == std::string::npos &&
    handleVectoredBody.find("WideCharToMultiByte") == std::string::npos &&
    "VEH must not perform loader, module, path, or text conversion lookups.");

  const std::string publishCrashBody =
    ExtractFunctionBody(crashHandler, "bool TryPublishCrashRecord(");
  const std::string claimCrashBody = ExtractFunctionBody(
    sharedProtocol,
    "inline bool TryClaimCrashIncidentOwnership(");
  AssertContains(
    claimCrashBody,
    "InterlockedCompareExchange(flags, desired, observed)",
    "Incident ownership must be claimed with compare-exchange on the shared state word.");
  AssertContains(
    claimCrashBody,
    "kState_Frozen",
    "Incident claim must reject an already-owned Frozen slot.");
  AssertOrdered(
    publishCrashBody,
    "TryClaimCrashIncidentOwnership(&shm->header.state_flags)",
    "InterlockedCompareExchange(sequence, 0, 0)",
    "Incident ownership must be claimed before CrashInfo seqlock publication begins.");
  AssertContains(
    publishCrashBody,
    "InterlockedCompareExchange(sequence, writing, observed)",
    "Crash record writer must acquire the odd seqlock state atomically.");
  AssertContains(
    publishCrashBody,
    "InterlockedExchange(sequence, committed)",
    "Crash record writer must publish an even committed sequence.");

  assert(
    publishCrashBody.find("std::string") == std::string::npos &&
    publishCrashBody.find("std::filesystem") == std::string::npos &&
    publishCrashBody.find("ResolveExceptionModuleBasenameUtf8") == std::string::npos &&
    "Fatal crash record publication must not allocate or resolve filesystem paths.");
  assert(
    handleVectoredBody.find("InterlockedOr(") == std::string::npos &&
    "Fatal handler must not set ownership after publication; the CAS claim is the only ownership point.");

  const std::string setupLogBody = ExtractFunctionBody(pluginMain, "bool SetupLog() noexcept");
  AssertContains(
    setupLogBody,
    "catch (...)",
    "File logger setup must catch every exception before it can escape plugin load.");
  AssertContains(
    setupLogBody,
    "InstallFallbackLogger()",
    "Logger setup failure must install a safe fallback logger.");
  AssertOrdered(
    setupLogBody,
    "skydiag::KeepSessionLog(*path, kPluginSessionLogsToKeep)",
    "basic_file_sink_mt",
    "The last session's SkyrimDiag.log must be moved aside before the truncating sink opens it.");
  AssertContains(
    pluginMain,
    "spdlog::sinks::null_sink_mt",
    "Fallback logging must use a no-op sink that is safe for later log calls.");

  const std::string pluginLoadBody = ExtractFunctionBody(
    pluginMain,
    "SKSEPluginLoad(");
  AssertContains(
    pluginLoadBody,
    "if (!SetupLog())",
    "Plugin load must explicitly tolerate file logger setup failure.");
  // CommonLib's default log opens SkyrimDiag.log truncated before SetupLog
  // could keep the last session's (2026-10-31 in game: no previous log).
  AssertOrdered(
    pluginLoadBody,
    "SKSE::Init(skse, false);",
    "if (!SetupLog())",
    "SKSE::Init must not open its own log before SetupLog keeps the last session's.");
  AssertContains(
    pluginLoadBody,
    "catch (...)",
    "Plugin initialization must never unwind through the SKSE C ABI.");
  AssertContains(
    pluginLoadBody,
    "return skseInitialized;",
    "A partial plugin initialization must keep the DLL resident after the SKSE boundary is established.");
  AssertOrdered(
    pluginLoadBody,
    "PinThisModuleForWorkerLifetime()",
    "StartHeartbeatScheduler(",
    "Plugin must pin its module before starting a worker that executes DLL code.");

  AssertContains(
    pluginMain,
    "StartHelperWatchdogIfConfigured(g_cfg, g_watchdogThread, g_watchdogStarted);",
    "The watchdog must be started with its own thread slot and started flag.");
  const std::string watchdogBody = ExtractFunctionBody(
    pluginMain,
    "void StartHelperWatchdogIfConfigured(");
  AssertContains(
    watchdogBody,
    "unconfirmed; retry in {} ms",
    "An unconfirmed helper launch must be logged as a retryable failure.");
  // The retry rules themselves are in HelperWatchdog.h and tested there
  // (helper_watchdog_policy_tests): a confirmed launch alone no longer puts
  // the wait back to its minimum, since a helper that exits seconds after
  // every start was then started again every few seconds without end.
  AssertContains(
    watchdogBody,
    "HelperWatchdogPolicy policy(GetTickCount64());",
    "The watchdog must take its retry decisions from HelperWatchdogPolicy.");
  AssertOrdered(
    watchdogBody,
    "policy.Tick(GetTickCount64(), present)",
    "policy.NoteLaunch(GetTickCount64(), confirmed);",
    "The watchdog must report every launch's outcome to the policy.");
  AssertContains(
    watchdogBody,
    "did not stay running after {} starts in a row",
    "Giving up on a helper that keeps exiting must be logged.");
  assert(
    watchdogBody.find("retryBackoffMs") == std::string::npos &&
    watchdogBody.find("nextAttemptTick") == std::string::npos &&
    "The watchdog must not keep retry state of its own beside the policy.");

  AssertContains(
    pluginMain,
    "GetModuleFileNameW(mod, buf.data(), static_cast<DWORD>(buf.size()))",
    "Plugin path resolution must use a dynamic buffer for long install paths.");

  AssertContains(
    pluginMain,
    "ResolvePluginIniPath()",
    "Plugin config loader must resolve SkyrimDiag.ini beside SkyrimDiag.dll.");

  AssertContains(
    pluginMain,
    "skydiag::ini::IniDocument::Parse(",
    "Plugin config loader must parse SkyrimDiag.ini through shared IniDocument.");

  AssertContains(
    pluginMain,
    "ReadIniString(ini, L\"SkyrimDiag\", L\"HelperExe\"",
    "Plugin config loader must still read helper path from ini.");

  assert(
    pluginMain.find("GetPrivateProfile") == std::string::npos &&
    "Plugin config loader must not rely on CWD-sensitive GetPrivateProfile*W APIs.");

  AssertContains(
    pluginMain,
    "ReadIniUint32Clamped(",
    "Plugin config loader must clamp numeric INI values before casting to uint32_t.");

  AssertContains(
    pluginMain,
    "HeartbeatIntervalMs",
    "Plugin config clamp helper must cover heartbeat interval.");

  assert(
    pluginMain.find("GetModuleFileNameW(mod, buf, MAX_PATH)") == std::string::npos &&
    "Plugin path resolution must not use MAX_PATH-sized fixed buffers.");

  // The adjacent-duplicate check runs before the adaptive throttle, so a
  // file reopened in a loop does not raise the sampling divisor and drop
  // new files right before a crash.
  {
    const std::string resourceLog = ReadAllText(repoRoot / "plugin" / "src" / "ResourceLog.cpp");
    AssertOrdered(resourceLog, "prev.path_hash == h", "ShouldRecordResourceEvent(shm, nowQpc)",
      "Resource dedup must run before the adaptive throttle.");
  }

  return 0;
}
