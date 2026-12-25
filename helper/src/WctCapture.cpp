#include "SkyrimDiagHelper/WctCapture.h"

#include <Windows.h>

#include <TlHelp32.h>
#include <wct.h>
#include <winternl.h>

#include <nlohmann/json.hpp>

#include "SkyrimDiagHandle.h"
#include "SkyrimDiagShared.h"
#include "SkyrimDiagWctWait.h"
#include "SkyrimDiagWctCycles.h"
#include "SkyrimDiagUtf.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace skydiag::helper {

ProcessThreads EnumerateProcessThreads(std::uint32_t pid)
{
  ProcessThreads threads;
  const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snap == INVALID_HANDLE_VALUE) {
    return threads;
  }

  THREADENTRY32 te{};
  te.dwSize = sizeof(te);
  for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
    if (te.th32OwnerProcessID == pid) {
      threads.ids.push_back(te.th32ThreadID);
    }
  }
  // The walk ends with ERROR_NO_MORE_FILES; anything else cut it short.
  threads.complete = GetLastError() == ERROR_NO_MORE_FILES;
  CloseHandle(snap);
  return threads;
}

namespace {

template <std::size_t N>
std::string WideToUtf8Bounded(const wchar_t (&buf)[N])
{
  std::size_t wlen = 0;
  while (wlen < N && buf[wlen] != L'\0') {
    wlen++;
  }
  return skydiag::utf::WideToUtf8(std::wstring_view(buf, wlen));
}

static_assert(static_cast<std::uint32_t>(WctStatusBlocked) == skydiag::kWctObjectStatusBlocked);

// SYSTEM_THREAD_INFORMATION with the two fields winternl.h leaves unnamed.
struct SystemThread
{
  LARGE_INTEGER kernelTime;
  LARGE_INTEGER userTime;
  LARGE_INTEGER createTime;
  ULONG waitStartTick;
  PVOID startAddress;
  CLIENT_ID id;
  LONG priority;
  LONG basePriority;
  ULONG contextSwitches;
  ULONG state;
  ULONG waitReason;
};
static_assert(sizeof(SystemThread) == sizeof(SYSTEM_THREAD_INFORMATION));
static_assert(offsetof(SystemThread, id) == offsetof(SYSTEM_THREAD_INFORMATION, ClientId));
static_assert(offsetof(SystemThread, state) == offsetof(SYSTEM_THREAD_INFORMATION, ThreadState));
static_assert(offsetof(SystemThread, waitReason) == offsetof(SYSTEM_THREAD_INFORMATION, WaitReason));

// KTHREAD_STATE and KWAIT_REASON values.
constexpr ULONG kThreadStateWaiting = 5;
constexpr ULONG kWaitDelayExecution = 4;    // Sleep
constexpr ULONG kWaitSuspended = 5;
constexpr ULONG kWaitUserRequest = 6;       // WaitForSingleObject, WaitForMultipleObjects
constexpr ULONG kWaitWrDelayExecution = 11;
constexpr ULONG kWaitWrSuspended = 12;
constexpr ULONG kWaitWrUserRequest = 13;    // SendMessage
constexpr ULONG kWaitWrQueue = 15;          // a pool thread without work
constexpr ULONG kWaitWrLpcReply = 17;       // RPC, COM
constexpr ULONG kWaitWrKeyedEvent = 21;
constexpr ULONG kWaitWrAlertByThreadId = 37;  // critical sections, SRW locks, condition variables

template <class Fn>
Fn NtdllFunction(const char* name)
{
  return reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), name));
}

// The answer of an NtQuery... call that says when it needs more room; empty
// when it fails.
template <class Query>
std::vector<std::byte> ReadGrowingList(Query query)
{
  constexpr LONG kInfoLengthMismatch = static_cast<LONG>(0xC0000004);
  std::vector<std::byte> list(std::size_t{ 4 } << 20);
  ULONG needed = 0;
  LONG status = 0;
  while ((status = query(list.data(), static_cast<ULONG>(list.size()), &needed)) == kInfoLengthMismatch) {
    // The list can grow before the next try.
    list.resize(std::max<std::size_t>(needed, list.size()) + (std::size_t{ 1 } << 20));
  }
  if (status < 0) {
    list.clear();
  }
  return list;
}

// The process's threads from one list of the system's; nullopt when the list
// cannot be read. Empty when the process is gone.
std::optional<std::vector<SystemThread>> ReadSystemThreads(std::uint32_t pid)
{
  using QueryFn = LONG(WINAPI*)(ULONG, PVOID, ULONG, PULONG);
  const auto query = NtdllFunction<QueryFn>("NtQuerySystemInformation");
  if (!query) {
    return std::nullopt;
  }
  const auto list = ReadGrowingList([&](PVOID at, ULONG size, PULONG needed) {
    return query(SystemProcessInformation, at, size, needed);
  });
  if (list.empty()) {
    return std::nullopt;
  }

  std::vector<SystemThread> threads;
  for (const std::byte* at = list.data();;) {
    const auto* process = reinterpret_cast<const SYSTEM_PROCESS_INFORMATION*>(at);
    if (reinterpret_cast<std::uintptr_t>(process->UniqueProcessId) == pid) {
      const auto* first = reinterpret_cast<const SystemThread*>(process + 1);
      threads.assign(first, first + process->NumberOfThreads);
      break;
    }
    if (process->NextEntryOffset == 0) {
      break;
    }
    at += process->NextEntryOffset;
  }
  return threads;
}

// What GetThreadWaitChain says of the thread itself, the first node of its
// chain. It calls an idle pool thread running.
WAITCHAIN_NODE_INFO OwnNode(const SystemThread& thread)
{
  WAITCHAIN_NODE_INFO node{};
  node.ObjectType = WctThreadType;
  node.ObjectStatus =
    thread.state == kThreadStateWaiting && thread.waitReason != kWaitWrQueue ? WctStatusBlocked : WctStatusRunning;
  node.ThreadObject.ProcessId = static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(thread.id.UniqueProcess));
  node.ThreadObject.ThreadId = static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(thread.id.UniqueThread));
  node.ThreadObject.WaitTime = thread.waitStartTick;
  node.ThreadObject.ContextSwitches = thread.contextSwitches;
  return node;
}

// Whether a thread waits on a lock.
enum class LockWait
{
  kNo,
  kMaybe,
  kLikely,
  kCriticalSection,  // it does, and the critical section names its owner
};

struct ThreadWait
{
  LockWait lock = LockWait::kNo;
  // The critical section the thread names, if any, its owner and how many
  // threads it says wait on it.
  std::uintptr_t section = 0;
  std::uint32_t sectionOwner = 0;
  std::uint32_t sectionWaiters = 0;
};

// Tells a thread that waits on a lock from an idle one, which most of a game's
// threads are, without the cost of GetThreadWaitChain: by the system call the
// thread waits in and that call's first argument. Asking for them does not
// disturb the wait. When an answer is missing, the thread may wait on a lock.
// The owner of a critical section is read from the section, because
// GetThreadWaitChain names none on Windows Server 2025, and on no Windows seen
// when the section has no debug info.
class LockWaitFinder
{
public:
  explicit LockWaitFinder(std::uint32_t pid) :
    process_(OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid)),
    queryThread_(NtdllFunction<QueryFn>("NtQueryInformationThread")),
    criticalSectionOffset_(FindCriticalSectionOffset())
  {
    // mov r10, rcx; mov eax, <the call's number>
    constexpr std::array<std::uint8_t, 4> kStub{ 0x4C, 0x8B, 0xD1, 0xB8 };
    const auto* stub = NtdllFunction<const std::uint8_t*>("NtWaitForSingleObject");
    if (stub && std::equal(kStub.begin(), kStub.end(), stub)) {
      std::uint32_t number = 0;
      std::memcpy(&number, stub + kStub.size(), sizeof(number));
      waitForSingleObject_ = number;
    }

    const HANDLE self = GetCurrentProcess();
    const UniqueHandle mutex(CreateMutexW(nullptr, FALSE, nullptr));
    const UniqueHandle thread(OpenThread(SYNCHRONIZE, FALSE, GetCurrentThreadId()));
    const UniqueHandle process(OpenProcess(SYNCHRONIZE, FALSE, GetCurrentProcessId()));
    const auto ownTypes = ReadHandleTypes(self);
    for (const HANDLE lock : { mutex.get(), thread.get(), process.get() }) {
      if (const auto type = ownTypes.find(lock); type != ownTypes.end()) {
        lockTypes_.push_back(type->second);
      }
    }
  }

  // For the threads of one sample: the process opens and closes handles.
  void ReadHandles() { handleTypes_ = ReadHandleTypes(process_.get()); }

  ThreadWait Find(const SystemThread& thread) const
  {
    if (thread.state != kThreadStateWaiting) {
      return { LockWait::kNo };
    }
    switch (thread.waitReason) {
    case kWaitWrQueue:
    case kWaitDelayExecution:
    case kWaitWrDelayExecution:
      return { LockWait::kNo };
    case kWaitUserRequest:
      return { ObjectWait(thread) };
    case kWaitWrAlertByThreadId:
      return AddressWait(thread);
    case kWaitSuspended:
    case kWaitWrSuspended: {
      // It can be suspended in a wait on a critical section, which counts it.
      auto wait = AddressWait(thread);
      wait.lock = LockWait::kLikely;
      return wait;
    }
    case kWaitWrUserRequest:
    case kWaitWrLpcReply:
    case kWaitWrKeyedEvent:
      return { LockWait::kLikely };
    default:
      return { LockWait::kMaybe };
    }
  }

private:
  using QueryFn = LONG(WINAPI*)(HANDLE, int, PVOID, ULONG, PULONG);
  using HandleTypes = std::unordered_map<HANDLE, ULONG>;

  // THREAD_LAST_SYSCALL_INFORMATION up to its padding, the size every version
  // of Windows takes.
  struct LastSystemCall
  {
    PVOID firstArgument;
    USHORT number;
    USHORT padding[3];
  };

  // PROCESS_HANDLE_SNAPSHOT_INFORMATION, PROCESS_HANDLE_TABLE_ENTRY_INFO
  struct HandleList
  {
    ULONG_PTR count;
    ULONG_PTR reserved;
  };
  struct HandleEntry
  {
    HANDLE value;
    ULONG_PTR handleCount;
    ULONG_PTR pointerCount;
    ULONG access;
    ULONG objectType;
    ULONG attributes;
    ULONG reserved;
  };

  // The process's handles with the type of each one's object.
  static HandleTypes ReadHandleTypes(HANDLE process)
  {
    constexpr int kProcessHandleInformation = 51;
    HandleTypes types;
    const auto query = NtdllFunction<QueryFn>("NtQueryInformationProcess");
    if (!process || !query) {
      return types;
    }
    const auto list = ReadGrowingList([&](PVOID at, ULONG size, PULONG needed) {
      return query(process, kProcessHandleInformation, at, size, needed);
    });
    if (!list.empty()) {
      const auto* head = reinterpret_cast<const HandleList*>(list.data());
      const auto* entries = reinterpret_cast<const HandleEntry*>(head + 1);
      for (ULONG_PTR i = 0; i < head->count; ++i) {
        types.emplace(entries[i].value, entries[i].objectType);
      }
    }
    return types;
  }

  std::optional<LastSystemCall> ReadLastSystemCall(DWORD tid) const
  {
    constexpr int kThreadLastSystemCall = 21;
    const UniqueHandle handle(OpenThread(THREAD_GET_CONTEXT, FALSE, tid));
    LastSystemCall call{};
    if (!handle || !queryThread_ || queryThread_(handle.get(), kThreadLastSystemCall, &call, sizeof(call), nullptr) < 0) {
      return std::nullopt;
    }
    return call;
  }

  std::optional<LastSystemCall> ReadLastSystemCall(const SystemThread& thread) const
  {
    return ReadLastSystemCall(static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(thread.id.UniqueThread)));
  }

  // How far into a critical section the first argument of the wait on it
  // points, seen on a thread of this process: 0 on Windows 11, 8 (LockCount) on
  // Windows Server 2022. Nothing documents it, and with a wrong offset a
  // deadlock would be taken for idle threads. nullopt when it points elsewhere.
  // Without it no critical section is read, and the thread can be slow to start
  // on a PC as busy as one with a frozen game on it, so the limit is long.
  std::optional<std::uintptr_t> FindCriticalSectionOffset() const
  {
    constexpr ULONGLONG kLimitMs = 2000;
    CRITICAL_SECTION section;
    InitializeCriticalSection(&section);
    EnterCriticalSection(&section);
    DWORD tid = 0;
    const UniqueHandle waiter(CreateThread(
      nullptr, 0,
      [](void* at) -> DWORD {
        EnterCriticalSection(static_cast<CRITICAL_SECTION*>(at));
        LeaveCriticalSection(static_cast<CRITICAL_SECTION*>(at));
        return 0;
      },
      &section, 0, &tid));
    std::optional<std::uintptr_t> offset;
    const ULONGLONG start = GetTickCount64();
    while (waiter && !offset && GetTickCount64() - start < kLimitMs) {
      Sleep(1);
      if (const auto call = ReadLastSystemCall(tid)) {
        const auto from = reinterpret_cast<std::uintptr_t>(call->firstArgument) - reinterpret_cast<std::uintptr_t>(&section);
        if (from < sizeof(section)) {
          offset = from;
        }
      }
    }
    LeaveCriticalSection(&section);
    if (waiter) {
      WaitForSingleObject(waiter.get(), INFINITE);
    }
    DeleteCriticalSection(&section);
    return offset;
  }

  // A wait on one handle is a wait on a lock when the handle is a mutex, a
  // thread or a process.
  LockWait ObjectWait(const SystemThread& thread) const
  {
    const auto call = ReadLastSystemCall(thread);
    if (!call || !waitForSingleObject_ || call->number != *waitForSingleObject_ || lockTypes_.empty()) {
      return LockWait::kMaybe;
    }
    const auto type = handleTypes_.find(call->firstArgument);
    if (type == handleTypes_.end()) {
      return LockWait::kMaybe;
    }
    const bool lock = std::find(lockTypes_.begin(), lockTypes_.end(), type->second) != lockTypes_.end();
    return lock ? LockWait::kLikely : LockWait::kNo;
  }

  // A wait on an address is a wait on a lock when a held critical section that
  // threads wait on is there. SRW locks and condition variables name no owner.
  // A thread that sleeps on a condition variable can name its critical section
  // here, but the section does not count it.
  ThreadWait AddressWait(const SystemThread& thread) const
  {
    const auto call = ReadLastSystemCall(thread);
    if (!call || !process_ || !criticalSectionOffset_) {
      return { LockWait::kLikely };
    }
    RTL_CRITICAL_SECTION section{};
    const auto at = reinterpret_cast<std::uintptr_t>(call->firstArgument) - *criticalSectionOffset_;
    if (!ReadProcessMemory(process_.get(), reinterpret_cast<const void*>(at), &section, sizeof(section), nullptr)) {
      return { LockWait::kNo };
    }
    const auto owner = reinterpret_cast<std::uintptr_t>(section.OwningThread);
    const bool held = section.RecursionCount > 0 && owner != 0 && owner % 4 == 0 && owner <= MAXDWORD;
    // Bit 0 is clear while the section is held. The bits from bit 2 on are the
    // number of waiting threads, inverted.
    const long waiters = section.LockCount < 0 && (section.LockCount & 1) == 0 ? (-1 - section.LockCount) >> 2 : 0;
    if (!held || waiters == 0) {
      return { LockWait::kNo };
    }
    return { LockWait::kCriticalSection, at, static_cast<std::uint32_t>(owner), static_cast<std::uint32_t>(waiters) };
  }

  UniqueHandle process_;
  QueryFn queryThread_;
  std::optional<std::uintptr_t> criticalSectionOffset_;
  HandleTypes handleTypes_;
  std::vector<ULONG> lockTypes_;
  std::optional<std::uint32_t> waitForSingleObject_;
};

nlohmann::json NodeJson(const WAITCHAIN_NODE_INFO& n)
{
  nlohmann::json node = nlohmann::json::object();
  node["objectType"] = static_cast<std::uint32_t>(n.ObjectType);
  node["objectStatus"] = static_cast<std::uint32_t>(n.ObjectStatus);
  if (n.ObjectType == WctThreadType) {
    node["thread"] = {
      { "processId", n.ThreadObject.ProcessId },
      { "threadId", n.ThreadObject.ThreadId },
      { "waitTime", n.ThreadObject.WaitTime },
      { "contextSwitches", n.ThreadObject.ContextSwitches },
    };
  } else {
    // For non-thread nodes, LockObject.ObjectName is valid. For thread nodes it's a union and reading it is garbage.
    node["objectName"] = WideToUtf8Bounded(n.LockObject.ObjectName);
  }
  return node;
}

// A thread that waits on a critical section.
struct SectionWait
{
  std::uint32_t tid;
  std::uint32_t owner;
};

struct WctPassResult
{
  // "chainRead": false marks a thread that can wait on a lock and whose chain
  // is not read (yet), or ends at such a thread.
  nlohmann::json threads = nlohmann::json::array();
  // Of each of them, when the sample was taken.
  std::vector<std::uint32_t> contextSwitches;
  // The threads whose chain is to be read, the likely waits on a lock first.
  std::vector<std::uint32_t> toRead;
  // By thread id.
  std::vector<SectionWait> sectionWaits;
  std::uint32_t chainsRead = 0;
  // Threads whose chain goes on past themselves.
  std::vector<std::uint32_t> lockWaiters;
  std::vector<std::uint32_t> cycleTids;
  bool hasUsableData = false;
  bool hasLoadingSignal = false;
  skydiag::WctLongestWaiter longestWaiter;
};

std::vector<std::uint32_t> SortedCycleThreadIds(const std::vector<std::uint32_t>& tids)
{
  std::vector<std::uint32_t> out(tids.begin(), tids.end());
  std::sort(out.begin(), out.end());
  return out;
}

bool ReadLoadingSignal(const volatile std::uint32_t* stateFlags)
{
  if (!stateFlags) {
    return false;
  }
  return ((*stateFlags & skydiag::kState_Loading) != 0u);
}

bool CrashPending(HANDLE crashEvent, DWORD waitMs = 0)
{
  return crashEvent && WaitForSingleObject(crashEvent, waitMs) == WAIT_OBJECT_0;
}

// Every thread with its own state, no chain read yet. The main thread's is
// always to be read.
WctPassResult SampleThreads(
  LockWaitFinder& finder, const std::vector<SystemThread>& threads, std::uint32_t pid, std::uint32_t mainTid,
  const volatile std::uint32_t* captureStateFlags)
{
  WctPassResult pass;
  finder.ReadHandles();
  std::vector<std::uint32_t> maybe;
  pass.hasLoadingSignal = ReadLoadingSignal(captureStateFlags);
  pass.hasUsableData = !threads.empty();
  std::vector<ThreadWait> waits;
  std::unordered_map<std::uintptr_t, std::uint32_t> namedBy;
  for (const auto& thread : threads) {
    waits.push_back(finder.Find(thread));
    if (waits.back().section != 0) {
      ++namedBy[waits.back().section];
    }
  }
  // The sections were read one after the other, while threads that only
  // contend for them went on. Their owners fit together only for the waits that
  // lasted until all were read.
  std::unordered_map<std::uint32_t, std::uint32_t> afterwards;
  if (!namedBy.empty()) {
    for (const auto& thread : ReadSystemThreads(pid).value_or(std::vector<SystemThread>{})) {
      const auto node = OwnNode(thread);
      afterwards.emplace(node.ThreadObject.ThreadId, node.ThreadObject.ContextSwitches);
    }
  }
  for (std::size_t i = 0; i < threads.size(); ++i) {
    const auto self = OwnNode(threads[i]);
    const std::uint32_t tid = self.ThreadObject.ThreadId;
    // The wait time is when the thread started waiting (a tick count).
    pass.longestWaiter.Observe(tid, static_cast<std::uint32_t>(self.ObjectStatus), self.ThreadObject.WaitTime);
    pass.threads.push_back({ { "tid", tid }, { "isCycle", false }, { "nodes", nlohmann::json::array({ NodeJson(self) }) } });
    pass.contextSwitches.push_back(self.ThreadObject.ContextSwitches);
    auto& wait = waits[i];
    if (wait.lock == LockWait::kCriticalSection) {
      const auto after = afterwards.find(tid);
      const bool lasted = after != afterwards.end() && after->second == self.ThreadObject.ContextSwitches;
      // With more threads than the section counts, some sleep on a condition
      // variable, and nothing here tells which.
      if (lasted && namedBy[wait.section] <= wait.sectionWaiters) {
        pass.sectionWaits.push_back({ tid, wait.sectionOwner });
      } else {
        wait.lock = LockWait::kLikely;  // the system is asked
      }
    }
    if (tid == mainTid || wait.lock == LockWait::kMaybe || wait.lock == LockWait::kLikely) {
      pass.threads.back()["chainRead"] = false;
      (wait.lock == LockWait::kLikely ? pass.toRead : maybe).push_back(tid);
    }
  }
  pass.toRead.insert(pass.toRead.end(), maybe.begin(), maybe.end());
  std::sort(pass.sectionWaits.begin(), pass.sectionWaits.end(), [](const auto& a, const auto& b) { return a.tid < b.tid; });
  return pass;
}

// nullptr when the thread waits on no critical section.
const SectionWait* FindSectionWait(const WctPassResult& pass, std::uint32_t tid)
{
  const auto wait = std::lower_bound(
    pass.sectionWaits.begin(), pass.sectionWaits.end(), tid, [](const auto& w, std::uint32_t id) { return w.tid < id; });
  return wait != pass.sectionWaits.end() && wait->tid == tid ? &*wait : nullptr;
}

// Puts the thread's wait chain in its entry and returns the other threads of
// the process the chain names.
std::vector<std::uint32_t> ReadChain(
  HWCT session, std::uint32_t pid, std::uint32_t tid, nlohmann::json& entry, WctPassResult& pass)
{
  std::vector<std::uint32_t> named;
  DWORD nodeCount = 0;
  WAITCHAIN_NODE_INFO nodes[WCT_MAX_NODE_COUNT]{};
  BOOL isCycle = FALSE;
  // While a program with thousands of threads starts or ends, the call can
  // miss a thread that is there. The next call finds it.
  constexpr int kAttempts = 3;
  DWORD lastErr = ERROR_NOT_FOUND;
  for (int i = 0; i < kAttempts && lastErr == ERROR_NOT_FOUND; ++i) {
    nodeCount = WCT_MAX_NODE_COUNT;
    const BOOL ok = GetThreadWaitChain(session, /*Context=*/0, WCTP_GETINFO_ALL_FLAGS, tid, &nodeCount, nodes, &isCycle);
    lastErr = ok ? ERROR_SUCCESS : GetLastError();
  }
  if ((lastErr != ERROR_SUCCESS && lastErr != ERROR_MORE_DATA) || nodeCount == 0) {
    entry["error"] = lastErr;
    return named;
  }
  entry.erase("chainRead");
  ++pass.chainsRead;

  // With ERROR_MORE_DATA the count is the chain's full length, which can
  // exceed the array; only its first WCT_MAX_NODE_COUNT nodes were written.
  nodeCount = std::min<DWORD>(nodeCount, WCT_MAX_NODE_COUNT);
  entry["isCycle"] = isCycle != FALSE;
  auto chain = nlohmann::json::array();
  for (DWORD i = 0; i < nodeCount; ++i) {
    chain.push_back(NodeJson(nodes[i]));
    if (nodes[i].ObjectType == WctThreadType && nodes[i].ThreadObject.ProcessId == pid) {
      named.push_back(nodes[i].ThreadObject.ThreadId);
    }
  }
  entry["nodes"] = std::move(chain);
  return named;
}

// 0 for a lock.
std::uint32_t NodeThreadId(const nlohmann::json& node)
{
  return node.contains("thread") ? node["thread"].at("threadId").get<std::uint32_t>() : 0u;
}

// Goes on with each chain that ends at a thread that waits on a critical
// section: with the section, its owner and what the owner waits on, as
// GetThreadWaitChain does where it names critical sections.
void FollowCriticalSections(WctPassResult& pass)
{
  std::unordered_map<std::uint32_t, std::size_t> indexes;
  for (std::size_t i = 0; i < pass.threads.size(); ++i) {
    indexes.emplace(pass.threads[i]["tid"].get<std::uint32_t>(), i);
  }
  // Whether the thread was still in the wait of the sample when the chain with
  // this node was read. If so, it released no lock in between.
  const auto stayed = [&](const nlohmann::json& node) {
    const auto index = indexes.find(NodeThreadId(node));
    return index != indexes.end() && node.at("objectStatus") == static_cast<std::uint32_t>(WctStatusBlocked) &&
           node["thread"].at("contextSwitches") == pass.contextSwitches[index->second];
  };
  for (auto& entry : pass.threads) {
    if (entry.contains("chainRead")) {
      continue;
    }
    auto& nodes = entry["nodes"];
    bool isCycle = entry["isCycle"].get<bool>();
    bool ownerUnread = false;
    // Where the chain names each thread first.
    std::unordered_map<std::uint32_t, std::size_t> firstAt;
    for (std::size_t i = 0; i < nodes.size(); ++i) {
      firstAt.emplace(NodeThreadId(nodes[i]), i);
    }
    while (!isCycle && nodes.size() + 1 < WCT_MAX_NODE_COUNT) {
      const auto* wait = FindSectionWait(pass, NodeThreadId(nodes.back()));
      if (!wait || !stayed(nodes.back())) {
        break;
      }
      const auto ownerIndex = indexes.find(wait->owner);
      const bool ended = ownerIndex == indexes.end();
      nodes.push_back({ { "objectType", static_cast<std::uint32_t>(WctCriticalSectionType) },
        { "objectStatus", static_cast<std::uint32_t>(ended ? WctStatusAbandoned : WctStatusOwned) },
        { "objectName", "" } });
      ownerUnread = false;
      if (ended) {
        break;
      }
      // A copy: the owner's chain is this one when the owner is its first thread.
      const auto owner = pass.threads[ownerIndex->second];
      const auto& ownersNodes = owner.at("nodes");
      const bool ownersCycle = owner.at("isCycle").get<bool>();
      ownerUnread = owner.contains("chainRead") && !owner.contains("error");
      bool closed = false;
      for (std::size_t i = 0; i < ownersNodes.size() && !closed && nodes.size() < WCT_MAX_NODE_COUNT; ++i) {
        const auto tid = NodeThreadId(ownersNodes[i]);
        nodes.push_back(ownersNodes[i]);
        if (tid == 0) {
          continue;
        }
        const auto [first, added] = firstAt.emplace(tid, nodes.size() - 1);
        closed = !added;
        if (closed) {
          isCycle = ownersCycle ||
                    std::all_of(nodes.begin() + static_cast<std::ptrdiff_t>(first->second), nodes.end(),
                      [&](const auto& node) { return NodeThreadId(node) == 0 || stayed(node); });
        }
      }
      isCycle = isCycle || ownersCycle;
      if (closed && !isCycle) {
        // The chain leads back to a thread that went on while it was read, so
        // its parts are of different moments.
        nodes.erase(nodes.end() - 2, nodes.end());
        break;
      }
    }
    entry["isCycle"] = isCycle;
    if (ownerUnread && !isCycle) {
      entry["chainRead"] = false;
    }
    const auto tid = entry["tid"].get<std::uint32_t>();
    if (isCycle) {
      pass.cycleTids.push_back(tid);
    }
    if (nodes.size() > 1) {
      pass.lockWaiters.push_back(tid);
    }
  }
}

// Reads the chains of `first`, however long they take, then those of `others`
// until the deadline. Each is followed by the chains of the threads it names.
void ReadChains(
  HWCT session, std::uint32_t pid, const std::vector<std::uint32_t>& first, const std::vector<std::uint32_t>& others,
  ULONGLONG deadline, HANDLE crashEvent, WctPassResult& pass)
{
  std::unordered_map<std::uint32_t, nlohmann::json*> unread;
  for (auto& entry : pass.threads) {
    if (entry.contains("chainRead")) {
      unread.emplace(entry["tid"].get<std::uint32_t>(), &entry);
    }
  }
  const auto readFrom = [&](std::uint32_t tid, bool always) {
    std::vector<std::uint32_t> next{ tid };
    std::unordered_set<std::uint32_t> visited;
    while (!next.empty()) {
      const std::uint32_t current = next.back();
      next.pop_back();
      if (!visited.insert(current).second) {
        continue;
      }
      if (const auto* wait = FindSectionWait(pass, current)) {
        next.push_back(wait->owner);
      }
      const auto entry = unread.find(current);
      if (entry == unread.end()) {
        continue;
      }
      if (CrashPending(crashEvent) || (!always && GetTickCount64() >= deadline)) {
        return false;
      }
      const auto named = ReadChain(session, pid, current, *entry->second, pass);
      unread.erase(entry);
      next.insert(next.end(), named.begin(), named.end());
    }
    return true;
  };
  const auto readAll = [&](const std::vector<std::uint32_t>& tids, bool always) {
    return std::all_of(tids.begin(), tids.end(), [&](std::uint32_t tid) { return readFrom(tid, always); });
  };
  if (readAll(first, /*always=*/true)) {
    readAll(others, /*always=*/false);
  }
  FollowCriticalSections(pass);
}

nlohmann::json PassJson(std::uint32_t index, ULONGLONG takenAtMs, const WctPassResult& pass)
{
  return {
    { "pass_index", index },
    { "taken_at_ms", takenAtMs },
    { "capture_usable", pass.hasUsableData },
    { "threads", pass.threads },
    { "critical_section_waits", pass.sectionWaits.size() },
    { "chains_read", pass.chainsRead },
    { "chains_not_read", std::count_if(pass.threads.begin(), pass.threads.end(), [](const auto& entry) {
       return entry.contains("chainRead");
     }) },
    { "cycle_thread_ids", SortedCycleThreadIds(pass.cycleTids) },
    { "has_loading_signal", pass.hasLoadingSignal },
    { "longest_wait_tid", pass.longestWaiter.tid() },
    { "longest_wait_start_tick", pass.longestWaiter.wait_start_tick() },
  };
}

}  // namespace

struct DebugPrivilegeResult
{
  bool enabled = false;
  DWORD error = 0;
};

DebugPrivilegeResult EnableDebugPrivilege()
{
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
    return DebugPrivilegeResult{ false, GetLastError() };
  }

  LUID luid{};
  if (!LookupPrivilegeValueW(nullptr, SE_DEBUG_NAME, &luid)) {
    const DWORD le = GetLastError();
    CloseHandle(token);
    return DebugPrivilegeResult{ false, le };
  }

  TOKEN_PRIVILEGES tp{};
  tp.PrivilegeCount = 1;
  tp.Privileges[0].Luid = luid;
  tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;

  const BOOL ok = AdjustTokenPrivileges(token, FALSE, &tp, sizeof(tp), nullptr, nullptr);
  const DWORD le = GetLastError();
  CloseHandle(token);

  return DebugPrivilegeResult{ ok && le == ERROR_SUCCESS, le };
}

bool CaptureWct(
  std::uint32_t pid,
  std::uint32_t mainTid,
  const volatile std::uint32_t* captureStateFlags,
  nlohmann::json& out,
  std::wstring* err,
  HANDLE crashEvent,
  const WctCaptureLimits& limits)
{
  out = nlohmann::json::object();
  out["pid"] = pid;
  out["threads"] = nlohmann::json::array();
  out["passes"] = nlohmann::json::array();
  out["capture_passes"] = 0;
  out["cycle_consensus"] = false;
  out["repeated_cycle_tids"] = nlohmann::json::array();
  out["consistent_loading_signal"] = false;
  out["longest_wait_tid_consensus"] = false;

  {
    const auto dbg = EnableDebugPrivilege();  // best-effort
    out["debugPrivilegeEnabled"] = dbg.enabled;
    if (!dbg.enabled && dbg.error != 0) {
      out["debugPrivilegeError"] = static_cast<std::uint32_t>(dbg.error);
    }
  }

  // Synchronous session: Flags=0. (Some SDKs only define WCT_ASYNC_OPEN_FLAG.)
  HWCT session = OpenThreadWaitChainSession(0, nullptr);
  if (!session) {
    if (err) *err = L"OpenThreadWaitChainSession failed: " + std::to_wstring(GetLastError());
    return false;
  }

  // Best-effort COM wait-chain support.
  bool comCallbackRegistered = false;
  if (HMODULE ole32 = GetModuleHandleW(L"ole32.dll"); ole32) {
    const auto pCoGetCallState = GetProcAddress(ole32, "CoGetCallState");
    const auto pCoGetActivationState = GetProcAddress(ole32, "CoGetActivationState");
    if (pCoGetCallState && pCoGetActivationState) {
      RegisterWaitChainCOMCallback(
        reinterpret_cast<PCOGETCALLSTATE>(pCoGetCallState),
        reinterpret_cast<PCOGETACTIVATIONSTATE>(pCoGetActivationState));
      comCallbackRegistered = true;
    }
  }
  out["comCallbackRegistered"] = comCallbackRegistered;

  std::vector<WctPassResult> passes;
  passes.reserve(2);
  const auto listFailed = [&] {
    if (err) *err = L"The system's thread list could not be read.";
    CloseThreadWaitChainSession(session);
    return false;
  };

  const ULONGLONG start = GetTickCount64();
  LockWaitFinder finder(pid);
  const auto firstThreads = ReadSystemThreads(pid);
  if (!firstThreads) {
    return listFailed();
  }
  const ULONGLONG secondAt = start + limits.sampleIntervalMs;
  passes.push_back(SampleThreads(finder, *firstThreads, pid, mainTid, captureStateFlags));
  ReadChains(session, pid, { mainTid }, passes[0].toRead, secondAt, crashEvent, passes[0]);

  // Whether a thread moved is judged over this time, so it is not cut short
  // when there are few chains to read.
  const ULONGLONG readAt = GetTickCount64();
  const auto left = static_cast<DWORD>(secondAt > readAt ? secondAt - readAt : 0);
  if (!crashEvent) {
    Sleep(left);
  } else if (CrashPending(crashEvent, left)) {
    CloseThreadWaitChainSession(session);
    return false;
  }

  // One sample of a lock can be a passing wait. Only the chains with one are
  // read again. A deadlock counts only when it is in both samples, so it is
  // read again without a limit: the first sample read it within its own.
  const ULONGLONG recheckStart = GetTickCount64();
  const auto secondThreads = ReadSystemThreads(pid);
  if (!secondThreads) {
    return listFailed();
  }
  passes.push_back(SampleThreads(finder, *secondThreads, pid, mainTid, captureStateFlags));
  std::vector<std::uint32_t> first{ mainTid };
  first.insert(first.end(), passes[0].cycleTids.begin(), passes[0].cycleTids.end());
  ReadChains(session, pid, first, passes[0].lockWaiters, recheckStart + limits.recheckMs, crashEvent, passes[1]);
  if (CrashPending(crashEvent)) {
    CloseThreadWaitChainSession(session);
    return false;
  }
  out["passes"].push_back(PassJson(0u, 0u, passes[0]));
  out["passes"].push_back(PassJson(1u, recheckStart - start, passes[1]));

  std::uint32_t usablePassCount = 0;
  for (const auto& pass : passes) {
    if (pass.hasUsableData) {
      usablePassCount++;
    }
  }
  out["capture_passes"] = usablePassCount;

  std::size_t primaryPassIndex = 0;
  if (!passes.empty() && !passes[0].hasUsableData) {
    for (std::size_t i = 1; i < passes.size(); ++i) {
      if (passes[i].hasUsableData) {
        primaryPassIndex = i;
        break;
      }
    }
  }
  out["threads"] = passes[primaryPassIndex].threads;

  if (passes.size() >= 2 && passes[0].hasUsableData && passes[1].hasUsableData) {
    std::vector<std::uint32_t> repeatedCycleTids;
    for (const auto tid : passes[0].cycleTids) {
      if (std::find(passes[1].cycleTids.begin(), passes[1].cycleTids.end(), tid) !=
          passes[1].cycleTids.end()) {
        repeatedCycleTids.push_back(tid);
      }
    }
    std::sort(repeatedCycleTids.begin(), repeatedCycleTids.end());
    out["repeated_cycle_tids"] = repeatedCycleTids;
    out["cycle_consensus"] = !repeatedCycleTids.empty();
    out["consistent_loading_signal"] = passes[0].hasLoadingSignal && passes[1].hasLoadingSignal;
    out["longest_wait_tid_consensus"] =
      passes[0].longestWaiter.tid() != 0 &&
      passes[0].longestWaiter.tid() == passes[1].longestWaiter.tid();
  }

  CloseThreadWaitChainSession(session);
  if (err) err->clear();
  return true;
}

bool WctHasCycle(const nlohmann::json& wct)
{
  return skydiag::AssessWctCycles(wct).cycles > 0;
}

}  // namespace skydiag::helper
