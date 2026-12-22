#include "SkyrimDiag/CrashHandler.h"

#include <Windows.h>
#include <Psapi.h>
#include <intrin.h>
#include <malloc.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>

#include "SkyrimDiag/Blackbox.h"
#include "SkyrimDiag/CloseRequestHooks.h"
#include "SkyrimDiag/CrashLoggerSkipLog.h"
#include "SkyrimDiag/SharedMemory.h"
#include "SkyrimDiagCrashCodes.h"
#include "SkyrimDiagCrashLoggerDumpFault.h"
#include "SkyrimDiagSecondFault.h"
#include "SkyrimDiagShared.h"
#include "SkyrimDiag/PerformanceCounter.h"

namespace skydiag::plugin {
namespace {

std::uint32_t g_crashHookMode = 1;
std::atomic<std::uint64_t> g_lastFirstChanceSignature{0};
std::atomic<std::uint64_t> g_lastFirstChanceQpc{0};
std::atomic<std::uint64_t> g_firstChanceWindowStartQpc{0};
std::atomic<std::uint32_t> g_firstChanceWindowCount{0};
CrashLoggerSkipLog g_crashLoggerSkipLog;
// A module range that transitions from empty to published exactly once.
//
// The crash handler reads these ranges from an arbitrary faulting thread while
// the SKSE lifecycle may still be publishing them. Storing `end` before
// releasing `begin` means a reader either sees begin == 0 (treated as "no
// range", the pre-publication behavior) or sees both halves of a complete
// range. A published range is never rewritten, so no torn update is possible.
struct PublishOnceModuleRange
{
  std::atomic<std::uintptr_t> begin{0};
  std::atomic<std::uintptr_t> end{0};

  CrashHandlerModuleRange Load() const noexcept
  {
    const auto loadedBegin = begin.load(std::memory_order_acquire);
    if (loadedBegin == 0u) {
      return {};
    }
    return { loadedBegin, end.load(std::memory_order_relaxed) };
  }

  bool IsPublished() const noexcept
  {
    return begin.load(std::memory_order_acquire) != 0u;
  }

  void PublishOnce(CrashHandlerModuleRange range) noexcept
  {
    if (range.begin == 0u || range.end <= range.begin) {
      return;
    }
    if (IsPublished()) {
      return;
    }
    end.store(range.end, std::memory_order_relaxed);
    begin.store(range.begin, std::memory_order_release);
  }
};

PublishOnceModuleRange g_crashLoggerRange{};
PublishOnceModuleRange g_crashLoggerSseRange{};
std::atomic<bool> g_crashLoggerLookupsFinal{false};
PublishOnceModuleRange g_raiseExceptionRange{};
constexpr const wchar_t* kExceptionRuntimeModules[] = {
  L"KernelBase.dll", L"kernel32.dll", L"ntdll.dll", L"ucrtbase.dll",
  L"vcruntime140.dll", L"vcruntime140_1.dll", L"concrt140.dll",
  L"msvcp140.dll", L"msvcp140_1.dll", L"msvcp140_2.dll", L"msvcp140_atomic_wait.dll",
};
PublishOnceModuleRange g_exceptionRuntimeRanges[std::size(kExceptionRuntimeModules)]{};
// Exception handlers must be able to consult this without initializing TLS.
struct ProbeStackInspection
{
  std::atomic<DWORD> tid{0};
  std::atomic<std::uintptr_t> stackBase{0};
};
constexpr std::size_t kProbeStackInspectionSlots = 32;
ProbeStackInspection g_probeStackInspections[kProbeStackInspectionSlots]{};

// The same lock-free (tid, record) publication as the second-fault table,
// with every old note eligible for replacement. These notes never occupy
// an ADR-0032 slot or nominate a second fault.
second_fault::CandidateTable g_skippedCrashLoggerFaults{};
constexpr std::uint32_t kSkippedCrashLoggerFault = 1u;
using GetCurrentThreadStackLimitsFn = void (WINAPI*)(PULONG_PTR, PULONG_PTR);
std::atomic<GetCurrentThreadStackLimitsFn> g_getCurrentThreadStackLimits{nullptr};

__forceinline bool IsInspectingProbeStack() noexcept
{
  const DWORD tid = GetCurrentThreadId();
  const auto* const tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
  const auto stackBase = reinterpret_cast<std::uintptr_t>(tib->StackBase);
  for (const auto& slot : g_probeStackInspections) {
    if (IsProbeStackInspectionOwner(slot.tid.load(std::memory_order_relaxed),
          slot.stackBase.load(std::memory_order_relaxed), tid, stackBase)) {
      return true;
    }
  }
  return false;
}

constexpr std::uint32_t kFirstChancePerSecondLimit = 8;

// A thread's latest unrecorded breakpoint or C++ throw (see
// ShouldKeepUnrecordedException), one slot per recently throwing thread
// (SelectKeptExceptionSlot). Static storage, so the handler never puts a
// CONTEXT on a possibly exhausted stack. `busy` is a try-lock: a thread that
// finds it taken just skips; tid and qpc are read without it to pick a slot.
struct KeptException
{
  std::atomic<LONG> busy{0};
  std::atomic<DWORD> tid{0};
  std::atomic<std::uint64_t> qpc{0};
  EXCEPTION_RECORD record{};
  CONTEXT context{};
  // Where the dispatcher keeps this exception's CONTEXT on the thread's stack;
  // it stays there, unchanged, while the exception is still being dispatched
  // (IsCrashLoggerReportingKeptException).
  std::uintptr_t dispatchContextAddress = 0;
};

KeptException g_keptExceptions[kKeptExceptionSlotCount]{};

// When the last crash record was published. The helper hands the incident
// slot back while it checks a captured fault (ADR-0017), so CrashLogger may
// probe on a thread whose kept exception is older than the crash it is
// reporting; that one is not it.
std::atomic<std::uint64_t> g_lastPublishedCrashQpc{0};

// CrashLogger writes its report within seconds; this only bounds how stale a
// kept exception may be when it is matched to a CrashLogger fault.
constexpr std::uint64_t kKeptExceptionMaxAgeSeconds = 60;

// terminate() follows an unhandled throw at once (a noexcept frame or a
// catch(...) that terminates), so a kept throw older than this was handled
// and is not why abort() runs. Short, so an unrelated abort() soon after a
// caught throw on the same thread is not blamed on it.
constexpr std::uint64_t kAbortKeptExceptionMaxAgeMs = 500;

// Bounds the stack scan for CrashLogger frames (see
// SelectCrashLoggerStackScanWindow).
constexpr std::uintptr_t kCrashLoggerStackScanMaxBytes = 0x10000u;  // 64 KB

// The filter and SIGABRT handler that were installed before ours; both are
// chained so this never changes what happens after it records the crash.
// ADR-0032: for the filter this is the one last displaced by
// ReclaimTopLevelFilterHandler, i.e. the filter under ours.
std::atomic<LPTOP_LEVEL_EXCEPTION_FILTER> g_previousUnhandledExceptionFilter{ nullptr };
// The filter that was there when the plugin installed its own; never changed
// afterwards (SelectFilterUnderOurs).
std::atomic<LPTOP_LEVEL_EXCEPTION_FILTER> g_installTimeUnhandledExceptionFilter{ nullptr };
std::atomic<std::uint32_t> g_unhandledCrashHoldMs{ kDefaultUnhandledCrashHoldMs };
// Set once the top-level filter is installed (mode 1).
std::atomic<bool> g_topLevelFilterInstalled{ false };
// Installed during plugin load, then moved on the SKSE lifecycle thread.
PVOID g_reclaimHandler = nullptr;
PVOID g_pendingReclaimRemoval = nullptr;
std::atomic<std::uint32_t> g_topLevelFilterThreads[kTopLevelFilterThreadSlotCount]{};
// How many times the filter is running on a slot's thread beyond the first;
// only that thread touches it.
std::uint32_t g_topLevelFilterDepth[kTopLevelFilterThreadSlotCount]{};
// How long a thread that finds every slot taken waits before it looks again.
constexpr DWORD kTopLevelFilterSlotWaitMs = 10;
// SelectUnrecordedFaultThreadSlot. `record` is where the dispatcher keeps that
// exception's EXCEPTION_RECORD on the thread's stack: the vectored handler and
// the top-level filter are handed the same one, so it tells that exception
// from another one dispatched inside it (a probe fault of a crash handler).
std::atomic<std::uint32_t> g_unrecordedFaultThreads[kUnrecordedFaultThreadSlotCount]{};
std::atomic<std::uintptr_t> g_unrecordedFaultRecords[kUnrecordedFaultThreadSlotCount]{};
std::atomic<std::uint32_t> g_unrecordedFaultFallbackSlot{ 0 };
// Tracks the thread's own published (EXCEPTION_RECORD*, crash_seq) so
// SignalUnhandledAndHold can still signal unhandledEvent if the helper thawed
// the crash before it reached the top-level filter.
std::atomic<std::uint32_t> g_publishedFaultThreads[kUnrecordedFaultThreadSlotCount]{};
std::atomic<std::uintptr_t> g_publishedFaultRecords[kUnrecordedFaultThreadSlotCount]{};
std::atomic<std::uint32_t> g_publishedFaultSeqs[kUnrecordedFaultThreadSlotCount]{};
std::atomic<std::uint32_t> g_publishedFaultFallbackSlot{ 0 };

// ADR-0036: the fatal exceptions that lost Frozen, by thread (CandidateTable).
// The ADR fixes the table at eight slots.
static_assert(second_fault::CandidateTable::kCount == 8);
second_fault::CandidateTable g_secondFaultCandidates{};

using AbortSignalHandlerFn = void(__cdecl*)(int);
std::atomic<AbortSignalHandlerFn> g_previousAbortSignalHandler{ nullptr };

// ADR-0037: dedicated front VEH for EXCEPTION_STACK_OVERFLOW.
std::mutex g_stackOverflowGuardMutex;
PVOID g_stackOverflowGuardHandle = nullptr;
std::atomic<bool> g_stackOverflowGuardInstalled{ false };
std::atomic<std::uint32_t> g_stackOverflowGuardActiveCount{ 0u };

struct StackOverflowGuardActiveScope
{
  StackOverflowGuardActiveScope() noexcept
  {
    g_stackOverflowGuardActiveCount.fetch_add(1u, std::memory_order_acq_rel);
  }
  ~StackOverflowGuardActiveScope() noexcept
  {
    g_stackOverflowGuardActiveCount.fetch_sub(1u, std::memory_order_acq_rel);
  }
};

CrashHandlerModuleRange QueryLoadedModuleRange(const wchar_t* moduleName, bool* absent = nullptr) noexcept
{
  const HMODULE module = GetModuleHandleW(moduleName);
  if (absent) {
    *absent = !module && GetLastError() == ERROR_MOD_NOT_FOUND;
  }
  if (!module) {
    return {};
  }

  MODULEINFO info{};
  if (!GetModuleInformation(
        GetCurrentProcess(),
        module,
        &info,
        static_cast<DWORD>(sizeof(info))) ||
      !info.lpBaseOfDll || info.SizeOfImage == 0u) {
    return {};
  }

  const auto begin = reinterpret_cast<std::uintptr_t>(info.lpBaseOfDll);
  const auto size = static_cast<std::uintptr_t>(info.SizeOfImage);
  const auto maxAddress = std::numeric_limits<std::uintptr_t>::max();
  if (size > maxAddress - begin) {
    return { begin, maxAddress };
  }
  return { begin, begin + size };
}

bool IsCrashCaptureFrozen(const skydiag::SharedLayout* shm) noexcept
{
  if (!shm) {
    return false;
  }
  auto* const flags = reinterpret_cast<volatile LONG*>(
    const_cast<volatile std::uint32_t*>(&shm->header.state_flags));
  const auto value = static_cast<std::uint32_t>(InterlockedCompareExchange(flags, 0, 0));
  return (value & skydiag::kState_Frozen) != 0u;
}

// A still holds Frozen at the generation a B candidate lost to.
bool OwnsSecondFaultGeneration(const skydiag::SharedLayout* shm, std::uint32_t seq) noexcept
{
  return IsCrashCaptureFrozen(shm) && shm->header.crash_seq == seq;
}

// seq == 0 forgets this thread's candidate for record.
void NoteSecondFaultCandidate(
  const skydiag::SharedLayout* shm, const EXCEPTION_RECORD* record, std::uint32_t seq) noexcept
{
  (void)g_secondFaultCandidates.Note(
    GetCurrentThreadId(), record, seq, [shm](std::uint32_t stored) noexcept {
      return OwnsSecondFaultGeneration(shm, stored);
    });
}

bool IsBenignFirstChanceException(DWORD code) noexcept
{
  // Benign exceptions: first-chance C++ SEH, OutputDebugString, thread naming,
  // breakpoints in debuggers, etc.
  switch (code) {
    case skydiag::kStatusCppException:         // MSVC C++ exception (SEH __CxxThrowException)
    case skydiag::kStatusThreadNameLegacy:     // SetThreadName via RaiseException (legacy)
    case skydiag::kStatusBreakpoint:           // debugger breakpoint
    case skydiag::kStatusSingleStep:           // single step (debugger)
    case skydiag::kStatusOutputDebugStringA:   // OutputDebugStringA
    case skydiag::kStatusOutputDebugStringW:   // OutputDebugStringW
      return true;
    default:
      return false;
  }
}

std::uint32_t BucketExceptionAddress(void* address) noexcept
{
  const auto raw = reinterpret_cast<std::uintptr_t>(address);
  return static_cast<std::uint32_t>((raw >> 4) & 0xFFFFFFFFu);
}

std::uint64_t HashFirstChanceSignature(
  DWORD code,
  std::uint32_t addressBucket) noexcept
{
  std::uint64_t signature = static_cast<std::uint64_t>(code);
  signature ^= (static_cast<std::uint64_t>(addressBucket) << 32);
  return signature;
}

inline std::uint64_t QpcFreqOrDefault(const skydiag::SharedLayout* shm) noexcept
{
  return (shm && shm->header.qpc_freq != 0u) ? shm->header.qpc_freq : 10000000ull;
}

bool ConsumeFirstChanceTelemetryBudget(std::uint64_t signature, std::uint64_t nowQpc) noexcept
{
  auto* shm = GetShared();
  const std::uint64_t qpcFreq = QpcFreqOrDefault(shm);
  const std::uint64_t dedupeWindowQpc = std::max<std::uint64_t>(1ull, qpcFreq / 2ull);

  const auto lastSignature = g_lastFirstChanceSignature.load(std::memory_order_relaxed);
  const auto lastQpc = g_lastFirstChanceQpc.load(std::memory_order_relaxed);
  if (lastSignature == signature && nowQpc >= lastQpc && (nowQpc - lastQpc) <= dedupeWindowQpc) {
    return false;
  }
  g_lastFirstChanceSignature.store(signature, std::memory_order_relaxed);
  g_lastFirstChanceQpc.store(nowQpc, std::memory_order_relaxed);

  auto windowStart = g_firstChanceWindowStartQpc.load(std::memory_order_relaxed);
  if (windowStart == 0u || nowQpc < windowStart || (nowQpc - windowStart) > qpcFreq) {
    g_firstChanceWindowStartQpc.store(nowQpc, std::memory_order_relaxed);
    g_firstChanceWindowCount.store(1u, std::memory_order_relaxed);
    return true;
  }

  const auto count = g_firstChanceWindowCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
  return count <= kFirstChancePerSecondLimit;
}

bool ShouldEmitFirstChanceTelemetry(const EXCEPTION_RECORD* record) noexcept
{
  return record != nullptr && !IsBenignFirstChanceException(record->ExceptionCode);
}

bool IsFatalExceptionCode(DWORD code) noexcept
{
  if (IsBenignFirstChanceException(code)) {
    return false;
  }
  switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_IN_PAGE_ERROR:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_STACK_OVERFLOW:
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
    case EXCEPTION_DATATYPE_MISALIGNMENT:
    case EXCEPTION_FLT_DENORMAL_OPERAND:
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:
    case EXCEPTION_FLT_INVALID_OPERATION:
    case EXCEPTION_FLT_OVERFLOW:
    case EXCEPTION_FLT_STACK_CHECK:
    case EXCEPTION_FLT_UNDERFLOW:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW:
    case EXCEPTION_NONCONTINUABLE_EXCEPTION:
    case EXCEPTION_INVALID_DISPOSITION:
    case skydiag::kStatusHeapCorruption:
    case skydiag::kStatusStackBufferOverrun:
      return true;
    default:
      return false;
  }
}

// Mode 1 (recommended): fatal exceptions only.
// Mode 2 (unsafe): record all exceptions, including handled first-chance exceptions.
bool ShouldRecordException(DWORD code) noexcept
{
  switch (g_crashHookMode) {
    case 2:  // All exceptions (legacy behavior; can false-trigger).
      return true;
    case 1:  // Fatal exceptions only.
      return IsFatalExceptionCode(code);
    default:  // Off / unknown.
      return false;
  }
}

void NoteFaultPublished(const EXCEPTION_RECORD* record, std::uint32_t crashSeq) noexcept
{
  const std::uint32_t tid = GetCurrentThreadId();
  std::uint32_t slotThreadIds[kUnrecordedFaultThreadSlotCount]{};
  for (std::size_t i = 0; i < kUnrecordedFaultThreadSlotCount; ++i) {
    slotThreadIds[i] = g_publishedFaultThreads[i].load(std::memory_order_relaxed);
  }
  const std::size_t slot = SelectUnrecordedFaultThreadSlot(
    slotThreadIds,
    kUnrecordedFaultThreadSlotCount,
    tid,
    g_publishedFaultFallbackSlot.fetch_add(1u, std::memory_order_relaxed));
  g_publishedFaultRecords[slot].store(reinterpret_cast<std::uintptr_t>(record), std::memory_order_relaxed);
  g_publishedFaultSeqs[slot].store(crashSeq, std::memory_order_relaxed);
  g_publishedFaultThreads[slot].store(tid, std::memory_order_release);
}

enum class CrashPublishFailure
{
  kOther,
  kFrozen,
};

bool TryPublishCrashRecord(
  skydiag::SharedLayout* shm,
  const EXCEPTION_POINTERS* ep,
  DWORD code,
  CrashPublishFailure* failure = nullptr) noexcept
{
  if (failure) {
    *failure = CrashPublishFailure::kOther;
  }
  if (!shm || !ep || !ep->ExceptionRecord || !ep->ContextRecord) {
    return false;
  }

  // This CAS is the protocol-v4 incident linearization point. Once claimed,
  // every later exception observes Frozen and leaves this record untouched
  // until the helper explicitly ACKs/rearms by clearing Frozen.
  if (!skydiag::TryClaimCrashIncidentOwnership(&shm->header.state_flags)) {
    if (failure) {
      *failure = CrashPublishFailure::kFrozen;
    }
    return false;
  }

  // Clear any stale unhandled signal left behind by a previously thawed crash
  // before publishing this new crash sequence.
  if (const HANDLE unhandled = GetUnhandledEvent()) {
    ResetEvent(unhandled);
  }

  auto* const sequence = reinterpret_cast<volatile LONG*>(&shm->header.crash_seq);
  const LONG observed = InterlockedCompareExchange(sequence, 0, 0);
  if ((observed & 1L) != 0L) {
    // Frozen ownership says no other writer can legitimately be active. Keep
    // the incident fail-closed rather than clearing ownership and allowing an
    // inconsistent CrashInfo record to be replaced.
    return false;
  }

  const auto writingBits = static_cast<std::uint32_t>(observed) + 1u;
  const LONG writing = std::bit_cast<LONG>(writingBits);
  if (InterlockedCompareExchange(sequence, writing, observed) != observed) {
    return false;
  }

  auto& crash = shm->header.crash;
  crash.exception_code = code;
  crash.exception_addr = reinterpret_cast<std::uint64_t>(ep->ExceptionRecord->ExceptionAddress);
  crash.faulting_tid = GetCurrentThreadId();
  std::memcpy(&crash.exception_record, ep->ExceptionRecord, sizeof(EXCEPTION_RECORD));
  std::memcpy(&crash.context, ep->ContextRecord, sizeof(CONTEXT));

  // Publish the complete record before the even sequence and event become
  // observable in the helper process.
  MemoryBarrier();
  const auto committedBits = static_cast<std::uint32_t>(observed) + 2u;
  LONG committed = std::bit_cast<LONG>(committedBits);
  if (committed == 0L) {
    committed = 2L;
  }
  InterlockedExchange(sequence, committed);
  g_lastPublishedCrashQpc.store(QpcNow(), std::memory_order_relaxed);
  NoteFaultPublished(ep->ExceptionRecord, static_cast<std::uint32_t>(committed));
  return true;
}

std::uint64_t KeptExceptionMaxAgeQpc(const skydiag::SharedLayout* shm) noexcept
{
  const std::uint64_t qpcFreq = QpcFreqOrDefault(shm);
  return kKeptExceptionMaxAgeSeconds * qpcFreq;
}

bool IsKeptExceptionRecent(const skydiag::SharedLayout* shm, std::uint64_t keptQpc, std::uint64_t nowQpc) noexcept
{
  return IsKeptExceptionSlotRecent(keptQpc, nowQpc, KeptExceptionMaxAgeQpc(shm));
}

// The slot that holds this thread's kept exception, if any.
KeptException* FindKeptException(DWORD tid) noexcept
{
  for (auto& slot : g_keptExceptions) {
    if (slot.tid.load(std::memory_order_relaxed) == tid) {
      return &slot;
    }
  }
  return nullptr;
}

// Whether this thread is still inside the dispatch of `kept` at stack pointer
// `sp`: the dispatcher's CONTEXT for it is in place, unchanged, on this
// thread's stack above sp. Once the exception was handled, that stack was
// unwound and reused. Reads only committed stack.
bool IsKeptExceptionStillDispatched(const KeptException& kept, std::uintptr_t sp) noexcept
{
  const auto* const tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
  const auto stackLow = reinterpret_cast<std::uintptr_t>(tib->StackLimit);
  const auto stackHigh = reinterpret_cast<std::uintptr_t>(tib->StackBase);
  const auto contextAddress = kept.dispatchContextAddress;
  if (sp < stackLow || sp >= stackHigh || static_cast<std::uintptr_t>(kept.context.Rsp) <= sp ||
      contextAddress <= sp || stackHigh <= sizeof(CONTEXT) || contextAddress > stackHigh - sizeof(CONTEXT)) {
    return false;
  }
  const auto* const dispatchContext = reinterpret_cast<const volatile CONTEXT*>(contextAddress);
  return dispatchContext->Rip == kept.context.Rip && dispatchContext->Rsp == kept.context.Rsp;
}

void KeepUnrecordedException(const skydiag::SharedLayout* shm, const EXCEPTION_POINTERS* ep) noexcept
{
  const auto& record = *ep->ExceptionRecord;
  const auto throwImageBase = record.NumberParameters >= 4u
    ? static_cast<std::uintptr_t>(record.ExceptionInformation[3])
    : std::uintptr_t{0};
  if (!ShouldKeepUnrecordedException(
        record.ExceptionCode,
        record.NumberParameters,
        throwImageBase,
        g_crashLoggerRange.Load(),
        g_crashLoggerSseRange.Load())) {
    return;
  }

  const DWORD tid = GetCurrentThreadId();
  const auto nowQpc = QpcNow();
  KeptExceptionSlotView views[kKeptExceptionSlotCount]{};
  for (std::size_t i = 0; i < kKeptExceptionSlotCount; ++i) {
    views[i].tid = g_keptExceptions[i].tid.load(std::memory_order_relaxed);
    views[i].qpc = g_keptExceptions[i].qpc.load(std::memory_order_relaxed);
  }
  const std::size_t slot = SelectKeptExceptionSlot(
    views, kKeptExceptionSlotCount, tid, nowQpc, KeptExceptionMaxAgeQpc(shm));
  auto& kept = g_keptExceptions[slot];
  if (kept.busy.exchange(1, std::memory_order_acquire) != 0) {
    return;
  }
  const DWORD keptTid = kept.tid.load(std::memory_order_relaxed);
  if (keptTid != views[slot].tid) {
    // Another thread took this slot after it was picked; its exception stays.
    kept.busy.store(0, std::memory_order_release);
    return;
  }
  if (ShouldReplaceKeptException(
        keptTid != 0u,
        keptTid == tid,
        IsKeptExceptionRecent(shm, kept.qpc.load(std::memory_order_relaxed), nowQpc),
        keptTid == tid && IsKeptExceptionStillDispatched(kept, static_cast<std::uintptr_t>(ep->ContextRecord->Rsp)),
        kept.record.ExceptionCode,
        record.ExceptionCode)) {
    kept.tid.store(tid, std::memory_order_relaxed);
    kept.qpc.store(nowQpc, std::memory_order_relaxed);
    std::memcpy(&kept.record, ep->ExceptionRecord, sizeof(EXCEPTION_RECORD));
    std::memcpy(&kept.context, ep->ContextRecord, sizeof(CONTEXT));
    kept.dispatchContextAddress = reinterpret_cast<std::uintptr_t>(ep->ContextRecord);
  }
  kept.busy.store(0, std::memory_order_release);
}

// Kept recently enough and after the last published crash (see
// g_lastPublishedCrashQpc).
bool IsKeptExceptionCurrent(std::uint64_t keptQpc, std::uint64_t maxAgeQpc) noexcept
{
  return IsKeptExceptionSlotRecent(keptQpc, QpcNow(), maxAgeQpc) &&
         keptQpc > g_lastPublishedCrashQpc.load(std::memory_order_relaxed);
}

// Records this thread's kept exception when `accept(kept, keptTid)` agrees,
// then clears the slot. Returns false when there is none, its slot is busy,
// `accept` refuses, or the incident is already owned.
template <class Accept>
bool TryPublishThreadKeptException(
  skydiag::SharedLayout* shm,
  Accept accept,
  DWORD* outCode,
  std::uint64_t* outAddress,
  bool* recognizedKept = nullptr) noexcept
{
  const DWORD tid = GetCurrentThreadId();
  auto* const slot = FindKeptException(tid);
  if (!slot) {
    return false;
  }
  auto& kept = *slot;
  if (kept.busy.exchange(1, std::memory_order_acquire) != 0) {
    return false;
  }
  bool published = false;
  const DWORD keptTid = kept.tid.load(std::memory_order_relaxed);
  if (accept(kept, keptTid)) {
    if (recognizedKept) {
      *recognizedKept = true;
    }
    EXCEPTION_POINTERS keptPointers{ &kept.record, &kept.context };
    published = TryPublishCrashRecord(shm, &keptPointers, kept.record.ExceptionCode);
    if (published) {
      *outCode = kept.record.ExceptionCode;
      *outAddress = reinterpret_cast<std::uint64_t>(kept.record.ExceptionAddress);
      kept.tid.store(0, std::memory_order_relaxed);
      kept.qpc.store(0, std::memory_order_relaxed);
    }
  }
  kept.busy.store(0, std::memory_order_release);
  return published;
}

bool IsKeptExceptionOnCrashLoggerThread(const KeptException& kept, const CONTEXT& fault, DWORD faultCode) noexcept;

// Handles a fatal-code exception inside CrashLogger (see ClassifyCrashLoggerFault):
// records the kept exception CrashLogger is reporting, if any. Returns false
// when the exception should be ignored. On success the incident is frozen.
bool TryPublishKeptExceptionForCrashLoggerFault(
  skydiag::SharedLayout* shm,
  std::uintptr_t exceptionAddress,
  const CONTEXT& fault,
  DWORD faultCode,
  DWORD* outCode,
  std::uint64_t* outAddress) noexcept
{
  const DWORD tid = GetCurrentThreadId();
  return TryPublishThreadKeptException(
    shm,
    [&](const KeptException& kept, DWORD keptTid) noexcept {
      return ClassifyCrashLoggerFault(
               IsCrashCaptureFrozen(shm),
               exceptionAddress,
               g_crashLoggerRange.Load(),
               g_crashLoggerSseRange.Load(),
               keptTid != 0u,
               keptTid == tid,
               IsKeptExceptionCurrent(kept.qpc.load(std::memory_order_relaxed), KeptExceptionMaxAgeQpc(shm))) ==
               CrashLoggerFaultAction::kRecordKeptException &&
             !IsKeptExceptionOnCrashLoggerThread(kept, fault, faultCode);
    },
    outCode,
    outAddress);
}

// Whether the fault is nested in the dispatch of this thread's kept exception
// with CrashLogger between the two (SelectCrashLoggerStackScanWindow): the
// kept exception's CONTEXT is still in place above the fault, and a CrashLogger
// code address is on the stack between them. Reads only the current thread's
// stack above the fault, which is committed, and at most a bounded amount.
bool IsCrashLoggerReportingKeptException(std::uintptr_t faultSp, const KeptException& kept) noexcept
{
  const auto crashLoggerRange = g_crashLoggerRange.Load();
  const auto crashLoggerSseRange = g_crashLoggerSseRange.Load();
  if (crashLoggerRange.begin == 0u && crashLoggerSseRange.begin == 0u) {
    return false;
  }
  const auto* const tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
  const auto stackLow = reinterpret_cast<std::uintptr_t>(tib->StackLimit);
  const auto stackHigh = reinterpret_cast<std::uintptr_t>(tib->StackBase);
  const auto contextAddress = kept.dispatchContextAddress;
  const auto window = SelectCrashLoggerStackScanWindow(
    faultSp, contextAddress, stackLow, stackHigh, kCrashLoggerStackScanMaxBytes);
  if (window.begin == 0u || contextAddress > stackHigh - sizeof(CONTEXT)) {
    return false;
  }
  // Once the exception was handled, its stack was unwound and reused.
  const auto* const dispatchContext = reinterpret_cast<const volatile CONTEXT*>(contextAddress);
  if (dispatchContext->Rip != kept.context.Rip || dispatchContext->Rsp != kept.context.Rsp) {
    return false;
  }
  for (auto at = window.begin; at < window.end; at += sizeof(std::uintptr_t)) {
    const auto value = *reinterpret_cast<const volatile std::uintptr_t*>(at);
    if (IsInCrashLoggerModule(value, crashLoggerRange, crashLoggerSseRange)) {
      return true;
    }
  }
  return false;
}

// ADR-0045: unwinds this thread's live call chain from `start` and reports
// whether a frame that IsCrashLoggerThreadOuterFrame counts returns into
// Crash Logger code. Only the first frame may lack unwind data (a leaf such
// as memcpy); past it the walk stops there, so it never reads stack words
// that are not return addresses. Called under GuardedCrashLoggerThreadCheck.
__declspec(noinline) bool UnwindReachesCrashLoggerThreadBase(
  const CONTEXT& start,
  std::uintptr_t fromSp,
  std::uintptr_t stackLow,
  std::uintptr_t stackBase,
  CrashHandlerModuleRange crashLogger,
  CrashHandlerModuleRange crashLoggerSse) noexcept
{
  CONTEXT frame = start;
  for (unsigned depth = 0; depth < kCrashLoggerThreadMaxFrames; ++depth) {
    const auto sp = static_cast<std::uintptr_t>(frame.Rsp);
    if (frame.Rip == 0 || sp < stackLow || sp >= stackBase) {
      return false;
    }
    // Return PCs lie after their call instruction.
    const auto pc = static_cast<std::uintptr_t>(frame.Rip) - (depth == 0 ? 0u : 1u);
    DWORD64 imageBase = 0;
    const auto entry = RtlLookupFunctionEntry(pc, &imageBase, nullptr);
    if (depth != 0 && IsInCrashLoggerModule(pc, crashLogger, crashLoggerSse) &&
        IsCrashLoggerThreadOuterFrame(sp, fromSp, stackBase, kCrashLoggerThreadOuterScanBytes)) {
      return entry != nullptr && (imageBase == crashLogger.begin || imageBase == crashLoggerSse.begin);
    }
    if (entry) {
      PVOID handlerData = nullptr;
      DWORD64 establisher = 0;
      RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, pc, entry, &frame, &handlerData, &establisher, nullptr);
    } else if (depth == 0 && stackBase - sp >= sizeof(std::uintptr_t)) {
      frame.Rip = *reinterpret_cast<const volatile std::uintptr_t*>(frame.Rsp);
      frame.Rsp += sizeof(std::uintptr_t);
    } else {
      return false;
    }
    if (static_cast<std::uintptr_t>(frame.Rsp) <= sp) {
      return false;
    }
  }
  return false;
}

// ADR-0045: whether this thread is one of Crash Logger's own
// (UnwindReachesCrashLoggerThreadBase from `start`, frames outer than
// fromSp). The same guard as IsCrashLoggerSoftwareException: enough stack
// left, this thread marked as inspecting so a nested exception skips the
// plugin's handlers, and any exception in the walk taken as "no". A cheap
// look at the outermost words first: without a Crash Logger address there,
// nothing is unwound.
__declspec(noinline) bool IsCrashLoggerThreadAbove(const CONTEXT& start, std::uintptr_t fromSp) noexcept
{
  const auto crashLogger = g_crashLoggerRange.Load();
  const auto crashLoggerSse = g_crashLoggerSseRange.Load();
  if (crashLogger.begin == 0u && crashLoggerSse.begin == 0u) {
    return false;
  }
  const auto* const tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
  const auto stackLow = reinterpret_cast<std::uintptr_t>(tib->StackLimit);
  const auto stackBase = reinterpret_cast<std::uintptr_t>(tib->StackBase);
  const auto returnSlot = reinterpret_cast<std::uintptr_t>(_AddressOfReturnAddress());
  if (stackBase <= stackLow || fromSp < returnSlot || fromSp >= stackBase || returnSlot < stackLow) {
    return false;
  }
  // A counted frame's return address lies one word below that frame, so
  // the look starts one word deeper than the frames counted.
  constexpr std::uintptr_t kWord = sizeof(std::uintptr_t);
  constexpr std::uintptr_t kOuterLookBytes = kCrashLoggerThreadOuterScanBytes + kWord;
  const auto outerEnd = stackBase & ~(kWord - 1u);
  if (outerEnd <= stackLow) {
    return false;
  }
  auto outerBegin = outerEnd - stackLow > kOuterLookBytes ? outerEnd - kOuterLookBytes : stackLow;
  if (outerBegin < fromSp) {
    outerBegin = fromSp;
  }
  outerBegin = (outerBegin + (kWord - 1u)) & ~(kWord - 1u);
  bool anyCrashLoggerWord = false;
  for (auto at = outerBegin; at + kWord <= outerEnd; at += kWord) {
    if (IsInCrashLoggerModule(*reinterpret_cast<const volatile std::uintptr_t*>(at), crashLogger, crashLoggerSse)) {
      anyCrashLoggerWord = true;
      break;
    }
  }
  if (!anyCrashLoggerWord) {
    return false;
  }

  const auto getStackLimits = g_getCurrentThreadStackLimits.load(std::memory_order_acquire);
  if (!getStackLimits) {
    return false;
  }
  ULONG_PTR reservedLow = 0;
  ULONG_PTR reservedBase = 0;
  getStackLimits(&reservedLow, &reservedBase);
  if (returnSlot >= reservedBase || !HasRoomForCrashLoggerProbe(returnSlot, reservedLow, 0)) {
    return false;
  }
  ULONG guarantee = 0;
  const DWORD savedError = GetLastError();
  if (!SetThreadStackGuarantee(&guarantee)) {
    SetLastError(savedError);
    return false;
  }
  if (!HasRoomForCrashLoggerProbe(returnSlot, reservedLow, guarantee)) {
    return false;
  }
  const DWORD tid = GetCurrentThreadId();
  for (auto& slot : g_probeStackInspections) {
    DWORD empty = 0;
    if (!slot.tid.compare_exchange_strong(empty, tid, std::memory_order_relaxed)) {
      continue;
    }
    slot.stackBase.store(reservedBase, std::memory_order_relaxed);
    bool owned = false;
    DWORD inspectionFault = 0;
    __try {
      owned = UnwindReachesCrashLoggerThreadBase(start, fromSp, stackLow, stackBase, crashLogger, crashLoggerSse);
    } __except ((inspectionFault = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER)) {
      if (inspectionFault == EXCEPTION_STACK_OVERFLOW) {
        (void)_resetstkoflw();
      }
    }
    slot.stackBase.store(0, std::memory_order_relaxed);
    slot.tid.store(0, std::memory_order_relaxed);
    return owned;
  }
  return false;
}

// ADR-0045: a kept exception on one of Crash Logger's own threads is not a
// game crash it reports (it reports those on the thread that crashed), even
// when Crash Logger's code below it raises: its freeze dump thread throws and
// catches C++ exceptions of its own, and Crash Logger's handler on that
// thread raises again while one is dispatched. While the kept exception is
// still dispatched (the dispatcher's CONTEXT for it still in place outer than
// the fault, as IsCrashLoggerReportingKeptException checks), its own CONTEXT
// is unwound: unwinding the fault's chain through the dispatcher restores
// only its instruction and stack pointers, not the registers its frames need.
// Otherwise the fault's chain, the live one. Never on a stack overflow, with
// no stack to spare.
bool IsKeptExceptionOnCrashLoggerThread(const KeptException& kept, const CONTEXT& fault, DWORD faultCode) noexcept
{
  if (faultCode == EXCEPTION_STACK_OVERFLOW) {
    return false;
  }
  const auto faultSp = static_cast<std::uintptr_t>(fault.Rsp);
  const auto* const tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
  const auto stackLow = reinterpret_cast<std::uintptr_t>(tib->StackLimit);
  const auto stackHigh = reinterpret_cast<std::uintptr_t>(tib->StackBase);
  if (faultSp < stackLow || faultSp >= stackHigh) {
    return false;
  }
  return IsKeptExceptionStillDispatched(kept, faultSp)
    ? IsCrashLoggerThreadAbove(kept.context, static_cast<std::uintptr_t>(kept.context.Rsp))
    : IsCrashLoggerThreadAbove(fault, faultSp);
}

// Handles a fatal-code exception outside CrashLogger. When CrashLogger is
// reporting this thread's kept exception and its report faults in game or
// runtime code, that fault is a side effect: record the kept exception
// instead. Returns false otherwise, and the fault itself is then recorded as
// before; the scan never makes a fault ignored.
bool TryPublishKeptExceptionForCrashLoggerSideFault(
  skydiag::SharedLayout* shm,
  const CONTEXT* faultContext,
  DWORD faultCode,
  DWORD* outCode,
  std::uint64_t* outAddress,
  bool* recognizedKept) noexcept
{
  if (g_crashHookMode != 1) {
    return false;
  }
  return TryPublishThreadKeptException(
    shm,
    [&](const KeptException& kept, DWORD keptTid) noexcept {
      const auto faultSp = static_cast<std::uintptr_t>(faultContext->Rsp);
      return keptTid == GetCurrentThreadId() &&
             IsKeptExceptionCurrent(kept.qpc.load(std::memory_order_relaxed), KeptExceptionMaxAgeQpc(shm)) &&
             IsCrashLoggerReportingKeptException(faultSp, kept) &&
             !IsKeptExceptionOnCrashLoggerThread(kept, *faultContext, faultCode);
    },
    outCode,
    outAddress,
    recognizedKept);
}

// Signals the helper about a crash record published outside the vectored
// handler. Same fixed-size, allocation-free steps as the VEH fatal path.
void SignalPublishedCrash(DWORD code, std::uint64_t address) noexcept
{
  if (code != EXCEPTION_STACK_OVERFLOW) {
    RecordCloseRequestAtCrash();
  }
  skydiag::EventPayload p{};
  p.a = code;
  p.b = address;
  PushEventAlways(skydiag::EventType::kCrash, p, sizeof(p));
  if (HANDLE ev = GetCrashEvent()) {
    SetEvent(ev);
  }
}

// ADR-0032: notes whether this thread's exception was recorded
// (kUnrecordedFaultThreadSlotCount). Fixed-size and allocation-free. Two
// threads may pick the same free slot; the note that is lost only puts that
// thread back to being judged by the record alone.
void NoteFaultRecorded(bool recorded, const EXCEPTION_RECORD* record) noexcept
{
  const std::uint32_t tid = GetCurrentThreadId();
  if (recorded) {
    for (auto& slot : g_unrecordedFaultThreads) {
      std::uint32_t expected = tid;
      slot.compare_exchange_strong(expected, 0u, std::memory_order_acq_rel);
    }
    return;
  }
  std::uint32_t slotThreadIds[kUnrecordedFaultThreadSlotCount]{};
  for (std::size_t i = 0; i < kUnrecordedFaultThreadSlotCount; ++i) {
    slotThreadIds[i] = g_unrecordedFaultThreads[i].load(std::memory_order_relaxed);
  }
  const std::size_t slot = SelectUnrecordedFaultThreadSlot(
    slotThreadIds,
    kUnrecordedFaultThreadSlotCount,
    tid,
    g_unrecordedFaultFallbackSlot.fetch_add(1u, std::memory_order_relaxed));
  g_unrecordedFaultRecords[slot].store(reinterpret_cast<std::uintptr_t>(record), std::memory_order_relaxed);
  g_unrecordedFaultThreads[slot].store(tid, std::memory_order_release);
}

// Whether `record` is the exception of this thread that was noted as not
// recorded.
bool IsThisThreadsFaultUnrecorded(const EXCEPTION_RECORD* record) noexcept
{
  const std::uint32_t tid = GetCurrentThreadId();
  for (std::size_t i = 0; i < kUnrecordedFaultThreadSlotCount; ++i) {
    if (g_unrecordedFaultThreads[i].load(std::memory_order_acquire) == tid) {
      return g_unrecordedFaultRecords[i].load(std::memory_order_relaxed) ==
             reinterpret_cast<std::uintptr_t>(record);
    }
  }
  return false;
}

bool IsThisThreadsPublishedFault(const EXCEPTION_RECORD* record, std::uint32_t crashSeq) noexcept
{
  const std::uint32_t tid = GetCurrentThreadId();
  for (std::size_t i = 0; i < kUnrecordedFaultThreadSlotCount; ++i) {
    if (g_publishedFaultThreads[i].load(std::memory_order_acquire) == tid) {
      return g_publishedFaultRecords[i].load(std::memory_order_relaxed) ==
               reinterpret_cast<std::uintptr_t>(record) &&
             g_publishedFaultSeqs[i].load(std::memory_order_relaxed) == crashSeq;
    }
  }
  return false;
}

__declspec(noinline) bool HasCrashLoggerCaller(const CONTEXT& context) noexcept
{
  const auto crashLogger = g_crashLoggerRange.Load();
  const auto crashLoggerSse = g_crashLoggerSseRange.Load();
  if (crashLogger.begin == 0 && crashLoggerSse.begin == 0) {
    return false;
  }
  const auto* const tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
  const auto stackLow = reinterpret_cast<std::uintptr_t>(tib->StackLimit);
  const auto stackBase = reinterpret_cast<std::uintptr_t>(tib->StackBase);
  if (context.Rsp < stackLow || context.Rsp >= stackBase) {
    return false;
  }
  const auto stackEnd = context.Rsp + (std::min<std::uint64_t>)(stackBase - context.Rsp,
    crashlogger_dump_fault::kStackBytes);
  CONTEXT frame = context;
  for (unsigned depth = 0; depth < crashlogger_dump_fault::kMaxFrames; ++depth) {
    if (frame.Rip == 0 || frame.Rsp >= stackEnd || stackEnd - frame.Rsp < sizeof(std::uintptr_t)) {
      return false;
    }
    // Return PCs lie after their call instruction. Stop at the first module
    // outside the Windows/CRT bridge so a game or mod callback keeps its
    // own exception even when Crash Logger called it.
    const auto pc = frame.Rip - (depth == 0 ? 0u : 1u);
    if (IsInCrashLoggerModule(pc, crashLogger, crashLoggerSse)) {
      DWORD64 imageBase = 0;
      return RtlLookupFunctionEntry(pc, &imageBase, nullptr) != nullptr &&
             (imageBase == crashLogger.begin || imageBase == crashLoggerSse.begin);
    }
    const bool runtime = std::ranges::any_of(g_exceptionRuntimeRanges, [pc](const auto& range) {
      return CrashHandlerModuleRangeContains(range.Load(), pc);
    });
    if (!runtime) {
      return false;
    }
    DWORD64 imageBase = 0;
    const auto entry = RtlLookupFunctionEntry(pc, &imageBase, nullptr);
    const auto oldSp = frame.Rsp;
    if (entry) {
      PVOID handlerData = nullptr;
      DWORD64 establisher = 0;
      RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, pc, entry,
        &frame, &handlerData, &establisher, nullptr);
    } else {
      frame.Rip = *reinterpret_cast<const volatile std::uintptr_t*>(frame.Rsp);
      frame.Rsp += sizeof(std::uintptr_t);
    }
    if (frame.Rsp <= oldSp) {
      return false;
    }
  }
  return false;
}

__declspec(noinline) bool IsCrashLoggerSoftwareException(const EXCEPTION_POINTERS* ep) noexcept
{
  const auto& record = *ep->ExceptionRecord;
  const auto address = reinterpret_cast<std::uintptr_t>(record.ExceptionAddress);
  const bool inRaiseException = ep->ContextRecord->Rip == address &&
    CrashHandlerModuleRangeContains(g_raiseExceptionRange.Load(), address);
  if (!crashlogger_dump_fault::IsProbeCode(record.ExceptionCode, record.ExceptionFlags) || !inRaiseException) {
    return false;
  }
  // MSVC reports the throw image in parameter 3. A rethrow may have no
  // image, so it still needs the caller check.
  if (record.ExceptionCode == kCrashHandlerCppExceptionCode && record.NumberParameters >= 4) {
    const auto imageBase = record.ExceptionInformation[3];
    if (imageBase != 0 && imageBase != g_crashLoggerRange.Load().begin && imageBase != g_crashLoggerSseRange.Load().begin &&
        std::ranges::none_of(g_exceptionRuntimeRanges, [imageBase](const auto& range) {
          return imageBase == range.Load().begin;
        })) {
      return false;
    }
  }

  // The reservation may still grow below the TEB's committed StackLimit.
  // The return slot approximates the live RSP. The margin allows for this frame.
  const auto getStackLimits = g_getCurrentThreadStackLimits.load(std::memory_order_acquire);
  if (!getStackLimits) {
    return false;
  }
  ULONG_PTR reservedLow = 0;
  ULONG_PTR stackBase = 0;
  getStackLimits(&reservedLow, &stackBase);
  const auto returnSlot = reinterpret_cast<std::uintptr_t>(_AddressOfReturnAddress());
  if (returnSlot >= stackBase || !HasRoomForCrashLoggerProbe(returnSlot, reservedLow, 0)) {
    return false;
  }
  // A zero request queries the existing guarantee without changing it.
  ULONG guarantee = 0;
  const DWORD savedError = GetLastError();
  if (!SetThreadStackGuarantee(&guarantee)) {
    SetLastError(savedError);
    return false;
  }
  if (!HasRoomForCrashLoggerProbe(returnSlot, reservedLow, guarantee)) {
    return false;
  }

  // A bad stack or unwind record leaves the original exception on its usual
  // path. If the table is full, leave inspection to another exception.
  const DWORD tid = GetCurrentThreadId();
  for (auto& slot : g_probeStackInspections) {
    DWORD empty = 0;
    if (!slot.tid.compare_exchange_strong(empty, tid, std::memory_order_relaxed)) {
      continue;
    }
    slot.stackBase.store(stackBase, std::memory_order_relaxed);
    bool caller = false;
    DWORD inspectionFault = 0;
    __try {
      caller = HasCrashLoggerCaller(*ep->ContextRecord);
    } __except ((inspectionFault = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER)) {
      if (inspectionFault == EXCEPTION_STACK_OVERFLOW) {
        (void)_resetstkoflw();
      }
    }
    slot.stackBase.store(0, std::memory_order_relaxed);
    slot.tid.store(0, std::memory_order_relaxed);
    return caller;
  }
  return false;
}

bool IsHardwareAccessViolationInCrashLogger(const EXCEPTION_POINTERS* ep) noexcept
{
  const auto& record = *ep->ExceptionRecord;
  const auto address = reinterpret_cast<std::uintptr_t>(record.ExceptionAddress);
  return record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
    (record.ExceptionFlags & crashlogger_dump_fault::kSoftwareOrigin) == 0 &&
    ep->ContextRecord->Rip == address &&
    IsInCrashLoggerModule(address, g_crashLoggerRange.Load(), g_crashLoggerSseRange.Load());
}

__declspec(noinline) LONG HandleVectoredException(EXCEPTION_POINTERS* ep) noexcept
{
  auto* shm = GetShared();
  if (!shm || !ep || !ep->ExceptionRecord || !ep->ContextRecord) {
    return EXCEPTION_CONTINUE_SEARCH;
  }

  const auto* const record = ep->ExceptionRecord;
  const DWORD code = record->ExceptionCode;
  const bool probeCode = crashlogger_dump_fault::IsProbeCode(code, record->ExceptionFlags);
  if (probeCode && g_crashHookMode == 1) {
    // The OS may reuse its record storage after handling an earlier probe.
    (void)g_skippedCrashLoggerFaults.Take(GetCurrentThreadId(), record);
  }
  if (probeCode && IsCrashLoggerSoftwareException(ep)) {
    if (g_crashHookMode == 1) {
      (void)g_skippedCrashLoggerFaults.Note(GetCurrentThreadId(), record, kSkippedCrashLoggerFault,
        [](std::uint32_t) noexcept { return false; });
      NoteSecondFaultCandidate(shm, record, 0u);
    }
    // An earlier real exception that Crash Logger is reporting still owns
    // the diagnosis. In particular, mode 1 may only have kept its throw.
    DWORD recordedCode = 0;
    std::uint64_t recordedAddress = 0;
    if (TryPublishKeptExceptionForCrashLoggerSideFault(
          shm, ep->ContextRecord, code, &recordedCode, &recordedAddress, nullptr)) {
      SignalPublishedCrash(recordedCode, recordedAddress);
    } else {
      if (const auto skipped = g_crashLoggerSkipLog.Note(GetTickCount64()); skipped != 0) {
        skydiag::EventPayload payload{};
        payload.a = code;
        payload.b = reinterpret_cast<std::uintptr_t>(ep->ExceptionRecord->ExceptionAddress);
        payload.c = skipped;
        PushEventAlways(skydiag::EventType::kCrashLoggerSoftwareExceptionSkipped, payload, sizeof(payload));
      }
    }
    return EXCEPTION_CONTINUE_SEARCH;
  }
  if (ShouldRecordException(code)) {
    const auto exceptionAddress =
      reinterpret_cast<std::uintptr_t>(ep->ExceptionRecord->ExceptionAddress);

    // The fatal path deliberately performs only fixed-size shared-memory
    // writes and kernel signaling. Module/path resolution and std::string /
    // std::filesystem telemetry are unsafe with a corrupt heap or low stack.
    DWORD recordedCode = code;
    auto recordedAddress = static_cast<std::uint64_t>(exceptionAddress);
    const bool canNoteSecondFault = g_crashHookMode == 1 && code != EXCEPTION_STACK_OVERFLOW && GetSecondFaultPostedEvent();
    if (IsInCrashLoggerModule(exceptionAddress, g_crashLoggerRange.Load(), g_crashLoggerSseRange.Load())) {
      // A first-chance fault inside Crash Logger may be its handled probe.
      // Record an earlier game exception it was reporting, if any.
      if (!TryPublishKeptExceptionForCrashLoggerFault(
            shm, exceptionAddress, *ep->ContextRecord, code, &recordedCode, &recordedAddress)) {
        NoteFaultRecorded(false, ep->ExceptionRecord);
        return EXCEPTION_CONTINUE_SEARCH;
      }
    } else {
      bool recognizedKept = false;
      if (!TryPublishKeptExceptionForCrashLoggerSideFault(
            shm, ep->ContextRecord, code, &recordedCode, &recordedAddress, &recognizedKept)) {
        const auto seq = canNoteSecondFault ? shm->header.crash_seq : 0u;
        // ADR-0045, mode 1: judged before the record is published, so this
        // inspection never stands between a published record and its signal.
        // Not on a stack overflow, where the little stack left is the
        // handler's, nor while another incident owns the record.
        const bool crashLoggerThreadFault = g_crashHookMode == 1 && code != EXCEPTION_STACK_OVERFLOW &&
          !IsCrashCaptureFrozen(shm) &&
          IsCrashLoggerThreadAbove(*ep->ContextRecord, static_cast<std::uintptr_t>(ep->ContextRecord->Rsp));
        CrashPublishFailure failure{};
        const bool published = canNoteSecondFault
          ? TryPublishCrashRecord(shm, ep, code, &failure)
          : TryPublishCrashRecord(shm, ep, code);
        if (!published) {
          if (canNoteSecondFault) {
            // A non-candidate forgets an earlier candidate of this thread
            // with the same record, which is not the exception reaching the
            // filter now. A published exception needs no such step: its new
            // generation already makes every stored one over.
            const bool candidate = second_fault::IsSecondFaultCandidate(
              failure == CrashPublishFailure::kFrozen, recognizedKept, seq, shm->header.crash_seq);
            NoteSecondFaultCandidate(shm, ep->ExceptionRecord, candidate ? seq : 0u);
          }
          NoteFaultRecorded(false, ep->ExceptionRecord);
          return EXCEPTION_CONTINUE_SEARCH;
        }
        if (crashLoggerThreadFault) {
          // Right after the publish and before the Crash event, so the
          // helper finds it with the record it marks.
          skydiag::EventPayload marker{};
          marker.a = code;
          marker.b = exceptionAddress;
          PushEventAlways(skydiag::EventType::kCrashOnCrashLoggerThread, marker, sizeof(marker));
        }
      }
    }
    // The record is this thread's now (ADR-0032, IsThisThreadsFaultUnrecorded).
    NoteFaultRecorded(true, ep->ExceptionRecord);

    // ADR-0022: Alt+F4 still held as the crash is recorded (a crash in the
    // frame that handles it), or the quit flag set since the pollers last
    // looked, before the Crash event. Not on a stack overflow, where the
    // little stack left is the handler's.
    if (code != EXCEPTION_STACK_OVERFLOW) {
      RecordCloseRequestAtCrash();
    }

    skydiag::EventPayload p{};
    p.a = recordedCode;
    p.b = recordedAddress;
    PushEventAlways(skydiag::EventType::kCrash, p, sizeof(p));

    if (HANDLE ev = GetCrashEvent()) {
      SetEvent(ev);
    }
    return EXCEPTION_CONTINUE_SEARCH;
  }

  if (g_crashHookMode == 1) {
    KeepUnrecordedException(shm, ep);
  }

  if (ShouldEmitFirstChanceTelemetry(ep->ExceptionRecord)) {
    const auto qpcNow = QpcNow();
    const auto addressBucket = BucketExceptionAddress(ep->ExceptionRecord->ExceptionAddress);
    const auto signature = HashFirstChanceSignature(code, addressBucket);
    if (ConsumeFirstChanceTelemetryBudget(signature, qpcNow)) {
      // VEH records only numeric telemetry. Loader/module/path lookup is
      // intentionally deferred to helper/analyzer processing outside the
      // faulting process.
      PushFirstChanceExceptionEvent(code, addressBucket, {});
    }
  }

  return EXCEPTION_CONTINUE_SEARCH;
}

LONG CALLBACK VectoredHandler(EXCEPTION_POINTERS* ep) noexcept
{
  if (IsInspectingProbeStack()) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  if (ep && ep->ExceptionRecord &&
      ep->ExceptionRecord->ExceptionCode == EXCEPTION_STACK_OVERFLOW &&
      g_stackOverflowGuardInstalled.load(std::memory_order_acquire)) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  return HandleVectoredException(ep);
}

struct CrashRecordSnapshot
{
  std::uint32_t recordThreadId;
  std::uint32_t recordCode;
  std::uint64_t recordAddress;
  std::uint32_t sequenceAfter;
  bool frozen;
};

__forceinline CrashRecordSnapshot ReadCrashRecordSnapshot(const skydiag::SharedLayout* shm) noexcept
{
  const std::uint32_t recordThreadId = shm->header.crash.faulting_tid;
  const std::uint32_t recordCode = shm->header.crash.exception_code;
  const std::uint64_t recordAddress = shm->header.crash.exception_addr;
  MemoryBarrier();
  const std::uint32_t sequenceAfter = shm->header.crash_seq;
  const bool frozen = IsCrashCaptureFrozen(shm);
  return { recordThreadId, recordCode, recordAddress, sequenceAfter, frozen };
}

// ADR-0037: stands at the front of the vectored exception chain so a late-loaded
// third-party VEH cannot exhaust the remaining overflow stack before SkyrimDiag
// records the crash and holds until the helper settles the dump.
LONG CALLBACK StackOverflowFrontGuard(EXCEPTION_POINTERS* ep) noexcept
{
  const StackOverflowGuardActiveScope activeScope{};
  if (IsInspectingProbeStack() || !ep || !ep->ExceptionRecord || ep->ExceptionRecord->ExceptionCode != EXCEPTION_STACK_OVERFLOW) {
    return EXCEPTION_CONTINUE_SEARCH;
  }

  auto* const shm = GetShared();
  const std::uint32_t seqBeforeCall = shm ? shm->header.crash_seq : 0u;
  const LONG result = HandleVectoredException(ep);
  if (!shm || !ep->ContextRecord) {
    return result;
  }

  const std::uint32_t sequenceBefore = shm->header.crash_seq;
  if (sequenceBefore == seqBeforeCall) {
    return result;
  }
  const auto snapshot = ReadCrashRecordSnapshot(shm);
  const bool wroteRecord = IsCrashRecordOfException(
    snapshot.frozen,
    sequenceBefore,
    snapshot.sequenceAfter,
    snapshot.recordThreadId,
    snapshot.recordCode,
    snapshot.recordAddress,
    GetCurrentThreadId(),
    ep->ExceptionRecord->ExceptionCode,
    reinterpret_cast<std::uint64_t>(ep->ExceptionRecord->ExceptionAddress));
  if (!wroteRecord) {
    return result;
  }

  const std::uint32_t holdMs =
    ComputeStackOverflowGuardHoldMs(g_unhandledCrashHoldMs.load(std::memory_order_relaxed));
  const wchar_t* const settledName = GetDumpSettledEventName();
  if (holdMs != 0u && settledName && settledName[0] != L'\0') {
    if (const HANDLE settled = OpenEventW(SYNCHRONIZE, FALSE, settledName)) {
      WaitForSingleObject(settled, holdMs);
      CloseHandle(settled);
    }
  }
  return result;
}

StackOverflowGuardMoveResult MoveStackOverflowGuardToFrontImpl(bool ignoreActiveCount) noexcept
{
  if (!g_stackOverflowGuardInstalled.load(std::memory_order_acquire)) {
    return StackOverflowGuardMoveResult::kNotInstalled;
  }
  try {
    std::lock_guard<std::mutex> lock(g_stackOverflowGuardMutex);
    PVOID oldHandle = g_stackOverflowGuardHandle;
    if (!oldHandle) {
      return StackOverflowGuardMoveResult::kNotInstalled;
    }
    if (!ignoreActiveCount) {
      // Another thread may be transiently passing through the guard on a
      // non-stack-overflow exception; yield briefly before skipping.
      constexpr int kMaxActiveWaitRetries = 8;
      for (int attempt = 0;
           attempt < kMaxActiveWaitRetries && g_stackOverflowGuardActiveCount.load(std::memory_order_acquire) != 0u;
           ++attempt) {
        SwitchToThread();
      }
      if (g_stackOverflowGuardActiveCount.load(std::memory_order_acquire) != 0u) {
        return StackOverflowGuardMoveResult::kSkippedBusy;
      }
    }
    PVOID newHandle = AddVectoredExceptionHandler(/*First=*/1, StackOverflowFrontGuard);
    if (!newHandle) {
      return StackOverflowGuardMoveResult::kFailed;
    }
    g_stackOverflowGuardHandle = newHandle;
    RemoveVectoredExceptionHandler(oldHandle);
    return StackOverflowGuardMoveResult::kMoved;
  } catch (...) {
    return StackOverflowGuardMoveResult::kFailed;
  }
}

// ADR-0032: tells the helper that the recorded crash was not handled, and
// holds this thread until the helper has written its dump (or the cap).
// Nothing here allocates: two kernel calls on handles and a name made at init.
// Returns whether the helper was told.
bool SignalUnhandledAndHold(const skydiag::SharedLayout* shm, const EXCEPTION_RECORD* record) noexcept
{
  const std::uint32_t sequenceBefore = shm->header.crash_seq;
  const auto snapshot = ReadCrashRecordSnapshot(shm);
  const bool matchesProbeRecord =
    record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
    (record->ExceptionFlags & crashlogger_dump_fault::kSoftwareOrigin) == 0 ||
    IsThisThreadsPublishedFault(record, sequenceBefore);
  const bool matchedFrozen = matchesProbeRecord && IsCrashRecordOfException(
    snapshot.frozen,
    sequenceBefore,
    snapshot.sequenceAfter,
    snapshot.recordThreadId,
    snapshot.recordCode,
    snapshot.recordAddress,
    GetCurrentThreadId(),
    record->ExceptionCode,
    reinterpret_cast<std::uint64_t>(record->ExceptionAddress));
  // If the helper already released and thawed this exact published exception
  // (e.g. during a Crash Logger thread-dump window) before it reached the
  // top-level filter, still signal unhandledEvent without waiting on settled
  // so the helper can report the released crash.
  const bool matchedReleased = !matchedFrozen && !snapshot.frozen &&
    IsThisThreadsPublishedFault(record, sequenceBefore) &&
    IsCrashRecordOfException(
      /*incidentClaimed=*/true,
      sequenceBefore,
      snapshot.sequenceAfter,
      snapshot.recordThreadId,
      snapshot.recordCode,
      snapshot.recordAddress,
      GetCurrentThreadId(),
      record->ExceptionCode,
      reinterpret_cast<std::uint64_t>(record->ExceptionAddress));
  if (!matchedFrozen && !matchedReleased) {
    return false;
  }

  const HANDLE unhandled = GetUnhandledEvent();
  if (!unhandled) {
    return false;
  }
  // The helper creates this event, so it cannot be opened when there is no
  // helper, the helper died, or it is one that does not know the signal: then
  // nobody would end the wait.
  const std::uint32_t holdMs = g_unhandledCrashHoldMs.load(std::memory_order_relaxed);
  const wchar_t* const settledName = GetDumpSettledEventName();
  const HANDLE settled =
    (matchedFrozen && holdMs != 0u && settledName[0] != L'\0')
      ? OpenEventW(SYNCHRONIZE, FALSE, settledName)
      : nullptr;
  if (matchedReleased && (IsCrashCaptureFrozen(shm) || shm->header.crash_seq != sequenceBefore)) {
    return false;
  }
  SetEvent(unhandled);
  if (settled) {
    // MiniDumpWriteDump suspends this thread with the rest of the game, so
    // once the dump has started the cap cannot end the wait early.
    WaitForSingleObject(settled, holdMs);
    CloseHandle(settled);
  }
  return true;
}

// ADR-0036: posts this fatal exception as A's B and holds the thread until the
// helper settles it or the hold runs out. entryQpc is when the thread reached
// the filter, before the filter's own slot wait: B's time and the start of its
// hold. Returns the generation posted for, 0 when none.
std::uint32_t PublishSecondFaultAndHold(
  const skydiag::SharedLayout* shm, const EXCEPTION_POINTERS* ep, DWORD tid, std::uint64_t entryQpc) noexcept
{
  const auto* record = ep->ExceptionRecord;
  if (record->ExceptionCode == EXCEPTION_STACK_OVERFLOW || !IsFatalExceptionCode(record->ExceptionCode) ||
      !g_crashLoggerLookupsFinal.load(std::memory_order_acquire)) {
    return 0;
  }

  const auto address = reinterpret_cast<std::uintptr_t>(record->ExceptionAddress);
  if (IsInCrashLoggerModule(address, g_crashLoggerRange.Load(), g_crashLoggerSseRange.Load())) {
    return 0;
  }
  const auto seq = g_secondFaultCandidates.Take(tid, record);
  if (seq == 0 || !OwnsSecondFaultGeneration(shm, seq)) {
    return 0;
  }

  auto* const slot = GetSecondFaultSlot();
  const HANDLE posted = GetSecondFaultPostedEvent();
  if (!slot || !posted) {
    return 0;
  }
  const HANDLE settled = OpenEventW(SYNCHRONIZE, FALSE, GetSecondFaultSettledEventName());
  if (!settled) {
    return 0;
  }

  const auto claim = second_fault::ClaimSlot(*slot, seq, [shm, seq]() noexcept {
    return OwnsSecondFaultGeneration(shm, seq);
  });
  if (claim != second_fault::SlotClaim::kClaimed) {
    if (claim == second_fault::SlotClaim::kGenerationEnded) {
      // The helper let A go between the first check and the claim: it
      // empties the settled slot, which carries no exception.
      SetEvent(posted);
    }
    CloseHandle(settled);
    return 0;
  }

  const auto holdMs = g_unhandledCrashHoldMs.load(std::memory_order_relaxed);
  const auto freq = shm->header.qpc_freq;
  const auto holdUntil = entryQpc + (freq * holdMs) / 1000u;
  slot->tid = tid;
  slot->code = record->ExceptionCode;
  slot->address = address;
  slot->qpc = entryQpc;
  slot->hold_until_qpc = holdUntil;
  std::memcpy(&slot->exception_record, record, sizeof(EXCEPTION_RECORD));
  std::memcpy(&slot->context, ep->ContextRecord, sizeof(CONTEXT));
  InterlockedExchange(&slot->state, second_fault::kPosted);
  SetEvent(posted);

  // The settled event is auto-reset and shared by every B of the session, so
  // the slot itself says when this B is settled: looked at after each slice.
  while (holdMs != 0 && freq != 0) {
    if (second_fault::ReadState(*slot) != second_fault::kPosted || second_fault::ReadOwner(*slot) != seq) {
      break;
    }
    const auto now = QpcNow();
    if (now >= holdUntil) {
      break;
    }
    const auto remainingMs = ((holdUntil - now) * 1000u + freq - 1) / freq;
    const auto sliceMs = static_cast<DWORD>((std::min)(remainingMs, std::uint64_t{second_fault::kHoldSliceMs}));
    const DWORD wait = WaitForSingleObject(settled, sliceMs);
    if (wait != WAIT_OBJECT_0 && wait != WAIT_TIMEOUT) {
      break;
    }
  }
  CloseHandle(settled);
  return seq;
}

// Top-level filter, chained in front of the previous one. Windows calls it
// only for an exception that no frame handler took, right before the process
// ends. In fatal-only mode the vectored handler skips C++ throws, breakpoints
// and other non-fatal codes because they are usually handled; when one gets
// here it was not, so this records it. Without CrashLogger faulting on the
// same thread (TryPublishKeptExceptionForCrashLoggerFault), nothing recorded
// it: the CRT's filter calls terminate() and the process ends by __fastfail.
LONG WINAPI UnhandledExceptionFilterHook(EXCEPTION_POINTERS* ep) noexcept
{
  // ADR-0032: a filter under ours may call the top-level filter again. Record
  // and report once per thread; a call from inside the filter only goes on
  // down the chain (SelectFilterUnderOurs).
  // ADR-0036: B's time is when it got here, before any wait for a slot below.
  const auto entryQpc = QpcNow();
  const DWORD tid = GetCurrentThreadId();
  std::size_t slot = kTopLevelFilterThreadSlotCount;
  auto entry = TopLevelFilterEntry::kNoSlot;
  for (;;) {
    std::uint32_t slotThreadIds[kTopLevelFilterThreadSlotCount]{};
    for (std::size_t i = 0; i < kTopLevelFilterThreadSlotCount; ++i) {
      slotThreadIds[i] = g_topLevelFilterThreads[i].load(std::memory_order_relaxed);
    }
    entry = ClassifyTopLevelFilterEntry(slotThreadIds, kTopLevelFilterThreadSlotCount, tid, &slot);
    if (entry == TopLevelFilterEntry::kReentered) {
      break;
    }
    if (entry == TopLevelFilterEntry::kEntered) {
      std::uint32_t expected = 0u;
      if (g_topLevelFilterThreads[slot].compare_exchange_strong(expected, tid, std::memory_order_acq_rel)) {
        break;
      }
      // Another crashing thread took the slot between the read and here.
      continue;
    }
    // kNoSlot: that many threads are in the filter already and the process is
    // ending. Wait for a slot rather than run without the guard.
    Sleep(kTopLevelFilterSlotWaitMs);
  }

  const auto lastDisplaced =
    reinterpret_cast<std::uintptr_t>(g_previousUnhandledExceptionFilter.load(std::memory_order_acquire));
  const auto presentAtInstall =
    reinterpret_cast<std::uintptr_t>(g_installTimeUnhandledExceptionFilter.load(std::memory_order_acquire));
  if (entry == TopLevelFilterEntry::kReentered) {
    const std::uint32_t depth = ++g_topLevelFilterDepth[slot];
    const auto under = reinterpret_cast<LPTOP_LEVEL_EXCEPTION_FILTER>(
      SelectFilterUnderOurs(lastDisplaced, presentAtInstall, depth));
    const LONG reenteredResult = under ? under(ep) : EXCEPTION_CONTINUE_SEARCH;
    --g_topLevelFilterDepth[slot];
    return reenteredResult;
  }
  g_topLevelFilterDepth[slot] = 0u;

  bool unhandledSignaled = false;
  std::uint32_t secondFaultSeq = 0;
  auto* shm = GetShared();
  if (shm && ep && ep->ExceptionRecord && ep->ContextRecord && g_crashHookMode == 1) {
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    const bool skippedSoftwareFault = crashlogger_dump_fault::IsProbeCode(code, ep->ExceptionRecord->ExceptionFlags) &&
      g_skippedCrashLoggerFaults.Take(tid, ep->ExceptionRecord) != 0u;
    const bool unrecorded = IsThisThreadsFaultUnrecorded(ep->ExceptionRecord);
    const bool skippedHardwareFault = unrecorded && IsHardwareAccessViolationInCrashLogger(ep);
    const bool escapedCrashLoggerFault = skippedSoftwareFault || skippedHardwareFault;
    const bool publishedHere = (!ShouldRecordException(code) || escapedCrashLoggerFault) &&
      TryPublishCrashRecord(shm, ep, code);
    if (publishedHere) {
      if (!skippedSoftwareFault) {
        NoteFaultRecorded(true, ep->ExceptionRecord);
      }
      SignalPublishedCrash(code, reinterpret_cast<std::uint64_t>(ep->ExceptionRecord->ExceptionAddress));
    }
    // An escaped probe may signal only the crash it just published. On
    // failure Frozen can belong to a different occurrence of the same fault.
    const bool maySignal = escapedCrashLoggerFault ? publishedHere : !(ShouldRecordException(code) && unrecorded);
    if (code != EXCEPTION_STACK_OVERFLOW && maySignal) {
      unhandledSignaled = SignalUnhandledAndHold(shm, ep->ExceptionRecord);
    }
    if (!escapedCrashLoggerFault) {
      secondFaultSeq = PublishSecondFaultAndHold(shm, ep, tid, entryQpc);
    }
  }
  const auto previous =
    reinterpret_cast<LPTOP_LEVEL_EXCEPTION_FILTER>(SelectFilterUnderOurs(lastDisplaced, presentAtInstall, 0u));
  const LONG result = previous ? previous(ep) : EXCEPTION_CONTINUE_SEARCH;
  if (unhandledSignaled && result == EXCEPTION_CONTINUE_EXECUTION) {
    // A filter under ours makes the thread run on: the exception was dealt
    // with after all, so the helper must not go on reading it as a crash in
    // progress (its late recovery waits while the signal is set).
    if (const HANDLE unhandled = GetUnhandledEvent()) {
      ResetEvent(unhandled);
    }
  }
  if (secondFaultSeq != 0 && result == EXCEPTION_CONTINUE_EXECUTION) {
    if (auto* secondFault = GetSecondFaultSlot()) {
      second_fault::MarkResumed(*secondFault, secondFaultSeq);
    }
  }
  g_topLevelFilterThreads[slot].store(0u, std::memory_order_release);
  return result;
}

// ADR-0032: last in the vectored chain, so it runs after any handler that
// sets the top-level filter while an exception is dispatched (CrashLogger
// does, on every exception). Puts ours back and remembers the one it
// displaced. It never consumes the exception and touches nothing else.
//
// Only for the codes recorded at first chance, the ones the filter can report
// as unhandled. SetUnhandledExceptionFilter queries the filter's memory three
// times (NtQueryVirtualMemory, about 3 microseconds in all), and a mod may
// throw and catch C++ exceptions thousands of times a second; for those and
// for breakpoints the filter slot is left as it was, and so is the way they
// are recorded when unhandled (the kept exception, ADR-0017).
//
// Not on a stack overflow: that call needs about 0.75 KB of the little stack
// left. Such a crash keeps the filter and the dump-first capture it had.
LONG CALLBACK ReclaimTopLevelFilterHandler(EXCEPTION_POINTERS* ep) noexcept
{
  if (IsInspectingProbeStack() || !ep || !ep->ExceptionRecord) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  const DWORD code = ep->ExceptionRecord->ExceptionCode;
  if (!ShouldRecordException(code) || code == EXCEPTION_STACK_OVERFLOW) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  const auto displaced = SetUnhandledExceptionFilter(UnhandledExceptionFilterHook);
  if (displaced != UnhandledExceptionFilterHook) {
    g_previousUnhandledExceptionFilter.store(displaced, std::memory_order_release);
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

std::uintptr_t ReclaimTopLevelFilter() noexcept
{
  if (!g_topLevelFilterInstalled.load(std::memory_order_acquire)) {
    return 0u;
  }
  const auto displaced = SetUnhandledExceptionFilter(UnhandledExceptionFilterHook);
  if (displaced == UnhandledExceptionFilterHook) {
    return 0u;
  }
  g_previousUnhandledExceptionFilter.store(displaced, std::memory_order_release);
  return reinterpret_cast<std::uintptr_t>(displaced);
}

bool IsCrashLoggerCodeAddress(std::uintptr_t address) noexcept
{
  RefreshCrashLoggerModuleRanges();
  return IsInCrashLoggerModule(address, g_crashLoggerRange.Load(), g_crashLoggerSseRange.Load());
}

namespace {

// abort() raises SIGABRT before it ends the process. A throw that leaves a
// noexcept function, or one caught only to call terminate(), never reaches the
// top-level filter: terminate() and abort() run right after it is thrown.
// Record this thread's kept throw then, if it is that recent.
void __cdecl AbortSignalHandler(int signalNumber) noexcept
{
  if (auto* shm = GetShared(); shm && g_crashHookMode == 1) {
    const std::uint64_t qpcFreq = QpcFreqOrDefault(shm);
    // Arithmetic only: this runs as a signal handler.
    const std::uint64_t maxAgeQpc = kAbortKeptExceptionMaxAgeMs * qpcFreq / 1000u;
    DWORD code = 0;
    std::uint64_t address = 0;
    if (TryPublishThreadKeptException(
          shm,
          [&](const KeptException& kept, DWORD keptTid) noexcept {
            return keptTid == GetCurrentThreadId() &&
                   IsKeptExceptionCurrent(kept.qpc.load(std::memory_order_relaxed), maxAgeQpc);
          },
          &code,
          &address)) {
      SignalPublishedCrash(code, address);
    }
  }
  const auto previous = g_previousAbortSignalHandler.load(std::memory_order_acquire);
  if (previous != SIG_DFL && previous != SIG_IGN && previous != SIG_ERR) {
    previous(signalNumber);
  }
}

}  // namespace

void RefreshCrashLoggerModuleRanges() noexcept
{
  // Safe context only. GetModuleHandleW takes the loader lock, so this must
  // never run from VectoredHandler.
  g_crashLoggerRange.PublishOnce(QueryLoadedModuleRange(L"CrashLogger.dll"));
  g_crashLoggerSseRange.PublishOnce(QueryLoadedModuleRange(L"CrashLoggerSSE.dll"));
  if (g_crashLoggerRange.IsPublished() || g_crashLoggerSseRange.IsPublished()) {
    for (std::size_t i = 0; i < std::size(kExceptionRuntimeModules); ++i) {
      if (!g_exceptionRuntimeRanges[i].IsPublished()) {
        g_exceptionRuntimeRanges[i].PublishOnce(QueryLoadedModuleRange(kExceptionRuntimeModules[i]));
      }
    }
    if (!g_raiseExceptionRange.IsPublished()) {
      const auto kernelBase = GetModuleHandleW(L"KernelBase.dll");
      const auto raise = kernelBase
        ? reinterpret_cast<std::uintptr_t>(GetProcAddress(kernelBase, "RaiseException")) : 0u;
      DWORD64 base = 0;
      if (CrashHandlerModuleRangeContains(g_exceptionRuntimeRanges[0].Load(), raise)) {
        if (const auto* entry = RtlLookupFunctionEntry(raise, &base, nullptr)) {
          g_raiseExceptionRange.PublishOnce({ base + entry->BeginAddress, base + entry->EndAddress });
        }
      }
    }
  }
}

void NoteCrashLoggerModuleRangesFinal() noexcept
{
  // ADR-0036: B is recorded only outside a known Crash Logger image, so only
  // once both names were looked up with every SKSE plugin loaded. A range
  // known from the install-time lookup alone could leave the other name's
  // image, loaded later, outside every known range.
  const auto publishedOrAbsent = [](PublishOnceModuleRange& range, const wchar_t* name) {
    bool absent = false;
    range.PublishOnce(QueryLoadedModuleRange(name, &absent));
    return range.IsPublished() || absent;
  };
  const bool standard = publishedOrAbsent(g_crashLoggerRange, L"CrashLogger.dll");
  const bool sse = publishedOrAbsent(g_crashLoggerSseRange, L"CrashLoggerSSE.dll");
  g_crashLoggerLookupsFinal.store(standard && sse, std::memory_order_release);
}

void SetUnhandledCrashHoldMs(std::uint32_t holdMs) noexcept
{
  g_unhandledCrashHoldMs.store((std::min)(holdMs, kMaxUnhandledCrashHoldMs), std::memory_order_relaxed);
}

bool IsUnhandledHoldConfigured(std::uint32_t crashHookMode, std::uint32_t heartbeatIntervalMs) noexcept
{
  return crashHookMode == 1 && heartbeatIntervalMs <= kMaxRecoveryFirstHeartbeatIntervalMs &&
    g_unhandledCrashHoldMs.load(std::memory_order_relaxed) >= kMinUnhandledHoldForRecoveryFirstMs;
}

bool MoveReclaimTopLevelFilterToEnd() noexcept
{
  if (!g_topLevelFilterInstalled.load(std::memory_order_acquire)) {
    return false;
  }
  if (g_pendingReclaimRemoval) {
    if (!RemoveVectoredExceptionHandler(g_pendingReclaimRemoval)) {
      SetUnhandledHoldReady(false);
      return false;
    }
    g_pendingReclaimRemoval = nullptr;
  }
  PVOID next = AddVectoredExceptionHandler(/*First=*/0, ReclaimTopLevelFilterHandler);
  if (!next || (g_reclaimHandler && !RemoveVectoredExceptionHandler(g_reclaimHandler))) {
    SetUnhandledHoldReady(false);
    if (next && !RemoveVectoredExceptionHandler(next)) {
      g_pendingReclaimRemoval = next;
    }
    return false;
  }
  g_reclaimHandler = next;
  SetUnhandledHoldReady(g_crashLoggerLookupsFinal.load(std::memory_order_acquire));
  return true;
}

StackOverflowGuardMoveResult MoveStackOverflowGuardToFront() noexcept
{
  return MoveStackOverflowGuardToFrontImpl(/*ignoreActiveCount=*/false);
}

bool IsStackOverflowGuardInstalled() noexcept
{
  return g_stackOverflowGuardInstalled.load(std::memory_order_acquire);
}

StackOverflowGuardMoveResult MoveStackOverflowGuardToFrontIgnoringActiveCountForTest() noexcept
{
  return MoveStackOverflowGuardToFrontImpl(/*ignoreActiveCount=*/true);
}

void* AddDuplicateStackOverflowGuardRegistrationForTest() noexcept
{
  if (!g_stackOverflowGuardInstalled.load(std::memory_order_acquire)) {
    return nullptr;
  }
  return AddVectoredExceptionHandler(/*First=*/1, StackOverflowFrontGuard);
}

bool InstallCrashHandler(std::uint32_t crashHookMode)
{
  g_crashHookMode = crashHookMode;
  // CrashLogger may not be resident yet; the SKSE lifecycle refreshes these
  // ranges again once the remaining plugins have loaded.
  RefreshCrashLoggerModuleRanges();

  // CommonLib targets Windows 7. Resolve the optional Windows 8 export
  // before registering the VEH, while the loader may safely be queried.
  if (const auto kernel32 = GetModuleHandleW(L"kernel32.dll")) {
    const auto getStackLimits = reinterpret_cast<GetCurrentThreadStackLimitsFn>(
      GetProcAddress(kernel32, "GetCurrentThreadStackLimits"));
    g_getCurrentThreadStackLimits.store(getStackLimits, std::memory_order_release);
  }

  // First=1 to run early, but we never consume the exception.
  PVOID h = AddVectoredExceptionHandler(/*First=*/1, VectoredHandler);

  // ADR-0037: register the stack-overflow front guard after VectoredHandler
  // with First=1 so it always runs ahead of VectoredHandler.
  if (h != nullptr && (crashHookMode == 1 || crashHookMode == 2)) {
    try {
      std::lock_guard<std::mutex> lock(g_stackOverflowGuardMutex);
      if (!g_stackOverflowGuardHandle) {
        if (PVOID guard = AddVectoredExceptionHandler(/*First=*/1, StackOverflowFrontGuard)) {
          g_stackOverflowGuardHandle = guard;
          g_stackOverflowGuardInstalled.store(true, std::memory_order_release);
        }
      }
    } catch (...) {  // NOLINT(bugprone-empty-catch): a lock failure leaves the guard out, as before ADR-0037
    }
  }

  // Fatal-only mode leaves unhandled C++ throws and breakpoints to these two;
  // mode 2 already records every exception at first chance. Each is installed
  // once and chains the handler it replaces (installing twice would chain to
  // itself).
  static std::atomic<bool> s_lastChanceHandlersInstalled{ false };
  if (h != nullptr && crashHookMode == 1 && !s_lastChanceHandlersInstalled.exchange(true)) {
    const auto presentAtInstall = SetUnhandledExceptionFilter(UnhandledExceptionFilterHook);
    g_installTimeUnhandledExceptionFilter.store(presentAtInstall, std::memory_order_release);
    g_previousUnhandledExceptionFilter.store(presentAtInstall, std::memory_order_release);
    g_topLevelFilterInstalled.store(true, std::memory_order_release);
    // Failing to add it leaves the filter as it was before ADR-0032.
    g_reclaimHandler = AddVectoredExceptionHandler(/*First=*/0, ReclaimTopLevelFilterHandler);
    const AbortSignalHandlerFn previousAbort = std::signal(SIGABRT, AbortSignalHandler);
    g_previousAbortSignalHandler.store(previousAbort == SIG_ERR ? nullptr : previousAbort, std::memory_order_release);
  }
  return h != nullptr;
}

}  // namespace skydiag::plugin
