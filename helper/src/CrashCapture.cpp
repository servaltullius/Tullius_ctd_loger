#include "CrashCapture.h"
#include "SkyrimDiagHandle.h"
#include "SkyrimDiagLongPath.h"

#include <Windows.h>

#include <TlHelp32.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

#include "CaptureCommon.h"
#include "CaptureMemoryReserve.h"
#include "CrashDumpDiagnostics.h"
#include "CrashEtwCapture.h"
#include "DumpToolLaunch.h"
#include "DumpWriterInternal.h"
#include "EtwCapture.h"
#include "ExceptionInHandler.h"
#include "HelperCommon.h"
#include "HelperLog.h"
#include "IncidentManifest.h"
#include "PendingCrashAnalysis.h"
#include "QuitRequestWatcher.h"
#include "SkyrimDiagHelper/PluginScanner.h"
#include "SeqlockCopy.h"
#include "HexFormat.h"
#include "SkyrimDiagHelper/Config.h"
#include "SkyrimDiagHelper/DumpWriter.h"
#include "SkyrimDiagHelper/HeadlessAnalysisPolicy.h"
#include "SkyrimDiagHelper/ProcessAttach.h"
#include "SkyrimDiagShared.h"

namespace skydiag::helper::internal {
static_assert(kStateInMenu == skydiag::kState_InMenu);

bool WriteWerFallbackHint(const std::filesystem::path& outBase, WerFallbackReason reason, DWORD exitCode)
{
  // Nothing removes the file, so it says when it was written.
  SYSTEMTIME now{};
  GetLocalTime(&now);
  char written[192]{};
  std::snprintf(
    written,
    sizeof(written),
    "Written %04u-%02u-%02u %02u:%02u:%02u (local time). This file stays after later game sessions, so check that "
    "this is the session you are looking into.\n",
    now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
  return WriteTextFileUtf8(outBase / kWerFallbackHintFilename, written + BuildWerFallbackHintText(reason, exitCode));
}

namespace {

namespace fault = skydiag::second_fault;

constexpr DWORD kSecondFaultPublicationWaitMs = 100;
std::atomic<CrashFilterWaitObserver> g_crashFilterWaitObserver{nullptr};
std::atomic<void*> g_crashFilterWaitContext{nullptr};
std::atomic<DWORD> g_secondFaultPublicationWaitMs{kSecondFaultPublicationWaitMs};

void ObserveCrashFilterWait(CrashFilterWait wait) noexcept
{
  if (const auto observer = g_crashFilterWaitObserver.load(std::memory_order_acquire)) {
    observer(wait, g_crashFilterWaitContext.load(std::memory_order_relaxed));
  }
}

constexpr DWORD kShutdownWaitMs = 3000;
constexpr DWORD kHeartbeatCheckIntervalMs = 2000;
constexpr int kStableSnapshotAttempts = 64;

// The retry window is deliberately short: the faulting game process is usually
// seconds from exiting, and once it does the dump can no longer be produced.
constexpr DWORD kDumpRetryBackoffMs = 250;

bool IsProcessStillActive(HANDLE process) noexcept
{
  if (!process) {
    return false;
  }
  return WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
}

std::uint64_t SecondFaultClock() noexcept
{
  LARGE_INTEGER now{};
  QueryPerformanceCounter(&now);
  return static_cast<std::uint64_t>(now.QuadPart);
}

struct FileRemovalObservation {
  bool existsAfter = false;
  std::error_code error;
};

FileRemovalObservation RemoveFileAndObserve(const std::filesystem::path& path) noexcept
{
  FileRemovalObservation result{};
  try {
    std::error_code ec;
    // ExistsForIo: under MO2 a dump past MAX_PATH read as already gone.
    (void)ExistsForIo(path, ec);
    if (ec) {
      result.error = ec;
      result.existsAfter = true;
      return result;
    }

    std::filesystem::remove(path, ec);
    if (ec) {
      result.error = ec;
    }
    ec.clear();
    result.existsAfter = ExistsForIo(path, ec);
    if (ec) {
      result.error = ec;
      // Fail closed when the final state cannot be observed.
      result.existsAfter = true;
    }
  } catch (...) {
    // ExistsForIo builds paths (out of memory): fail closed as above.
    result.error = std::make_error_code(std::errc::not_enough_memory);
    result.existsAfter = true;
  }
  return result;
}

std::uint32_t ReadCrashSequence(const skydiag::SharedHeader* header) noexcept
{
  if (!header) {
    return 0u;
  }
  auto* const sequence = reinterpret_cast<volatile LONG*>(
    const_cast<volatile std::uint32_t*>(&header->crash_seq));
  return static_cast<std::uint32_t>(InterlockedCompareExchange(sequence, 0, 0));
}

bool TryCaptureDumpIdentity(
  const std::filesystem::path& dumpPath,
  CleanExitDumpIdentity* out)
{
  if (out) {
    *out = CleanExitDumpIdentity{};
  }
  if (!out || dumpPath.empty()) {
    return false;
  }

  std::uint64_t sizeBytes = 0u;
  std::uint64_t lastWriteTimeUtc100ns = 0u;
  if (!skydiag::TryQueryFileSizeAndWriteTimeUtc100nsForIo(dumpPath, &sizeBytes, &lastWriteTimeUtc100ns)) {
    return false;
  }

  out->valid = true;
  out->filename = dumpPath.filename().wstring();
  out->sizeBytes = sizeBytes;
  out->lastWriteTimeUtc100ns = lastWriteTimeUtc100ns;
  return true;
}

struct CleanExitDumpStateName
{
  const char* narrow;
  wchar_t wide[sizeof("not_written_before_exit")]{};

  template <std::size_t N>
  consteval explicit CleanExitDumpStateName(const char (&text)[N]) noexcept : narrow(text)
  {
    static_assert(N <= sizeof(wide) / sizeof(wide[0]));
    for (std::size_t i = 0; i < N; ++i) {
      wide[i] = static_cast<wchar_t>(text[i]);
    }
  }
};

inline const CleanExitDumpStateName& CleanExitDumpStateId(CleanExitDumpState state) noexcept
{
  static constexpr CleanExitDumpStateName pendingDelete("pending_delete");
  static constexpr CleanExitDumpStateName discarded("discarded");
  static constexpr CleanExitDumpStateName preserved("preserved");
  static constexpr CleanExitDumpStateName deleteFailed("delete_failed");
  static constexpr CleanExitDumpStateName notCaptured("not_captured");
  static constexpr CleanExitDumpStateName notWrittenBeforeExit("not_written_before_exit");

  switch (state) {
    case CleanExitDumpState::kPendingDelete:
      return pendingDelete;
    case CleanExitDumpState::kDiscarded:
      return discarded;
    case CleanExitDumpState::kPreserved:
      return preserved;
    case CleanExitDumpState::kDeleteFailed:
      return deleteFailed;
    case CleanExitDumpState::kNotCaptured:
      return notCaptured;
    case CleanExitDumpState::kNotWrittenBeforeExit:
      return notWrittenBeforeExit;
  }
  return notCaptured;
}

bool IsFinalCleanExitDumpState(CleanExitDumpState state) noexcept
{
  return state != CleanExitDumpState::kPendingDelete;
}

// Records the evidence of a strong fault that a zero exit code caused us to
// filter. Deletion uses a two-phase record: `pending_delete` is committed before
// touching the dump, then the same file is atomically replaced with the observed
// final state. A crash or disk failure can therefore leave "pending", but can
// never leave a false claim that the dump was discarded.
bool WriteCleanExitEvidenceRecord(
  const std::filesystem::path& recordPath,
  const CrashEventInfo& info,
  const CleanExitDumpIdentity& dumpIdentity,
  std::wstring_view context,
  CleanExitDumpState dumpState,
  bool unhandledSignalLeftSet)
{
  nlohmann::json j = nlohmann::json::object();
  j["schema"] = "skydiag.clean_exit_evidence.v1";
  // late_recovery: the process did not exit; it kept running past the
  // late-recovery window, which proves the exception was handled.
  const std::string why = context == L"late_recovery"
    ? "strong_fault_published_but_game_kept_running"
    : "strong_fault_published_but_process_exited_zero";
  j["dump_state"] = CleanExitDumpStateId(dumpState).narrow;
  switch (dumpState) {
    case CleanExitDumpState::kPendingDelete:
      j["reason"] = why + "_dump_delete_pending";
      j["dump_preserved"] = nullptr;
      break;
    case CleanExitDumpState::kDiscarded:
      j["reason"] = why + "_dump_discarded";
      j["dump_preserved"] = false;
      break;
    case CleanExitDumpState::kPreserved:
      j["reason"] = why + "_dump_preserved";
      j["dump_preserved"] = true;
      break;
    case CleanExitDumpState::kDeleteFailed:
      j["reason"] = why + "_dump_delete_failed";
      j["dump_preserved"] = true;
      break;
    case CleanExitDumpState::kNotCaptured:
      j["reason"] = "strong_fault_published_after_final_event_poll_dump_not_captured";
      j["dump_preserved"] = false;
      break;
    case CleanExitDumpState::kNotWrittenBeforeExit:
      j["reason"] = "strong_fault_process_exited_zero_during_recovery_check";
      j["dump_preserved"] = false;
      break;
  }
  j["captured_at"] = WideToUtf8(Timestamp());
  j["filter_context"] = WideToUtf8(context);
  if (unhandledSignalLeftSet) {
    // Additive (ADR-0032): the plugin reported the exception as not handled
    // and had not taken that back when the capture was let go.
    j["unhandled_signal_left_set"] = true;
  }
  j["exception_code"] = info.exceptionCode;
  j["exception_addr"] = info.exceptionAddr;
  j["faulting_tid"] = info.faultingTid;
  j["state_flags"] = info.stateFlags;
  j["crash_seq"] = info.crashSeq;
  j["in_menu"] = info.inMenu;
  if (dumpIdentity.valid) {
    j["dump_filename"] = WideToUtf8(dumpIdentity.filename);
    j["dump_size_bytes"] = dumpIdentity.sizeBytes;
    j["dump_last_write_time_utc_100ns"] = dumpIdentity.lastWriteTimeUtc100ns;
  } else {
    j["dump_filename"] = nullptr;
    j["dump_size_bytes"] = nullptr;
    j["dump_last_write_time_utc_100ns"] = nullptr;
  }
  if (dumpState == CleanExitDumpState::kPendingDelete) {
    j["note"] =
      "The evidence record was committed before dump deletion. A final atomic update "
      "will record whether the dump was discarded or remained on disk.";
  } else if (dumpState == CleanExitDumpState::kPreserved) {
    j["note"] = context == L"late_recovery"
      ? (unhandledSignalLeftSet
           ? "The game published a strong fault record and the plugin reported the exception as not "
             "handled, a report it never took back, but the game kept running for minutes with its "
             "heartbeat advancing. The dump remains available; derived crash actions were suppressed."
           : "The game published a strong fault record but kept running for over a minute with "
             "its heartbeat advancing. The dump remains available; derived crash actions were suppressed.")
      : "The game published a strong fault record but exited with code 0. The filtered "
        "dump remains available; derived crash actions were suppressed.";
  } else if (dumpState == CleanExitDumpState::kDeleteFailed) {
    j["note"] = context == L"late_recovery"
      ? "The game published a strong fault record but kept running. Dump deletion "
        "failed, so the file remains available and the observed state is preserved."
      : "The game published a strong fault record but exited with code 0. Dump deletion "
        "failed, so the file remains available and the observed state is preserved.";
  } else if (dumpState == CleanExitDumpState::kNotWrittenBeforeExit) {
    j["note"] = "The game exited with code 0 during the recovery check before a dump was written.";
  } else if (dumpState == CleanExitDumpState::kNotCaptured) {
    j["note"] =
      "The strong fault was published after the helper's final live-process event poll. "
      "The process had already exited, so only immutable metadata could be preserved.";
  } else {
    j["note"] = context == L"late_recovery"
      ? "The game published a strong fault record but kept running. The dump was "
        "discarded and derived crash actions were suppressed."
      : "The game published a strong fault record but exited with code 0. The dump was "
        "successfully discarded and derived crash actions were suppressed.";
  }

  if (!WriteTextFileUtf8(recordPath, DumpJsonForFile(j))) {
    AppendLogLine(
      recordPath.parent_path(),
      L"Failed to atomically update clean-exit evidence metadata; any existing record remains authoritative: "
        + recordPath.wstring());
    return false;
  }
  AppendLogLine(
    recordPath.parent_path(),
    L"Zero-exit filter wrote evidence metadata (dump_state="
      + std::wstring(CleanExitDumpStateId(dumpState).wide)
      + L"): "
      + recordPath.wstring());
  return true;
}

bool HasNewerCrashRecord(
  const skydiag::SharedHeader* shm,
  std::uint32_t expectedCrashSeq) noexcept
{
  const auto current = ReadCrashSequence(shm);
  return current != 0u && current != expectedCrashSeq;
}

}  // namespace

void SetCrashFilterWaitObserverForTests(
  CrashFilterWaitObserver observer, void* context, DWORD publicationWaitMs) noexcept
{
  g_secondFaultPublicationWaitMs.store(
    publicationWaitMs == 0 ? kSecondFaultPublicationWaitMs : publicationWaitMs, std::memory_order_relaxed);
  g_crashFilterWaitContext.store(context, std::memory_order_relaxed);
  g_crashFilterWaitObserver.store(observer, std::memory_order_release);
}

DWORD WaitForCrashOrProcess(HANDLE crashEvent, HANDLE process, DWORD waitMs) noexcept
{
  if (crashEvent && process) {
    // Crash event first: if both handles become signaled together, Windows
    // returns the lowest index and we get a chance to snapshot the newer crash
    // before the process address space disappears.
    const HANDLE handles[] = { crashEvent, process };
    return WaitForMultipleObjects(static_cast<DWORD>(std::size(handles)), handles, FALSE, waitMs);
  }
  if (process) {
    const DWORD result = WaitForSingleObject(process, waitMs);
    if (result == WAIT_OBJECT_0) {
      return WAIT_OBJECT_0 + 1u;
    }
    return result;
  }
  return WAIT_FAILED;
}

DWORD WaitForCrashUnhandledOrProcess(
  HANDLE crashEvent,
  HANDLE unhandledEvent,
  HANDLE process,
  DWORD waitMs) noexcept
{
  if (crashEvent && process && unhandledEvent) {
    const HANDLE handles[] = { crashEvent, process, unhandledEvent };
    return WaitForMultipleObjects(static_cast<DWORD>(std::size(handles)), handles, FALSE, waitMs);
  }
  return WaitForCrashOrProcess(crashEvent, process, waitMs);
}

bool IsUnhandledExceptionSignaled(HANDLE unhandledEvent) noexcept
{
  return unhandledEvent && WaitForSingleObject(unhandledEvent, 0) == WAIT_OBJECT_0;
}

HANDLE UnhandledEventFor(
  const skydiag::helper::AttachedProcess& proc,
  const CrashEventInfo& info,
  const CrashCaptureState* crashState) noexcept
{
  if (crashState &&
      IsSignalLeftSetFault(crashState->signalLeftSetFaults, info.exceptionCode, info.exceptionAddr)) {
    return nullptr;
  }
  return proc.unhandledEvent;
}

std::filesystem::path NewSecondFaultStem(const std::filesystem::path& outBase, std::wstring_view ts)
{
  const std::wstring head = L"SkyrimDiag_SecondFault_" + std::wstring(ts);
  for (int n = 1; n <= 99; ++n) {
    auto stem = outBase / (n == 1 ? head : head + L"-" + std::to_wstring(n));
    bool taken = false;
    for (const wchar_t* extension : { L".dmp", L".dmp.partial", L".json" }) {
      auto file = stem;
      file += extension;
      std::error_code ec;
      if (skydiag::ExistsForIo(file, ec) || ec) {
        taken = true;
        break;
      }
    }
    if (!taken) {
      return stem;
    }
  }
  return {};
}

namespace {

struct SecondFaultFilter
{
  const AttachedProcess& proc;
  const std::filesystem::path& outBase;
  const CrashEventInfo& info;
  // Available after A's dump has been written.
  const DumpProfile* profile;
  // The generation whose dump was written: only its B may be dumped.
  std::uint32_t dumpedCrashSeq = 0;
  bool dumpEnabled = false;
  nlohmann::json* incident = nullptr;
  bool interruptForSecondFault = false;
};

bool SecondFaultPostedFor(const AttachedProcess& proc, std::uint32_t crashSeq) noexcept
{
  return proc.secondFault && fault::ReadState(*proc.secondFault) == fault::kPosted &&
    fault::ReadOwner(*proc.secondFault) == crashSeq;
}

bool SecondFaultHandlesReady(const AttachedProcess& proc) noexcept
{
  return proc.secondFault && proc.secondFaultPosted && proc.secondFaultSettled;
}

bool SecondFaultChannelReady(const AttachedProcess& proc, std::uint32_t crashSeq) noexcept
{
  return SecondFaultHandlesReady(proc) &&
    (fault::ReadState(*proc.secondFault) == fault::kEmpty || fault::ReadOwner(*proc.secondFault) == crashSeq);
}

enum class SecondFaultOutcome
{
  kNone,        // nothing posted
  kHeld,        // left posted for its own A, whose handling has not begun
  kRecorded,    // settled without a MiniDumpWriteDump call
  kDumpCalled,  // settled after MiniDumpWriteDump suspended the game for B
};

void LogSecondFaultError(const std::filesystem::path& outBase, std::wstring_view message) noexcept
{
  try {
    AppendLogLine(outBase, message);
  } catch (...) {  // NOLINT(bugprone-empty-catch): logging must not interrupt crash capture
  }
}

LONG ReadSecondFaultFlag(volatile LONG& value) noexcept
{
  return InterlockedCompareExchange(&value, 0, 0);
}

bool SecondFaultHoldExpired(const fault::Slot& slot) noexcept
{
  return SecondFaultClock() >= slot.hold_until_qpc;
}

// The committed generation while it holds Frozen, 0 otherwise.
std::uint32_t LiveFrozenCrashSeq(const AttachedProcess& proc, CrashEventInfo* live) noexcept
{
  CrashEventInfo current{};
  if (!proc.shm || !TryCaptureCommittedCrashInfo(&proc.shm->header, &current) ||
      (current.stateFlags & skydiag::kState_Frozen) == 0u) {
    return 0u;
  }
  if (live) {
    *live = current;
  }
  return current.crashSeq;
}

std::filesystem::path NewSecondFaultStemNow(const std::filesystem::path& outBase)
{
  return NewSecondFaultStem(outBase, Timestamp());
}

// The record's counters may move after B was released. The record is only
// rewritten while it is still there: retention may have deleted it.
void RefreshSecondFaultRecord(const AttachedProcess& proc) noexcept
{
  if (proc.secondFaultRecord.empty() || !proc.secondFault) {
    return;
  }
  try {
    auto& slot = *proc.secondFault;
    const auto owner = fault::ReadOwner(slot);
    const LONG resumed = ReadSecondFaultFlag(slot.resumed);
    const LONG dropped = fault::ReadDropped(slot, owner);
    if (resumed == proc.secondFaultRecordedResumed && dropped == proc.secondFaultRecordedDropped) {
      return;
    }
    std::string previous;
    if (!ReadTextFileUtf8(proc.secondFaultRecord, &previous)) {
      proc.secondFaultRecord.clear();
      return;
    }
    auto record = nlohmann::json::parse(previous);
    record["resumed"] = resumed != 0;
    record["dropped"] = dropped;
    if (ReplaceTextFileUtf8(proc.secondFaultRecord, DumpJsonForFile(record))) {
      proc.secondFaultRecordedResumed = resumed;
      proc.secondFaultRecordedDropped = dropped;
      proc.secondFaultRetentionPending = true;
    } else {
      LogSecondFaultError(proc.secondFaultOutputBase, L"Could not update the second fault record.");
    }
  } catch (...) {
    LogSecondFaultError(proc.secondFaultOutputBase, L"Could not update the second fault record.");
  }
}

void SettleSecondFaultSlot(const AttachedProcess& proc) noexcept
{
  InterlockedExchange(&proc.secondFault->state, fault::kSettled);
  // Closed once the helper stops: the plugin then sees the state.
  if (proc.secondFaultSettled) {
    SetEvent(proc.secondFaultSettled);
  }
}

// ADR-0036: records the B in the slot, and dumps it on the dump-first path
// after A's dump (filter). info is the A being handled. With holdForItsOwnA,
// a B of a newer A that still holds Frozen is left to that A's own handling.
SecondFaultOutcome ProcessSecondFault(
  const AttachedProcess& proc,
  const std::filesystem::path& outBase,
  const CrashEventInfo& info,
  const char* recordOnlyReason,
  const SecondFaultFilter* filter = nullptr,
  nlohmann::json* incident = nullptr,
  bool holdForItsOwnA = true) noexcept try
{
  auto* slot = proc.secondFault;
  if (!slot || fault::ReadState(*slot) != fault::kPosted) {
    return SecondFaultOutcome::kNone;
  }

  const std::uint32_t owner = fault::ReadOwner(*slot);
  const bool matches = owner == info.crashSeq;
  const bool alive = IsProcessStillActive(proc.process);
  CrashEventInfo live{};
  const std::uint32_t liveSeq = matches ? 0u : LiveFrozenCrashSeq(proc, &live);
  if (holdForItsOwnA && alive && !matches && liveSeq != 0u && liveSeq == owner && !SecondFaultHoldExpired(*slot)) {
    return SecondFaultOutcome::kHeld;
  }
  // A's identity, when the helper knows which exception owns the slot.
  const CrashEventInfo* a = matches ? &info : (liveSeq != 0u && liveSeq == owner ? &live : nullptr);
  if (a && a->faultingTid == 0u && a->exceptionCode == 0u) {
    a = nullptr;
  }

  const char* reason = nullptr;
  if (!alive) {
    reason = "process_exited";
  } else if (!matches) {
    reason = "a_mismatch";
  } else if (recordOnlyReason) {
    reason = recordOnlyReason;
  } else if (!filter || !filter->profile || filter->dumpedCrashSeq != owner) {
    reason = "no_a_dump_yet";
  } else if (SecondFaultHoldExpired(*slot)) {
    reason = "hold_expired";
  } else if (!filter->dumpEnabled) {
    reason = "second_fault_dumps_disabled";
  }

  std::wstring detail;
  std::filesystem::path stem;
  std::wstring dumpFilename;
  bool dumpCalled = false;
  // Only a live, matching post-dump filter can suspend the target for B.
  if (!reason) {
    try {
      StableSharedSnapshot snapshot;
      if (!CaptureStableSharedSnapshot(proc.shm, proc.shmSize, &snapshot)) {
        reason = "snapshot_unavailable";
      } else if (snapshot.layout()->header.crash_seq != info.crashSeq ||
                 (snapshot.layout()->header.state_flags & skydiag::kState_Frozen) == 0u) {
        reason = "a_mismatch";
      } else if (stem = NewSecondFaultStemNow(outBase); stem.empty()) {
        reason = "dump_write_failed";
        detail = L"no free file name";
      } else {
        auto dumpPath = stem;
        dumpPath += L".dmp";
        auto filename = dumpPath.filename().wstring();
        SecondFaultDumpInput input{*slot, {}};
        input.stream.version = fault::kVersion;
        input.stream.size = static_cast<std::uint32_t>(sizeof(input.stream));
        input.stream.tid = slot->tid;
        input.stream.code = slot->code;
        input.stream.address = slot->address;
        input.stream.qpc = slot->qpc;
        input.stream.a_crash_seq = info.crashSeq;
        input.stream.a_code = info.exceptionCode;
        input.stream.a_address = info.exceptionAddr;
        input.stream.a_tid = info.faultingTid;
        const bool written = skydiag::helper::WriteDumpWithStreams(
          proc.process,
          proc.pid,
          dumpPath.wstring(),
          snapshot.layout(),
          snapshot.size(),
          {},
          {},
          true,
          *filter->profile,
          false,
          &detail,
          nullptr,
          &input);
        dumpCalled = input.dumpCalled;
        if (written) {
          dumpFilename = std::move(filename);
        } else {
          reason = input.processExited ? "process_exited" : input.holdExpired ? "hold_expired" : "dump_write_failed";
        }
      }
    } catch (...) {
      reason = "capture_exception";
    }
  }

  // Release the plugin even if path creation, dump capture, or JSON fails.
  SettleSecondFaultSlot(proc);

  try {
    const LONG resumed = ReadSecondFaultFlag(slot->resumed);
    const LONG dropped = fault::ReadDropped(*slot, owner);
    nlohmann::json evidence{
      {"exception_code", slot->code},
      {"exception_addr", slot->address},
      {"faulting_tid", slot->tid},
      {"resumed", resumed != 0},
    };
    if (reason) {
      evidence["reason"] = reason;
    } else {
      evidence["dump_filename"] = WideToUtf8(dumpFilename);
    }
    if (incident && matches) {
      *incident = evidence;
    }

    evidence["schema"] = "skydiag.second_fault.v1";
    evidence["qpc"] = slot->qpc;
    evidence["dropped"] = dropped;
    auto aRecord = nlohmann::json{{"crash_seq", owner}};
    aRecord["exception_code"] = a ? nlohmann::json(a->exceptionCode) : nlohmann::json(nullptr);
    aRecord["exception_addr"] = a ? nlohmann::json(a->exceptionAddr) : nlohmann::json(nullptr);
    aRecord["faulting_tid"] = a ? nlohmann::json(a->faultingTid) : nlohmann::json(nullptr);
    evidence["a"] = std::move(aRecord);
    if (!detail.empty()) {
      evidence["detail"] = WideToUtf8(detail);
    }
    const auto text = DumpJsonForFile(evidence);
    // A new record never replaces a file already there (another B's, or one
    // left by an earlier session): a name taken meanwhile gets the next one.
    bool written = false;
    for (int attempt = 0; attempt < 3 && !written; ++attempt) {
      if (stem.empty() || attempt > 0) {
        stem = NewSecondFaultStemNow(outBase);
      }
      if (stem.empty()) {
        break;
      }
      auto recordPath = stem;
      recordPath += L".json";
      if (CreateTextFileUtf8(recordPath, text)) {
        written = true;
        proc.secondFaultRecord = std::move(recordPath);
        proc.secondFaultRecordedResumed = resumed;
        proc.secondFaultRecordedDropped = dropped;
        proc.secondFaultRetentionPending = true;
      } else {
        std::error_code ec;
        if (!skydiag::ExistsForIo(recordPath, ec)) {
          break;
        }
      }
    }
    if (!written) {
      LogSecondFaultError(outBase, L"Could not write the second fault record.");
    }
    if (reason) {
      AppendLogLine(outBase, L"Second fault recorded without a dump (" + std::wstring(reason, reason + std::strlen(reason)) +
        (detail.empty() ? L")." : L"): " + detail + L"."));
    } else {
      AppendLogLine(outBase, L"Second fault dump written: " + dumpFilename + L".");
    }
  } catch (...) {
    LogSecondFaultError(outBase, L"Could not write the second fault record.");
  }
  return dumpCalled ? SecondFaultOutcome::kDumpCalled : SecondFaultOutcome::kRecorded;
} catch (...) {
  if (proc.secondFault && fault::ReadState(*proc.secondFault) == fault::kPosted) {
    SettleSecondFaultSlot(proc);
  }
  LogSecondFaultError(outBase, L"Could not process the second fault record.");
  return SecondFaultOutcome::kRecorded;
}

// Empties a settled slot once its incident is over; the record's counters
// are read a last time first.
void ClearSecondFault(const AttachedProcess& proc) noexcept
{
  if (!proc.secondFault || fault::ReadState(*proc.secondFault) != fault::kSettled) {
    return;
  }
  RefreshSecondFaultRecord(proc);
  proc.secondFaultRecord.clear();
  InterlockedCompareExchange(&proc.secondFault->state, fault::kEmpty, fault::kSettled);
}

// A thawed A's B: a B still posted is recorded, and the slot emptied.
void ReleaseSecondFaultOf(const AttachedProcess& proc, std::uint32_t crashSeq) noexcept
{
  auto* const slot = proc.secondFault;
  if (!slot || fault::ReadState(*slot) < fault::kPosted || fault::ReadOwner(*slot) != crashSeq) {
    return;
  }
  // A thaw at helper startup (rearm) runs before the capture loop knows its
  // output folder: leave the posted B to the loop's first drain, which
  // records it as a_released once that folder is set.
  if (fault::ReadState(*slot) == fault::kPosted && proc.secondFaultOutputBase.empty()) {
    return;
  }
  if (fault::ReadState(*slot) == fault::kPosted) {
    CrashEventInfo released{};
    if (!proc.shm || !TryCaptureCommittedCrashInfo(&proc.shm->header, &released) || released.crashSeq != crashSeq) {
      released = CrashEventInfo{};
      released.crashSeq = crashSeq;
    }
    (void)ProcessSecondFault(proc, proc.secondFaultOutputBase, released, "a_released", nullptr, nullptr, false);
  }
  ClearSecondFault(proc);
}

// The lower filter may have returned after B's record was first written.
void ResampleSecondFaultResumed(const AttachedProcess& proc, const CrashEventInfo& info, nlohmann::json* secondFault) noexcept
{
  if (!secondFault || !secondFault->is_object() || !proc.secondFault) {
    return;
  }
  try {
    if (fault::ReadState(*proc.secondFault) == fault::kSettled && fault::ReadOwner(*proc.secondFault) == info.crashSeq) {
      (*secondFault)["resumed"] = ReadSecondFaultFlag(proc.secondFault->resumed) != 0;
    }
  } catch (...) {
    LogSecondFaultError(proc.secondFaultOutputBase, L"Could not update the second fault in the crash incident record.");
  }
}

struct CrashFilterWaitResult
{
  DWORD result;
  bool restart;
};

inline DWORD RemainingWaitMs(ULONGLONG deadline) noexcept
{
  const auto now = GetTickCount64();
  return now < deadline ? static_cast<DWORD>(deadline - now) : 0u;
}

CrashFilterWaitResult WaitWithSecondFault(
  HANDLE crashEvent,
  HANDLE unhandledEvent,
  HANDLE process,
  DWORD waitMs,
  const SecondFaultFilter& filter,
  bool heartbeatCheck) noexcept
{
  const ULONGLONG deadline = GetTickCount64() + waitMs;
  ObserveCrashFilterWait(heartbeatCheck ? CrashFilterWait::kHeartbeatCheck : CrashFilterWait::kShutdown);
  // The original ordering makes a pending crash, process exit or unhandled
  // signal take priority over B. A is still responsible for its own verdict.
  const HANDLE handles[] = { crashEvent, process, unhandledEvent ? unhandledEvent : filter.proc.secondFaultPosted,
    filter.proc.secondFaultPosted };
  const DWORD count = unhandledEvent ? 4u : 3u;
  for (;;) {
    const bool pending = fault::ReadState(*filter.proc.secondFault) == fault::kPosted;
    const DWORD result = WaitForMultipleObjects(count, handles, FALSE, pending ? 0u : RemainingWaitMs(deadline));
    if (result == WAIT_FAILED) {
      // Continue the original wait if the optional handle could not be used.
      return {WaitForCrashUnhandledOrProcess(crashEvent, unhandledEvent, process, RemainingWaitMs(deadline)), false};
    }
    if (result != WAIT_OBJECT_0 + count - 1u && !(result == WAIT_TIMEOUT && pending)) {
      return {result, false};
    }
    if (filter.interruptForSecondFault && SecondFaultPostedFor(filter.proc, filter.info.crashSeq)) {
      // Leave B posted (and held) until A's dump is finished.
      return {result, false};
    }
    const auto outcome = ProcessSecondFault(
      filter.proc,
      filter.outBase,
      filter.info,
      filter.profile ? nullptr : "a_checked_first",
      &filter,
      filter.incident);
    if (outcome == SecondFaultOutcome::kHeld) {
      // A newer A's B: that A comes first. Wait as before, without B.
      return {WaitForCrashUnhandledOrProcess(crashEvent, unhandledEvent, process, RemainingWaitMs(deadline)), false};
    }
    // Only a check that B's dump suspended the game is started over (its hb0
    // is read again); a record alone lets the check go on.
    if (outcome == SecondFaultOutcome::kDumpCalled && heartbeatCheck) {
      return {WAIT_TIMEOUT, true};
    }
  }
}

// ADR-0036: the wait for the game's exit after A was kept, with B recorded
// whenever it is posted meanwhile. The result is the original wait's: the
// process's exit (WAIT_OBJECT_0), WAIT_TIMEOUT, or WAIT_FAILED.
DWORD WaitForExitRecordingSecondFault(
  const AttachedProcess& proc,
  const std::filesystem::path& outBase,
  const CrashEventInfo& info,
  DWORD waitMs) noexcept
{
  if (!proc.secondFault || !proc.secondFaultPosted || !proc.secondFaultSettled) {
    return WaitForSingleObject(proc.process, waitMs);
  }
  const ULONGLONG deadline = GetTickCount64() + waitMs;
  const HANDLE handles[] = { proc.process, proc.secondFaultPosted };
  for (;;) {
    const bool pending = fault::ReadState(*proc.secondFault) == fault::kPosted;
    const DWORD result = WaitForMultipleObjects(2u, handles, FALSE, pending ? 0u : RemainingWaitMs(deadline));
    if (result == WAIT_OBJECT_0) {
      return result;
    }
    if (result == WAIT_FAILED) {
      return WaitForSingleObject(proc.process, RemainingWaitMs(deadline));
    }
    if (result == WAIT_TIMEOUT && !pending) {
      return WAIT_TIMEOUT;
    }
    if (ProcessSecondFault(proc, outBase, info, "a_already_captured") == SecondFaultOutcome::kHeld) {
      return WaitForSingleObject(proc.process, RemainingWaitMs(deadline));
    }
  }
}

// ADR-0032: an exception whose "not handled" report was left set before
// while the game ran on is judged without that report (UnhandledEventFor).
// The plugin holds its thread in the top-level filter until the dump is
// settled, and where recovery is checked first no dump may ever be written:
// the hold is ended at once.
void EndHoldOfSignalLeftSetFault(
  const skydiag::helper::AttachedProcess& proc,
  const std::filesystem::path& outBase,
  const CrashEventInfo& info,
  const CrashCaptureState* crashState)
{
  if (!crashState ||
      !IsSignalLeftSetFault(crashState->signalLeftSetFaults, info.exceptionCode, info.exceptionAddr)) {
    return;
  }
  AppendLogLine(
    outBase,
    L"This exception (same code and address) kept the plugin's \"not handled\" report set earlier in this "
    L"session while the game ran on; that report is not used for it. Judging it by the heartbeat and the exit "
    L"code.");
  if (proc.dumpSettledEvent) {
    SetEvent(proc.dumpSettledEvent);
  }
}

// ADR-0032: the plugin said this exception reached the top-level filter, so
// nothing in the game handled it. Logged once per incident.
void NoteUnhandledSignal(
  const std::filesystem::path& outBase,
  const CrashEventInfo& info,
  CrashCaptureState* crashState)
{
  if (crashState) {
    if (crashState->unhandledSignalCrashSeq == info.crashSeq) {
      return;
    }
    crashState->unhandledSignalCrashSeq = info.crashSeq;
  }
  AppendLogLine(
    outBase,
    L"The game did not handle this exception: it reached the process's top-level exception filter "
    L"(crash_seq=" + std::to_wstring(info.crashSeq) + L"). It is a crash; not waiting for the heartbeat.");
}

}  // namespace

FilterVerdict ClassifyExitCodeVerdictWithContext(
  const skydiag::helper::HelperConfig& cfg,
  std::uint32_t exitCode,
  HANDLE unhandledEvent,
  const CrashEventInfo& info,
  const std::filesystem::path& outBase,
  std::wstring_view context,
  int checkIndex,
  CrashCaptureState* crashState)
{
  // ADR-0032: before the exit code, here for every caller.
  if (IsUnhandledExceptionSignaled(unhandledEvent)) {
    NoteUnhandledSignal(outBase, info, crashState);
    return FilterVerdict::kKeepDump;
  }
  const auto verdict = ClassifyExitCodeVerdict(exitCode, info, outBase);
  const std::wstring checkSuffix = (checkIndex >= 0)
    ? (L", check=" + std::to_wstring(checkIndex + 1))
    : L"";

  // The filters only give the verdict; the caller logs what happens to the
  // dump, since the early check runs before any dump is written.
  if (verdict == FilterVerdict::kDeleteBenign) {
    AppendLogLine(
      outBase,
      L"Crash event received but process exited normally (context=" + std::wstring(context)
        + L", exit_code=0"
        + checkSuffix
        + L"); treating it as a handled first-chance or shutdown exception."
    );
    if (crashState && cfg.enableCleanExitEvidenceQuarantine &&
        ShouldQuarantineCleanExitEvidence(exitCode, info)) {
      crashState->cleanExitFilterContext.assign(context);
    }
    return verdict;
  }

  if (info.inMenu && exitCode != 0) {
    AppendLogLine(
      outBase,
      L"Crash event reached menu/shutdown boundary with non-zero exit (context="
        + std::wstring(context)
        + L", exit_code="
        + std::to_wstring(exitCode)
        + checkSuffix
        + L", state_flags="
        + std::to_wstring(info.stateFlags)
        + L"); treating it as a crash and preserving crash auto-actions.");
  }

  return verdict;
}

namespace {

// Reads the exit code, reporting whether it is trustworthy. A failed query used
// to leave the STILL_ACTIVE initializer in place, which reads as a non-zero
// (crash-like) exit; callers must not treat that as an observed exit code.
bool TryReadExitCode(
  HANDLE process,
  const std::filesystem::path& outBase,
  DWORD* outExitCode) noexcept
{
  DWORD exitCode = STILL_ACTIVE;
  if (!GetExitCodeProcess(process, &exitCode)) {
    AppendLogLine(
      outBase,
      L"GetExitCodeProcess failed (error=" + std::to_wstring(GetLastError())
        + L"); treating the exit code as unknown, not as a normal exit.");
    return false;
  }
  if (outExitCode) {
    *outExitCode = exitCode;
  }
  return true;
}

FilterVerdict FilterShutdownException(
  const skydiag::helper::HelperConfig& cfg,
  HANDLE process,
  HANDLE crashEvent,
  HANDLE unhandledEvent,
  const skydiag::SharedHeader* shm,
  const CrashEventInfo& info,
  const std::filesystem::path& outBase,
  CrashCaptureState* crashState,
  const SecondFaultFilter& secondFault)
{
  const DWORD pw = SecondFaultHandlesReady(secondFault.proc)
    ? WaitWithSecondFault(
        crashEvent, unhandledEvent, process, kShutdownWaitMs, secondFault, /*heartbeatCheck=*/false).result
    : WaitForCrashUnhandledOrProcess(crashEvent, unhandledEvent, process, kShutdownWaitMs);
  if (pw == WAIT_OBJECT_0 && crashEvent) {
    if (HasNewerCrashRecord(shm, info.crashSeq)) {
      AppendLogLine(outBase, L"A newer crash record arrived during shutdown filtering; prioritizing the newer CTD.");
      return FilterVerdict::kRetryNewerCrash;
    }
  }
  // ADR-0032: before the exit code is looked at. An unhandled exception that
  // some filter ended with exit code 0 is still a crash.
  if (IsUnhandledExceptionSignaled(unhandledEvent)) {
    NoteUnhandledSignal(outBase, info, crashState);
    return FilterVerdict::kKeepDump;
  }
  if (pw == WAIT_OBJECT_0 + 1u) {
    DWORD exitCode = STILL_ACTIVE;
    if (!TryReadExitCode(process, outBase, &exitCode)) {
      return FilterVerdict::kKeepDump;
    }
    return ClassifyExitCodeVerdictWithContext(
      cfg, exitCode, unhandledEvent, info, outBase, L"shutdown", -1, crashState);
  }
  return FilterVerdict::kKeepDump;
}

FilterVerdict FilterFirstChanceException(
  const skydiag::helper::HelperConfig& cfg,
  HANDLE process,
  HANDLE crashEvent,
  HANDLE unhandledEvent,
  const skydiag::SharedHeader* shm,
  const CrashEventInfo& info,
  const std::filesystem::path& outBase,
  CrashCaptureState* crashState,
  const SecondFaultFilter& secondFault)
{
  if (!shm) {
    return FilterVerdict::kKeepDump;
  }

  HeartbeatChecks checks;
  bool inHandler = false;
  for (;;) {
    const auto hb0 = shm->last_heartbeat_qpc;
    const auto wait = SecondFaultHandlesReady(secondFault.proc)
      ? WaitWithSecondFault(
          crashEvent, unhandledEvent, process, kHeartbeatCheckIntervalMs, secondFault, /*heartbeatCheck=*/true)
      : CrashFilterWaitResult{
          WaitForCrashUnhandledOrProcess(crashEvent, unhandledEvent, process, kHeartbeatCheckIntervalMs), false};
    if (wait.restart) {
      continue;
    }
    const DWORD waitResult = wait.result;
    if (waitResult == WAIT_OBJECT_0 && crashEvent) {
      if (HasNewerCrashRecord(shm, info.crashSeq)) {
        AppendLogLine(
          outBase,
          L"A newer crash record arrived during first-chance recovery filtering; prioritizing the newer CTD.");
        return FilterVerdict::kRetryNewerCrash;
      }
    }
    // ADR-0032: the plugin knows what the heartbeat can only suggest. Before
    // the exit code is looked at, as in FilterShutdownException.
    if (IsUnhandledExceptionSignaled(unhandledEvent)) {
      NoteUnhandledSignal(outBase, info, crashState);
      return FilterVerdict::kKeepDump;
    }
    if (secondFault.interruptForSecondFault && SecondFaultPostedFor(secondFault.proc, info.crashSeq)) {
      return FilterVerdict::kKeepDump;
    }
    if (waitResult == WAIT_OBJECT_0 + 1u) {
      DWORD exitCode = STILL_ACTIVE;
      if (!TryReadExitCode(process, outBase, &exitCode)) {
        return FilterVerdict::kKeepDump;
      }
      return ClassifyExitCodeVerdictWithContext(
        cfg, exitCode, unhandledEvent, info, outBase, L"heartbeat_check", checks.done, crashState);
    }

    const auto hb1 = shm->last_heartbeat_qpc;
    const bool wasInHandler = std::exchange(inHandler, false);
    const auto verdict = CountHeartbeatCheck(checks, hb1 > hb0, [&] {
      inHandler = IsThreadHandlingException(process, info.faultingTid, info.exceptionCode, info.exceptionAddr);
      return inHandler;
    });
    const std::wstring thread = L"thread " + std::to_wstring(info.faultingTid);
    if (verdict == HeartbeatVerdict::kRecovered) {
      AppendLogLine(
        outBase,
        L"Crash event received but heartbeat is still advancing across multiple checks (hb0="
          + std::to_wstring(hb0)
          + L" hb1="
          + std::to_wstring(hb1)
          + L", check="
          + std::to_wstring(checks.done)
          + L", advances="
          + std::to_wstring(checks.advances)
          + L"); likely a handled first-chance exception"
          + (inHandler ? L" (" + thread + L" is still in its handler, and the game runs on)." : L".")
      );
      return FilterVerdict::kDeleteRecovered;
    }
    if (verdict == HeartbeatVerdict::kNotRecovered) {
      if (inHandler) {
        AppendLogLine(outBase, L"The heartbeat stopped while " + thread + L" was still in the handler of this exception (check="
          + std::to_wstring(checks.done) + L", advances=" + std::to_wstring(checks.advances) + L").");
      }
      return FilterVerdict::kKeepDump;
    }
    if (inHandler && !wasInHandler) {
      AppendLogLine(outBase, L"The heartbeat advanced, but " + thread
        + L" is still in the handler of this exception; checking on.");
    }
  }
}

// ADR-0055: the heartbeat at which the game stands still when a handler of this
// kept exception still runs: a freeze, not a crash to the desktop. 0 otherwise,
// and without the plugin's signal, since then the two look alike.
std::uint64_t StopInHandlerHeartbeat(
  const skydiag::helper::AttachedProcess& proc,
  const CrashEventInfo& info,
  HANDLE unhandledEvent) noexcept
{
  const bool stopped = proc.shm && unhandledEvent && !IsUnhandledExceptionSignaled(unhandledEvent) &&
    IsThreadHandlingException(proc.process, info.faultingTid, info.exceptionCode, info.exceptionAddr);
  return stopped ? proc.shm->header.last_heartbeat_qpc : 0u;
}

void ProcessValidCrashDump(
  const skydiag::helper::HelperConfig& cfg,
  const skydiag::helper::AttachedProcess& proc,
  const std::filesystem::path& outBase,
  const std::wstring& dumpPath,
  const std::wstring& ts,
  const CrashEventInfo& info,
  // ADR-0032: the plugin's signal as far as this exception goes
  // (UnhandledEventFor), not the process's event itself.
  HANDLE unhandledEvent,
  std::uint64_t stoppedInHandlerQpc,
  const skydiag::ForcedCloseMatch& forcedClose,
  const skydiag::helper::DumpProfile& writtenProfile,
  const CrashDumpCompleteness& dumpCompleteness,
  const PluginScanInputs& pluginScanInputs,
  nlohmann::json& secondFault,
  PendingCrashEtwCapture* pendingCrashEtw,
  PendingCrashAnalysis* pendingCrashAnalysis,
  std::wstring* pendingCrashViewerDumpPath)
{
  const auto etwPath = outBase / (kCrashDumpPrefix.data() + ts + L".etl");
  std::filesystem::path writtenManifestPath;
  const std::filesystem::path dumpFs(dumpPath);

  std::wcout << L"[SkyrimDiagHelper] Crash dump written: " << dumpPath << L"\n";

  {
    const std::string pluginScanJson = CollectPluginScanJson(pluginScanInputs, outBase);
    if (!pluginScanJson.empty()) {
      const auto pluginScanPath = dumpFs.parent_path() / (dumpFs.stem().wstring() + L"_PluginScan.json");
      const bool written = WriteTextFileUtf8(pluginScanPath, pluginScanJson);
      AppendLogLine(outBase,
        (written ? L"Plugin scan sidecar written: " : L"Plugin scan sidecar write failed: ") + pluginScanPath.wstring());
    }
  }
  // A driver reset moments before the crash can be why it crashed (ADR-0029).
  WriteGpuDriverEventsSidecar(outBase, dumpFs, proc.pid);
  // ADR-0036: A is kept now; a B posted meanwhile is recorded at once.
  (void)ProcessSecondFault(proc, outBase, info, "a_already_captured", nullptr, &secondFault);

  bool etwStarted = false;
  std::string etwStatus = cfg.enableEtwCaptureOnCrash ? "start_failed" : "disabled";
  if (cfg.enableEtwCaptureOnCrash && pendingCrashEtw && !pendingCrashEtw->active) {
    const std::wstring effectiveProfile = cfg.etwCrashProfile.empty() ? L"GeneralProfile" : cfg.etwCrashProfile;
    std::wstring etwErr;
    if (StartEtwCaptureWithProfile(cfg, outBase, effectiveProfile, &etwErr)) {
      etwStarted = true;
      etwStatus = "recording";

      pendingCrashEtw->active = true;
      pendingCrashEtw->etwPath = etwPath;
      pendingCrashEtw->manifestPath.clear();
      pendingCrashEtw->startedAtTick64 = GetTickCount64();
      pendingCrashEtw->captureSeconds = cfg.etwCrashCaptureSeconds;
      pendingCrashEtw->cleanupPending = false;
      pendingCrashEtw->stopAttempts = 0;
      pendingCrashEtw->nextCleanupAttemptTick64 = 0;

      AppendLogLine(
        outBase,
        L"ETW crash capture started (profile=" + effectiveProfile
          + L", seconds="
          + std::to_wstring(pendingCrashEtw->captureSeconds)
          + L").");
    } else {
      AppendLogLine(outBase, L"ETW crash capture start failed: " + etwErr);
    }
  }
  (void)ProcessSecondFault(proc, outBase, info, "a_already_captured", nullptr, &secondFault);

  if (cfg.enableIncidentManifest) {
    nlohmann::json ctx = nlohmann::json::object();
    ctx["reason"] = "crash_event";
    if (forcedClose.matched()) {
      // ADR-0022: an error of a game being closed. Retention keeps few of
      // these (IsForcedCloseCrashManifest), apart from the real crashes.
      ctx["forced_close"] = true;
    }
    if (IsUnhandledExceptionSignaled(unhandledEvent)) {
      // ADR-0032: the plugin saw the exception reach the top-level filter.
      ctx["unhandled_exception_signal"] = true;
    } else if (stoppedInHandlerQpc != 0u) {
      // Whether another crash ended the game after all is the analyzer's to say.
      ctx["stopped_in_handler"] = true;
    }
    if (!secondFault.is_null()) {
      // The lower filter may have returned after the standalone record was
      // first written. Sample again before writing A's manifest once.
      ResampleSecondFaultResumed(proc, info, &secondFault);
      try {
        ctx["second_fault"] = std::move(secondFault);
      } catch (...) {
        LogSecondFaultError(outBase, L"Could not add the second fault to the crash incident record.");
      }
    }
    const auto manifest = MakeIncidentManifestV1(
      "crash",
      ts,
      proc.pid,
      std::filesystem::path(dumpPath),
      std::nullopt,
      etwStarted ? std::optional<std::filesystem::path>(etwPath) : std::nullopt,
      etwStatus,
      info.stateFlags,
      ctx,
      &writtenProfile,
      /*recaptureDecision=*/nullptr,
      cfg,
      cfg.incidentManifestIncludeConfigSnapshot,
      &dumpCompleteness);
    const auto manifestPath = outBase / (L"SkyrimDiag_Incident_Crash_" + ts + L".json");
    if (WriteIncidentManifest(outBase, manifestPath, manifest)) {
      writtenManifestPath = manifestPath;
      if (etwStarted) {
        pendingCrashEtw->manifestPath = manifestPath;
      }
    }
  }

  // The viewer reuses the CLI's result. For a deferred crash, wait for
  // zero-exit filtering before starting it unless the live policy needs it.
  bool analysisRequested = false;
  auto requestAnalysis = [&] {
    if (analysisRequested || !cfg.autoAnalyzeDump) {
      return;
    }
    analysisRequested = true;
    std::wstring analyzeQueueErr;
    if (StartPendingCrashAnalysisTask(cfg, dumpPath, outBase, writtenManifestPath, pendingCrashAnalysis, &analyzeQueueErr)) {
      AppendLogLine(outBase, cfg.enableAutoRecaptureOnUnknownCrash
        ? L"Crash headless analysis queued for unknown-bucket recapture policy."
        : L"Crash headless analysis queued with tracked process lifetime.");
    } else {
      AppendLogLine(outBase, L"Crash headless analysis queue failed: " + analyzeQueueErr);
    }
  };
  if (cfg.enableAutoRecaptureOnUnknownCrash) {
    requestAnalysis();
  }
  bool normalExitDuringWait = false;
  if (cfg.autoOpenViewerOnCrash && forcedClose.matched()) {
    // ADR-0022: the player closed the game; this is no CTD to pop up for.
    // The headless analysis below still writes the report and summary.
    AppendLogLine(outBase, L"Skipped viewer auto-open: " + DescribeForcedCloseForLog(forcedClose) + L".");
  } else if (cfg.autoOpenViewerOnCrash) {
    if (!cfg.autoOpenCrashOnlyIfProcessExited) {
      requestAnalysis();
      StartDumpToolViewer(cfg, dumpPath, outBase, L"crash");
    } else if (proc.process) {
      const DWORD waitExitMs = static_cast<DWORD>(std::min<std::uint32_t>(cfg.autoOpenCrashWaitForExitMs, 10000u));
      const DWORD wExit = WaitForExitRecordingSecondFault(proc, outBase, info, waitExitMs);
      if (wExit == WAIT_OBJECT_0) {
        DWORD processExitCode = STILL_ACTIVE;
        if (!GetExitCodeProcess(proc.process, &processExitCode)) {
          processExitCode = 0xFFFFFFFFu;
        }
        // ADR-0032: this dump was just kept as a crash (it is latched right
        // after this, and its late recovery has not begun); an exit with code
        // 0 undoes that only when the plugin does not report it as not handled.
        const bool crashOutlivesZeroExit = DoesCapturedCrashOutliveZeroExit(
          /*crashLatched=*/true, IsUnhandledExceptionSignaled(unhandledEvent), /*lateRecoveryWithheld=*/false) ||
          IsStopInHandlerClosedByPlayer(cfg, proc.shm, stoppedInHandlerQpc);
        if (IsNormalExitForCapturedCrash(processExitCode, crashOutlivesZeroExit)) {
          normalExitDuringWait = true;
          AppendLogLine(
            outBase,
            L"Process exited with exit_code=0 during wait window; "
              L"suppressing deferred crash viewer; normal-exit cleanup will remove filtered crash artifacts (wait_ms="
              + std::to_wstring(waitExitMs)
              + L", dump="
              + dumpFs.filename().wstring()
              + L").");
        } else {
          requestAnalysis();
          const auto launch = StartDumpToolViewer(cfg, dumpPath, outBase, L"crash_exit");
          const bool viewerNow = launch == DumpToolViewerLaunchResult::kLaunched;
          if (viewerNow) {
            AppendLogLine(
              outBase,
              L"Auto-opened DumpTool viewer for crash after process exit during wait window (wait_ms="
                + std::to_wstring(waitExitMs)
                + L", dump="
                + dumpFs.filename().wstring()
                + L").");
          } else {
            AppendLogLine(
              outBase,
              L"Crash viewer auto-open attempt failed after process exit during wait window (wait_ms="
                + std::to_wstring(waitExitMs)
                + L", dump="
                + dumpFs.filename().wstring()
                + L").");
          }
        }
      } else if (wExit == WAIT_TIMEOUT) {
        const bool deferred = QueueDeferredCrashViewer(dumpPath, pendingCrashViewerDumpPath);
        AppendLogLine(
          outBase,
          L"Crash dump captured but process is still running after auto-open wait (wait_ms="
            + std::to_wstring(waitExitMs)
            + L", dump="
            + dumpFs.filename().wstring()
            + L"); "
            + (deferred ? L"deferring viewer to process exit." : L"deferred viewer queue unchanged."));
      } else {
        const DWORD le = GetLastError();
        const bool deferred = QueueDeferredCrashViewer(dumpPath, pendingCrashViewerDumpPath);
        AppendLogLine(
          outBase,
          L"Crash viewer auto-open wait failed (wait_ms="
            + std::to_wstring(waitExitMs)
            + L", err="
            + std::to_wstring(le)
            + L"); "
            + (deferred ? L"deferring viewer to process exit." : L"deferred viewer queue unchanged."));
      }
    } else {
      AppendLogLine(outBase, L"Crash viewer auto-open suppressed: missing process handle.");
    }
  }

  if (!normalExitDuringWait) {
    requestAnalysis();
  }

  (void)ProcessSecondFault(proc, outBase, info, "a_already_captured");
  ApplyRetentionFromConfig(cfg, outBase);
}

}

bool IsStopInHandlerClosedByPlayer(
  const skydiag::helper::HelperConfig& cfg,
  const skydiag::SharedLayout* shm,
  std::uint64_t stoppedInHandlerQpc) noexcept
{
  if (!shm || stoppedInHandlerQpc == 0u || shm->header.last_heartbeat_qpc != stoppedInHandlerQpc) {
    return false;
  }
  // The plugin records close requests after a crash too. The first poll reads
  // all of them that the ring still holds.
  QuitRequestWatcher requests;
  (void)requests.Poll(shm);
  return requests.CloseAfterStall(shm, stoppedInHandlerQpc, cfg.hangThresholdInGameSec);
}

void DiscardReleasedCrashDump(
  const std::filesystem::path& outBase,
  CrashCaptureState* crashState,
  std::wstring_view reason)
{
  if (!crashState || crashState->releasedDumpPath.empty()) {
    return;
  }
  const std::filesystem::path dumpPath(crashState->releasedDumpPath);
  const std::wstring filename = dumpPath.filename().wstring();
  if (crashState->releasedDumpPreserve) {
    AppendLogLine(
      outBase,
      L"Released crash dump kept (PreserveFilteredCrashDumps=1); " + std::wstring(reason) + L": " + filename);
  } else {
    const auto removal = RemoveFileAndObserve(dumpPath);
    AppendLogLine(
      outBase,
      (removal.existsAfter ? L"Released crash dump could not be removed; " : L"Released crash dump deleted; ")
        + std::wstring(reason) + L": " + filename);
  }
  ClearReleasedDump(*crashState);
}

bool IsCleanExitEvidenceRequired(
  const skydiag::helper::HelperConfig& cfg,
  const CrashCaptureState* crashState) noexcept
{
  return crashState &&
         cfg.enableCleanExitEvidenceQuarantine &&
         ShouldQuarantineCleanExitEvidence(0u, crashState->capturedInfo);
}

bool TryWriteCleanExitEvidenceRecord(
  const skydiag::helper::HelperConfig& cfg,
  const std::filesystem::path& outBase,
  CrashCaptureState* crashState,
  std::wstring_view context,
  const std::filesystem::path& dumpPath,
  CleanExitDumpState dumpState)
{
  if (!IsCleanExitEvidenceRequired(cfg, crashState)) {
    return false;
  }
  if (crashState->cleanExitEvidenceFinalized) {
    return true;
  }

  if (crashState->cleanExitEvidencePath.empty()) {
    crashState->cleanExitEvidencePath =
      outBase
      / (L"SkyrimDiag_CleanExitEvidence_"
         + Timestamp()
         + L"_"
         + std::to_wstring(crashState->capturedInfo.crashSeq)
         + L".json");
  }
  if (!crashState->cleanExitDumpIdentity.valid && !dumpPath.empty()) {
    TryCaptureDumpIdentity(dumpPath, &crashState->cleanExitDumpIdentity);
  }

  if (!WriteCleanExitEvidenceRecord(
        crashState->cleanExitEvidencePath,
        crashState->capturedInfo,
        crashState->cleanExitDumpIdentity,
        context,
        dumpState,
        crashState->cleanExitUnhandledSignalLeftSet)) {
    return false;
  }
  crashState->cleanExitEvidenceWritten = true;
  crashState->cleanExitEvidenceFinalized = IsFinalCleanExitDumpState(dumpState);
  return true;
}

const skydiag::SharedLayout* StableSharedSnapshot::layout() const noexcept
{
  if (byteSize < sizeof(skydiag::SharedLayout) || !storage) {
    return nullptr;
  }
  return std::launder(reinterpret_cast<const skydiag::SharedLayout*>(storage.get()));
}

std::size_t StableSharedSnapshot::size() const noexcept
{
  return byteSize;
}

void StableSharedSnapshot::AlignedByteDeleter::operator()(std::byte* ptr) const noexcept
{
  if (ptr) {
    ::operator delete(ptr, std::align_val_t{alignment});
  }
}

bool CaptureStableSharedSnapshot(
  const skydiag::SharedLayout* shm,
  std::size_t shmBytes,
  StableSharedSnapshot* out) noexcept
{
  if (!shm || !out || shmBytes < sizeof(skydiag::SharedLayout)) {
    return false;
  }

  out->storage.reset();
  out->byteSize = 0;
  constexpr std::size_t kSnapshotAlignment = alignof(skydiag::SharedLayout);
  const auto* extended = reinterpret_cast<const skydiag::ExtendedLayout*>(shm);
  const bool scripts = shmBytes >= sizeof(*extended) && extended->scripts.magic == skydiag::kScriptTraceMagic;
  const auto size = scripts ? sizeof(*extended) : sizeof(skydiag::SharedLayout);
  auto* rawStorage = static_cast<std::byte*>(::operator new(
    size,
    std::align_val_t{kSnapshotAlignment},
    std::nothrow));
  if (!rawStorage) {
    return false;
  }
  out->storage = StableSharedSnapshot::Storage(
    rawStorage,
    StableSharedSnapshot::AlignedByteDeleter{kSnapshotAlignment});
  out->byteSize = size;

  for (int attempt = 0; attempt < kStableSnapshotAttempts; ++attempt) {
    const std::uint32_t before = ReadCrashSequence(&shm->header);
    if ((before & 1u) != 0u) {
      SwitchToThread();
      continue;
    }

    auto* const snapshot =
      std::launder(reinterpret_cast<skydiag::SharedLayout*>(out->storage.get()));
    std::memset(snapshot, 0, size);
    std::memcpy(&snapshot->header, &shm->header, sizeof(snapshot->header));

    for (std::size_t i = 0; i < skydiag::kEventCapacity; ++i) {
      (void)CopyStableSeqlockEntry(&shm->events[i], &snapshot->events[i]);
    }

    auto* const resourceWriteIndex = reinterpret_cast<volatile LONG*>(
      const_cast<volatile std::uint32_t*>(&shm->resources.write_index));
    snapshot->resources.write_index = static_cast<std::uint32_t>(
      InterlockedCompareExchange(resourceWriteIndex, 0, 0));
    snapshot->resources.reserved = shm->resources.reserved;
    for (std::size_t i = 0; i < skydiag::kResourceCapacity; ++i) {
      (void)CopyStableSeqlockEntry(
        &shm->resources.entries[i],
        &snapshot->resources.entries[i]);
    }
    if (scripts) {
      auto& dest = reinterpret_cast<skydiag::ExtendedLayout*>(snapshot)->scripts;
      dest.magic = skydiag::kScriptTraceMagic;
      dest.write_index = extended->scripts.write_index;
      for (std::size_t i = 0; i < skydiag::kScriptCapacity; ++i) {
        (void)CopyStableSeqlockEntry(&extended->scripts.entries[i], &dest.entries[i]);
      }
    }

    MemoryBarrier();
    const std::uint32_t after = ReadCrashSequence(&shm->header);
    if (before == after &&
        (after & 1u) == 0u &&
        snapshot->header.crash_seq == after) {
      return true;
    }
    SwitchToThread();
  }

  out->storage.reset();
  out->byteSize = 0;
  return false;
}

bool TryClearRecoveredCrashFreeze(
  skydiag::SharedLayout* shm,
  std::uint32_t expectedCrashSeq) noexcept
{
  if (!shm || expectedCrashSeq == 0u || (expectedCrashSeq & 1u) != 0u) {
    return false;
  }

  if (ReadCrashSequence(&shm->header) != expectedCrashSeq) {
    return false;
  }

  InterlockedAnd(
    reinterpret_cast<volatile LONG*>(&shm->header.state_flags),
    ~static_cast<LONG>(skydiag::kState_Frozen));
  MemoryBarrier();

  if (ReadCrashSequence(&shm->header) != expectedCrashSeq) {
    // A newer crash began or committed while the recovered record was being
    // thawed. Restore the freeze so its evidence cannot be overwritten.
    InterlockedOr(
      reinterpret_cast<volatile LONG*>(&shm->header.state_flags),
      static_cast<LONG>(skydiag::kState_Frozen));
    return false;
  }
  return true;
}

bool ThawCrashCapture(
  const skydiag::helper::AttachedProcess& proc,
  std::uint32_t expectedCrashSeq) noexcept
{
  if (!proc.shmWritable) {
    return false;
  }
  // Only for the incident being let go: when a newer record is already there,
  // TryClearRecoveredCrashFreeze refuses and its signals must stay.
  if (ReadCrashSequence(&proc.shmWritable->header) == expectedCrashSeq) {
    if (proc.unhandledEvent) {
      ResetEvent(proc.unhandledEvent);
    }
    if (proc.dumpSettledEvent) {
      ResetEvent(proc.dumpSettledEvent);
    }
    // ADR-0036: before Frozen is lowered, so the next A's first B finds the
    // slot empty. Nothing to do without a B.
    if (proc.secondFault && fault::ReadState(*proc.secondFault) != fault::kEmpty) {
      ReleaseSecondFaultOf(proc, expectedCrashSeq);
    }
  }
  return TryClearRecoveredCrashFreeze(proc.shmWritable, expectedCrashSeq);
}

void DrainSecondFault(
  const HelperConfig& cfg,
  const AttachedProcess& proc,
  const std::filesystem::path& outBase,
  const CrashCaptureState& crashState,
  SecondFaultDrain when) noexcept
{
  auto* const slot = proc.secondFault;
  if (!slot) {
    return;
  }
  const LONG slotState = fault::ReadState(*slot);
  if (slotState != fault::kEmpty) {
    const bool stopping = when == SecondFaultDrain::kHelperStopping;
    const bool gameExited = when == SecondFaultDrain::kProcessExited ||
      (proc.process && WaitForSingleObject(proc.process, 0) == WAIT_OBJECT_0);
    const auto owner = fault::ReadOwner(*slot);
    CrashEventInfo current{};
    const bool haveCurrent = proc.shm && TryCaptureCommittedCrashInfo(&proc.shm->header, &current);
    const bool currentOwner = haveCurrent && current.crashSeq == owner;
    const bool ownerFrozen = currentOwner && (current.stateFlags & skydiag::kState_Frozen) != 0u;
    if (slotState == fault::kPosted) {
      const bool observed = crashState.capturedInfo.crashSeq == owner;
      // A's crash event is still to be handled: its dump or check comes first,
      // within B's hold.
      const bool aNotStarted = ownerFrozen && !observed && proc.crashEvent && !crashState.latched;
      if (stopping || gameExited || !aNotStarted || SecondFaultHoldExpired(*slot)) {
        const char* reason = gameExited ? "process_exited"
          : stopping ? "helper_stopped"
          : !currentOwner ? "a_mismatch"
          : !ownerFrozen ? "a_released"
          : (observed || crashState.latched) ? "a_already_captured"
          : "no_a_dump_yet";
        (void)ProcessSecondFault(
          proc, outBase, observed ? crashState.capturedInfo : current, reason, nullptr, nullptr, false);
      }
    } else if (slotState == fault::kSettled) {
      RefreshSecondFaultRecord(proc);
    } else if (gameExited) {
      // kWriting with the writer gone: a partly written slot is no record.
      InterlockedCompareExchange(&slot->state, fault::kEmpty, fault::kWriting);
    }
    // Emptied once its incident is over.
    if (stopping || gameExited || !ownerFrozen) {
      ClearSecondFault(proc);
    }
  }
  if (proc.secondFaultRetentionPending) {
    proc.secondFaultRetentionPending = false;
    try {
      ApplyRetentionFromConfig(cfg, outBase);
    } catch (...) {
      LogSecondFaultError(outBase, L"Could not schedule retention for the second fault record.");
    }
  }
}

skydiag::ForcedCloseMatch FindForcedCloseInSnapshot(
  const skydiag::SharedLayout* snapshot,
  std::size_t snapshotBytes) noexcept
{
  if (!snapshot || snapshotBytes < sizeof(skydiag::SharedLayout) || snapshot->header.magic != skydiag::kMagic ||
      snapshot->header.qpc_freq == 0u) {
    return {};
  }
  const auto& header = snapshot->header;
  std::uint32_t capacity = header.capacity;
  if (capacity == 0u || capacity > skydiag::kEventCapacity) {
    capacity = skydiag::kEventCapacity;
  }
  const auto toMs = [&](std::uint64_t qpc) {
    const std::uint64_t since = qpc > header.start_qpc ? qpc - header.start_qpc : 0u;
    return 1000.0 * static_cast<double>(since) / static_cast<double>(header.qpc_freq);
  };
  skydiag::ForcedCloseScanner scanner;
  const std::uint32_t writeIndex = header.write_index;
  const std::uint32_t begin = writeIndex > capacity ? writeIndex - capacity : 0u;
  for (std::uint32_t i = begin; i < writeIndex; ++i) {
    const auto& event = snapshot->events[i % capacity];
    // The snapshot marks an entry it could not copy stably with an odd seq.
    if ((event.seq & 1u) != 0u) {
      continue;
    }
    if (event.type == static_cast<std::uint16_t>(skydiag::EventType::kCloseRequest)) {
      scanner.AddCloseRequest(toMs(event.qpc), event.payload.a, event.payload.d);
    } else if (event.type == static_cast<std::uint16_t>(skydiag::EventType::kCrash)) {
      scanner.AddCrash(toMs(event.qpc));
    }
  }
  return scanner.Result();
}

bool IsCrashOnCrashLoggerThreadInSnapshot(
  const skydiag::SharedLayout* snapshot,
  std::size_t snapshotBytes,
  const CrashEventInfo& info) noexcept
{
  if (!snapshot || snapshotBytes < sizeof(skydiag::SharedLayout) || snapshot->header.magic != skydiag::kMagic ||
      info.faultingTid == 0u) {
    return false;
  }
  std::uint32_t capacity = snapshot->header.capacity;
  if (capacity == 0u || capacity > skydiag::kEventCapacity) {
    capacity = skydiag::kEventCapacity;
  }
  // The two events are pushed back to back; other threads' events may fall
  // between them, but not many.
  constexpr std::uint32_t kMaxEventsBack = 512u;
  const std::uint32_t writeIndex = snapshot->header.write_index;
  const std::uint32_t available = writeIndex > capacity ? capacity : writeIndex;
  const std::uint32_t scan = available > kMaxEventsBack ? kMaxEventsBack : available;
  bool sawCrash = false;
  for (std::uint32_t back = 1u; back <= scan; ++back) {
    const auto& event = snapshot->events[(writeIndex - back) % capacity];
    // The snapshot marks an entry it could not copy stably with an odd seq.
    if ((event.seq & 1u) != 0u || event.tid != info.faultingTid ||
        event.payload.a != info.exceptionCode || event.payload.b != info.exceptionAddr) {
      continue;
    }
    if (event.type == static_cast<std::uint16_t>(skydiag::EventType::kCrash)) {
      if (sawCrash) {
        return false;
      }
      sawCrash = true;
    } else if (event.type == static_cast<std::uint16_t>(skydiag::EventType::kCrashOnCrashLoggerThread)) {
      return true;
    }
  }
  return false;
}

CrashEventInfo ExtractCrashInfo(const skydiag::SharedHeader* shm) noexcept
{
  if (!shm) {
    return {};
  }
  auto info = BuildCrashEventInfo(
    shm->crash.exception_code,
    shm->crash.exception_addr,
    shm->crash.faulting_tid,
    shm->state_flags);
  info.crashSeq = ReadCrashSequence(shm);
  info.exceptionFlags = shm->crash.exception_record.ExceptionFlags;
  return info;
}

bool TryCaptureCommittedCrashInfo(
  const skydiag::SharedHeader* shm,
  CrashEventInfo* out) noexcept
{
  if (out) {
    *out = CrashEventInfo{};
  }
  if (!shm || !out) {
    return false;
  }

  for (int attempt = 0; attempt < kStableSnapshotAttempts; ++attempt) {
    const std::uint32_t before = ReadCrashSequence(shm);
    if (!IsCommittedCrashSequence(before)) {
      if ((before & 1u) != 0u) {
        SwitchToThread();
        continue;
      }
      return false;
    }

    skydiag::CrashInfo crash{};
    std::memcpy(&crash, &shm->crash, sizeof(crash));
    auto* const stateFlagsWord = reinterpret_cast<volatile LONG*>(
      const_cast<volatile std::uint32_t*>(&shm->state_flags));
    const auto stateFlags = static_cast<std::uint32_t>(
      InterlockedCompareExchange(stateFlagsWord, 0, 0));
    MemoryBarrier();
    const std::uint32_t after = ReadCrashSequence(shm);
    if (before == after && IsCommittedCrashSequence(after)) {
      *out = BuildCrashEventInfo(
        crash.exception_code,
        crash.exception_addr,
        crash.faulting_tid,
        stateFlags);
      out->crashSeq = after;
      out->exceptionFlags = crash.exception_record.ExceptionFlags;
      return true;
    }
    SwitchToThread();
  }
  return false;
}

bool TryWritePostExitCrashEvidenceRecord(
  const std::filesystem::path& outBase,
  const CrashEventInfo& info,
  DWORD exitCode,
  PostExitEvidenceReason reason)
{
  const auto ts = Timestamp();
  nlohmann::json j = nlohmann::json::object();
  j["schema"] = "skydiag.post_exit_crash_evidence.v1";
  switch (reason) {
    case PostExitEvidenceReason::kPublishedAfterFinalLivePoll:
      j["reason"] = "committed_fault_published_after_final_live_process_poll";
      break;
    case PostExitEvidenceReason::kDumpWriteFailed:
      j["reason"] = "committed_fault_dump_write_failed";
      break;
    case PostExitEvidenceReason::kDumpWriteFailedProcessExited:
      j["reason"] = "committed_fault_dump_write_failed_process_exited";
      break;
    case PostExitEvidenceReason::kReleasedFaultFollowedByAbnormalExit:
      j["reason"] = "released_fault_followed_by_abnormal_exit";
      break;
    case PostExitEvidenceReason::kReleasedFaultReportedUnhandled:
      j["reason"] = "released_fault_reported_unhandled";
      break;
  }
  j["captured_at"] = WideToUtf8(ts);
  j["capture_status"] = "metadata_only_process_already_exited";
  j["dump_captured"] = false;
  j["exit_code"] = exitCode;
  j["exception_code"] = info.exceptionCode;
  j["exception_addr"] = info.exceptionAddr;
  j["faulting_tid"] = info.faultingTid;
  j["state_flags"] = info.stateFlags;
  j["crash_seq"] = info.crashSeq;
  j["in_menu"] = info.inMenu;
  const auto path =
    outBase
    / (L"SkyrimDiag_PostExitCrashEvidence_"
       + ts
       + L"_"
       + std::to_wstring(info.crashSeq)
       + L".json");
  if (!WriteTextFileUtf8(path, DumpJsonForFile(j))) {
    AppendLogLine(
      outBase,
      L"Failed to write post-exit crash evidence metadata: " + path.wstring());
    return false;
  }
  std::wstring logLine;
  switch (reason) {
    case PostExitEvidenceReason::kPublishedAfterFinalLivePoll:
      logLine =
        L"Captured committed crash metadata after process exit; no live address space "
        L"remained for dump capture: ";
      break;
    case PostExitEvidenceReason::kDumpWriteFailed:
    case PostExitEvidenceReason::kDumpWriteFailedProcessExited:
      logLine = L"Recorded crash metadata after process exit for a crash whose dump could not be written: ";
      break;
    case PostExitEvidenceReason::kReleasedFaultFollowedByAbnormalExit:
      logLine =
        L"Recorded crash metadata after process exit for an exception released as handled before the "
        L"game exited abnormally: ";
      break;
    case PostExitEvidenceReason::kReleasedFaultReportedUnhandled:
      logLine =
        L"Recorded crash metadata after process exit for an exception released as handled that the "
        L"plugin then reported as not handled: ";
      break;
  }
  AppendLogLine(outBase, logLine + path.wstring());
  return true;
}

namespace {
std::atomic<std::uint64_t> g_lastCrashLoggerHotkeyTick64{ 0 };

enum class ThreadDumpWindowOutcome
{
  kNotApplicable,
  kWriteDumpAfterCheck,
  kExitedBeforeDump,
  kReleased,
  kSuperseded,
};

  // Right after Crash Logger's thread dump hotkey, a C++ exception or
  // breakpoint is most likely one of its thread dump's probes
  // (IsLikelyCrashLoggerThreadDumpFault): check that the game keeps running
  // before writing a dump, not after. Not for one on the game's main thread:
  // that is a crash Crash Logger is reporting, and it may end the game before
  // the check is done.
ThreadDumpWindowOutcome CheckCrashLoggerThreadDumpWindow(
  const skydiag::helper::HelperConfig& cfg,
  const skydiag::helper::AttachedProcess& proc,
  const std::filesystem::path& outBase,
  const CrashEventInfo& info,
  const skydiag::SharedLayout* dumpSnapshot,
  std::size_t dumpSnapshotBytes,
  const skydiag::ForcedCloseMatch& forcedClose,
  CrashCaptureState* crashState,
  nlohmann::json* secondFault)
{
  const std::uint64_t nowTick64 = GetTickCount64();
  const std::uint64_t lastCrashLoggerHotkeyTick64 = g_lastCrashLoggerHotkeyTick64.load(std::memory_order_relaxed);
  const bool inThreadDumpWindow = proc.process && proc.shm &&
    IsInCrashLoggerThreadDumpWindow(info.exceptionCode, nowTick64, lastCrashLoggerHotkeyTick64);
  const std::uint32_t mainThreadId = inThreadDumpWindow
    ? skydiag::helper::InferMainThreadIdFromSnapshot(dumpSnapshot, dumpSnapshotBytes).value_or(0u)
    : 0u;
  if (inThreadDumpWindow &&
      !IsLikelyCrashLoggerThreadDumpFault(
        info.exceptionCode, nowTick64, lastCrashLoggerHotkeyTick64, info.faultingTid, mainThreadId)) {
    AppendLogLine(
      outBase,
      L"This exception came within a minute of Crash Logger's thread dump hotkey, but on the game's main thread "
      L"(tid=" + std::to_wstring(mainThreadId)
        + L"), so it is not one of its thread dump's probes: writing the crash dump now.");
  } else if (inThreadDumpWindow) {
    FILETIME eventTime{};
    GetSystemTimeAsFileTime(&eventTime);
    const auto early = FilterFirstChanceException(
      cfg,
      proc.process,
      proc.crashEvent,
      UnhandledEventFor(proc, info, crashState),
      &proc.shm->header,
      info,
      outBase,
      crashState,
      SecondFaultFilter{proc, outBase, info, nullptr, 0, false, secondFault});
    (void)ProcessSecondFault(proc, outBase, info, "a_checked_first", nullptr, secondFault);
    if (early == FilterVerdict::kDeleteRecovered || early == FilterVerdict::kDeleteBenign) {
      const bool thawed = early == FilterVerdict::kDeleteRecovered && proc.shmWritable &&
        ThawCrashCapture(proc, info.crashSeq);
      if (crashState) {
        crashState->latched = false;
        // As weak as the release after a dump (ShouldReportReleasedCrashAtExit),
        // and a non-zero exit also needs Crash Logger's crash log to record it.
        NoteReleasedCrash(
          *crashState, info.crashSeq, ReleasedCrashOrigin::kOther,
          /*onBriefHeartbeat=*/early == FilterVerdict::kDeleteRecovered, ReleasedCrashWindow::kThreadDumpWindow);
        crashState->releasedForcedClose = forcedClose;
        crashState->releasedCrashEventFileTimeUtc =
          (static_cast<std::uint64_t>(eventTime.dwHighDateTime) << 32) | eventTime.dwLowDateTime;
      }
      AppendLogLine(
        outBase,
        std::wstring(L"No dump written: this exception came within a minute of Crash Logger's thread dump hotkey, "
                     L"whose thread dump probes each thread, and the game ")
          + (early == FilterVerdict::kDeleteRecovered ? L"kept running" : L"exited normally")
          + (early == FilterVerdict::kDeleteRecovered && !thawed ? L" (capture not thawed: a newer crash record is present)." : L"."));
      return ThreadDumpWindowOutcome::kReleased;
    }
    if (early == FilterVerdict::kRetryNewerCrash) {
      AppendLogLine(
        outBase,
        L"No dump written for the superseded thread-dump-window exception; immediately retrying the newer crash event.");
      return ThreadDumpWindowOutcome::kSuperseded;
    }
    // The filter keeps the dump when the game exited with a non-zero or
    // unreadable exit code. Its address space is gone then: MiniDumpWriteDump
    // can only fail and leave an empty file.
    const bool exitedBeforeDump = WaitForSingleObject(proc.process, 0) == WAIT_OBJECT_0;
    AppendLogLine(
      outBase,
      exitedBeforeDump
        ? L"The game exited after this exception, before a crash dump could be written."
        : L"The game did not keep running after this exception; writing the crash dump.");
    return exitedBeforeDump ? ThreadDumpWindowOutcome::kExitedBeforeDump : ThreadDumpWindowOutcome::kWriteDumpAfterCheck;
  }
  return ThreadDumpWindowOutcome::kNotApplicable;
}

enum class RecoveryCheckOutcome
{
  kNotApplicable,
  kWriteDumpAfterCheck,
  kWriteDumpForSecondFault,
  kExitedBeforeDump,
  kReleased,
  kSuperseded,
};

// ADR-0043: eligible first occurrences use the plugin's hold. ADR-0031
// remains available to repeated faults even without that capability.
RecoveryCheckOutcome CheckRecoveryBeforeDump(
  const skydiag::helper::HelperConfig& cfg,
  const skydiag::helper::AttachedProcess& proc,
  const std::filesystem::path& outBase,
  const CrashEventInfo& info,
  const skydiag::ForcedCloseMatch& forcedClose,
  CrashCaptureState* crashState,
  nlohmann::json* secondFault)
{
  if (!crashState || !proc.process || !proc.shm) {
    return RecoveryCheckOutcome::kNotApplicable;
  }
  const HANDLE unhandled = UnhandledEventFor(proc, info, crashState);
  const bool eligible = ShouldCheckFirstOccurrenceBeforeDump(
    info.exceptionCode, unhandled && proc.dumpSettledEvent && SecondFaultChannelReady(proc, info.crashSeq),
    proc.unhandledHold && WaitForSingleObject(proc.unhandledHold, 0) == WAIT_OBJECT_0,
    cfg.checkRecoveryBeforeCrashDump, cfg.preserveFilteredCrashDumps,
    (info.exceptionFlags & EXCEPTION_NONCONTINUABLE) != 0u);
  const auto path = SelectRecoveryCheckPath(
    IsRepeatedRecoveredFault(crashState->recoveredFaults, info.exceptionCode, info.exceptionAddr), eligible);
  const bool firstOccurrence = path == RecoveryCheckPath::kFirstOccurrence;
  if (firstOccurrence) {
    AppendLogLine(outBase, L"Checking whether the game handles this exception before writing a crash dump "
      L"(unhandled-exception signal and hold ready).");
  } else if (path == RecoveryCheckPath::kRepeated) {
    AppendLogLine(outBase, L"This exception (same code and address) was already released as handled at least "
      + std::to_wstring(kRepeatedRecoveredFaultMinCount)
      + L" times in this session; checking whether the game recovers before writing a crash dump.");
  } else {
    // ADR-0043: a code the recovery check covers, written first anyway. Say
    // which prerequisite was missing, so a dump pause can be traced.
    if (ShouldCheckFirstOccurrenceBeforeDump(info.exceptionCode, true, true, true, false)) {
      const wchar_t* why = L"the second-fault channel is not ready";
      if (!cfg.checkRecoveryBeforeCrashDump) {
        why = L"CheckRecoveryBeforeCrashDump=0";
      } else if (cfg.preserveFilteredCrashDumps) {
        why = L"PreserveFilteredCrashDumps=1";
      } else if ((info.exceptionFlags & EXCEPTION_NONCONTINUABLE) != 0u) {
        why = L"the exception is noncontinuable";
      } else if (!unhandled || !proc.dumpSettledEvent) {
        why = L"the unhandled-exception signal is not available for this exception";
      } else if (!proc.unhandledHold) {
        why = L"the plugin offers no hold (an older plugin, or CrashHookMode, UnhandledCrashHoldMs or "
              L"HeartbeatIntervalMs out of range)";
      } else if (WaitForSingleObject(proc.unhandledHold, 0) != WAIT_OBJECT_0) {
        why = L"the plugin's hold is not ready (SKSE plugins still loading, or the filter could not be placed)";
      }
      AppendLogLine(outBase, std::wstring(L"Writing the crash dump first: ") + why + L".");
    }
    return RecoveryCheckOutcome::kNotApplicable;
  }
  auto early = FilterFirstChanceException(
    cfg,
    proc.process,
    proc.crashEvent,
    unhandled,
    &proc.shm->header,
    info,
    outBase,
    crashState,
    SecondFaultFilter{proc, outBase, info, nullptr, 0, false, secondFault, cfg.checkRecoveryBeforeCrashDump});
  if ((early == FilterVerdict::kDeleteRecovered || early == FilterVerdict::kDeleteBenign) &&
      cfg.checkRecoveryBeforeCrashDump && SecondFaultHandlesReady(proc) && fault::ReadState(*proc.secondFault) == fault::kWriting) {
    // ClaimSlot marks the slot writing before publishing its owner.
    const auto deadline = GetTickCount64() + g_secondFaultPublicationWaitMs.load(std::memory_order_relaxed);
    AppendLogLine(outBase, L"Waiting for the second fault being published before releasing this capture.");
    ObserveCrashFilterWait(CrashFilterWait::kSecondFaultPublication);
    while (fault::ReadState(*proc.secondFault) == fault::kWriting) {
      const auto now = GetTickCount64();
      if (now >= deadline || WaitForSingleObject(proc.secondFaultPosted, static_cast<DWORD>(deadline - now)) != WAIT_OBJECT_0) {
        break;
      }
      ObserveCrashFilterWait(CrashFilterWait::kSecondFaultPublicationSignaled);
    }
  }
  if (early != FilterVerdict::kRetryNewerCrash && IsUnhandledExceptionSignaled(unhandled)) {
    NoteUnhandledSignal(outBase, info, crashState);
    early = FilterVerdict::kKeepDump;
  }
  if (early != FilterVerdict::kRetryNewerCrash && cfg.checkRecoveryBeforeCrashDump &&
      SecondFaultPostedFor(proc, info.crashSeq)) {
    if (!IsProcessStillActive(proc.process)) {
      AppendLogLine(outBase, L"A second unhandled fault was posted, but the game already exited before A could be dumped.");
      return RecoveryCheckOutcome::kExitedBeforeDump;
    }
    AppendLogLine(outBase, L"A second unhandled fault arrived during the recovery check. "
      L"Writing the original crash dump now, before settling the second fault.");
    return RecoveryCheckOutcome::kWriteDumpForSecondFault;
  }
  if (!cfg.checkRecoveryBeforeCrashDump) {
    (void)ProcessSecondFault(proc, outBase, info, "a_checked_first", nullptr, secondFault);
  }
  if (early == FilterVerdict::kDeleteRecovered || early == FilterVerdict::kDeleteBenign) {
    const bool thawed = early == FilterVerdict::kDeleteRecovered && proc.shmWritable &&
      ThawCrashCapture(proc, info.crashSeq);
    crashState->latched = false;
    // Keep ShouldReportReleasedCrashAtExit active for a worker-thread crash
    // whose main loop kept ticking briefly, without requiring Crash Logger's
    // crash log (releasedInThreadDumpWindow stays false).
    NoteReleasedCrash(
      *crashState, info.crashSeq, ReleasedCrashOrigin::kOther,
      /*onBriefHeartbeat=*/early == FilterVerdict::kDeleteRecovered, ReleasedCrashWindow::kOutsideThreadDump);
    crashState->releasedForcedClose = forcedClose;
    if (early == FilterVerdict::kDeleteRecovered) {
      NoteRecoveredFault(&crashState->recoveredFaults, info.exceptionCode, info.exceptionAddr);
    } else if (firstOccurrence) {
      (void)TryWriteCleanExitEvidenceRecord(cfg, outBase, crashState, L"first_occurrence_recovery_check", {},
        CleanExitDumpState::kNotWrittenBeforeExit);
    }
    AppendLogLine(
      outBase,
      std::wstring(firstOccurrence
        ? (early == FilterVerdict::kDeleteRecovered ? L"No dump written: the game handled this exception and "
                                                   : L"No dump written: the game ")
        : L"No dump written: this repeated exception was handled again and the game ")
        + (early == FilterVerdict::kDeleteRecovered ? L"kept running" : L"exited normally")
        + (early == FilterVerdict::kDeleteRecovered && !thawed
             ? L" (capture not thawed: a newer crash record is present)."
             : L"."));
    return RecoveryCheckOutcome::kReleased;
  }
  if (early == FilterVerdict::kRetryNewerCrash) {
    AppendLogLine(
      outBase,
      L"No dump written for the superseded exception; immediately retrying the newer crash event.");
    return RecoveryCheckOutcome::kSuperseded;
  }
  const bool exitedBeforeDump = WaitForSingleObject(proc.process, 0) == WAIT_OBJECT_0;
  const bool unhandledSignal = crashState->unhandledSignalCrashSeq == info.crashSeq;
  if (firstOccurrence) {
    AppendLogLine(outBase, exitedBeforeDump
      ? L"The game exited before a crash dump could be written."
      : (unhandledSignal ? L"The game did not handle this exception; writing the crash dump now."
                         : L"The game did not recover during the check. Writing the crash dump now."));
  } else {
    AppendLogLine(outBase, exitedBeforeDump
        ? L"The game exited after this repeated exception, before a crash dump could be written."
        : (unhandledSignal
             ? L"The game did not handle this repeated exception; writing the crash dump now."
             : L"The game did not recover from this repeated exception; writing the crash dump now."));
  }
  return exitedBeforeDump
    ? RecoveryCheckOutcome::kExitedBeforeDump
    : RecoveryCheckOutcome::kWriteDumpAfterCheck;
}

std::optional<std::uint32_t> CountCrashProcessThreads(std::uint32_t pid) noexcept
{
  const skydiag::UniqueHandle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0));
  if (snapshot.get() == INVALID_HANDLE_VALUE) {
    return std::nullopt;
  }

  THREADENTRY32 entry{};
  entry.dwSize = sizeof(entry);
  if (!Thread32First(snapshot.get(), &entry)) {
    return std::nullopt;
  }
  std::uint32_t count = 0;
  do {
    if (entry.th32OwnerProcessID == pid) {
      ++count;
    }
  } while (Thread32Next(snapshot.get(), &entry));
  if (GetLastError() != ERROR_NO_MORE_FILES) {
    return std::nullopt;
  }
  return count;
}

CrashDumpFailureState ObserveCrashDumpFailure(
  const skydiag::helper::AttachedProcess& proc, HANDLE unhandled, std::uint64_t gameImageBase) noexcept
{
  CrashDumpFailureState state{};
  const DWORD signalWait = unhandled ? WaitForSingleObject(unhandled, 0) : WAIT_FAILED;
  if (signalWait == WAIT_OBJECT_0) {
    state.signal = CrashDumpSignalState::kSet;
  } else if (signalWait == WAIT_TIMEOUT) {
    state.signal = CrashDumpSignalState::kNotSet;
  }

  const DWORD processWait = proc.process ? WaitForSingleObject(proc.process, 0) : WAIT_FAILED;
  if (processWait == WAIT_OBJECT_0) {
    state.process = CrashDumpProcessState::kExited;
    DWORD exitCode = 0;
    if (GetExitCodeProcess(proc.process, &exitCode)) {
      state.processCode = exitCode;
    }
  } else if (processWait == WAIT_TIMEOUT) {
    state.process = CrashDumpProcessState::kRunningMemoryNotChecked;
    if (gameImageBase != 0) {
      std::uint8_t bytes[2]{};
      if (ReadProcessMemory(proc.process, reinterpret_cast<const void*>(gameImageBase), bytes, sizeof(bytes), nullptr)) {
        state.process = CrashDumpProcessState::kRunningMemoryReadable;
      } else {
        state.processCode = GetLastError();
        state.process = CrashDumpProcessState::kRunningMemoryNotReadable;
      }
    }
  }
  state.threadCount = CountCrashProcessThreads(proc.pid);
  return state;
}

void LogCrashDumpProcessExit(const std::filesystem::path& outBase, const CrashDumpCompleteness& completeness)
{
  if (!completeness.process.error && !completeness.process.exited.value_or(false)) {
    return;
  }
  const auto attempt = std::to_wstring(completeness.attempt);
  if (completeness.process.error) {
    AppendLogLine(outBase, L"Crash dump attempt " + attempt + L" process check: " +
      (completeness.process.exited.has_value() ? L"GetExitCodeProcess" : L"WaitForSingleObject") +
      L" failed (error " + std::to_wstring(*completeness.process.error) + L").");
  }
  if (completeness.process.exited.value_or(false)) {
    const auto code = completeness.process.exitCode;
    AppendLogLine(outBase,
      L"The game had already ended when crash dump attempt " + attempt +
      L" finished (exit code " + (code ? std::to_wstring(*code) : L"unknown") +
      L"); the dump may be missing the crashing thread and other threads.");
  }
}

}  // namespace

void CheckWrittenCrashDump(
  const std::filesystem::path& outBase,
  const std::wstring& dumpPath,
  std::uint32_t faultingTid,
  CrashDumpCompleteness& completeness) noexcept
{
  try {
    std::wstring error;
    completeness.threads = CheckCrashDumpThreads(dumpPath, faultingTid, error);
    if (!completeness.threads) {
      AppendLogLine(outBase, L"Crash dump check: could not read the dump thread list (" + error + L").");
    } else if (!completeness.threads->hasCrashThread) {
      AppendLogLine(outBase,
        L"Crash dump check: the dump does not contain the crashing thread (tid " + std::to_wstring(faultingTid) +
        L"); it holds " + std::to_wstring(completeness.threads->count) + L" thread(s).");
    }
  } catch (...) {  // NOLINT(bugprone-empty-catch): diagnostics must not interrupt reporting a crash
  }
}

// The crash event was already consumed and reset, and the game has committed
// its record and will not signal again for this fault. Nothing would drive a
// later attempt, so a transient failure (sharing violation, momentary disk
// pressure) has to be retried here or the incident is lost outright.
bool WriteCrashDumpWithRetries(
  const skydiag::helper::AttachedProcess& proc,
  const std::filesystem::path& outBase,
  const std::wstring& dumpPath,
  const skydiag::SharedLayout* dumpSnapshot,
  std::size_t dumpSnapshotBytes,
  const skydiag::helper::DumpProfile& dumpProfile,
  bool exitedBeforeDump,
  std::uint64_t crashReceivedTick,
  HANDLE unhandled,
  std::wstring* dumpErrOut,
  skydiag::helper::DumpObjectMemoryStats* dumpMemoryOut,
  CrashDumpCompleteness* completeness)
{
  std::wstring dumpErr = exitedBeforeDump ? L"the game process had already exited" : L"";
  bool dumpOk = false;
  skydiag::helper::DumpObjectMemoryStats dumpMemory{};
  std::uint64_t lastKnownGameImageBase = 0;
  for (int attempt = 0; attempt < kDumpWriteAttempts && !exitedBeforeDump; ++attempt) {
    if (attempt > 0) {
      if (!ShouldAttemptDumpWrite(attempt, IsProcessStillActive(proc.process))) {
        AppendLogLine(
          outBase,
          L"Skipping remaining crash dump retries because the game process already exited; "
            L"its address space is gone and no dump can be produced.");
        break;
      }
      Sleep(kDumpRetryBackoffMs);
      AppendLogLine(
        outBase,
        L"Retrying crash dump write (attempt " + std::to_wstring(attempt + 1)
          + L" of " + std::to_wstring(kDumpWriteAttempts) + L").");
    }

    dumpErr.clear();
    CrashDumpAttemptTiming timing{};
    GetLocalTime(&timing.startedAt);
    timing.afterEventMs = GetTickCount64() - crashReceivedTick;
    try {
      AppendLogLine(outBase, FormatCrashDumpAttemptStarted(attempt + 1, timing));
    } catch (...) {  // NOLINT(bugprone-empty-catch): diagnostics must not prevent the dump attempt
    }
    std::uint64_t gameImageBase = 0;
    const std::uint64_t writeStart = GetTickCount64();
    dumpOk = internal::WriteDumpWithStreams(
      proc.process,
      proc.pid,
      dumpPath,
      dumpSnapshot,
      dumpSnapshotBytes,
      {},
      {},
      true,
      dumpProfile,
      /*isProcessSnapshot=*/false,
      &dumpErr,
      &dumpMemory,
      nullptr,
      &gameImageBase);
    timing.durationMs = GetTickCount64() - writeStart;
    if (dumpOk && completeness) {
      completeness->process = ObserveProcessExitAfterDump(proc.process);
      completeness->attempt = attempt + 1;
    }
    try {
      if (dumpOk) {
        AppendLogLine(outBase, FormatCrashDumpAttemptWritten(attempt + 1, timing));
      } else {
        if (gameImageBase != 0) {
          lastKnownGameImageBase = gameImageBase;
        }
        const auto state = ObserveCrashDumpFailure(proc, unhandled, lastKnownGameImageBase);
        AppendLogLine(outBase, FormatCrashDumpAttemptFailure(attempt + 1, dumpErr, timing));
        AppendLogLine(outBase, FormatCrashDumpFailureState(attempt + 1, state));
      }
    } catch (...) {  // NOLINT(bugprone-empty-catch): diagnostics must not interrupt crash capture
    }
    if (dumpOk) {
      if (attempt > 0) {
        AppendLogLine(
          outBase,
          L"Crash dump succeeded on attempt " + std::to_wstring(attempt + 1) + L".");
      }
      LogDumpCodeMemory(outBase, dumpMemory.code);
      break;
    }
  }
  *dumpErrOut = dumpErr;
  *dumpMemoryOut = dumpMemory;
  return dumpOk;
}

// No dump could be written for this crash event: the WER hint, and a thaw so
// a later CTD can still be recorded.
void HandleCrashDumpWriteFailure(
  const skydiag::helper::HelperConfig& cfg,
  const skydiag::helper::AttachedProcess& proc,
  const std::filesystem::path& outBase,
  const std::wstring& dumpPath,
  const std::wstring& dumpErr,
  const CrashEventInfo& info,
  std::uint64_t crashReceivedTick,
  CrashCaptureState* crashState,
  std::wstring* lastCrashDumpPath)
{
  AppendLogLine(outBase, FormatCrashDumpFailure(dumpErr, GetTickCount64() - crashReceivedTick));
  std::wcerr << L"[SkyrimDiagHelper] Crash dump failed: " << dumpErr << L"\n";
  bool werHintWriteFailed = false;
  if (cfg.enableWerDumpFallbackHint) {
    werHintWriteFailed = !WriteWerFallbackHint(outBase, WerFallbackReason::kDumpWriteFailed, 0);
    AppendLogLine(
      outBase,
      (werHintWriteFailed ? L"Could not write WER LocalDumps fallback hint: " : L"Wrote WER LocalDumps fallback hint: ")
        + (outBase / kWerFallbackHintFilename).wstring());
  }
  // Only the writer owns its .partial. The final path may belong to another capture.
  if (IsRegularFileForIo(dumpPath)) {
    AppendLogLine(outBase, L"Kept an existing dump at the failed destination: " +
      std::filesystem::path(dumpPath).filename().wstring());
  }
  if (lastCrashDumpPath) {
    lastCrashDumpPath->clear();
  }

  // Terminal state for this incident: no dump exists, so there is no evidence
  // left to protect. Leaving the game frozen would keep blackbox recording
  // stopped and, with strong-fault preservation active, would block every
  // later CTD from being published. Thawing restores normal capture.
  if (proc.shmWritable) {
    const bool thawed = ThawCrashCapture(proc, info.crashSeq);
    AppendLogLine(
      outBase,
      thawed
        ? L"Crash dump could not be written; thawed capture so a later CTD can still be recorded."
        : L"Crash dump could not be written; capture was not thawed because a newer crash record "
          L"is already present.");
  }
  if (crashState) {
    crashState->latched = false;
    crashState->dumpWriteFailedCrashSeq = info.crashSeq;
    crashState->dumpFailureWerHintWriteFailed = werHintWriteFailed;
    crashState->dumpWriteFailedProcessExited =
      proc.process && WaitForSingleObject(proc.process, 0) == WAIT_OBJECT_0;
    crashState->dumpWriteFailedTick64 = GetTickCount64();
  }
}

namespace {

// A crash event the shutdown or first-chance filter released: thaw the
// capture, keep, hold or delete the dump, and record the release.
void ReleaseFilteredCrashDump(
  const skydiag::helper::HelperConfig& cfg,
  const skydiag::helper::AttachedProcess& proc,
  const std::filesystem::path& outBase,
  const std::wstring& dumpPath,
  const CrashEventInfo& info,
  const skydiag::ForcedCloseMatch& forcedClose,
  FilterVerdict verdict,
  const PluginScanInputs& pluginScanInputs,
  std::wstring_view ts,
  const skydiag::helper::DumpProfile& writtenProfile,
  const CrashDumpCompleteness& dumpCompleteness,
  CrashCaptureState* crashState,
  std::wstring* lastCrashDumpPath,
  nlohmann::json& secondFault)
{
  // ADR-0036: the lower filter may have returned since B's record. Sampled
  // before the thaw below empties the slot.
  ResampleSecondFaultResumed(proc, info, &secondFault);
  if (verdict == FilterVerdict::kDeleteRecovered) {
    const bool thawed = ThawCrashCapture(proc, info.crashSeq);
    AppendLogLine(
      outBase,
      thawed
        ? L"Recovered first-chance exception thawed blackbox/resource capture for a later real CTD."
        : L"Recovered first-chance exception was not thawed because a newer crash record is already present.");
  } else if (verdict == FilterVerdict::kRetryNewerCrash) {
    AppendLogLine(
      outBase,
      L"Discarding the superseded first-chance dump state and immediately retrying the newer crash event.");
  }

  bool preserveFilteredDump = cfg.preserveFilteredCrashDumps;
  bool dumpRemovalHandled = false;
  if (verdict == FilterVerdict::kDeleteBenign) {
    const std::wstring_view context =
      (crashState && !crashState->cleanExitFilterContext.empty())
        ? std::wstring_view(crashState->cleanExitFilterContext)
        : std::wstring_view(L"filtered_exit");
    const bool evidenceRequired = IsCleanExitEvidenceRequired(cfg, crashState);
    if (evidenceRequired && cfg.preserveFilteredCrashDumps) {
      (void)TryWriteCleanExitEvidenceRecord(
        cfg,
        outBase,
        crashState,
        context,
        dumpPath,
        CleanExitDumpState::kPreserved);
      preserveFilteredDump = true;
    } else if (evidenceRequired) {
      const bool pendingWritten = TryWriteCleanExitEvidenceRecord(
        cfg,
        outBase,
        crashState,
        context,
        dumpPath,
        CleanExitDumpState::kPendingDelete);
      // Without a durable pending record, keep the dump as the fail-safe.
      preserveFilteredDump =
        ShouldPreserveFilteredDump(cfg.preserveFilteredCrashDumps, evidenceRequired, pendingWritten);
      if (!preserveFilteredDump) {
        const auto removal = RemoveFileAndObserve(dumpPath);
        dumpRemovalHandled = true;
        preserveFilteredDump = removal.existsAfter;
        const auto finalState = removal.existsAfter
          ? CleanExitDumpState::kDeleteFailed
          : CleanExitDumpState::kDiscarded;
        if (!TryWriteCleanExitEvidenceRecord(
              cfg,
              outBase,
              crashState,
              context,
              dumpPath,
              finalState)) {
          AppendLogLine(
            outBase,
            L"Clean-exit evidence finalization failed; the durable pending_delete record "
            L"does not claim an unobserved dump state.");
        }
        if (removal.existsAfter) {
          AppendLogLine(
            outBase,
            L"Filtered crash dump removal failed or could not be verified; preserving observed file state"
              + (removal.error
                   ? L" (err=" + std::to_wstring(removal.error.value()) + L")."
                   : L"."));
        }
      }
    }
  }
  // A release on a few seconds of heartbeat may still be followed by the
  // crash it was (ShouldReportReleasedCrashAtExit), so its dump is held
  // until that is settled (CrashCaptureState::releasedDumpPath).
  const bool holdReleasedDump = verdict == FilterVerdict::kDeleteRecovered && crashState;
  std::wstring heldDumpPath = dumpPath;
  if (preserveFilteredDump) {
    AppendLogLine(
      outBase,
      cfg.preserveFilteredCrashDumps
        ? L"Filtered dump file preserved without crash post-processing or capture latch "
          L"(PreserveFilteredCrashDumps=1)."
        : L"Clean-exit evidence metadata write failed; preserved the filtered dump as a fail-safe "
          L"without crash post-processing or capture latch.");
  } else if (holdReleasedDump) {
    // Held under its own name (ReleasedDumpPathFor): a helper that stops
    // before the release is settled leaves no dump that reads as a crash.
    const std::wstring releasedPath = ReleasedDumpPathFor(dumpPath);
    if (MoveFileExW(dumpPath.c_str(), releasedPath.c_str(), 0)) {
      RecordSessionDump(releasedPath);
      heldDumpPath = releasedPath;
    } else {
      AppendLogLine(
        outBase,
        L"Could not rename the released dump while it is held (err=" + std::to_wstring(GetLastError())
          + L"); keeping its crash name.");
    }
    AppendLogLine(
      outBase,
      L"Keeping the released dump until the game exits or outlives this exception: "
        + std::filesystem::path(heldDumpPath).filename().wstring());
  } else if (!dumpRemovalHandled) {
    const auto removal = RemoveFileAndObserve(dumpPath);
    if (removal.existsAfter) {
      preserveFilteredDump = true;
      AppendLogLine(
        outBase,
        L"Filtered crash dump removal failed or could not be verified; file remains on disk"
          + (removal.error
               ? L" (err=" + std::to_wstring(removal.error.value()) + L")."
               : L"."));
    }
  }
  if (lastCrashDumpPath) {
    lastCrashDumpPath->clear();
  }
  if (crashState) {
    crashState->latched = false;
    if (verdict != FilterVerdict::kRetryNewerCrash) {
      NoteReleasedCrash(
        *crashState, info.crashSeq, ReleasedCrashOrigin::kOther,
        /*onBriefHeartbeat=*/verdict == FilterVerdict::kDeleteRecovered,
        info.onCrashLoggerThread ? ReleasedCrashWindow::kCrashLoggerThread : ReleasedCrashWindow::kOutsideThreadDump);
      crashState->releasedForcedClose = forcedClose;
      if (info.onCrashLoggerThread) {
        crashState->releasedCrashEventFileTimeUtc = info.receivedFileTimeUtc;
      }
    }
    if (holdReleasedDump) {
      NoteRecoveredFault(&crashState->recoveredFaults, info.exceptionCode, info.exceptionAddr);
      if (info.onCrashLoggerThread) {
        NoteRecoveredFault(&crashState->crashLoggerThreadRecoveredFaults, info.exceptionCode, info.exceptionAddr);
      }
      crashState->releasedDumpPath = heldDumpPath;
      crashState->releasedDumpExceptionCode = info.exceptionCode;
      crashState->releasedDumpExceptionAddr = info.exceptionAddr;
      crashState->releasedDumpPreserve = preserveFilteredDump;
      // For the exit that reports this fault after all (PromoteReleasedCrashDump).
      crashState->releasedDumpContext = std::make_shared<const ReleasedDumpContext>(ReleasedDumpContext{
        pluginScanInputs,
        std::wstring(ts),
        proc.pid,
        info.stateFlags,
        info.faultingTid,
        writtenProfile,
        std::move(secondFault),
        dumpCompleteness,
      });
      StartLateRecovery(
        &crashState->releasedDumpRecovery,
        GetTickCount64(),
        proc.shm ? proc.shm->header.last_heartbeat_qpc : 0u);
    }
  }
  AppendLogLine(
    outBase,
    (preserveFilteredDump || holdReleasedDump)
      ? L"Filtered crash event consumed; dump kept, capture remains ready for a later CTD."
      : L"Filtered crash event consumed; dump deleted, capture remains ready for a later CTD.");
}

}  // namespace

void NoteCrashLoggerThreadDumpHotkeyPressed(std::uint64_t tick64) noexcept
{
  g_lastCrashLoggerHotkeyTick64.store(tick64, std::memory_order_relaxed);
}

bool HandleCrashEventTick(
  const skydiag::helper::HelperConfig& cfg,
  const skydiag::helper::AttachedProcess& proc,
  const std::filesystem::path& outBase,
  DWORD waitMs,
  CrashCaptureState* crashState,
  PendingCrashEtwCapture* pendingCrashEtw,
  PendingCrashAnalysis* pendingCrashAnalysis,
  std::wstring* lastCrashDumpPath,
  std::wstring* pendingHangViewerDumpPath,
  std::wstring* pendingCrashViewerDumpPath)
{
  if (!proc.crashEvent) {
    Sleep(waitMs);
    return false;
  }

  const DWORD w = WaitForSingleObject(proc.crashEvent, waitMs);
  if (w == WAIT_FAILED) {
    AppendLogLine(outBase, L"Crash event wait failed: " + std::to_wstring(GetLastError()));
    if (waitMs > 0) {
      Sleep(waitMs);
    }
    return false;
  }
  if (w != WAIT_OBJECT_0) {
    return false;
  }

  const std::uint64_t crashReceivedTick = GetTickCount64();
  CaptureMemory().Release(crashReceivedTick);
  SYSTEMTIME crashReceivedAt{};
  GetLocalTime(&crashReceivedAt);
  if (!ResetEvent(proc.crashEvent)) {
    AppendLogLine(outBase, L"Failed to reset crash event: " + std::to_wstring(GetLastError()));
  }

  if (crashState && crashState->latched) {
    AppendLogLine(outBase, L"Crash event signaled again; ignoring (already captured).");
    return true;
  }

  StableSharedSnapshot stableSnapshot{};
  const skydiag::SharedLayout* dumpSnapshot = nullptr;
  std::size_t dumpSnapshotBytes = 0;
  if (proc.shm) {
    if (!CaptureStableSharedSnapshot(proc.shm, proc.shmSize, &stableSnapshot)) {
      const bool processStillActive =
        proc.process && WaitForSingleObject(proc.process, 0) == WAIT_TIMEOUT;
      AppendLogLine(
        outBase,
        processStillActive
          ? L"Crash event snapshot was not stable; scheduling a retry before dump capture."
          : L"Crash event snapshot was not stable after process exit; allowing exit fallback handling.");
      if (processStillActive) {
        SetEvent(proc.crashEvent);
      }
      return false;
    }
    dumpSnapshot = stableSnapshot.layout();
    dumpSnapshotBytes = stableSnapshot.size();
  }

  auto info = ExtractCrashInfo(dumpSnapshot ? &dumpSnapshot->header : nullptr);
  info.onCrashLoggerThread = IsCrashOnCrashLoggerThreadInSnapshot(dumpSnapshot, dumpSnapshotBytes, info);
  {
    FILETIME received{};
    GetSystemTimeAsFileTime(&received);
    info.receivedFileTimeUtc = (static_cast<std::uint64_t>(received.dwHighDateTime) << 32) | received.dwLowDateTime;
  }
  if (!IsCommittedCrashSequence(info.crashSeq)) {
    AppendLogLine(
      outBase,
      L"Crash event rejected before dump capture because crash_seq is not a non-zero committed sequence "
        L"(crash_seq=" + std::to_wstring(info.crashSeq) + L").");
    return false;
  }
  if (crashState) {
    crashState->capturedInfo = info;
    ResetCleanExitEvidence(*crashState);
    crashState->cleanExitFilterContext.clear();
    crashState->cleanExitUnhandledSignalLeftSet = false;
    // An earlier released exception's held dump is not needed once this
    // newer crash has a dump of its own (the exit path only ever reports the
    // newest committed crash). Until then it is kept: if this dump cannot be
    // written (the game is already gone), it is the only dump of the crash.
  }
  AppendLogLine(
    outBase,
    L"Crash event signaled (exception_code=" + Hex32(info.exceptionCode)
      + L", exception_addr=" + Hex64(info.exceptionAddr)
      + L", tid=" + std::to_wstring(info.faultingTid)
      + L", crash_seq=" + std::to_wstring(info.crashSeq)
      + L")." + FormatCrashEventReceived(crashReceivedAt));
  const auto forcedClose = FindForcedCloseInSnapshot(dumpSnapshot, dumpSnapshotBytes);
  if (crashState) {
    crashState->forcedClose = forcedClose;
  }
  if (forcedClose.matched()) {
    AppendLogLine(
      outBase,
      L"This " + DescribeForcedCloseForLog(forcedClose)
        + L": an error while the game was being closed, not a CTD (the viewer will not open).");
  }

  // ADR-0032: this incident's dump is not settled yet. The event is cleared
  // when an incident is let go (ThawCrashCapture), but one that a newer crash
  // record superseded is never let go: left set, it would end the plugin's
  // hold of the crash that superseded it before that crash's dump is written.
  if (proc.dumpSettledEvent) {
    ResetEvent(proc.dumpSettledEvent);
  }
  EndHoldOfSignalLeftSetFault(proc, outBase, info, crashState);
  // ADR-0036: A first. A B posted already stays posted until A's dump (the
  // filters after it may dump B) or A's recovery-first check has begun.
  nlohmann::json secondFault;

  bool exitedBeforeDump = false;
  bool checkedRecoveryBeforeDump = false;
  bool interruptedForSecondFault = false;
  // ADR-0045: its handler may hold this thread past any check here, and then
  // end the game; only a dump written now can show what happened. Bounded, so
  // a thread that keeps faulting gets the usual checks.
  const bool crashLoggerThreadDumpFirst = info.onCrashLoggerThread && crashState &&
    crashState->crashLoggerThreadDumpsFirst < kCrashLoggerThreadDumpFirstLimit &&
    RecoveredFaultCount(crashState->crashLoggerThreadRecoveredFaults, info.exceptionCode, info.exceptionAddr) == 0u;
  if (info.onCrashLoggerThread && !crashLoggerThreadDumpFirst) {
    AppendLogLine(
      outBase,
      L"This exception is on one of Crash Logger's own threads, but such exceptions were already dumped first "
      L"this session or this one was handled before; checking it as usual.");
  }
  if (crashLoggerThreadDumpFirst) {
    ++crashState->crashLoggerThreadDumpsFirst;
    AppendLogLine(
      outBase,
      L"This exception is on one of Crash Logger's own threads (its freeze dump or its workers); writing the "
      L"crash dump first, as Crash Logger may end the game after it. If the game keeps running, the dump is held "
      L"for " + std::to_wstring(kCrashLoggerThreadFaultHoldMs / 1000u) + L" s.");
  } else switch (CheckCrashLoggerThreadDumpWindow(
    cfg, proc, outBase, info, dumpSnapshot, dumpSnapshotBytes, forcedClose, crashState, &secondFault)) {
    case ThreadDumpWindowOutcome::kReleased:
      // Released without a dump: the exit path would take an older held dump
      // for this exception's.
      DiscardReleasedCrashDump(outBase, crashState, L"a newer crash event arrived");
      return true;
    case ThreadDumpWindowOutcome::kSuperseded:
      return true;
    case ThreadDumpWindowOutcome::kExitedBeforeDump:
      exitedBeforeDump = true;
      checkedRecoveryBeforeDump = true;
      break;
    case ThreadDumpWindowOutcome::kWriteDumpAfterCheck:
      checkedRecoveryBeforeDump = true;
      break;
    case ThreadDumpWindowOutcome::kNotApplicable:
      switch (CheckRecoveryBeforeDump(cfg, proc, outBase, info, forcedClose, crashState, &secondFault)) {
        case RecoveryCheckOutcome::kNotApplicable:
          break;
        case RecoveryCheckOutcome::kReleased:
          DiscardReleasedCrashDump(outBase, crashState, L"a newer crash event arrived");
          return true;
        case RecoveryCheckOutcome::kSuperseded:
          return true;
        case RecoveryCheckOutcome::kExitedBeforeDump:
          exitedBeforeDump = true;
          checkedRecoveryBeforeDump = true;
          break;
        case RecoveryCheckOutcome::kWriteDumpForSecondFault:
          // Judge A after settling B. A resumed B can release A on the heartbeat.
          interruptedForSecondFault = true;
          break;
        case RecoveryCheckOutcome::kWriteDumpAfterCheck:
          checkedRecoveryBeforeDump = true;
          break;
      }
      break;
  }

  const auto ts = AvailableCaptureTimestamp(outBase, kCrashDumpPrefix, Timestamp());
  const auto dumpPath = (outBase / (kCrashDumpPrefix.data() + ts + L".dmp")).wstring();
  const auto dumpProfile = skydiag::helper::ResolveDumpProfile(
    cfg.dumpMode,
    skydiag::helper::CaptureKind::Crash,
    cfg.dumpAllModuleCode);
  std::wstring dumpErr;
  skydiag::helper::DumpObjectMemoryStats dumpMemory{};
  CrashDumpCompleteness dumpCompleteness{};
  const bool dumpOk = WriteCrashDumpWithRetries(
    proc, outBase, dumpPath, dumpSnapshot, dumpSnapshotBytes, dumpProfile, exitedBeforeDump, crashReceivedTick,
    UnhandledEventFor(proc, info, crashState), &dumpErr, &dumpMemory, &dumpCompleteness);
  const SecondFaultFilter secondFaultFilter{
    proc, outBase, info, &dumpProfile, info.crashSeq, cfg.maxSecondFaultDumps != 0u, &secondFault};
  std::optional<PluginScanInputs> scanBeforeSettlement;
  if (SecondFaultPostedFor(proc, info.crashSeq)) {
    if (dumpOk) {
      try {
        scanBeforeSettlement = CollectPluginScanInputs(proc);
      } catch (const std::exception&) {
        LogSecondFaultError(outBase, L"Could not collect plugin scan inputs while the second fault was held.");
      }
    }
    (void)ProcessSecondFault(proc, outBase, info, dumpOk ? nullptr : "a_dump_failed", &secondFaultFilter, &secondFault);
  }
  // ADR-0032: written or given up, the dump is settled. The plugin holds the
  // crashing thread in the top-level filter until this, so that the game does
  // not end while the dump is still to be written.
  if (proc.dumpSettledEvent) {
    SetEvent(proc.dumpSettledEvent);
  }
  if (!dumpOk || checkedRecoveryBeforeDump || !proc.process) {
    (void)ProcessSecondFault(
      proc,
      outBase,
      info,
      !dumpOk ? "a_dump_failed" : checkedRecoveryBeforeDump ? "a_checked_first" : "a_already_captured",
      nullptr,
      &secondFault);
  }

  if (!dumpOk) {
    const bool recoveryCheckPrecededDump = checkedRecoveryBeforeDump || interruptedForSecondFault;
    if (recoveryCheckPrecededDump && crashState && !crashState->releasedDumpPath.empty() &&
        crashState->releasedDumpExceptionCode == info.exceptionCode &&
        crashState->releasedDumpExceptionAddr == info.exceptionAddr) {
      // An earlier held dump of this same repeated fault came from a handled
      // probe, not a dying game; do not promote it as this crash's dump.
      DiscardReleasedCrashDump(
        outBase,
        crashState,
        L"the current dump failed after a recovery check at the same code and address");
    }
    HandleCrashDumpWriteFailure(cfg, proc, outBase, dumpPath, dumpErr, info, crashReceivedTick, crashState, lastCrashDumpPath);
    if (crashState && !crashState->releasedDumpPath.empty()) {
      AppendLogLine(
        outBase,
        L"Keeping the dump held from the exception released before this one: it may be the only dump of this "
        L"crash (" + std::filesystem::path(crashState->releasedDumpPath).filename().wstring() + L").");
    }
    return true;
  }
  DiscardReleasedCrashDump(outBase, crashState, L"a newer crash's dump was written");

  if (lastCrashDumpPath) {
    *lastCrashDumpPath = dumpPath;
  }

  // Read these while the game is still alive: the filters below wait for it to
  // exit, after which its exe path and module list can no longer be queried.
  const PluginScanInputs pluginScanInputs = scanBeforeSettlement ? std::move(*scanBeforeSettlement) : CollectPluginScanInputs(proc);

  auto verdict = FilterVerdict::kKeepDump;
  if (proc.process) {
    if (checkedRecoveryBeforeDump) {
      if (WaitForSingleObject(proc.process, 0) == WAIT_OBJECT_0) {
        DWORD exitCode = STILL_ACTIVE;
        if (TryReadExitCode(proc.process, outBase, &exitCode)) {
          verdict = ClassifyExitCodeVerdictWithContext(
            cfg, exitCode, UnhandledEventFor(proc, info, crashState), info, outBase, L"post_dump_exit_check", -1,
            crashState);
        }
      }
    } else {
      verdict = FilterShutdownException(
        cfg,
        proc.process,
        proc.crashEvent,
        UnhandledEventFor(proc, info, crashState),
        proc.shm ? &proc.shm->header : nullptr,
        info,
        outBase,
        crashState,
        secondFaultFilter);
      if (verdict == FilterVerdict::kKeepDump && proc.shm) {
        verdict = FilterFirstChanceException(
          cfg,
          proc.process,
          proc.crashEvent,
          UnhandledEventFor(proc, info, crashState),
          &proc.shm->header,
          info,
          outBase,
          crashState,
          secondFaultFilter);
      }
    }
    (void)ProcessSecondFault(
      proc,
      outBase,
      info,
      verdict == FilterVerdict::kKeepDump          ? "a_already_captured"
        : verdict == FilterVerdict::kRetryNewerCrash ? "a_superseded"
                                                     : "a_released",
      nullptr,
      &secondFault);
  }
  try {
    LogCrashDumpProcessExit(outBase, dumpCompleteness);
  } catch (...) {  // NOLINT(bugprone-empty-catch): diagnostics must not interrupt crash capture
  }
  // A released fault may still signal UNHANDLED before thaw. Leave reading
  // that dump to the exit path if it is promoted.
  if (verdict == FilterVerdict::kKeepDump) {
    CheckWrittenCrashDump(outBase, dumpPath, info.faultingTid, dumpCompleteness);
  }
  if (verdict != FilterVerdict::kKeepDump) {
    ReleaseFilteredCrashDump(
      cfg,
      proc,
      outBase,
      dumpPath,
      info,
      forcedClose,
      verdict,
      pluginScanInputs,
      ts,
      WrittenDumpProfile(dumpProfile, dumpMemory),
      dumpCompleteness,
      crashState,
      lastCrashDumpPath,
      secondFault);
    return true;
  }
  // A kept crash takes the exit's viewer from an earlier hang capture. One
  // released above as a handled exception does not: the hang's viewer was
  // dropped for it before, and then no viewer opened at the exit at all.
  if (pendingHangViewerDumpPath) {
    pendingHangViewerDumpPath->clear();
  }

  // The profile the kept dump was written with, for its manifest (ADR-0023).
  const auto writtenProfile = WrittenDumpProfile(dumpProfile, dumpMemory);
  const HANDLE unhandledEvent = UnhandledEventFor(proc, info, crashState);
  const auto stoppedInHandlerQpc = StopInHandlerHeartbeat(proc, info, unhandledEvent);

  ProcessValidCrashDump(
    cfg,
    proc,
    outBase,
    dumpPath,
    ts,
    info,
    unhandledEvent,
    stoppedInHandlerQpc,
    forcedClose,
    writtenProfile,
    dumpCompleteness,
    pluginScanInputs,
    secondFault,
    pendingCrashEtw,
    pendingCrashAnalysis,
    pendingCrashViewerDumpPath);

  if (crashState) {
    crashState->latched = ShouldLatchCrashCapture(verdict);
    crashState->stoppedInHandlerQpc = stoppedInHandlerQpc;
    if (crashState->latched && proc.shm) {
      crashState->latchedHeartbeatQpc = proc.shm->header.last_heartbeat_qpc;
      StartLateRecovery(&crashState->lateRecovery, GetTickCount64(), proc.shm->header.last_heartbeat_qpc);
    }
  }
  AppendLogLine(outBase, L"Crash captured; waiting for process exit.");
  return true;
}

}
