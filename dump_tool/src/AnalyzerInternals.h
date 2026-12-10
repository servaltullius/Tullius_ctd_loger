#pragma once

#include "AddressLibrary.h"
#include "Analyzer.h"
#include "MinidumpUtil.h"
#include "MainThreadWait.h"
#include "ModalDialogWait.h"
#include "WctTypes.h"
#include "Utf.h"

#include <Windows.h>

#include <DbgHelp.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace skydiag::dump_tool {
class AddressResolver;
class GameLockFunctionMatcher;
}  // namespace skydiag::dump_tool

namespace skydiag::dump_tool::internal {

namespace stackwalk_internal {
struct MinidumpMemoryView;
}  // namespace stackwalk_internal

// The Crash Logger SKSE plugin's own DLL (CrashLogger.dll, or CrashLoggerSSE.dll
// in older builds), by file name.
inline bool IsCrashLoggerModuleName(std::wstring_view filename)
{
  const auto lower = minidump::WideLower(filename);
  return lower == L"crashlogger.dll" || lower == L"crashloggersse.dll";
}

inline std::wstring DecodePackedShortText(std::uint64_t b, std::uint64_t c, std::uint64_t d, bool isUtf8 = false)
{
  char bytes[24]{};
  std::memcpy(bytes, &b, sizeof(b));
  std::memcpy(bytes + sizeof(b), &c, sizeof(c));
  std::memcpy(bytes + sizeof(b) + sizeof(c), &d, sizeof(d));
  bytes[23] = '\0';
  // Older writers could leave a partial UTF-8 character at the end.
  return isUtf8 ? Utf8ToWide(bytes) : WidenBytes(bytes);
}

inline bool IsActionableModuleName(std::wstring_view moduleName)
{
  return !moduleName.empty() &&
         !minidump::IsSystemishModule(moduleName) &&
         !minidump::IsExternalSoftwareModule(moduleName) &&
         !minidump::IsGameExeModule(moduleName);
}

std::wstring EventTypeName(std::uint16_t t);

std::wstring FormatEventDetail(std::uint16_t type, std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d);

std::optional<std::uint32_t> InferMainThreadIdFromEvents(const std::vector<EventRow>& events);

std::optional<double> InferHeartbeatAgeFromEventsSec(const std::vector<EventRow>& events);

// lastHeartbeatMs: the last main-thread heartbeat (-1 = unknown). Game-state
// times are measured to it when it is later than the newest event.
BlackboxFreezeSummary BuildBlackboxFreezeSummary(
  const std::vector<EventRow>& events,
  bool loadingContext,
  double lastHeartbeatMs = -1.0,
  std::optional<double> captureMs = std::nullopt);

// ADR-0022: the close request the newest Crash event followed
// (ForcedCloseScanner: the quit flag at any time before it, the others at
// most kForcedCloseCrashWindowMs before it); detected is false without one.
ForcedCloseInfo DetectForcedClose(
  const std::vector<EventRow>& events,
  std::optional<double> crashTimeMs = std::nullopt);

// ADR-0035: the newest close request in the blackbox that set the game's
// quit flag (IsQuitFlagCloseRequest); detected is false without one.
QuitBeforeFreezeInfo DetectQuitRequest(const std::vector<EventRow>& events);

// ADR-0035: sets out.quit_before_freeze for a freeze (hangLike) with no
// exception and no validated clean exit, from out.events.
void DetectSlowShutdown(bool hangLike, AnalysisResult& out);

// A capture left out of the crash history and its statistics: a validated
// clean exit, a forced close (ADR-0022), a slow shutdown (ADR-0035).
bool KeepsOutOfCrashHistory(const AnalysisResult& out);

// ADR-0025: the newest SaveLoadStart and whether a SaveLoadEnd followed it.
// Fills the blackbox part of SaveLoadInfo; the history counts stay 0.
SaveLoadInfo DetectSaveLoad(
  const std::vector<EventRow>& events,
  std::optional<double> crashTimeMs = std::nullopt);
// The save name a SaveLoadStart carries in b..d, read as UTF-8 (else ANSI).
std::wstring DecodeSaveLoadName(std::uint64_t b, std::uint64_t c, std::uint64_t d);
// Whether this capture is a failed load for crash_history.json: a crash or an
// automatic freeze capture before the load finished. A manual capture may be
// taken during a load that would have finished.
bool CountsAsFailedLoad(const AnalysisResult& r);
// Where a failed load failed, for counting places: the faulting module and
// offset; without a module, what the faulting instruction did (a null read,
// a jump into data); for a freeze, its wait bucket. Not the crash bucket: that
// holds the callers too, and one fault reached from two call paths is one place.
std::string SaveLoadFailurePlace(const AnalysisResult& r);
// SaveLoadInfo::attempt_key for a save in play: "<pid>-<session start QPC>-
// <SaveLoadStart's ring index>", all hex. Empty without a save or a session.
std::string SaveLoadAttemptKey(const AnalysisResult& r);

FirstChanceSummary BuildFirstChanceSummary(
  const std::vector<EventRow>& events,
  bool loadingContext,
  std::optional<double> captureMs = std::nullopt);

std::wstring ResourceKindFromPath(std::wstring_view path);

// exceptionContext: the faulting context from the exception stream. The
// exception thread's scan starts at its Rsp when that lies in the captured
// stack: by the time the dump is written the thread is inside the crash
// handlers (Crash Logger, WER), and their frames below the fault would
// otherwise take the heaviest slots. No default: a caller passes nullptr
// only when the dump has no exception context.
std::vector<SuspectItem> ComputeStackScanSuspects(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<minidump::ModuleInfo>& modules,
  const std::vector<std::uint32_t>& targetTids,
  std::uint32_t exceptionTid,
  i18n::Language lang,
  const CONTEXT* exceptionContext);

std::vector<std::uint32_t> FindThreadsWithNearStackModule(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<minidump::ModuleInfo>& modules,
  std::wstring_view moduleFilename,
  std::size_t maxSlots,
  std::wstring_view modulePath = {});

struct GameLockStackwalk
{
  GameLockFunctionMatcher& functions;
  std::vector<FrameRegisters> main_registers;
  std::vector<ThreadTopFrames> extra_threads;
};

bool TryComputeStackwalkSuspects(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<minidump::ModuleInfo>& modules,
  const std::vector<std::uint32_t>& targetTids,
  std::uint32_t preferredTid,
  std::uint32_t excTid,
  const std::optional<CONTEXT>& excCtx,
  const std::vector<minidump::ThreadRecord>& threads,
  i18n::Language lang,
  AnalysisResult& out,
  std::uint32_t modalProbeTid = 0,
  std::vector<ModalStackFrame>* outModalProbeFrames = nullptr,
  const std::vector<std::uint32_t>* sideTids = nullptr,
  std::vector<ThreadTopFrames>* outSideFrames = nullptr,
  const AddressResolver* gameFunctions = nullptr,
  const stackwalk_internal::MinidumpMemoryView* sharedDumpMemory = nullptr,
  GameLockStackwalk* lockWalk = nullptr);

// Whether a pointer scan of the raw stack follows a stack walk that named no
// suspect (ComputeSuspects).
enum class StackScanChoice : std::uint8_t
{
  kScan,
  // ADR-0015: the walk reached the thread start and its only plugin frames
  // wrap the thread's entry.
  kSkipThreadEntryHooksOnly,
  // ADR-0034: the crashing thread's own walk reached its start with no plugin
  // on it (policy::SkipStackScanAfterCompleteWalk).
  kSkipCompleteWalk,
};
StackScanChoice ChooseStackScan(const AnalysisResult& out, bool hangLike);

// What crash_logger_thread_dump_deadlock reads from the dump itself.
struct CrashLoggerThreadDumpProbe
{
  // The thread other than the main thread and the lock owner with the most
  // Crash Logger return addresses on its stack (raw scan; Crash Logger ships
  // no PDB, so it is matched by module); 0 when none.
  std::uint32_t crash_logger_tid = 0;
  std::wstring crash_logger_module;
  // MainThreadLockOwnerInfo::ip_state of the lock owner.
  std::string owner_ip_state;
};

CrashLoggerThreadDumpProbe ProbeCrashLoggerThreadDump(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<minidump::ModuleInfo>& modules,
  const std::vector<minidump::ThreadRecord>& threads,
  std::uint32_t mainTid,
  std::uint32_t ownerTid,
  const stackwalk_internal::MinidumpMemoryView* sharedDumpMemory = nullptr);

// ADR-0021: the engine-lock facts a freeze signature matches on: the game
// threads waiting in a delay (out.game_lock_waits), the wait-for cycle, and a
// reader of the game executable's writable data that the dump itself holds.
void FillGameLockSignatureInput(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<minidump::ModuleInfo>& modules,
  const AnalysisResult& out,
  SignatureMatchInput& input,
  const std::shared_ptr<const stackwalk_internal::MinidumpMemoryView>& sharedDumpMemory = nullptr);

// What engine_spin_nan reads from the dump for one thread: a floating-point
// compare loop at its instruction pointer (EngineSpinLoop.h), from the code
// bytes the dump holds or else the matching local image, and whether the
// compared XMM register (low lane, from the thread's own context) is NaN.
struct FloatCompareSpinProbe
{
  bool loop_found = false;
  bool nan = false;
  std::uint64_t rip = 0;
  std::string compare;       // comiss / ucomiss / comisd / ucomisd
  std::string nan_register;  // e.g. "xmm0"
  std::uint64_t nan_bits = 0;
  std::uint32_t mxcsr = 0;
};

FloatCompareSpinProbe ProbeFloatCompareSpin(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<minidump::ModuleInfo>& modules,
  const std::vector<minidump::ThreadRecord>& threads,
  std::uint32_t tid,
  const stackwalk_internal::MinidumpMemoryView* sharedDumpMemory = nullptr);

// ADR-0019: an access violation's faulting instruction, decoded from the
// code bytes the dump holds at the exception address and checked against the
// exception record with the faulting context's registers (FaultInstruction.h).
// Not for a fault inside Crash Logger (its own memory probes).
FaultInstructionInfo ProbeFaultInstruction(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<minidump::ModuleInfo>& modules,
  const std::vector<minidump::ThreadRecord>& threads,
  const AnalysisResult& out,
  const std::optional<CONTEXT>& excCtx,
  const stackwalk_internal::MinidumpMemoryView* sharedDumpMemory = nullptr);

// ADR-0033: for a bad_pointer whose base register held a FormID, the form the
// game's FormID table gives for it, through the lookup the helper added to
// the dump; sets the fault instruction's base_value_form. library: the
// dump's Address Library (where TESForm::allForms is), null or empty when
// the dump has none.
void ResolveFormIdBaseValue(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<minidump::ModuleInfo>& modules,
  const std::vector<minidump::ThreadRecord>& threads,
  const AddressLibrary* library,
  AnalysisResult& out,
  const stackwalk_internal::MinidumpMemoryView* sharedDumpMemory = nullptr);

// ADR-0024: for a bad_jump into freed code, whose hook stub the target was,
// from the helper's record in the dump (kMinidumpUserStream_HookPages); sets
// out.freed_hook and the fault instruction's freed_hook_* fields.
void ResolveFreedHookOwner(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<minidump::ModuleInfo>& modules,
  AnalysisResult& out);

// ADR-0016: the crash ran the int3 padding of a hook stub that was being
// written; detected only for EXCEPTION_BREAKPOINT outside every module.
HookStubRaceInfo DetectHookStubRace(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<minidump::ModuleInfo>& modules,
  const std::vector<minidump::ThreadRecord>& threads,
  const AnalysisResult& out,
  const std::optional<CONTEXT>& excCtx,
  const stackwalk_internal::MinidumpMemoryView* sharedDumpMemory = nullptr);

void ComputeCrashBucket(AnalysisResult& out);
// After freeze_analysis is built: a lock_owner_wait or
// crash_logger_thread_dump_deadlock is keyed by the lock owner instead of the
// main thread's wait. True when that changed crash_bucket_key.
bool RekeyLockOwnerFreezeBucket(AnalysisResult& out);

}  // namespace skydiag::dump_tool::internal
