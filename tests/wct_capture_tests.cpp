// The wait-chain capture (helper/src/WctCapture.cpp) against real processes:
// this program started again with many threads, or with threads in every kind
// of wait the capture tells apart.

#include <Windows.h>
#include <wct.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <nlohmann/json.hpp>

#include "HelperRuntimeTestUtils.h"
#include "SkyrimDiagHelper/WctCapture.h"

using skydiag::helper::CaptureWct;
using skydiag::helper::WctCaptureLimits;
using skydiag::tests::runtime::Require;

namespace {

HANDLE NamedEvent(const wchar_t* what, DWORD pid)
{
  const std::wstring name = L"Local\\skydiag_wct_" + std::wstring(what) + L"_" + std::to_wstring(pid);
  HANDLE event = CreateEventW(nullptr, TRUE, FALSE, name.c_str());
  Require(event != nullptr, "the child process event");
  return event;
}

// The child's threads that the tests name.
struct ChildThreads
{
  DWORD lockOwner;    // holds the lock the main thread waits on
  DWORD cycle[2];     // each holds the lock the other waits on
  DWORD sleeper;
  DWORD spinner;
  DWORD idleWorker;   // a pool thread without work
  DWORD sender;       // in SendMessage to a window whose thread does not answer
  DWORD mutexWaiter;
  DWORD threadWaiter;     // waits for the lock's holder to end
  DWORD orphanWaiter;     // waits on a lock whose holder has ended
  DWORD conditionWaiter;  // a condition variable
  DWORD addressWaiter;    // WaitOnAddress
  DWORD eventWaiter;
  DWORD suspended;    // waits on the lock the main thread waits on, then suspended
};

ChildThreads& SharedThreads(DWORD pid)
{
  const std::wstring name = L"Local\\skydiag_wct_threads_" + std::to_wstring(pid);
  const HANDLE mapping =
    CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(ChildThreads), name.c_str());
  Require(mapping != nullptr, "the child process's list of threads");
  auto* view = static_cast<ChildThreads*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(ChildThreads)));
  Require(view != nullptr, "a view of the child process's list of threads");
  return *view;
}

DWORD WINAPI WaitForEvent(void* event)
{
  WaitForSingleObject(event, INFINITE);
  return 0;
}

template <class Body>
HANDLE StartThread(DWORD& tid, Body body)
{
  const HANDLE thread = CreateThread(
    nullptr, 0, [](void* p) -> DWORD { (*static_cast<Body*>(p))(); return 0; }, new Body(body), 0, &tid);
  Require(thread != nullptr, "a thread of the child process");
  return thread;
}

DWORD WINAPI WaitForEvents(void* event)
{
  const HANDLE both[] = { event, event };
  WaitForMultipleObjects(2, both, FALSE, INFINITE);
  return 0;
}

// The process a capture looks at: `idle` threads that wait on nothing of note,
// started first, half of them on two objects at once, then one thread in each
// other kind of wait when `kinds`, then two in a deadlock. The main thread
// waits on a lock.
int RunChild(int idle, bool kinds)
{
  static CRITICAL_SECTION mainLock;
  static CRITICAL_SECTION cycleLocks[2];
  InitializeCriticalSection(&mainLock);
  static HANDLE never = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  auto& threads = SharedThreads(GetCurrentProcessId());
  for (int i = 0; i < idle; ++i) {
    const HANDLE thread = CreateThread(
      nullptr, 64 * 1024, i % 2 ? WaitForEvents : WaitForEvent, never, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    Require(thread != nullptr, "an idle thread of the child process");
    CloseHandle(thread);
  }

  static HANDLE held = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  static HANDLE lockOwner = StartThread(threads.lockOwner, [] {
    EnterCriticalSection(&mainLock);
    SetEvent(held);
    WaitForEvents(never);
  });
  WaitForSingleObject(held, INFINITE);

  if (kinds) {
    DWORD unused = 0;
    StartThread(threads.sleeper, [] { Sleep(INFINITE); });
    StartThread(threads.spinner, [] { for (volatile long i = 0;; i = i + 1) {} });
    static HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0);
    StartThread(threads.idleWorker, [] {
      DWORD bytes = 0;
      ULONG_PTR key = 0;
      OVERLAPPED* overlapped = nullptr;
      GetQueuedCompletionStatus(port, &bytes, &key, &overlapped, INFINITE);
    });
    static HWND window = nullptr;
    StartThread(unused, [] {
      window = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 1, 1, HWND_MESSAGE, nullptr, nullptr, nullptr);
      SetEvent(held);
      WaitForSingleObject(never, INFINITE);
    });
    WaitForSingleObject(held, INFINITE);
    StartThread(threads.sender, [] { SendMessageW(window, WM_NULL, 0, 0); });
    static HANDLE mutex = CreateMutexW(nullptr, TRUE, nullptr);
    StartThread(threads.mutexWaiter, [] { WaitForSingleObject(mutex, INFINITE); });
    StartThread(threads.threadWaiter, [] { WaitForSingleObject(lockOwner, INFINITE); });
    static CRITICAL_SECTION orphan;
    InitializeCriticalSection(&orphan);
    WaitForSingleObject(StartThread(unused, [] { EnterCriticalSection(&orphan); }), INFINITE);
    StartThread(threads.orphanWaiter, [] { EnterCriticalSection(&orphan); });
    StartThread(threads.conditionWaiter, [] {
      static SRWLOCK lock = SRWLOCK_INIT;
      static CONDITION_VARIABLE condition = CONDITION_VARIABLE_INIT;
      AcquireSRWLockExclusive(&lock);
      for (;;) {
        SleepConditionVariableSRW(&condition, &lock, INFINITE, 0);
      }
    });
    StartThread(threads.addressWaiter, [] {
      static volatile LONG value = 0;
      LONG zero = 0;
      for (;;) {
        WaitOnAddress(&value, &zero, sizeof(zero), INFINITE);
      }
    });
    StartThread(threads.eventWaiter, [] { WaitForSingleObject(never, INFINITE); });
    const HANDLE waiter = StartThread(threads.suspended, [] { EnterCriticalSection(&mainLock); });
    Sleep(200);
    SuspendThread(waiter);
  }

  static HANDLE bothHeld[2];
  for (int i = 0; i < 2; ++i) {
    InitializeCriticalSection(&cycleLocks[i]);
    bothHeld[i] = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  }
  for (int i = 0; i < 2; ++i) {
    StartThread(threads.cycle[i], [i] {
      EnterCriticalSection(&cycleLocks[i]);
      SetEvent(bothHeld[i]);
      WaitForSingleObject(bothHeld[1 - i], INFINITE);
      EnterCriticalSection(&cycleLocks[1 - i]);
    });
  }
  SetEvent(NamedEvent(L"ready", GetCurrentProcessId()));
  EnterCriticalSection(&mainLock);
  return 0;
}

// What GetThreadWaitChain itself says of a thread.
struct SystemChain
{
  bool cycle = false;
  DWORD waitTime = 0;
  DWORD contextSwitches = 0;
  // Object type, object status, thread id (0 for a lock).
  std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>> nodes;
};

SystemChain AskTheSystem(DWORD tid)
{
  static const HWCT session = OpenThreadWaitChainSession(0, nullptr);
  SystemChain chain;
  DWORD count = WCT_MAX_NODE_COUNT;
  WAITCHAIN_NODE_INFO nodes[WCT_MAX_NODE_COUNT]{};
  BOOL cycle = FALSE;
  Require(
    GetThreadWaitChain(session, 0, WCTP_GETINFO_ALL_FLAGS, tid, &count, nodes, &cycle) != 0, "the chain of a thread");
  chain.cycle = cycle != FALSE;
  chain.waitTime = nodes[0].ThreadObject.WaitTime;
  chain.contextSwitches = nodes[0].ThreadObject.ContextSwitches;
  for (DWORD i = 0; i < count; ++i) {
    const bool thread = nodes[i].ObjectType == WctThreadType;
    chain.nodes.emplace_back(
      nodes[i].ObjectType, nodes[i].ObjectStatus, thread ? nodes[i].ThreadObject.ThreadId : 0u);
  }
  return chain;
}

// This program running as `arguments` says, its threads all started.
class Child
{
public:
  explicit Child(const std::wstring& arguments)
  {
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring command = L"\"" + std::wstring(self) + L"\" " + arguments;
    STARTUPINFOW startup{ sizeof(startup) };
    Require(
      CreateProcessW(
        nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, nullptr, &startup, &process_) != 0,
      "the child process");
    // A failed test ends this process at once; the child must not outlive it.
    const HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    Require(
      SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) &&
        AssignProcessToJobObject(job, process_.hProcess),
      "the job that ends the child process with this one");
    ResumeThread(process_.hThread);
    const HANDLE waits[] = { NamedEvent(L"ready", process_.dwProcessId), process_.hProcess };
    Require(WaitForMultipleObjects(2, waits, FALSE, 60'000) == WAIT_OBJECT_0, "the child process has started");
    CloseHandle(waits[0]);
    threads_ = SharedThreads(process_.dwProcessId);
    // The last threads to wait may still be on their way into the wait. Windows
    // Server 2025 (26100) never names the owner of a critical section.
    const ULONGLONG start = GetTickCount64();
    while (AskTheSystem(mainTid()).nodes.size() < 3 || !AskTheSystem(threads_.cycle[0]).cycle) {
      Require(GetTickCount64() - start < 60'000, "GetThreadWaitChain names the owner of a critical section");
      Sleep(20);
    }
  }
  ~Child()
  {
    TerminateProcess(process_.hProcess, 0);
    WaitForSingleObject(process_.hProcess, INFINITE);
    CloseHandle(process_.hThread);
    CloseHandle(process_.hProcess);
  }
  Child(const Child&) = delete;
  Child& operator=(const Child&) = delete;

  DWORD pid() const { return process_.dwProcessId; }
  DWORD mainTid() const { return process_.dwThreadId; }
  const ChildThreads& threads() const { return threads_; }

private:
  PROCESS_INFORMATION process_{};
  ChildThreads threads_{};
};

const nlohmann::json& Entry(const nlohmann::json& pass, DWORD tid)
{
  for (const auto& entry : pass.at("threads")) {
    if (entry.at("tid") == tid) {
      return entry;
    }
  }
  Require(false, "every thread has an entry");
  return pass;
}

// The entry says what the system says. `chain`: of the whole chain, not only
// of the thread itself.
bool SaysTheSame(const nlohmann::json& entry, const SystemChain& system, bool chain)
{
  const auto& nodes = entry.at("nodes");
  const auto& self = nodes.at(0).at("thread");
  if (self.at("waitTime") != system.waitTime || self.at("contextSwitches") != system.contextSwitches ||
      nodes[0].at("objectStatus") != std::get<1>(system.nodes[0])) {
    return false;
  }
  if (!chain) {
    return nodes.size() == 1 && entry.at("isCycle") == false;
  }
  if (nodes.size() != system.nodes.size() || entry.at("isCycle") != system.cycle) {
    return false;
  }
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    const auto& [type, status, tid] = system.nodes[i];
    if (nodes[i].at("objectType") != type || nodes[i].at("objectStatus") != status ||
        (nodes[i].contains("thread") ? nodes[i]["thread"].at("threadId").get<std::uint32_t>() : 0u) != tid) {
      return false;
    }
  }
  return true;
}

bool Read(const nlohmann::json& entry)
{
  return entry.value("chainRead", true);
}

nlohmann::json Capture(const Child& child, const WctCaptureLimits& limits)
{
  nlohmann::json wct;
  std::wstring error;
  Require(CaptureWct(child.pid(), child.mainTid(), nullptr, wct, &error, nullptr, limits), "the capture");
  Require(wct.at("passes").size() == 2 && wct.at("capture_passes") == 2, "two samples");
  Require(wct.at("threads") == wct["passes"][0].at("threads"), "the first sample is the main one");
  return wct;
}

void RequireTheMainThreadsLock(const Child& child, const nlohmann::json& pass)
{
  const auto& main = Entry(pass, child.mainTid());
  Require(
    main.at("nodes").size() == 3 && main["nodes"][2].at("thread").at("threadId") == child.threads().lockOwner,
    "the main thread's chain names the thread that holds its lock");
  Require(Read(Entry(pass, child.threads().lockOwner)), "the chain of the lock's holder is read too");
}

void RequireTheDeadlock(const Child& child, const nlohmann::json& wct)
{
  auto deadlock = std::vector<std::uint32_t>{ child.threads().cycle[0], child.threads().cycle[1] };
  std::sort(deadlock.begin(), deadlock.end());
  Require(
    wct.at("cycle_consensus") == true && wct.at("repeated_cycle_tids") == deadlock, "the deadlock is in both samples");
}

// The hang dump waits for this capture. One GetThreadWaitChain call costs a
// list of every thread in the system, so asking for each thread of a game
// with 4,589 of them held the dump back for 105 s (2026-12-24).
void TestAProcessWithManyThreadsDoesNotHoldTheDumpBack()
{
  constexpr int kThreads = 3000;
  constexpr DWORD kLimitMs = 10'000;
  const Child child(L"--threads " + std::to_wstring(kThreads));

  // Setting the crash event is how a capture is told to stop.
  const HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  const HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  std::thread limit([&] {
    if (WaitForSingleObject(done, kLimitMs) == WAIT_TIMEOUT) {
      SetEvent(stop);
    }
  });
  nlohmann::json wct;
  std::wstring error;
  const bool captured = CaptureWct(child.pid(), child.mainTid(), nullptr, wct, &error, stop);
  SetEvent(done);
  limit.join();
  Require(captured, "the capture of 3,000 threads ends within 10 s");
  CloseHandle(done);
  CloseHandle(stop);

  for (const auto& pass : wct.at("passes")) {
    Require(pass.at("threads").size() >= kThreads, "every thread is in each sample");
    for (const auto& entry : pass["threads"]) {
      Require(entry.at("nodes").at(0).at("thread").at("waitTime") > 0, "and says what the thread was doing");
    }
    RequireTheMainThreadsLock(child, pass);
    // Without its chain, only a thread that waits on two objects at once may
    // wait on a lock.
    Require(pass.at("chains_not_read") < kThreads / 2 + 100, "a wait on an event is known to be no lock");
  }
  // Of the two threads started last, behind 3,000 that wait on no lock.
  RequireTheDeadlock(child, wct);
}

// Threads that do not move between the capture and the question.
void TestEachThreadReadsAsTheSystemSaysIt()
{
  const Child child(L"--kinds 3");
  constexpr std::uint32_t kIntervalMs = 6000;
  const auto wct = Capture(child, { .sampleIntervalMs = kIntervalMs, .recheckMs = 3000 });
  const auto& first = wct["passes"][0];
  const auto& second = wct["passes"][1];
  Require(first.at("chains_not_read") == 0, "there is time for every chain");
  Require(second.at("taken_at_ms") >= kIntervalMs, "the second sample comes after the whole interval");

  const auto& threads = child.threads();
  for (const auto& entry : first.at("threads")) {
    const DWORD tid = entry.at("tid");
    if (tid != threads.spinner) {
      const auto system = AskTheSystem(tid);
      Require(SaysTheSame(entry, system, /*chain=*/true), "a thread and its chain in the first sample");
      const auto& again = Entry(second, tid);
      Require(SaysTheSame(again, system, Read(again)), "the thread in the second sample");
      Require(Read(again) || system.nodes.size() == 1, "the second sample reads every lock again");
    }
  }
  Require(
    Entry(first, threads.spinner)["nodes"][0].at("objectStatus") == WctStatusRunning, "a thread that runs is running");
  const auto chainLength = [&](DWORD tid) { return Entry(first, tid).at("nodes").size(); };
  Require(
    chainLength(threads.sender) > 1 && chainLength(threads.mutexWaiter) > 1 && chainLength(threads.threadWaiter) > 1 &&
      chainLength(threads.orphanWaiter) > 1 && chainLength(threads.cycle[1]) > 1,
    "each kind of wait on another thread is in the chains");
}

void TestWithoutTimeOnlyTheMainThreadsLockIsRead()
{
  const Child child(L"--kinds 3");
  const auto wct = Capture(child, { .sampleIntervalMs = 0, .recheckMs = 0 });
  const auto& threads = child.threads();
  for (const auto& pass : wct["passes"]) {
    RequireTheMainThreadsLock(child, pass);
    for (const DWORD tid : { threads.cycle[0], threads.cycle[1], threads.sender, threads.mutexWaiter,
           threads.threadWaiter, threads.orphanWaiter, threads.suspended }) {
      const auto& entry = Entry(pass, tid);
      Require(!Read(entry), "a chain that was not read is marked");
      Require(SaysTheSame(entry, AskTheSystem(tid), /*chain=*/false), "with what the thread was doing");
    }
    for (const DWORD tid : { threads.sleeper, threads.spinner, threads.idleWorker, threads.conditionWaiter,
           threads.addressWaiter, threads.eventWaiter }) {
      Require(Read(Entry(pass, tid)), "a thread that waits on no lock has no chain to read");
    }
  }
  Require(wct.at("cycle_consensus") == false, "a deadlock that was not read is not claimed");

  nlohmann::json other;
  Require(
    CaptureWct(child.pid(), threads.eventWaiter, nullptr, other, nullptr, nullptr, { .sampleIntervalMs = 0, .recheckMs = 0 }) &&
      other.at("passes").at(0).at("chains_read") == 1,
    "the main thread's chain is read whatever it waits on");
}

// A deadlock in one sample only does not count, so it is read again before
// other locks and however little time is left.
void TestADeadlockIsReadAgainWithoutTimeForOtherLocks()
{
  const Child child(L"--kinds 3");
  const auto wct = Capture(child, { .sampleIntervalMs = 6000, .recheckMs = 0 });
  const auto& second = wct["passes"][1];
  RequireTheDeadlock(child, wct);
  RequireTheMainThreadsLock(child, second);
  Require(!Read(Entry(second, child.threads().mutexWaiter)), "there was no time for another lock");
}

void TestACrashEndsTheCapture()
{
  const Child child(L"--kinds 3");
  const HANDLE crash = CreateEventW(nullptr, TRUE, TRUE, nullptr);
  nlohmann::json wct;
  std::wstring error;
  const ULONGLONG start = GetTickCount64();
  Require(
    !CaptureWct(child.pid(), child.mainTid(), nullptr, wct, &error, crash, { .sampleIntervalMs = 60'000 }),
    "a crash is captured first");
  Require(GetTickCount64() - start < 30'000, "without waiting for the second sample");
  CloseHandle(crash);
}

}  // namespace

int wmain(int argc, wchar_t** argv)
{
  if (argc == 3) {
    return RunChild(_wtoi(argv[2]), std::wstring(argv[1]) == L"--kinds");
  }
  SKYDIAG_RUN_TEST(TestAProcessWithManyThreadsDoesNotHoldTheDumpBack);
  SKYDIAG_RUN_TEST(TestEachThreadReadsAsTheSystemSaysIt);
  SKYDIAG_RUN_TEST(TestWithoutTimeOnlyTheMainThreadsLockIsRead);
  SKYDIAG_RUN_TEST(TestADeadlockIsReadAgainWithoutTimeForOtherLocks);
  SKYDIAG_RUN_TEST(TestACrashEndsTheCapture);
  return 0;
}
