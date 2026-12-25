// The wait-chain capture (helper/src/WctCapture.cpp) against real processes:
// this program started again with many threads, or with threads in every kind
// of wait the capture tells apart.

#include <Windows.h>
#include <wct.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "HelperRuntimeTestUtils.h"
#include "SkyrimDiagHelper/WctCapture.h"

using skydiag::helper::CaptureWct;
using skydiag::helper::WctCaptureLimits;
using skydiag::tests::runtime::Require;
using namespace std::chrono_literals;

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
  DWORD lockOwner;    // holds the lock the main thread waits on, and waits on a mutex
  DWORD mutexOwner;   // holds that mutex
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
  // On critical sections without debug info, whose owner GetThreadWaitChain
  // names on no Windows seen.
  DWORD bareWaiter;
  DWORD bareOrphanWaiter;
  DWORD bareCycle[2];
  DWORD mixedCycle[2];             // [0] waits on a mutex, [1] on a critical section
  DWORD sectionConditionWaiter;    // a condition variable, its section held by another thread
  DWORD sharedConditionWaiter;     // the same without debug info, and one more thread waits on that section
  DWORD sharedSectionWaiter;       // that thread
  DWORD shared2ConditionWaiter;    // the same, but the thread that waits is suspended
  DWORD behindCycle;               // waits on a lock of the deadlock without being part of it
  DWORD behindBareCycle;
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

// How many threads wait on the held critical section, from its LockCount.
long Waiters(const CRITICAL_SECTION& section)
{
  const long count = section.LockCount;
  return count < 0 && (count & 1) == 0 ? (-1 - count) >> 2 : 0;
}

// Starts two threads that each take one of the two locks and then wait on the
// other's.
template <class Take>
void StartDeadlock(DWORD (&tids)[2], Take take)
{
  const HANDLE taken[] = { CreateEventW(nullptr, TRUE, FALSE, nullptr), CreateEventW(nullptr, TRUE, FALSE, nullptr) };
  for (int i = 0; i < 2; ++i) {
    StartThread(tids[i], [i, take, mine = taken[i], other = taken[1 - i]] {
      take(i);
      SetEvent(mine);
      WaitForSingleObject(other, INFINITE);
      take(1 - i);
    });
  }
}

// Waits on the section after another thread does.
void WaitBehind(CRITICAL_SECTION& section)
{
  while (Waiters(section) == 0) {
    Sleep(10);
  }
  EnterCriticalSection(&section);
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
int RunChild(int idle, bool kinds, DWORD mainLockFlags)
{
  static CRITICAL_SECTION mainLock;
  static CRITICAL_SECTION cycleLocks[2];
  static CRITICAL_SECTION bareLock;
  InitializeCriticalSectionEx(&mainLock, 0, mainLockFlags);
  InitializeCriticalSection(&cycleLocks[0]);
  InitializeCriticalSection(&cycleLocks[1]);
  InitializeCriticalSectionEx(&bareLock, 0, CRITICAL_SECTION_NO_DEBUG_INFO);
  // The sections the tests look at and how many threads come to wait on each.
  static std::vector<std::pair<const CRITICAL_SECTION*, long>> awaited;
  awaited.emplace_back(&mainLock, kinds ? 2 : 1);
  static HANDLE never = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  auto& threads = SharedThreads(GetCurrentProcessId());
  for (int i = 0; i < idle; ++i) {
    const HANDLE thread = CreateThread(
      nullptr, 64 * 1024, i % 2 ? WaitForEvents : WaitForEvent, never, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    Require(thread != nullptr, "an idle thread of the child process");
    CloseHandle(thread);
  }

  static HANDLE held = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  static HANDLE ownersMutex = CreateMutexW(nullptr, FALSE, nullptr);
  StartThread(threads.mutexOwner, [] {
    WaitForSingleObject(ownersMutex, INFINITE);
    SetEvent(held);
    WaitForEvents(never);
  });
  WaitForSingleObject(held, INFINITE);
  static HANDLE lockOwner = StartThread(threads.lockOwner, [] {
    EnterCriticalSection(&mainLock);
    EnterCriticalSection(&bareLock);
    SetEvent(held);
    WaitForSingleObject(ownersMutex, INFINITE);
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
    static CRITICAL_SECTION orphan, bareOrphan;
    InitializeCriticalSection(&orphan);
    InitializeCriticalSectionEx(&bareOrphan, 0, CRITICAL_SECTION_NO_DEBUG_INFO);
    WaitForSingleObject(
      StartThread(unused, [] { EnterCriticalSection(&orphan); EnterCriticalSection(&bareOrphan); }), INFINITE);
    StartThread(threads.orphanWaiter, [] { EnterCriticalSection(&orphan); });
    StartThread(threads.bareOrphanWaiter, [] { EnterCriticalSection(&bareOrphan); });
    StartThread(threads.bareWaiter, [] { EnterCriticalSection(&bareLock); });

    static CRITICAL_SECTION bareLocks[2];
    for (auto& lock : bareLocks) {
      InitializeCriticalSectionEx(&lock, 0, CRITICAL_SECTION_NO_DEBUG_INFO);
    }
    StartDeadlock(threads.bareCycle, [](int i) { EnterCriticalSection(&bareLocks[i]); });
    static CRITICAL_SECTION mixedLock;
    InitializeCriticalSection(&mixedLock);
    static HANDLE mixedMutex = CreateMutexW(nullptr, FALSE, nullptr);
    StartDeadlock(threads.mixedCycle, [](int i) {
      if (i == 0) {
        EnterCriticalSection(&mixedLock);
      } else {
        WaitForSingleObject(mixedMutex, INFINITE);
      }
    });
    for (const auto* lock : { &orphan, &bareOrphan, &bareLock, &bareLocks[1], &mixedLock }) {
      awaited.emplace_back(lock, 1);
    }
    awaited.emplace_back(&bareLocks[0], 2);

    // A thread sleeps on a condition variable with each section, and one more
    // waits on the last three.
    static CRITICAL_SECTION conditionSections[4];
    DWORD* const sleepers[] = {
      &threads.sectionConditionWaiter, &unused, &threads.sharedConditionWaiter, &threads.shared2ConditionWaiter };
    DWORD* const waiters[] = { nullptr, &unused, &threads.sharedSectionWaiter, &unused };
    HANDLE lastWaiter = nullptr;
    for (int i = 0; i < 4; ++i) {
      InitializeCriticalSectionEx(&conditionSections[i], 0, i >= 2 ? CRITICAL_SECTION_NO_DEBUG_INFO : 0);
      StartThread(*sleepers[i], [i] {
        static CONDITION_VARIABLE conditions[4];
        EnterCriticalSection(&conditionSections[i]);
        SetEvent(held);
        SleepConditionVariableCS(&conditions[i], &conditionSections[i], INFINITE);
      });
      WaitForSingleObject(held, INFINITE);
      StartThread(unused, [i] {
        EnterCriticalSection(&conditionSections[i]);
        SetEvent(held);
        WaitForSingleObject(never, INFINITE);
      });
      WaitForSingleObject(held, INFINITE);
      if (waiters[i]) {
        lastWaiter = StartThread(*waiters[i], [i] { EnterCriticalSection(&conditionSections[i]); });
        awaited.emplace_back(&conditionSections[i], 1);
      }
    }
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
    SuspendThread(lastWaiter);
    StartThread(threads.behindBareCycle, [] { WaitBehind(bareLocks[0]); });
    StartThread(threads.behindCycle, [] { WaitBehind(cycleLocks[0]); });
  }

  awaited.emplace_back(&cycleLocks[0], kinds ? 2 : 1);
  awaited.emplace_back(&cycleLocks[1], 1);
  StartDeadlock(threads.cycle, [](int i) { EnterCriticalSection(&cycleLocks[i]); });
  DWORD unused = 0;
  StartThread(unused, [] {
    while (!std::all_of(awaited.begin(), awaited.end(), [](const auto& lock) { return Waiters(*lock.first) == lock.second; })) {
      Sleep(20);
    }
    // They are counted shortly before they wait.
    Sleep(200);
    SetEvent(NamedEvent(L"ready", GetCurrentProcessId()));
    // The tests ask about every thread they saw, so none may end.
    WaitForSingleObject(never, INFINITE);
  });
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
  DWORD count = 0;
  WAITCHAIN_NODE_INFO nodes[WCT_MAX_NODE_COUNT]{};
  BOOL cycle = FALSE;
  // On a busy PC the call can miss a thread that is there.
  BOOL found = FALSE;
  for (int i = 0; i < 5 && !found; ++i) {
    count = WCT_MAX_NODE_COUNT;
    found = GetThreadWaitChain(session, 0, WCTP_GETINFO_ALL_FLAGS, tid, &count, nodes, &cycle);
  }
  Require(found != 0, "the chain of a thread");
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

void WorkFor(std::chrono::microseconds time)
{
  const auto until = std::chrono::steady_clock::now() + time;
  while (std::chrono::steady_clock::now() < until) {}
}

// The process a capture looks at: threads that contend for locks, which are in
// a deadlock at no moment. Without `mutex`, six threads take one critical
// section in turn, and `idle` threads between them make a capture come to them
// at different moments. With it, one thread takes the mutex while it holds the
// section, and the others, the main thread too, take one after the other.
int RunContendingChild(int idle, bool mutex)
{
  static CRITICAL_SECTION section;
  InitializeCriticalSectionEx(&section, 0, CRITICAL_SECTION_NO_DEBUG_INFO);
  static HANDLE second = mutex ? CreateMutexW(nullptr, FALSE, nullptr) : nullptr;
  static HANDLE never = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  const auto takeInTurn = [] {
    for (int i = 0;; ++i) {
      EnterCriticalSection(&section);
      if (!second) {
        WorkFor(500us);
      }
      LeaveCriticalSection(&section);
      if (second) {
        WaitForSingleObject(second, INFINITE);
        // A little longer than it takes to read a chain.
        WorkFor(40ms * (1 + i % 2));
        ReleaseMutex(second);
      } else {
        WorkFor(100us);  // or this thread would take the section again at once
      }
    }
  };
  DWORD unused = 0;
  for (int i = 0; i < (second ? 3 : 6); ++i) {
    if (second && i == 0) {
      StartThread(unused, [] {
        for (;;) {
          EnterCriticalSection(&section);
          WaitForSingleObject(second, INFINITE);
          ReleaseMutex(second);
          LeaveCriticalSection(&section);
        }
      });
    } else {
      StartThread(unused, takeInTurn);
    }
    for (int j = 0; j < idle; ++j) {
      CloseHandle(CreateThread(nullptr, 64 * 1024, WaitForEvent, never, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
    }
  }
  SetEvent(NamedEvent(L"ready", GetCurrentProcessId()));
  if (second) {
    takeInTurn();
  }
  return static_cast<int>(WaitForSingleObject(never, INFINITE));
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
// of the thread itself. Where the system's chain ends at a thread that waits on
// a critical section, the entry's goes on.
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
  const std::size_t known = system.nodes.size();
  if (nodes.size() > known ? nodes[known].at("objectType") != WctCriticalSectionType || system.cycle :
                             nodes.size() != known || entry.at("isCycle") != system.cycle) {
    return false;
  }
  for (std::size_t i = 0; i < known; ++i) {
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

// A lock and the thread that holds it, 0 when that thread has ended.
struct Link
{
  std::uint32_t lock;
  DWORD owner;
};

// The thread's chain goes on with these links, and it is a cycle when the last
// link leads back to a thread before it.
void RequireChain(const nlohmann::json& pass, DWORD tid, std::initializer_list<Link> links, std::string_view what)
{
  std::vector<std::array<std::uint32_t, 3>> expected{ { WctThreadType, WctStatusBlocked, tid } };
  bool cycle = false;
  for (const auto& link : links) {
    cycle = std::any_of(expected.begin(), expected.end(), [&](const auto& node) { return link.owner && node[2] == link.owner; });
    expected.push_back({ link.lock, static_cast<std::uint32_t>(link.owner ? WctStatusOwned : WctStatusAbandoned), 0u });
    if (link.owner) {
      expected.push_back({ WctThreadType, WctStatusBlocked, link.owner });
    }
  }
  const auto& entry = Entry(pass, tid);
  std::vector<std::array<std::uint32_t, 3>> nodes;
  for (const auto& node : entry.at("nodes")) {
    nodes.push_back({ node.at("objectType").get<std::uint32_t>(), node.at("objectStatus").get<std::uint32_t>(),
      node.contains("thread") ? node["thread"].at("threadId").get<std::uint32_t>() : 0u });
  }
  Require(Read(entry) && nodes == expected && entry.at("isCycle") == cycle, what);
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
  const auto& threads = child.threads();
  RequireChain(
    pass, child.mainTid(), { { WctCriticalSectionType, threads.lockOwner }, { WctMutexType, threads.mutexOwner } },
    "the main thread's chain names the threads it waits on");
  Require(
    Read(Entry(pass, threads.lockOwner)) && Read(Entry(pass, threads.mutexOwner)), "the chains of these threads are read too");
}

std::vector<std::uint32_t> SectionDeadlocks(const ChildThreads& threads)
{
  return { threads.cycle[0], threads.cycle[1], threads.behindCycle, threads.bareCycle[0], threads.bareCycle[1],
    threads.behindBareCycle };
}

std::vector<std::uint32_t> AllDeadlocks(const ChildThreads& threads)
{
  auto tids = SectionDeadlocks(threads);
  tids.insert(tids.end(), std::begin(threads.mixedCycle), std::end(threads.mixedCycle));
  return tids;
}

// Also says so of a thread behind a deadlock, as the system does.
void RequireDeadlocks(const nlohmann::json& wct, std::vector<std::uint32_t> tids)
{
  std::sort(tids.begin(), tids.end());
  Require(
    wct.at("cycle_consensus") == true && wct.at("repeated_cycle_tids") == tids, "the deadlocks are in both samples");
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
  RequireDeadlocks(wct, { child.threads().cycle[0], child.threads().cycle[1] });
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
  const bool systemNamesSections = AskTheSystem(threads.cycle[0]).cycle;
  for (const auto& entry : first.at("threads")) {
    const DWORD tid = entry.at("tid");
    if (tid != threads.spinner) {
      const auto system = AskTheSystem(tid);
      Require(SaysTheSame(entry, system, /*chain=*/true), "a thread and its chain in the first sample");
      const auto& again = Entry(second, tid);
      Require(SaysTheSame(again, system, Read(again)), "the thread in the second sample");
      Require(Read(again) || entry.at("nodes").size() == 1, "the second sample reads every lock again");
      const bool bare = tid == threads.bareWaiter || tid == threads.bareOrphanWaiter || tid == threads.bareCycle[0] ||
                        tid == threads.bareCycle[1] || tid == threads.behindBareCycle || tid == threads.sharedSectionWaiter;
      Require(
        bare || !systemNamesSections || entry.at("nodes").size() == system.nodes.size(),
        "a chain goes on only where the system does not name a critical section");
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

// GetThreadWaitChain names the owner of no critical section on Windows Server
// 2025 (26100), and on no Windows seen when the section has no debug info. The
// section itself says it.
void TestCriticalSectionsAreFollowedWhateverTheSystemSays()
{
  constexpr std::uint32_t kSection = WctCriticalSectionType;
  constexpr std::uint32_t kMutex = WctMutexType;
  const Child child(L"--kinds 3");
  const auto& threads = child.threads();
  const auto wct = Capture(child, { .sampleIntervalMs = 3000, .recheckMs = 3000 });
  for (const auto& pass : wct["passes"]) {
    RequireTheMainThreadsLock(child, pass);
    RequireChain(
      pass, threads.bareWaiter, { { kSection, threads.lockOwner }, { kMutex, threads.mutexOwner } },
      "a critical section without debug info");
    RequireChain(pass, threads.orphanWaiter, { { kSection, 0 } }, "a critical section whose holder has ended");
    RequireChain(pass, threads.bareOrphanWaiter, { { kSection, 0 } }, "one without debug info whose holder has ended");
    RequireChain(
      pass, threads.mutexWaiter, { { kMutex, child.mainTid() }, { kSection, threads.lockOwner }, { kMutex, threads.mutexOwner } },
      "a critical section behind a mutex");
    for (const auto* cycle : { &threads.cycle, &threads.bareCycle }) {
      for (int i = 0; i < 2; ++i) {
        const DWORD self = (*cycle)[i];
        RequireChain(pass, self, { { kSection, (*cycle)[1 - i] }, { kSection, self } }, "a deadlock of critical sections");
      }
      RequireChain(
        pass, cycle == &threads.cycle ? threads.behindCycle : threads.behindBareCycle,
        { { kSection, (*cycle)[0] }, { kSection, (*cycle)[1] }, { kSection, (*cycle)[0] } }, "a wait behind a deadlock");
    }
    const auto& mixed = threads.mixedCycle;
    RequireChain(pass, mixed[0], { { kMutex, mixed[1] }, { kSection, mixed[0] } }, "a mutex, then a critical section");
    RequireChain(pass, mixed[1], { { kSection, mixed[0] }, { kMutex, mixed[1] } }, "a critical section, then a mutex");
    RequireChain(pass, threads.sectionConditionWaiter, {}, "a condition variable is no wait on its critical section");
    for (const DWORD tid : { threads.sharedConditionWaiter, threads.shared2ConditionWaiter }) {
      const auto& entry = Entry(pass, tid);
      Require(
        entry.at("nodes").size() == 1 && entry.at("isCycle") == false,
        "a condition variable is no wait on its critical section when another thread waits on that section");
    }
  }
  RequireDeadlocks(wct, AllDeadlocks(threads));
}

// Critical sections cost no question to the system, so they need no time.
void TestWithoutTimeTheMainThreadsLockAndCriticalSectionsAreRead()
{
  // No system names the owner of the main thread's lock here.
  const Child child(L"--kinds-bare-main-lock 3");
  const auto wct = Capture(child, { .sampleIntervalMs = 0, .recheckMs = 0 });
  const auto& threads = child.threads();
  for (const auto& pass : wct["passes"]) {
    RequireTheMainThreadsLock(child, pass);
    const auto& cut = Entry(pass, threads.mixedCycle[1]);
    Require(
      !Read(cut) && cut.at("nodes").size() == 3 && cut.at("isCycle") == false,
      "a chain that ends at a thread whose own chain was not read is marked too");
    for (const DWORD tid :
      { threads.mixedCycle[0], threads.sender, threads.mutexWaiter, threads.threadWaiter, threads.suspended }) {
      const auto& entry = Entry(pass, tid);
      Require(!Read(entry), "a chain that was not read is marked");
      Require(SaysTheSame(entry, AskTheSystem(tid), /*chain=*/false), "with what the thread was doing");
    }
    for (const DWORD tid : { threads.sleeper, threads.spinner, threads.idleWorker, threads.conditionWaiter,
           threads.addressWaiter, threads.eventWaiter, threads.sectionConditionWaiter }) {
      Require(Read(Entry(pass, tid)), "a thread that waits on no lock has no chain to read");
    }
  }
  RequireDeadlocks(wct, SectionDeadlocks(threads));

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
  const auto& threads = child.threads();
  RequireDeadlocks(wct, AllDeadlocks(threads));
  RequireTheMainThreadsLock(child, second);
  Require(!Read(Entry(second, threads.mutexWaiter)), "there was no time for another lock");
}

// A capture reads each thread at another moment. What it reads then can look
// like a deadlock of threads that go on all the time.
void TestThreadsThatContendAreInNoDeadlock()
{
  const auto lookAt = [](const Child& child, ULONGLONG ms) {
    const ULONGLONG start = GetTickCount64();
    while (GetTickCount64() - start < ms) {
      const auto wct = Capture(child, { .sampleIntervalMs = 0, .recheckMs = 0 });
      for (const auto& pass : wct.at("passes")) {
        Require(pass.at("cycle_thread_ids").empty(), "threads that contend for locks are in no deadlock");
        for (const auto& entry : pass.at("threads")) {
          const auto& nodes = entry.at("nodes");
          Require(
            nodes.size() == 1 || nodes[0].at("objectStatus") == WctStatusBlocked, "a thread that runs waits on no lock");
        }
      }
    }
  };
  lookAt(Child(L"--contend 500"), 5000);
  lookAt(Child(L"--contend-with-mutex 0"), 6000);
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
    const std::wstring_view kind = argv[1];
    if (kind.starts_with(L"--contend")) {
      return RunContendingChild(_wtoi(argv[2]), kind == L"--contend-with-mutex");
    }
    const bool bareMainLock = kind == L"--kinds-bare-main-lock";
    return RunChild(
      _wtoi(argv[2]), kind == L"--kinds" || bareMainLock, bareMainLock ? CRITICAL_SECTION_NO_DEBUG_INFO : 0);
  }
  SKYDIAG_RUN_TEST(TestAProcessWithManyThreadsDoesNotHoldTheDumpBack);
  SKYDIAG_RUN_TEST(TestEachThreadReadsAsTheSystemSaysIt);
  SKYDIAG_RUN_TEST(TestCriticalSectionsAreFollowedWhateverTheSystemSays);
  SKYDIAG_RUN_TEST(TestWithoutTimeTheMainThreadsLockAndCriticalSectionsAreRead);
  SKYDIAG_RUN_TEST(TestADeadlockIsReadAgainWithoutTimeForOtherLocks);
  SKYDIAG_RUN_TEST(TestThreadsThatContendAreInNoDeadlock);
  SKYDIAG_RUN_TEST(TestACrashEndsTheCapture);
  return 0;
}
