#pragma once

#include <cstddef>
#include <cstdint>

#include "SkyrimDiagCloseRequest.h"
#include "SkyrimDiagCrashCodes.h"

namespace skydiag::plugin {

struct CrashHandlerModuleRange
{
  std::uintptr_t begin = 0;
  std::uintptr_t end = 0;
};

constexpr bool CrashHandlerModuleRangeContains(
  CrashHandlerModuleRange range,
  std::uintptr_t address) noexcept
{
  return range.begin != 0u && range.end > range.begin &&
         address >= range.begin && address < range.end;
}

constexpr bool IsInCrashLoggerModule(
  std::uintptr_t address,
  CrashHandlerModuleRange crashLoggerRange,
  CrashHandlerModuleRange crashLoggerSseRange) noexcept
{
  return CrashHandlerModuleRangeContains(crashLoggerRange, address) ||
         CrashHandlerModuleRangeContains(crashLoggerSseRange, address);
}

// In fatal-only mode an assert/abort breakpoint and a C++ throw are not
// recorded, because they are usually handled. When one is not handled,
// CrashLogger reports it, and while doing so it raises access violations of its
// own that it catches internally. Those probes are fatal codes, so without this
// the first thing recorded for the crash would be CrashLogger's probe.
//
// The handler therefore keeps the latest such exception, tagged with its
// thread, and records it instead when CrashLogger faults on that thread before
// anything else has been recorded.
inline constexpr std::uint32_t kCrashHandlerBreakpointCode = skydiag::kStatusBreakpoint;
inline constexpr std::uint32_t kCrashHandlerCppExceptionCode = skydiag::kStatusCppException;

// throwImageBase is ExceptionInformation[3] of a C++ exception: the image that
// threw it. CrashLogger's own throws while writing its report are not the crash.
constexpr bool ShouldKeepUnrecordedException(
  std::uint32_t code,
  std::uint32_t numberParameters,
  std::uintptr_t throwImageBase,
  CrashHandlerModuleRange crashLoggerRange,
  CrashHandlerModuleRange crashLoggerSseRange) noexcept
{
  if (code == kCrashHandlerBreakpointCode) {
    return true;
  }
  if (code == kCrashHandlerCppExceptionCode) {
    return !(numberParameters >= 4u &&
             IsInCrashLoggerModule(throwImageBase, crashLoggerRange, crashLoggerSseRange));
  }
  return false;
}

// A breakpoint is the more specific signal (assert/abort), so a C++ throw
// inside its dispatch, while it is being reported, does not displace it. Once
// it was handled, a later throw is the newer event. That also covers a
// breakpoint left by an ended thread whose id a new thread got.
constexpr bool ShouldReplaceKeptException(
  bool haveKept,
  bool keptOnSameThread,
  bool keptIsRecent,
  bool keptStillDispatched,
  std::uint32_t keptCode,
  std::uint32_t newCode) noexcept
{
  if (!haveKept || !keptOnSameThread || !keptIsRecent || !keptStillDispatched) {
    return true;
  }
  return !(keptCode == kCrashHandlerBreakpointCode && newCode != kCrashHandlerBreakpointCode);
}

// Kept exceptions live in one slot per recently throwing thread. With a
// single slot, a caught throw on another thread (an audio or Papyrus worker)
// replaced the unhandled one CrashLogger was still reporting, and the crash
// was then ignored (review #5).
inline constexpr std::size_t kKeptExceptionSlotCount = 8;

struct KeptExceptionSlotView
{
  std::uint32_t tid = 0;
  std::uint64_t qpc = 0;
};

constexpr bool IsKeptExceptionSlotRecent(
  std::uint64_t keptQpc,
  std::uint64_t nowQpc,
  std::uint64_t maxAgeQpc) noexcept
{
  return skydiag::IsRecentTimestamp(keptQpc, nowQpc, maxAgeQpc);
}

// The slot a thread keeps its exception in: its own, else an empty or stale
// one, else the oldest.
constexpr std::size_t SelectKeptExceptionSlot(
  const KeptExceptionSlotView* slots,
  std::size_t count,
  std::uint32_t tid,
  std::uint64_t nowQpc,
  std::uint64_t maxAgeQpc) noexcept
{
  for (std::size_t i = 0; i < count; ++i) {
    if (slots[i].tid == tid) {
      return i;
    }
  }
  for (std::size_t i = 0; i < count; ++i) {
    if (slots[i].tid == 0u || !IsKeptExceptionSlotRecent(slots[i].qpc, nowQpc, maxAgeQpc)) {
      return i;
    }
  }
  std::size_t oldest = 0;
  for (std::size_t i = 1; i < count; ++i) {
    if (slots[i].qpc < slots[oldest].qpc) {
      oldest = i;
    }
  }
  return oldest;
}

// What to do with a fatal-code exception raised inside CrashLogger.
//
// CrashLogger catches the access violations its memory probes raise, both
// while it reports a crash and while it writes a thread dump on its hotkey
// (Ctrl+Shift+F12 by default in CrashLogger 1.25, also SkyrimDiag's manual
// capture hotkey up to v0.2.68-rc3). At first chance, record the exception
// it is reporting when one was kept on that thread. Otherwise defer its
// hardware access violation until the top-level filter can tell it escaped.
enum class CrashLoggerFaultAction
{
  kNotInCrashLogger,
  kRecordKeptException,
  kIgnore,
};

constexpr CrashLoggerFaultAction ClassifyCrashLoggerFault(
  bool crashAlreadyFrozen,
  std::uintptr_t exceptionAddress,
  CrashHandlerModuleRange crashLoggerRange,
  CrashHandlerModuleRange crashLoggerSseRange,
  bool haveKept,
  bool keptOnSameThread,
  bool keptIsRecent) noexcept
{
  if (!IsInCrashLoggerModule(exceptionAddress, crashLoggerRange, crashLoggerSseRange)) {
    return CrashLoggerFaultAction::kNotInCrashLogger;
  }
  if (!crashAlreadyFrozen && haveKept && keptOnSameThread && keptIsRecent) {
    return CrashLoggerFaultAction::kRecordKeptException;
  }
  return CrashLoggerFaultAction::kIgnore;
}

// Leave the normal overflow reserve intact, including the guard page.
// Allow extra room when the host keeps a larger exception stack back.
constexpr bool HasRoomForCrashLoggerProbe(
  std::uintptr_t stackPointer, std::uintptr_t reservedLow, std::uint32_t guaranteedBytes) noexcept
{
  constexpr std::uintptr_t kDefaultReserve = std::uintptr_t{17} * 1024u;
  constexpr std::uintptr_t kInspectionReserve = std::uintptr_t{8} * 1024u;
  const auto extendedReserve = static_cast<std::uintptr_t>(guaranteedBytes) + kInspectionReserve;
  const auto reserve = extendedReserve > kDefaultReserve ? extendedReserve : kDefaultReserve;
  return reservedLow != 0 && stackPointer >= reservedLow && stackPointer - reservedLow >= reserve;
}

constexpr bool IsProbeStackInspectionOwner(
  std::uint32_t slotTid, std::uintptr_t slotBase, std::uint32_t tid, std::uintptr_t stackBase) noexcept
{
  return slotTid == tid && slotBase == stackBase;
}

// While CrashLogger reports a kept exception, its report can also fault
// outside its own image, in game or runtime code it calls (a stale form's
// name, for example). That fault is nested in the dispatch of the kept
// exception: on the same thread, below the CONTEXT the dispatcher keeps for
// the kept exception (still unchanged there), with CrashLogger's frames
// between the two. The handler scans that part of the stack for a CrashLogger
// address and, if one is there, records the kept exception instead of the
// fault. Any other fault is recorded as before; the scan never makes a fault
// ignored.
struct CrashLoggerStackScanWindow
{
  std::uintptr_t begin = 0;
  std::uintptr_t end = 0;
};

// The pointer-aligned stack range to scan: from the fault's stack pointer up
// to the kept exception's dispatch CONTEXT, at most maxBytes, and only inside
// this thread's stack [stackLow, stackHigh). Empty when the fault is not
// nested below that CONTEXT on that stack.
constexpr CrashLoggerStackScanWindow SelectCrashLoggerStackScanWindow(
  std::uintptr_t faultSp,
  std::uintptr_t keptContextAddress,
  std::uintptr_t stackLow,
  std::uintptr_t stackHigh,
  std::uintptr_t maxBytes) noexcept
{
  constexpr std::uintptr_t kAlign = sizeof(std::uintptr_t);
  if (stackLow >= stackHigh || faultSp < stackLow || keptContextAddress > stackHigh ||
      faultSp >= keptContextAddress) {
    return {};
  }
  const std::uintptr_t begin = (faultSp + (kAlign - 1u)) & ~(kAlign - 1u);
  std::uintptr_t end = keptContextAddress & ~(kAlign - 1u);
  if (begin >= end) {
    return {};
  }
  if (end - begin > maxBytes) {
    end = begin + (maxBytes & ~(kAlign - 1u));
  }
  return { begin, end };
}

// ADR-0045. Crash Logger's own threads (the one that writes its automatic
// freeze dump, its worker pool) run Crash Logger code in their outermost
// frames, near the stack base: in field dumps within 0xA88 bytes of it, while
// no game thread had a Crash Logger address that close. A thread whose live
// call chain, unwound from an exception, returns into Crash Logger code in a
// frame there is taken for one of Crash Logger's. Only frames outer than the
// exception count: Crash Logger's handler frames run inside it on whatever
// thread faulted. Unwinding, not a scan of the stack's words, so a Crash
// Logger return address left behind by an earlier call does not count.
inline constexpr std::uintptr_t kCrashLoggerThreadOuterScanBytes = 0x1000u;
inline constexpr unsigned kCrashLoggerThreadMaxFrames = 256u;

// Whether a caller frame with stack pointer frameSp counts: outer than fromSp,
// on the stack, and within maxBytes of its base.
constexpr bool IsCrashLoggerThreadOuterFrame(
  std::uintptr_t frameSp,
  std::uintptr_t fromSp,
  std::uintptr_t stackBase,
  std::uintptr_t maxBytes) noexcept
{
  return frameSp > fromSp && frameSp < stackBase && stackBase - frameSp <= maxBytes;
}

// Protocol v4 preserves the first selected exception for one incident.
//
// kState_Frozen is the cross-process incident ownership/ACK bit. A fatal writer
// must CAS-claim it before changing crash_seq or CrashInfo. Later writers lose
// that same atomic claim and cannot overwrite the first committed record. If
// the helper proves the record was recovered or cannot retain its dump, its
// atomic clear of kState_Frozen acknowledges the old generation and rearms the
// slot for the next incident. crash_seq remains the CrashInfo seqlock and
// generation used for stable helper snapshots.

// CrashHookMode:
//   0 = Off
//   1 = Fatal exceptions only (recommended; avoids many false positives)
//   2 = All exceptions (can false-trigger on handled exceptions)
//
// ADR-0032: whether the crash record in shared memory is the record of the
// exception that just reached the top-level filter. Only then may that filter
// tell the helper "this one was not handled": the incident slot may still be
// held by an earlier exception the helper is checking (ADR-0017), and saying
// it about that one would be wrong. sequenceBefore and sequenceAfter are
// crash_seq read before and after the record's fields; an odd or changed
// value means the record was being written.
constexpr bool IsCrashRecordOfException(
  bool incidentClaimed,
  std::uint32_t sequenceBefore,
  std::uint32_t sequenceAfter,
  std::uint32_t recordThreadId,
  std::uint32_t recordCode,
  std::uint64_t recordAddress,
  std::uint32_t threadId,
  std::uint32_t code,
  std::uint64_t address) noexcept
{
  return incidentClaimed && sequenceBefore != 0u && (sequenceBefore & 1u) == 0u &&
         sequenceBefore == sequenceAfter && recordThreadId == threadId && recordCode == code &&
         recordAddress == address;
}

// ADR-0032: the threads that are inside the top-level filter now, so a filter
// under ours that calls ours again is not answered a second time. A fixed
// array instead of thread-local storage, which may have to be allocated on the
// crashing thread. 0 marks a free slot.
inline constexpr std::size_t kTopLevelFilterThreadSlotCount = 8;

enum class TopLevelFilterEntry
{
  // First time on this thread: slot taken, leave it on the way out.
  kEntered,
  // This thread is already inside the filter.
  kReentered,
  // Every slot is taken by another thread. The filter waits for one: without
  // a slot it could not tell a filter under ours calling it again, and two
  // filters that call each other would never end.
  kNoSlot,
};

// What entering does given the slots' current owners; `slotOut` is the slot to
// take for kEntered and the thread's own slot for kReentered.
constexpr TopLevelFilterEntry ClassifyTopLevelFilterEntry(
  const std::uint32_t* slotThreadIds,
  std::size_t slotCount,
  std::uint32_t threadId,
  std::size_t* slotOut) noexcept
{
  std::size_t freeSlot = slotCount;
  for (std::size_t i = 0; i < slotCount; ++i) {
    if (slotThreadIds[i] == threadId) {
      *slotOut = i;
      return TopLevelFilterEntry::kReentered;
    }
    if (slotThreadIds[i] == 0u && freeSlot == slotCount) {
      freeSlot = i;
    }
  }
  if (freeSlot == slotCount) {
    return TopLevelFilterEntry::kNoSlot;
  }
  *slotOut = freeSlot;
  return TopLevelFilterEntry::kEntered;
}

// ADR-0032: the filter the plugin's top-level filter calls when it is done.
// `depth` is how many times the filter is already running on this thread.
//
// The plugin takes the filter slot back from whatever took it, and that filter
// becomes the one under ours (`lastDisplaced`). One that had kept ours as its
// own previous filter calls ours again when it is done; the chain then goes on
// with the filter that was there when the plugin loaded (`presentAtInstall`),
// which is what that call reached before the slot was taken back. A further
// call ends the chain. 0: no filter to call.
constexpr std::uintptr_t SelectFilterUnderOurs(
  std::uintptr_t lastDisplaced,
  std::uintptr_t presentAtInstall,
  std::uint32_t depth) noexcept
{
  if (depth == 0u) {
    return lastDisplaced;
  }
  if (depth == 1u && presentAtInstall != lastDisplaced) {
    return presentAtInstall;
  }
  return 0u;
}

// ADR-0032: the threads whose latest fatal-code exception could not be
// recorded (the incident was another exception's). The top-level filter must
// not report such an exception as the recorded crash, even when the record has
// the same thread, code and address: that is an earlier occurrence, which the
// game handled and the helper is still checking. 0 marks a free slot.
inline constexpr std::size_t kUnrecordedFaultThreadSlotCount = 8;

// The slot that notes `threadId`: the one it already has, else a free one,
// else `fallbackSlot` (another thread's note is lost, and that thread is then
// judged by the record alone, as before).
constexpr std::size_t SelectUnrecordedFaultThreadSlot(
  const std::uint32_t* slotThreadIds,
  std::size_t slotCount,
  std::uint32_t threadId,
  std::size_t fallbackSlot) noexcept
{
  std::size_t freeSlot = slotCount;
  for (std::size_t i = 0; i < slotCount; ++i) {
    if (slotThreadIds[i] == threadId) {
      return i;
    }
    if (slotThreadIds[i] == 0u && freeSlot == slotCount) {
      freeSlot = i;
    }
  }
  return freeSlot != slotCount ? freeSlot : fallbackSlot % slotCount;
}

// Mode 1 also chains a top-level unhandled exception filter and a SIGABRT
// handler. They record an unhandled C++ throw or breakpoint when CrashLogger is
// not there to fault while reporting it: the filter sees one no frame handled,
// and the SIGABRT handler the kept throw that terminate() ends the process for
// (a throw out of a noexcept function never reaches the filter). Neither runs
// for a handled exception, and both use only the fatal path's fixed-size,
// allocation-free steps.
//
// ADR-0032: other plugins take the top-level filter slot too (CrashLogger
// registers its own again while every exception is dispatched), so mode 1 also
// adds a vectored handler at the end of the chain that, for an exception of a
// fatal code, puts the filter back and remembers the one it displaced, which
// the filter calls when it is done.
// When the exception that reached the filter is the recorded crash, the filter
// sets the "unhandled" event and holds the thread until the helper has written
// the dump (SetUnhandledCrashHoldMs).
bool InstallCrashHandler(std::uint32_t crashHookMode);

// ADR-0032: puts the plugin's top-level filter back now, outside any
// exception. Returns the address of the filter that was on top instead, or 0
// when the plugin's was (or the filter is not installed: mode 0 or 2).
//
// The vectored handler does this only while a fatal-code exception is
// dispatched. Without CrashLogger nothing re-registers per exception, but
// something may still take the slot once after the plugin loaded; then an
// unhandled C++ throw or breakpoint, which only the filter records in that
// configuration, left no record (seen in game 2026-11-13). The plugin calls
// this once a second from a thread of its own.
//
// Not for the crash path: it is a few kernel calls and takes a lock inside
// kernelbase.
std::uintptr_t ReclaimTopLevelFilter() noexcept;

// Whether a code address is inside CrashLogger (CrashLogger.dll or
// CrashLoggerSSE.dll). Looks the modules up when they were not loaded yet at
// the last look, so not for the crash path. CrashLogger registers its filter
// again on every exception: a filter slot it holds needs no reclaim on a
// timer, and the plugin's once-a-second reclaim stops when it finds that.
bool IsCrashLoggerCodeAddress(std::uintptr_t address) noexcept;

// ADR-0032: how long at most the top-level filter holds the crashing thread
// for the helper's dump. 0: signal only, never hold. Call before
// InitSharedMemory; the default is kDefaultUnhandledCrashHoldMs.
inline constexpr std::uint32_t kDefaultUnhandledCrashHoldMs = 5000;
inline constexpr std::uint32_t kMaxUnhandledCrashHoldMs = 30000;
void SetUnhandledCrashHoldMs(std::uint32_t holdMs) noexcept;
inline constexpr std::uint32_t kMinUnhandledHoldForRecoveryFirstMs = 2000;
inline constexpr std::uint32_t kMaxRecoveryFirstHeartbeatIntervalMs = 500;
bool IsUnhandledHoldConfigured(std::uint32_t crashHookMode, std::uint32_t heartbeatIntervalMs) noexcept;
bool MoveReclaimTopLevelFilterToEnd() noexcept;

// ADR-0037: the stack-overflow front guard caps its hold at 5 seconds even
// when UnhandledCrashHoldMs is higher, so helper paths that check heartbeat
// before dumping (ADR-0031) cannot see a false hang caused by the guard.
inline constexpr std::uint32_t kMaxStackOverflowGuardHoldMs = 5000;

constexpr std::uint32_t ComputeStackOverflowGuardHoldMs(std::uint32_t unhandledCrashHoldMs) noexcept
{
  return unhandledCrashHoldMs < kMaxStackOverflowGuardHoldMs
    ? unhandledCrashHoldMs
    : kMaxStackOverflowGuardHoldMs;
}

enum class StackOverflowGuardMoveResult
{
  kNotInstalled,
  kMoved,
  kSkippedBusy,
  kFailed,
};

// ADR-0037: registers the stack-overflow front guard again at the front of the
// vectored exception chain, then removes its previous registration. Skips while
// any thread is executing inside the guard, and leaves the previous
// registration intact if adding the new one fails. Not for the crash path.
StackOverflowGuardMoveResult MoveStackOverflowGuardToFront() noexcept;

// Whether the stack-overflow front guard is installed (CrashHookMode 1 or 2).
bool IsStackOverflowGuardInstalled() noexcept;

// Test-only entry points for ADR-0037 verification.
StackOverflowGuardMoveResult MoveStackOverflowGuardToFrontIgnoringActiveCountForTest() noexcept;
void* AddDuplicateStackOverflowGuardRegistrationForTest() noexcept;

// Caches the CrashLogger module image ranges used by nested-exception
// suppression. InstallCrashHandler runs during SKSE plugin load, which is too
// early to observe a CrashLogger build that loads after us, so the SKSE
// lifecycle calls this again once more plugins are resident.
//
// Each range is published exactly once and never rewritten, so the crash
// handler only ever observes an empty range or a fully published one.
//
// MUST NOT be called from the crash handler: GetModuleHandleW acquires the
// loader lock, which may already be held by the faulting thread.
void RefreshCrashLoggerModuleRanges() noexcept;

// ADR-0036: the lookup once every SKSE plugin has loaded (the SKSE lifecycle,
// from kPostLoad). Only after both names have been checked may a
// top-level filter exception become a second fault. Same context rule as
// RefreshCrashLoggerModuleRanges.
void NoteCrashLoggerModuleRangesFinal() noexcept;

}  // namespace skydiag::plugin
