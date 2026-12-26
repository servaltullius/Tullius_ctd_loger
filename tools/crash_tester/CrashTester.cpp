// Development-only SKSE plugin that causes crashes and freezes whose cause is
// known in advance, so the logger's analysis can be checked in the real game.
// It is never packaged. Hotkeys (Ctrl+Shift+...), each run on the game's main
// thread:
//   F1  access violation inside CrashTester.dll while RCX holds the reference
//       under the crosshair (the player when nothing is targeted)
//   F2  breakpoint (0x80000003), the way a mod's failed internal check stops
//   F3  unhandled C++ exception thrown from CrashTester.dll, while another
//       thread keeps throwing and catching C++ exceptions
//   F4  main thread held in Sleep inside CrashTester.dll for 45 s (a freeze);
//       may be pressed again after the game recovers
//   F5  a caught access violation, then a real one on a thread of its own
//       2 s after the helper settles the first dump
//   F6  access violation inside SkyrimSE.exe: CrashTester.dll passes a
//       corrupt reference to the engine's TESObjectREFR::GetDisplayFullName
//   F7  access violation in CrashTester.dll's menu event sink, called by the
//       game when the Journal Menu opens (a mod's callback crashing)
//   F8  access violation on a thread CrashTester.dll started itself
//   F9  stack overflow from recursion inside CrashTester.dll
//   F10 game job thread spinning in CrashTester.dll for 45 s (a busy freeze)
//   F11 menu event sink holding the game for 45 s when the Journal Menu opens
//   End a call through an empty (null) function pointer from CrashTester.dll:
//       execution at address 0, the caller's return address on the stack
//   Home FormID 0x00012EB6 used as a form pointer inside CrashTester.dll
//   PgUp C++ exception caught by CrashTester.dll, then an access violation
//       inside the catch block
//   PgDn same as F5, with both faults on one CrashTester.dll worker thread
//   Insthe same access violation inside SkyrimSE.exe, caught by
//       CrashTester.dll, 6 times 15 s apart, on the game's task thread and a
//       thread of CrashTester.dll in turn; not a crash, may be pressed again
//   Del the same access violation caught twice, 15 s apart, and the third
//       time left unhandled on the game's task thread (a crash)
// AutoScenario=18 has no key: a breakpoint CrashTester.dll handles, then an
// unhandled C++ exception on the same thread
// AutoScenario=19 has no key: an access violation in three frames of the main
// menu, handled by code that takes 1.5 s, 1.5 s and then 90 s
// Built a second time as SkyrimCrashGuard.dll (CRASH_TESTER_GUARD_STUB),
// which only loads and does nothing, to check the problem-module warning.

// CommonLibSSE-NG must come before any Windows API header (REX/W32/BASE.h).
#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <spdlog/sinks/basic_file_sink.h>

#include "../../shared/SkyrimDiagProtocol.h"
#include "../../shared/SkyrimDiagShared.h"

using namespace std::literals;

#ifdef CRASH_TESTER_GUARD_STUB
SKSEPluginInfo(
  .Version = REL::Version{ 0, 0, 1, 0 },
  .Name = "SkyrimCrashGuardStub"sv,
  .Author = "Tullius CTD Logger tests"sv,
  .StructCompatibility = SKSE::StructCompatibility::Independent,
  .RuntimeCompatibility = SKSE::VersionIndependence::AddressLibrary)

SKSEPluginLoad(const SKSE::LoadInterface* skse)
{
  SKSE::Init(skse);
  return true;
}
#else
SKSEPluginInfo(
  .Version = REL::Version{ 0, 0, 1, 0 },
  .Name = "CrashTester"sv,
  .Author = "Tullius CTD Logger tests"sv,
  .StructCompatibility = SKSE::StructCompatibility::Independent,
  .RuntimeCompatibility = SKSE::VersionIndependence::AddressLibrary)

namespace {

std::atomic_bool g_crashQueued{ false };
std::atomic_bool g_freezeRunning{ false };

RE::TESObjectREFR* CrosshairOrPlayer()
{
  if (auto* pick = RE::CrosshairPickData::GetSingleton()) {
    if (auto ref = pick->target.get()) {
      return ref.get();
    }
  }
  return RE::PlayerCharacter::GetSingleton();
}

// Scenario 1. noinline keeps a CrashTester.dll frame at the fault; the
// reference stays in RCX (the first argument) when the store faults.
__declspec(noinline) void AccessViolationWith(RE::TESObjectREFR* ref)
{
  volatile std::uint32_t* nowhere = nullptr;
  *nowhere = ref->GetFormID();
}

// Scenario 2.
__declspec(noinline) void Breakpoint()
{
  __debugbreak();
}

// The End scenario: a mod calling a callback, a vtable slot or a hook's
// original function that was never set (ADR-0019 null_jump). volatile keeps
// the compiler from knowing the pointer is empty. The log line after the call
// keeps it a call: as the function's last statement it could become a tail
// jmp, which leaves no return address of this function on the stack.
__declspec(noinline) void CallEmptyFunctionPointer()
{
  using Callback = void (*)();
  volatile Callback callback = nullptr;
  callback();
  spdlog::warn("CrashTester: the empty function pointer returned");
}

// The Home scenario: a mod holding a FormID where a pointer to the form
// belongs, and reading the form's type through it (ADR-0033), as a mod that
// reads an inventory while the save is still loading may. 0x00012EB6 is
// Skyrim.esm's ArmorIronShield, there in every load order. volatile keeps the
// compiler from folding the address; the read is through a register
// (movzx eax, byte ptr [rax+0x1a]), so the analyzer sees rax=0x12EB6.
__declspec(noinline) std::uint8_t ReadFormTypeThroughFormId()
{
  volatile std::uintptr_t formId = 0x00012EB6u;
  const auto* form = reinterpret_cast<const volatile std::uint8_t*>(formId);
  const std::uint8_t type = form[0x1A];
  spdlog::warn("CrashTester: the FormID read returned form type {}", type);
  return type;
}

// The PageUp scenario: a C++ exception that CrashTester.dll catches itself,
// followed by an access violation inside the catch block. On x64 MSVC the
// catch funclet runs below the exception dispatcher's CONTEXT, which is still
// unchanged on the stack; stale CrashLogger addresses left there by
// CrashLogger's vectored handler can make IsCrashLoggerReportingKeptException
// mistake this real access violation (0xC0000005) for a side fault of
// CrashLogger reporting the already-caught C++ throw (0xE06D7363).
__declspec(noinline) void AccessViolationInCatchBlock(const std::exception& ex)
{
  volatile std::uint32_t* nowhere = nullptr;
  const char* const what = ex.what();
  *nowhere = what ? static_cast<std::uint32_t>(static_cast<unsigned char>(what[0])) : 1u;
}

__declspec(noinline) void ThrowCaughtThenAccessViolation()
{
  try {
    throw std::runtime_error("CrashTester: caught C++ exception before AV in catch");
  } catch (const std::exception& ex) {
    AccessViolationInCatchBlock(ex);
    // Keeps AccessViolationInCatchBlock a real call (not a tail jump) so the
    // catch funclet stays on the stack underneath it.
    spdlog::warn("CrashTester: catch block access violation returned");
  }
}

// Scenario 3.
__declspec(noinline) void ThrowUnhandled()
{
  throw std::runtime_error("CrashTester: intentional unhandled C++ exception");
}

// Scenario 18: this thread handles a breakpoint, then a C++ exception nothing
// handles is thrown from the same depth. The plugin keeps a thread's last
// breakpoint, and that one used to outrank a later throw for a minute, so the
// report blamed the breakpoint or no dump was left (ADR-0017). Nothing with a
// destructor may live in a function that uses __try.
__declspec(noinline) void HandledBreakpoint()
{
  __try {
    __debugbreak();
  } __except (GetExceptionCode() == EXCEPTION_BREAKPOINT ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
  }
}

// The log line comes first: nothing may run between the two, or it could
// overwrite what the breakpoint left on the stack.
__declspec(noinline) void HandledBreakpointThenUnhandledThrow()
{
  spdlog::warn("CrashTester: handling a breakpoint, then throwing an unhandled C++ exception on tid={}",
    GetCurrentThreadId());
  spdlog::default_logger()->flush();
  HandledBreakpoint();
  ThrowUnhandled();
}

// Another thread throwing and catching C++ exceptions while the unhandled one
// is being reported. With one kept-exception slot these replaced it and the
// crash was ignored (review #5).
void StartCaughtThrowNoise()
{
  std::thread([] {
    for (int i = 0; i < 20000; ++i) {
      try {
        throw std::runtime_error("CrashTester: caught noise");
      } catch (const std::exception&) {
      }
      Sleep(1);
    }
  }).detach();
}

// Scenario 4.
__declspec(noinline) void HoldMainThread()
{
  for (int i = 0; i < 45; ++i) {
    Sleep(1000);
  }
}

// Scenario 5: bad data handed to engine code, the most common real pattern.
// The "reference" is a page that cannot be read, so the engine's first access
// to it faults inside SkyrimSE.exe. (Readable garbage made the engine wait
// forever on what looked like a held lock instead of crashing.)
__declspec(noinline) const char* EngineFaultWithCorruptReference()
{
  auto* fake = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS));
  if (!fake) {
    return nullptr;
  }
  const char* name = reinterpret_cast<RE::TESObjectREFR*>(fake)->GetDisplayFullName();
  // Used after the call, so it is a real call (not a tail jump) and this
  // frame stays on the stack under the engine's frames, as a mod's would.
  spdlog::warn("CrashTester: engine returned {}", name ? name : "(null)");
  VirtualFree(fake, 0, MEM_RELEASE);
  return name;
}

// Scenario 7 (F7): the game calls a mod's event sink, which crashes. The
// sink's frame is at the fault with the game's event dispatch below it.
__declspec(noinline) void CrashInEventSink(const RE::MenuOpenCloseEvent* event)
{
  volatile std::uint32_t* nowhere = nullptr;
  *nowhere = event->opening ? 1u : 0u;
}

// Scenario 8 (F8): a thread the mod started itself; no game frame below it.
__declspec(noinline) void CrashOnOwnThread()
{
  volatile std::uint64_t* nowhere = nullptr;
  *nowhere = 0x4F574E54ull;
}

// Scenario 9 (F9): unbounded recursion. The local buffer and the use of the
// result after the call keep every level a real frame.
__declspec(noinline) std::uint64_t Recurse(std::uint64_t depth)
{
  volatile std::uint8_t pad[256];
  pad[depth % sizeof(pad)] = static_cast<std::uint8_t>(depth);
  return Recurse(depth + 1) + pad[0];
}

// Scenario 10 (F10): a freeze that burns CPU in the mod instead of waiting.
__declspec(noinline) void SpinInPlugin()
{
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(45);
  volatile std::uint64_t spins = 0;
  while (std::chrono::steady_clock::now() < until) {
    spins = spins + 1;
    YieldProcessor();
  }
}

// Scenario 11 (F11): the game calls a mod's event sink, which blocks.
__declspec(noinline) void HoldInEventSink()
{
  for (int i = 0; i < 45; ++i) {
    Sleep(1000);
  }
}

// What the menu sink does the next time the Journal Menu opens.
enum class SinkAction : int
{
  kNone = 0,
  kCrash = 1,
  kHold = 2,
};
std::atomic<int> g_sinkAction{ static_cast<int>(SinkAction::kNone) };

class JournalSink final : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
{
public:
  RE::BSEventNotifyControl ProcessEvent(
    const RE::MenuOpenCloseEvent* event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
  {
    if (event && event->opening && event->menuName == RE::JournalMenu::MENU_NAME) {
      switch (static_cast<SinkAction>(g_sinkAction.exchange(static_cast<int>(SinkAction::kNone)))) {
      case SinkAction::kCrash:
        CrashInEventSink(event);
        break;
      case SinkAction::kHold:
        HoldInEventSink();
        spdlog::warn("CrashTester: F11 event sink released");
        spdlog::default_logger()->flush();
        break;
      default:
        break;
      }
    }
    return RE::BSEventNotifyControl::kContinue;
  }
};

JournalSink g_journalSink;

template <class F>
void RunOnMainThread(const char* what, F&& task)
{
  spdlog::warn("CrashTester: {}", what);
  spdlog::default_logger()->flush();
  if (auto* tasks = SKSE::GetTaskInterface()) {
    tasks->AddTask(std::forward<F>(task));
  }
}

// Arms the menu sink and opens the Journal Menu so the game calls it.
void OpenJournalWith(SinkAction action, const char* what)
{
  g_sinkAction.store(static_cast<int>(action));
  RunOnMainThread(what, [] {
    if (auto* queue = RE::UIMessageQueue::GetSingleton()) {
      queue->AddMessage(RE::JournalMenu::MENU_NAME, RE::UI_MESSAGE_TYPE::kShow, nullptr);
    }
  });
}

// F5 and PageDown: post B during the helper's check of the caught fault A.
constexpr int kCaughtAccessViolation = -1;
constexpr DWORD kSecondFaultDelayMs = 2000;
constexpr DWORD kFirstDumpProbeMs = 1000;

__declspec(noinline) int CaughtAccessViolation()
{
  __try {
    volatile std::uint32_t* nowhere = nullptr;
    return static_cast<int>(*nowhere);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return kCaughtAccessViolation;
  }
}

bool IsFrozenCrashSequence(const skydiag::SharedHeader& header, std::uint32_t crashSeq)
{
  return (ReadUInt32Acquire(&header.state_flags) & skydiag::kState_Frozen) != 0u &&
         ReadUInt32Acquire(&header.crash_seq) == crashSeq;
}

void RunSecondFaultScenario(bool sameThread)
{
  using KernelHandle = std::unique_ptr<void, decltype(&CloseHandle)>;
  using MappingView = std::unique_ptr<void, decltype(&UnmapViewOfFile)>;
  using namespace skydiag::protocol;
  const DWORD pid = GetCurrentProcessId();
  const auto mappingName = MakeKernelName(pid, kKernelObjectSuffix_SharedMemory);
  const auto settledName = MakeKernelName(pid, kKernelObjectSuffix_DumpSettledEvent);
  KernelHandle settled(OpenEventW(SYNCHRONIZE, FALSE, settledName.c_str()), &CloseHandle);
  KernelHandle mapping(OpenFileMappingW(FILE_MAP_READ, FALSE, mappingName.c_str()), &CloseHandle);
  MappingView view(
    mapping ? MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, sizeof(skydiag::SharedHeader)) : nullptr,
    &UnmapViewOfFile);

  const auto abort = [](const char* reason) {
    spdlog::warn("CrashTester: second-fault scenario stopped: {}", reason);
    spdlog::default_logger()->flush();
    g_crashQueued.store(false);
  };
  const auto* shared = static_cast<const skydiag::SharedHeader*>(view.get());
  if (!settled || !shared || shared->magic != skydiag::kMagic || shared->version != skydiag::kVersion) {
    abort("the v4 crash record or the helper's dump-settled event is unavailable");
    return;
  }
  const auto previousSeq = ReadUInt32Acquire(&shared->crash_seq);
  if ((previousSeq & 1u) != 0u || (ReadUInt32Acquire(&shared->state_flags) & skydiag::kState_Frozen) != 0u ||
      WaitForSingleObject(settled.get(), 0) != WAIT_TIMEOUT) {
    abort("an earlier incident is still active or its dump-settled event is still set");
    return;
  }

  const DWORD firstTid = GetCurrentThreadId();
  const int caught = CaughtAccessViolation();
  const auto crashSeq = ReadUInt32Acquire(&shared->crash_seq);
  if (caught != kCaughtAccessViolation || crashSeq == previousSeq || crashSeq == 0u || (crashSeq & 1u) != 0u ||
      shared->crash.exception_code != EXCEPTION_ACCESS_VIOLATION || shared->crash.faulting_tid != firstTid ||
      !IsFrozenCrashSequence(*shared, crashSeq)) {
    abort("the caught access violation did not publish a frozen crash record");
    return;
  }

  auto raiseSecondFault = [abort, crashSeq, firstTid, view = std::move(view), settled = std::move(settled)] {
    const auto& header = *static_cast<const skydiag::SharedHeader*>(view.get());
    const DWORD wait = WaitForSingleObject(settled.get(), kFirstDumpProbeMs);
    if ((wait != WAIT_OBJECT_0 && wait != WAIT_TIMEOUT) || !IsFrozenCrashSequence(header, crashSeq)) {
      abort("the dump-settled wait failed or the caught fault is no longer frozen");
      return;
    }
    if (wait == WAIT_OBJECT_0) {
      Sleep(kSecondFaultDelayMs);
    }
    if (!IsFrozenCrashSequence(header, crashSeq)) {
      abort("the helper finished checking the caught fault before the second fault");
      return;
    }
    spdlog::warn("CrashTester: raising the second fault on thread {} for crash_seq={} (first thread {}): {}",
      GetCurrentThreadId(), crashSeq, firstTid, wait == WAIT_OBJECT_0
        ? "two seconds after DUMP_SETTLED" : "during recovery check (no DUMP_SETTLED within one second)");
    spdlog::default_logger()->flush();
    CrashOnOwnThread();
  };
  if (sameThread) {
    raiseSecondFault();
  } else {
    std::thread(std::move(raiseSecondFault)).detach();
  }
}

void CaughtThenRealCrash(const char* what, bool sameThread)
{
  if (sameThread) {
    spdlog::warn("CrashTester: {}", what);
    spdlog::default_logger()->flush();
    std::thread(RunSecondFaultScenario, true).detach();
  } else {
    RunOnMainThread(what, [] { RunSecondFaultScenario(false); });
  }
}

// Scenario Insert: the same fatal-code exception at the same address, handled
// every time, the way a game or mod that probes memory under SEH raises it
// (a Nexus stutter report of 2026-11: 14 times in 23 minutes at one
// SkyrimSE.exe address, on six threads). With the hold ready, none of
// these handled faults should write a dump. With the option off the first
// two write dumps and ADR-0031 checks the rest before dumping. The fault is the engine's first access to an unreadable
// "reference", so its address is inside SkyrimSE.exe and the same on every
// thread.
std::atomic_bool g_repeatRunning{ false };
std::atomic<int> g_repeatCount{ 6 };
std::atomic<int> g_repeatIntervalSec{ 15 };

// Never freed: a task queued by the scenario may still use it after the
// scenario's own thread ended.
void* UnreadablePage()
{
  static void* const page = VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
  return page;
}

// True when the engine call faulted and the fault was caught here. With
// catchIt false the same fault, at the same address, is left to the game:
// nothing handles it and the game crashes. Nothing with a destructor may live
// in a function that uses __try.
__declspec(noinline) bool EngineFault(void* unreadable, const char** nameOut, bool catchIt)
{
  __try {
    *nameOut = reinterpret_cast<RE::TESObjectREFR*>(unreadable)->GetDisplayFullName();
    return false;
  } __except (catchIt && GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
    return true;
  }
}

void RaiseHandledEngineFault(void* unreadable, int index, int count, const char* where)
{
  const char* name = nullptr;
  const bool caught = EngineFault(unreadable, &name, true);
  spdlog::warn("CrashTester: handled fault {} of {} on {} tid={} caught={}", index, count, where,
    GetCurrentThreadId(), caught);
  spdlog::default_logger()->flush();
}

// ---- probe of the top-level exception filter (Delete scenario) ----
// When an exception is not handled by any frame, Windows calls the process's
// top-level filter (SetUnhandledExceptionFilter) before it ends the process.
// A plugin that wants to act at that point has to be that filter when the
// exception is dispatched, and other plugins set the filter too. The probe
// shows who holds it and whether a filter put on top from the last vectored
// handler is called: it logs when it is reached, optionally holds the thread
// there (UnhandledHoldMs), then calls the filter it replaced.
std::atomic<LPTOP_LEVEL_EXCEPTION_FILTER> g_filterUnderProbe{ nullptr };
std::atomic_bool g_probeArmed{ false };
std::atomic<std::int64_t> g_fatalFaultQpc{ 0 };
std::atomic<int> g_unhandledHoldMs{ 0 };

std::int64_t QpcNow()
{
  LARGE_INTEGER value{};
  QueryPerformanceCounter(&value);
  return value.QuadPart;
}

// "Module.dll+0x1234" for a code address, for the log.
std::string DescribeCodeAddress(const void* address)
{
  if (!address) {
    return "none";
  }
  HMODULE module = nullptr;
  if (!GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        static_cast<LPCWSTR>(address), &module) ||
      !module) {
    return "an address outside every module";
  }
  wchar_t path[MAX_PATH]{};
  GetModuleFileNameW(module, path, MAX_PATH);
  const std::wstring_view full(path);
  const auto slash = full.find_last_of(L"\\/");
  const std::wstring_view name = slash == std::wstring_view::npos ? full : full.substr(slash + 1);
  char nameA[MAX_PATH]{};
  WideCharToMultiByte(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), nameA, sizeof(nameA) - 1, nullptr,
    nullptr);
  char text[MAX_PATH + 32]{};
  std::snprintf(text, sizeof(text), "%s+0x%llX", nameA,
    static_cast<unsigned long long>(
      reinterpret_cast<std::uintptr_t>(address) - reinterpret_cast<std::uintptr_t>(module)));
  return text;
}

LONG WINAPI ProbeTopLevelFilter(EXCEPTION_POINTERS* exception)
{
  const auto under = g_filterUnderProbe.load();
  LARGE_INTEGER frequency{};
  QueryPerformanceFrequency(&frequency);
  const std::int64_t faultQpc = g_fatalFaultQpc.load();
  const double sinceFaultMs =
    faultQpc != 0 ? static_cast<double>(QpcNow() - faultQpc) * 1000.0 / static_cast<double>(frequency.QuadPart) : -1.0;
  const int holdMs = g_unhandledHoldMs.load();
  spdlog::warn("CrashTester: top-level filter reached {:.1f} ms after the fault on tid={}; the filter under it is {}; "
               "holding {} ms",
    sinceFaultMs, GetCurrentThreadId(), DescribeCodeAddress(reinterpret_cast<const void*>(under)), holdMs);
  spdlog::default_logger()->flush();
  if (holdMs > 0) {
    Sleep(static_cast<DWORD>(holdMs));
    spdlog::warn("CrashTester: hold over, calling the filter under the probe");
    spdlog::default_logger()->flush();
  }
  return under ? under(exception) : EXCEPTION_CONTINUE_SEARCH;
}

// Puts the probe on top and returns the filter that was there.
LPTOP_LEVEL_EXCEPTION_FILTER PutProbeOnTop()
{
  const auto previous = SetUnhandledExceptionFilter(ProbeTopLevelFilter);
  if (previous != ProbeTopLevelFilter) {
    g_filterUnderProbe.store(previous);
  }
  return previous;
}

// Registered last in the vectored chain, so it runs after any handler that
// sets the top-level filter while an exception is dispatched. Acts once, on
// the fault the scenario leaves unhandled; no logging here.
LONG CALLBACK ProbeLastVectoredHandler(EXCEPTION_POINTERS* exception)
{
  if (exception && exception->ExceptionRecord &&
      exception->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && g_probeArmed.exchange(false)) {
    g_fatalFaultQpc.store(QpcNow());
    PutProbeOnTop();
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

void StartTopLevelFilterProbe()
{
  static std::atomic_bool s_vectoredHandlerAdded{ false };
  if (!s_vectoredHandlerAdded.exchange(true)) {
    AddVectoredExceptionHandler(/*First=*/0, ProbeLastVectoredHandler);
  }
  const auto previous = PutProbeOnTop();
  spdlog::warn("CrashTester: top-level filter before the scenario: {}",
    DescribeCodeAddress(reinterpret_cast<const void*>(previous)));
  spdlog::default_logger()->flush();
}

// Whether something took the top-level filter back while a handled exception
// was dispatched; the probe goes back on top either way.
void LogTopLevelFilterAfterHandledFault(int index)
{
  const auto current = PutProbeOnTop();
  if (current == ProbeTopLevelFilter) {
    spdlog::warn("CrashTester: after handled fault {} the probe was still the top-level filter", index);
  } else {
    spdlog::warn("CrashTester: after handled fault {} the top-level filter was {} (set while the exception was "
                 "dispatched)",
      index, DescribeCodeAddress(reinterpret_cast<const void*>(current)));
  }
  spdlog::default_logger()->flush();
}

// The log line comes first: nothing runs after the fault.
void RaiseUnhandledEngineFault(void* unreadable, int index, int count)
{
  g_probeArmed.store(true);
  spdlog::warn("CrashTester: fault {} of {} on the game's task thread tid={} is not caught: the game crashes now",
    index, count, GetCurrentThreadId());
  spdlog::default_logger()->flush();
  const char* name = nullptr;
  EngineFault(unreadable, &name, false);
}

// The longest time this thread went without running in the next `seconds`.
// MiniDumpWriteDump suspends every thread of the game, this one included, so
// a dump written by the helper shows up here as one long gap.
std::uint32_t LongestPauseMs(int seconds)
{
  using Clock = std::chrono::steady_clock;
  const auto until = Clock::now() + std::chrono::seconds(seconds);
  auto before = Clock::now();
  std::chrono::milliseconds longest{ 0 };
  for (;;) {
    Sleep(5);
    const auto now = Clock::now();
    longest = std::max(longest, std::chrono::duration_cast<std::chrono::milliseconds>(now - before));
    before = now;
    if (now >= until) {
      break;
    }
  }
  return static_cast<std::uint32_t>(longest.count());
}

// Scenario Delete: the same fault handled twice, then left unhandled on the
// game's task thread, so the helper meets a real crash at an address it has
// stopped dumping up front (ADR-0031, decision 2: it must find that the game
// did not recover and write the dump then, or record the exception when the
// game is already gone).
constexpr int kHandledBeforeUnhandled = 2;

// fatalIndex 0: every fault is caught. Otherwise that fault is not caught.
void RepeatHandledEngineFault(const char* what, int count, int fatalIndex)
{
  const int intervalSec = g_repeatIntervalSec.load();
  spdlog::warn("CrashTester: {} ({} times, {} s apart)", what, count, intervalSec);
  spdlog::default_logger()->flush();
  std::thread([count, intervalSec, fatalIndex] {
    void* const unreadable = UnreadablePage();
    auto* const tasks = SKSE::GetTaskInterface();
    if (!unreadable || !tasks) {
      spdlog::warn("CrashTester: repeated handled fault not started (no unreadable page or no SKSE task interface)");
    } else if (fatalIndex != 0) {
      StartTopLevelFilterProbe();
    }
    for (int index = 1; unreadable && tasks && index <= count; ++index) {
      if (index == fatalIndex) {
        tasks->AddTask([unreadable, index, count] { RaiseUnhandledEngineFault(unreadable, index, count); });
      } else if (index % 2 == 1) {
        tasks->AddTask([unreadable, index, count] {
          RaiseHandledEngineFault(unreadable, index, count, "the game's task thread");
        });
      } else {
        RaiseHandledEngineFault(unreadable, index, count, "a CrashTester.dll thread");
      }
      const std::uint32_t pauseMs = LongestPauseMs(intervalSec);
      spdlog::warn("CrashTester: handled fault {} of {}: the longest pause in the {} s after it was {} ms", index,
        count, intervalSec, pauseMs);
      spdlog::default_logger()->flush();
      if (fatalIndex != 0 && index < fatalIndex) {
        LogTopLevelFilterAfterHandledFault(index);
      }
    }
    spdlog::warn("CrashTester: repeated handled fault finished");
    spdlog::default_logger()->flush();
    g_repeatRunning.store(false);
  }).detach();
}

void CrashOnNewThread()
{
  spdlog::warn("CrashTester: F8 access violation on a thread of its own");
  spdlog::default_logger()->flush();
  std::thread([] { CrashOnOwnThread(); }).detach();
}

void SpinJobThread()
{
  RunOnMainThread("F10 job thread spinning for 45 s", [] {
    SpinInPlugin();
    g_freezeRunning.store(false);
    spdlog::warn("CrashTester: F10 spin released");
    spdlog::default_logger()->flush();
  });
}

void HotkeyLoop(const std::stop_token& stop)
{
  // A key counts as pressed when it is down now and was up at the previous
  // poll. GetAsyncKeyState's "pressed since the last call" bit is shared with
  // every other caller, and SkyrimDiag samples F4 every 25 ms for its Alt+F4
  // log (ADR-0022), so that bit was mostly gone by the time this loop looked
  // and Ctrl+Shift+F4 often did nothing (2026-10-31).
  std::array<bool, 12> wasDown{};
  bool insertWasDown = false;
  bool deleteWasDown = false;
  bool endWasDown = false;
  bool homeWasDown = false;
  bool pageUpWasDown = false;
  bool pageDownWasDown = false;
  while (!stop.stop_requested()) {
    const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    const auto pressed = [&](int key) {
      const bool down = (GetAsyncKeyState(key) & 0x8000) != 0;
      bool& before = wasDown[static_cast<std::size_t>(key - VK_F1)];
      const bool edge = down && !before;
      before = down;
      return edge;
    };
    // Read every key so a key held from before the chord does not fire later.
    const bool f1 = pressed(VK_F1);
    const bool f2 = pressed(VK_F2);
    const bool f3 = pressed(VK_F3);
    const bool f4 = pressed(VK_F4);
    const bool f5 = pressed(VK_F5);
    const bool f6 = pressed(VK_F6);
    const bool f7 = pressed(VK_F7);
    const bool f8 = pressed(VK_F8);
    const bool f9 = pressed(VK_F9);
    const bool f10 = pressed(VK_F10);
    const bool f11 = pressed(VK_F11);
    const bool insertDown = (GetAsyncKeyState(VK_INSERT) & 0x8000) != 0;
    const bool insert = insertDown && !insertWasDown;
    insertWasDown = insertDown;
    const bool deleteDown = (GetAsyncKeyState(VK_DELETE) & 0x8000) != 0;
    const bool del = deleteDown && !deleteWasDown;
    deleteWasDown = deleteDown;
    const bool endDown = (GetAsyncKeyState(VK_END) & 0x8000) != 0;
    const bool end = endDown && !endWasDown;
    endWasDown = endDown;
    const bool homeDown = (GetAsyncKeyState(VK_HOME) & 0x8000) != 0;
    const bool home = homeDown && !homeWasDown;
    homeWasDown = homeDown;
    const bool pageUpDown = (GetAsyncKeyState(VK_PRIOR) & 0x8000) != 0;
    const bool pageUp = pageUpDown && !pageUpWasDown;
    pageUpWasDown = pageUpDown;
    const bool pageDownDown = (GetAsyncKeyState(VK_NEXT) & 0x8000) != 0;
    const bool pageDown = pageDownDown && !pageDownWasDown;
    pageDownWasDown = pageDownDown;
    if (ctrl && shift) {
      if (insert && !g_repeatRunning.exchange(true)) {
        RepeatHandledEngineFault(
          "Insert access violation inside SkyrimSE.exe, caught every time", g_repeatCount.load(), 0);
      }
      if (del && !g_crashQueued.load() && !g_repeatRunning.exchange(true)) {
        g_crashQueued.store(true);
        RepeatHandledEngineFault("Delete access violation inside SkyrimSE.exe, caught twice and then not caught",
          kHandledBeforeUnhandled + 1, kHandledBeforeUnhandled + 1);
      }
      if ((f7 || f8 || f9) && !g_crashQueued.exchange(true)) {
        if (f7) {
          OpenJournalWith(SinkAction::kCrash, "F7 access violation in the Journal Menu event sink");
        } else if (f8) {
          CrashOnNewThread();
        } else {
          RunOnMainThread("F9 stack overflow", [] { spdlog::warn("CrashTester: depth {}", Recurse(0)); });
        }
      }
      if (f5 && !g_crashQueued.exchange(true)) {
        CaughtThenRealCrash("F5 caught access violation, then a real one on a different thread", false);
      }
      if (pageDown && !g_crashQueued.exchange(true)) {
        CaughtThenRealCrash("PageDown caught access violation, then a real one on the same thread", true);
      }
      if (end && !g_crashQueued.exchange(true)) {
        RunOnMainThread("End call through an empty function pointer", [] { CallEmptyFunctionPointer(); });
      }
      if (home && !g_crashQueued.exchange(true)) {
        RunOnMainThread("Home FormID used as a form pointer", [] { (void)ReadFormTypeThroughFormId(); });
      }
      if (pageUp && !g_crashQueued.exchange(true)) {
        RunOnMainThread("PageUp access violation inside a C++ catch block", [] { ThrowCaughtThenAccessViolation(); });
      }
      if (f10 && !g_freezeRunning.exchange(true)) {
        SpinJobThread();
      }
      if (f11) {
        OpenJournalWith(SinkAction::kHold, "F11 Journal Menu event sink held for 45 s");
      }
      if ((f1 || f2 || f3 || f6) && !g_crashQueued.exchange(true)) {
        if (f1) {
          RunOnMainThread("F1 access violation with the crosshair reference in RCX", [] {
            auto* ref = CrosshairOrPlayer();
            spdlog::warn("CrashTester: target formID={:08X}", ref ? ref->GetFormID() : 0u);
            spdlog::default_logger()->flush();
            AccessViolationWith(ref);
          });
        } else if (f2) {
          RunOnMainThread("F2 breakpoint", [] { Breakpoint(); });
        } else if (f3) {
          StartCaughtThrowNoise();
          RunOnMainThread("F3 unhandled C++ exception", [] { ThrowUnhandled(); });
        } else {
          RunOnMainThread("F6 corrupt reference passed to SkyrimSE.exe", [] { EngineFaultWithCorruptReference(); });
        }
      }
      if (f4 && !g_freezeRunning.exchange(true)) {
        RunOnMainThread("F4 main thread held for 45 s", [] {
          HoldMainThread();
          g_freezeRunning.store(false);
          spdlog::warn("CrashTester: F4 freeze released");
          spdlog::default_logger()->flush();
        });
      }
    }
    Sleep(50);
  }
}

std::jthread* g_hotkeys = nullptr;

// ---- unattended runs (CrashTester.ini next to the DLL) ----
// [CrashTester]
// AutoScenario=1..19 (1: freeze twice, then F1 on the nearest NPC; 2: F2;
//                     3: F3; 4: F6; 5: F7; 6: F8; 7: F9; 8: F10; 9: F11;
//                     10: F5; 11: Insert; 12: Delete; 13: End; 14: Home;
//                     15: PageUp; 16: PageDown; 17: freeze the main menu twice without loading a save;
//                     18: a handled breakpoint, then an unhandled C++ exception;
//                     19: stop inside the handler of an access violation, on the main menu).
//                     0 or missing: hotkeys only.
// SaveName=<save file name without .ess>, loaded from the main menu
// StartDelaySec=20   seconds after the save has loaded
// RepeatCount=6        how many times the Insert scenario faults (1..50)
// RepeatIntervalSec=15 seconds between its faults (5..120), and between
//                      those of the Delete scenario; both also apply to the
//                      hotkeys
// UnhandledHoldMs=0    how long the Delete scenario's top-level filter probe
//                      holds the crashing thread before it calls the filter
//                      under it (0..60000)

struct AutoConfig
{
  int scenario = 0;
  std::string saveName;
  int startDelaySec = 20;
};

AutoConfig g_auto{};

// The SKSE log folder first: it is a real folder, while a file added to an
// MO2 mod folder stays invisible until MO2 refreshes.
std::wstring IniPath()
{
  if (auto dir = SKSE::log::log_directory()) {
    const auto ini = *dir / "CrashTester.ini";
    if (GetFileAttributesW(ini.c_str()) != INVALID_FILE_ATTRIBUTES) {
      return ini.wstring();
    }
  }
  HMODULE self = nullptr;
  GetModuleHandleExW(
    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
    reinterpret_cast<LPCWSTR>(&IniPath), &self);
  wchar_t path[MAX_PATH]{};
  GetModuleFileNameW(self, path, MAX_PATH);
  std::wstring ini(path);
  const auto slash = ini.find_last_of(L"\\/");
  return ini.substr(0, slash == std::wstring::npos ? 0 : slash + 1) + L"CrashTester.ini";
}

AutoConfig ReadAutoConfig()
{
  const auto ini = IniPath();
  AutoConfig cfg{};
  cfg.scenario = static_cast<int>(GetPrivateProfileIntW(L"CrashTester", L"AutoScenario", 0, ini.c_str()));
  cfg.startDelaySec = static_cast<int>(GetPrivateProfileIntW(L"CrashTester", L"StartDelaySec", 20, ini.c_str()));
  g_repeatCount.store(
    std::clamp(static_cast<int>(GetPrivateProfileIntW(L"CrashTester", L"RepeatCount", 6, ini.c_str())), 1, 50));
  g_repeatIntervalSec.store(
    std::clamp(static_cast<int>(GetPrivateProfileIntW(L"CrashTester", L"RepeatIntervalSec", 15, ini.c_str())), 5, 120));
  g_unhandledHoldMs.store(
    std::clamp(static_cast<int>(GetPrivateProfileIntW(L"CrashTester", L"UnhandledHoldMs", 0, ini.c_str())), 0, 60000));
  wchar_t save[260]{};
  GetPrivateProfileStringW(L"CrashTester", L"SaveName", L"", save, 260, ini.c_str());
  char saveA[520]{};
  WideCharToMultiByte(CP_ACP, 0, save, -1, saveA, sizeof(saveA), nullptr, nullptr);
  cfg.saveName = saveA;
  return cfg;
}

RE::Actor* NearestNpc()
{
  auto* player = RE::PlayerCharacter::GetSingleton();
  auto* lists = RE::ProcessLists::GetSingleton();
  if (!player || !lists) {
    return nullptr;
  }
  RE::Actor* best = nullptr;
  float bestDistance = 0.0f;
  for (auto& handle : lists->highActorHandles) {
    auto actor = handle.get();
    if (!actor || actor.get() == player || actor->IsDead()) {
      continue;
    }
    const float distance = actor->GetPosition().GetDistance(player->GetPosition());
    if (!best || distance < bestDistance) {
      best = actor.get();
      bestDistance = distance;
    }
  }
  return best;
}

void WaitForFreezeToEnd()
{
  while (g_freezeRunning.load()) {
    Sleep(500);
  }
}

void RunAutoScenario()
{
  spdlog::warn("CrashTester: auto scenario {} starts in {} s", g_auto.scenario, g_auto.startDelaySec);
  spdlog::default_logger()->flush();
  Sleep(static_cast<DWORD>(g_auto.startDelaySec) * 1000u);
  switch (g_auto.scenario) {
  case 1:
    for (int round = 1; round <= 2; ++round) {
      g_freezeRunning.store(true);
      RunOnMainThread(round == 1 ? "auto freeze 1 of 2 (45 s)" : "auto freeze 2 of 2 (45 s)", [] {
        HoldMainThread();
        g_freezeRunning.store(false);
        spdlog::warn("CrashTester: auto freeze released");
        spdlog::default_logger()->flush();
      });
      Sleep(2000);
      WaitForFreezeToEnd();
      Sleep(20000);
    }
    RunOnMainThread("auto F1 access violation with the nearest NPC in RCX", [] {
      RE::TESObjectREFR* ref = NearestNpc();
      if (!ref) {
        ref = RE::PlayerCharacter::GetSingleton();
      }
      spdlog::warn("CrashTester: target formID={:08X} name={}", ref ? ref->GetFormID() : 0u,
        ref ? ref->GetDisplayFullName() : "");
      spdlog::default_logger()->flush();
      AccessViolationWith(ref);
    });
    break;
  case 2:
    RunOnMainThread("auto F2 breakpoint", [] { Breakpoint(); });
    break;
  case 3:
    StartCaughtThrowNoise();
    RunOnMainThread("auto F3 unhandled C++ exception", [] { ThrowUnhandled(); });
    break;
  case 4:
    RunOnMainThread("auto F6 corrupt reference passed to SkyrimSE.exe", [] { EngineFaultWithCorruptReference(); });
    break;
  case 5:
    OpenJournalWith(SinkAction::kCrash, "auto F7 access violation in the Journal Menu event sink");
    break;
  case 6:
    CrashOnNewThread();
    break;
  case 7:
    RunOnMainThread("auto F9 stack overflow", [] { spdlog::warn("CrashTester: depth {}", Recurse(0)); });
    break;
  case 8:
    g_freezeRunning.store(true);
    SpinJobThread();
    break;
  case 9:
    OpenJournalWith(SinkAction::kHold, "auto F11 Journal Menu event sink held for 45 s");
    break;
  case 10:
    if (!g_crashQueued.exchange(true)) {
      CaughtThenRealCrash("auto F5 caught access violation, then a real one on a different thread", false);
    }
    break;
  case 11:
    if (!g_repeatRunning.exchange(true)) {
      RepeatHandledEngineFault(
        "auto Insert access violation inside SkyrimSE.exe, caught every time", g_repeatCount.load(), 0);
    }
    break;
  case 12:
    if (!g_crashQueued.exchange(true) && !g_repeatRunning.exchange(true)) {
      RepeatHandledEngineFault("auto Delete access violation inside SkyrimSE.exe, caught twice and then not caught",
        kHandledBeforeUnhandled + 1, kHandledBeforeUnhandled + 1);
    }
    break;
  case 13:
    RunOnMainThread("auto End call through an empty function pointer", [] { CallEmptyFunctionPointer(); });
    break;
  case 14:
    RunOnMainThread("auto Home FormID used as a form pointer", [] { (void)ReadFormTypeThroughFormId(); });
    break;
  case 15:
    RunOnMainThread("auto PageUp access violation inside a C++ catch block", [] { ThrowCaughtThenAccessViolation(); });
    break;
  case 16:
    if (!g_crashQueued.exchange(true)) {
      CaughtThenRealCrash("auto PageDown caught access violation, then a real one on the same thread", true);
    }
    break;
  case 18:
    RunOnMainThread("auto handled breakpoint, then an unhandled C++ exception",
      [] { HandledBreakpointThenUnhandledThrow(); });
    break;
  default:
    break;
  }
}

// Scenario 17 exercises recovery and repeat grouping without loading a save.
// Queue the same call site twice, only on the main menu. A delayed or lost
// callback never causes a second task to pile up behind it.
void RunMainMenuFreezes()
{
  Sleep(static_cast<DWORD>(std::clamp(g_auto.startDelaySec, 5, 120)) * 1000u);
  for (int round = 1; round <= 2; ++round) {
    auto* tasks = SKSE::GetTaskInterface();
    if (!tasks) return;
    auto done = std::make_shared<std::atomic_int>(0);
    tasks->AddUITask([round, done] {
      auto* ui = RE::UI::GetSingleton();
      if (!ui || !ui->IsMenuOpen(RE::MainMenu::MENU_NAME) || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) {
        spdlog::warn("CrashTester: skipping menu freeze outside the ready main menu");
        done->store(-1);
        return;
      }
      spdlog::warn("CrashTester: main menu freeze {} of 2 starts (20 s)", round);
      spdlog::default_logger()->flush();
      Sleep(20000);
      spdlog::warn("CrashTester: main menu freeze {} of 2 released", round);
      spdlog::default_logger()->flush();
      done->store(1);
    });
    for (int i = 0; i < 120 && !done->load(); ++i) Sleep(500);
    if (done->load() != 1 || round == 2) return;
    Sleep(20000);
  }
}

// Scenario 19: what NVIDIA Streamline did on 2026-12-23 (ADR-0055). Its handler
// around Present wrote a dump inside the game after each fault. The frames
// between still moved the heartbeat, until one of those dumps never ended.
int HandleSlowly(int holdMs)
{
  spdlog::warn("CrashTester: in the handler for {} ms, tid={}", holdMs, GetCurrentThreadId());
  spdlog::default_logger()->flush();
  Sleep(static_cast<DWORD>(holdMs));
  return EXCEPTION_EXECUTE_HANDLER;
}

// Nothing with a destructor may live in a function that uses __try.
__declspec(noinline) void FaultWithSlowHandler(int holdMs)
{
  __try {
    *reinterpret_cast<volatile int*>(std::uintptr_t{ 8 }) = holdMs;
  } __except (HandleSlowly(holdMs)) {
  }
}

void RunStopInHandler()
{
  Sleep(static_cast<DWORD>(std::clamp(g_auto.startDelaySec, 5, 120)) * 1000u);
  for (const int holdMs : { 1500, 1500, 90000 }) {
    auto* tasks = SKSE::GetTaskInterface();
    if (!tasks) return;
    auto done = std::make_shared<std::atomic_bool>(false);
    tasks->AddUITask([holdMs, done] {
      FaultWithSlowHandler(holdMs);
      spdlog::warn("CrashTester: handled after {} ms", holdMs);
      spdlog::default_logger()->flush();
      done->store(true);
    });
    for (int i = 0; i < 6000 && !done->load(); ++i) Sleep(20);
    Sleep(200);  // some frames, so the heartbeat moves
  }
}

// The scenarios that need no save.
bool RunsOnMainMenu(int scenario)
{
  return scenario == 17 || scenario == 19;
}

class MainMenuWatcher final : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
{
public:
  RE::BSEventNotifyControl ProcessEvent(
    const RE::MenuOpenCloseEvent* event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
  {
    if (event && event->opening && event->menuName == RE::MainMenu::MENU_NAME && !loadRequested_.exchange(true)) {
      if (RunsOnMainMenu(g_auto.scenario)) {
        std::thread(g_auto.scenario == 17 ? RunMainMenuFreezes : RunStopInHandler).detach();
        return RE::BSEventNotifyControl::kContinue;
      }
      std::thread([] {
        Sleep(3000);
        spdlog::warn("CrashTester: loading save {}", g_auto.saveName);
        spdlog::default_logger()->flush();
        if (auto* tasks = SKSE::GetTaskInterface()) {
          tasks->AddTask([] {
            if (auto* manager = RE::BGSSaveLoadManager::GetSingleton()) {
              manager->Load(g_auto.saveName.c_str());
            }
          });
        }
      }).detach();
    }
    return RE::BSEventNotifyControl::kContinue;
  }

private:
  std::atomic_bool loadRequested_{ false };
};

MainMenuWatcher g_mainMenuWatcher;
std::atomic_bool g_scenarioStarted{ false };

void OnSkseMessage(SKSE::MessagingInterface::Message* message)
{
  if (message && message->type == SKSE::MessagingInterface::kDataLoaded) {
    if (auto* ui = RE::UI::GetSingleton()) {
      ui->AddEventSink<RE::MenuOpenCloseEvent>(&g_journalSink);
    }
  }
  if (!message || g_auto.scenario <= 0) {
    return;
  }
  if (message->type == SKSE::MessagingInterface::kDataLoaded && (RunsOnMainMenu(g_auto.scenario) || !g_auto.saveName.empty())) {
    if (auto* ui = RE::UI::GetSingleton()) {
      ui->AddEventSink<RE::MenuOpenCloseEvent>(&g_mainMenuWatcher);
    }
  } else if (!RunsOnMainMenu(g_auto.scenario) && message->type == SKSE::MessagingInterface::kPostLoadGame &&
             message->data != nullptr &&  // null when the load failed
             !g_scenarioStarted.exchange(true)) {
    std::thread(RunAutoScenario).detach();
  }
}

}  // namespace

SKSEPluginLoad(const SKSE::LoadInterface* skse)
{
  SKSE::Init(skse);
  if (auto dir = SKSE::log::log_directory()) {
    auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>((*dir / "CrashTester.log").string(), true);
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("CrashTester", std::move(sink)));
  }
  g_auto = ReadAutoConfig();
  spdlog::warn("CrashTester loaded: Ctrl+Shift+F1 AV, F2 breakpoint, F3 C++ exception, F4 freeze 45 s, "
               "F5 second fault on another thread, F6 engine fault, "
               "F7 event sink AV, F8 own-thread AV, F9 stack overflow, F10 spin freeze, F11 event sink freeze, "
               "End empty function pointer call, Home FormID used as a form pointer, "
               "PageUp AV in catch block, PageDown second fault on the same thread, "
               "Insert repeated handled AV ({} times, {} s apart), Delete handled AV twice then unhandled "
               "(top-level filter hold {} ms); AutoScenario={} SaveName={}",
    g_repeatCount.load(), g_repeatIntervalSec.load(), g_unhandledHoldMs.load(), g_auto.scenario, g_auto.saveName);
  spdlog::default_logger()->flush();
  if (auto* messaging = SKSE::GetMessagingInterface()) {
    messaging->RegisterListener(OnSkseMessage);
  }
  g_hotkeys = new std::jthread(HotkeyLoop);
  return true;
}
#endif
