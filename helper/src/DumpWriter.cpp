#include "DumpWriterInternal.h"
#include "SkyrimDiagHelperProgress.h"

#include <Windows.h>

#include <DbgHelp.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <exception>
#include <iterator>
#include <optional>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "AddressLibraryFile.h"
#include "CrashObjectMemory.h"
#include "GpuDriverEvents.h"
#include "GpuMemory.h"
#include "HangObjectMemory.h"
#include "HelperLog.h"
#include "HookPageRecord.h"
#include "ModuleUnwindMemory.h"
#include "SkyrimDiagLongPath.h"
#include "SkyrimDiagProtocol.h"
#include "StackCodeMemory.h"

namespace skydiag::helper {
namespace {

using internal::DumpProgress;

struct DumpCallbackContext
{
  DumpProfile profile{};
  DWORD preferredThreadId = 0;
  std::vector<DWORD> preferredThreadIds;
  bool isProcessSnapshot = false;
  // SKYDIAG_DUMP_IO_TRACE=1 (set by CI, never by the game setup): the callback
  // performs the dump's file writes itself so a failing write is recorded.
  bool traceIo = false;
  // Crash dumps: objects the crash registers and stack point at (ADR-0010),
  // handed to the writer one range per MemoryCallback.
  std::vector<internal::ExtraDumpMemory> extraMemory;
  std::size_t nextExtraMemory = 0;
  // Freeze and manual dumps: objects of the threads that matter, read from
  // the contexts the writer reports and added to extraMemory at the first
  // MemoryCallback (ADR-0010, addendum 2026-10-22).
  internal::HangObjectMemoryCollector* hangObjects = nullptr;
  // ADR-0023: dumps that write only the game executable's code whole. The
  // other modules' code is left out in ModuleCallback, and the collector,
  // fed the modules and contexts the writer reports, adds the code the
  // stacks point at at the first MemoryCallback.
  std::uint64_t gameImageBase = 0;
  internal::StackCodeMemoryCollector* stackCode = nullptr;
  bool lateMemoryAdded = false;
  DumpProgress progress{};
};

std::atomic<std::uint64_t> g_tracedDumpWrites{ 0 };
std::atomic<std::uint64_t> g_xstateSizedContexts{ 0 };
std::atomic<std::uint64_t> g_crashObjectMemoryBytes{ 0 };
std::atomic<std::uint64_t> g_hangObjectMemoryBytes{ 0 };

std::uint64_t TotalBytes(const std::vector<internal::ExtraDumpMemory>& ranges)
{
  std::uint64_t total = 0;
  for (const auto& range : ranges) {
    total += range.size;
  }
  return total;
}

bool DumpIoTraceRequested()
{
  wchar_t value[8]{};
  const DWORD n = GetEnvironmentVariableW(L"SKYDIAG_DUMP_IO_TRACE", value, static_cast<DWORD>(std::size(value)));
  return n == 1 && value[0] == L'1';
}

HRESULT WriteAllAt(HANDLE file, ULONG64 offset, const BYTE* bytes, ULONG size, ULONG maxChunk)
{
  LARGE_INTEGER pos{};
  pos.QuadPart = static_cast<LONGLONG>(offset);
  if (!SetFilePointerEx(file, pos, nullptr, FILE_BEGIN)) {
    return HRESULT_FROM_WIN32(GetLastError());
  }
  while (size > 0) {
    const DWORD chunk = std::min<ULONG>(size, maxChunk);
    DWORD written = 0;
    if (!WriteFile(file, bytes, chunk, &written, nullptr)) {
      return HRESULT_FROM_WIN32(GetLastError());
    }
    if (written == 0) {
      return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
    }
    bytes += written;
    size -= written;
  }
  return S_OK;
}

// IoWriteAllCallback: write the block the way dbghelp would (one WriteFile).
// A failure is recorded together with whether the same bytes could be written
// in 1 MiB pieces, which tells a large-buffer failure apart from one tied to
// the bytes or the file. The write still fails as dbghelp's would, so tracing
// diagnoses the failure without hiding it.
HRESULT TracedWriteAll(const MINIDUMP_IO_CALLBACK& io, DumpProgress& progress)
{
  const auto* bytes = static_cast<const BYTE*>(io.Buffer);
  const HRESULT hr = WriteAllAt(io.Handle, io.Offset, bytes, io.BufferBytes, io.BufferBytes == 0 ? 1u : io.BufferBytes);
  ++progress.ioWriteCount;
  g_tracedDumpWrites.fetch_add(1, std::memory_order_relaxed);
  if (SUCCEEDED(hr)) {
    progress.ioBytesWritten += io.BufferBytes;
  } else if (progress.failedWriteStatus == S_OK) {
    progress.failedWriteOffset = io.Offset;
    progress.failedWriteBytes = io.BufferBytes;
    progress.failedWriteStatus = hr;
    progress.chunkedRetryStatus = WriteAllAt(io.Handle, io.Offset, bytes, io.BufferBytes, 1u << 20);
  }
  return hr;
}

// The exception context handed to MiniDumpWriteDump. The dbghelp shipped with
// Windows Server 2022 (10.0.20348) writes it with the CPU's full extended-state
// size, about 11.5 KB on AMX hosts (Xeon Sapphire/Emerald/Granite Rapids),
// instead of sizeof(CONTEXT). From a bare CONTEXT that read can run past the
// end of the stack, and the dump fails with ERROR_INVALID_USER_BUFFER. A
// CONTEXT_EX-backed buffer of that size keeps the read inside valid memory;
// the stored context has no extended state, so that area stays zero.
PCONTEXT CopyIntoXStateSizedContext(const CONTEXT& source, std::vector<BYTE>& storage)
{
  // CONTEXT_XSTATE is CONTEXT_AMD64 plus this bit; CONTEXT_ALL already has CONTEXT_AMD64.
  constexpr DWORD kXStateBit = 0x00000040;
  // NOLINTNEXTLINE(misc-redundant-expression) -- the SDK's CONTEXT_ALL repeats CONTEXT_AMD64 in its own expansion.
  constexpr DWORD kRegisterSets = CONTEXT_ALL;
  constexpr DWORD kFlags = kRegisterSets | kXStateBit;
  DWORD length = 0;
  InitializeContext(nullptr, kFlags, nullptr, &length);
  if (length == 0) {
    return nullptr;
  }
  // Slack in case that dbghelp sizes the read from more features than this
  // process sees enabled (AMX tile data alone is 8 KB).
  length += 16u * 1024u;
  storage.assign(length, 0);
  PCONTEXT out = nullptr;
  if (!InitializeContext(storage.data(), kFlags, &out, &length) || !out) {
    return nullptr;
  }
  // The shared-memory copy is a bare CONTEXT: never ask CopyContext for its
  // (absent) extended state, and pass only register-set bits (the exception
  // context also carries CONTEXT_EXCEPTION_* and similar status bits).
  CONTEXT sourceCopy = source;
  sourceCopy.ContextFlags &= ~kXStateBit;
  if (!CopyContext(out, sourceCopy.ContextFlags & kRegisterSets, &sourceCopy)) {
    return nullptr;
  }
  g_xstateSizedContexts.fetch_add(1, std::memory_order_relaxed);
  return out;
}

// File version of the dbghelp.dll this process loaded, e.g. "10.0.20348.1 C:\...\dbghelp.dll".
std::wstring DescribeLoadedDbgHelp()
{
  HMODULE module = GetModuleHandleW(L"dbghelp.dll");
  if (!module) {
    return L"not loaded";
  }
  wchar_t path[MAX_PATH]{};
  if (GetModuleFileNameW(module, path, MAX_PATH) == 0) {
    return L"unknown";
  }
  std::wstring version = L"?";
  DWORD handle = 0;
  const DWORD size = GetFileVersionInfoSizeW(path, &handle);
  if (size > 0) {
    std::vector<BYTE> data(size);
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT ffiSize = 0;
    if (GetFileVersionInfoW(path, 0, size, data.data()) &&
        VerQueryValueW(data.data(), L"\\", reinterpret_cast<LPVOID*>(&ffi), &ffiSize) && ffi) {
      version = std::to_wstring(HIWORD(ffi->dwFileVersionMS)) + L"." + std::to_wstring(LOWORD(ffi->dwFileVersionMS)) +
        L"." + std::to_wstring(HIWORD(ffi->dwFileVersionLS)) + L"." + std::to_wstring(LOWORD(ffi->dwFileVersionLS));
    }
  }
  return version + L" " + path;
}

ULONG64 CallbackSubject(const MINIDUMP_CALLBACK_INPUT& input) noexcept
{
  switch (input.CallbackType) {
    case ThreadCallback:
    case ThreadExCallback:
      return input.Thread.ThreadId;
    case IncludeThreadCallback:
      return input.IncludeThread.ThreadId;
    case ModuleCallback:
      return input.Module.BaseOfImage;
    case IncludeModuleCallback:
      return input.IncludeModule.BaseOfImage;
    default:
      return 0;
  }
}

std::wstring Hex(ULONG64 value)
{
  wchar_t buf[32]{};
  swprintf_s(buf, L"0x%llX", static_cast<unsigned long long>(value));
  return buf;
}

std::wstring DescribeDumpProgress(const DumpProgress& progress)
{
  std::wstring text = L"last callback type=" + std::to_wstring(progress.lastCallbackType);
  if (progress.lastCallbackSubject != 0) {
    text += L" subject=" + Hex(progress.lastCallbackSubject);
  }
  text += L", memory read failures=" + std::to_wstring(progress.readFailureCount);
  if (progress.readFailureCount != 0) {
    text += L" (first at " + Hex(progress.firstFailedReadOffset) + L" size=" +
      std::to_wstring(progress.firstFailedReadBytes) + L" status=" +
      Hex(static_cast<ULONG>(progress.firstFailedReadStatus)) + L")";
  }
  if (progress.ioTraced) {
    text += L", io writes=" + std::to_wstring(progress.ioWriteCount) + L" bytes=" + std::to_wstring(progress.ioBytesWritten);
    if (progress.failedWriteStatus != S_OK) {
      text += L" (write at " + Hex(progress.failedWriteOffset) + L" size=" + std::to_wstring(progress.failedWriteBytes) +
        L" failed " + Hex(static_cast<ULONG>(progress.failedWriteStatus)) + L", 1 MiB retry " +
        (SUCCEEDED(progress.chunkedRetryStatus) ? std::wstring(L"ok") : Hex(static_cast<ULONG>(progress.chunkedRetryStatus))) +
        L")";
    }
  }
  return text;
}

void AppendPreferredThreadId(std::vector<DWORD>& preferredThreadIds, DWORD tid)
{
  if (tid == 0) {
    return;
  }
  if (std::find(preferredThreadIds.begin(), preferredThreadIds.end(), tid) == preferredThreadIds.end()) {
    preferredThreadIds.push_back(tid);
  }
}

std::vector<DWORD> ExtractPreferredWctThreadIds(std::string_view wctJsonUtf8)
{
  std::vector<DWORD> tids;
  if (wctJsonUtf8.empty()) {
    return tids;
  }

  const auto json = nlohmann::json::parse(wctJsonUtf8, nullptr, /*allow_exceptions=*/false);
  if (!json.is_object() || !json.contains("threads") || !json["threads"].is_array()) {
    return tids;
  }

  for (const auto& thread : json["threads"]) {
    if (!thread.is_object() || !thread.value("isCycle", false)) {
      continue;
    }
    const auto tid = thread.value("tid", 0u);
    if (tid != 0u) {
      AppendPreferredThreadId(tids, tid);
    }
  }

  return tids;
}

}  // namespace

std::optional<DWORD> InferMainThreadIdFromSnapshot(
  const skydiag::SharedLayout* snapshot,
  std::size_t snapshotBytes)
{
  if (!snapshot || snapshotBytes < offsetof(skydiag::SharedLayout, events)) {
    return std::nullopt;
  }
  if (snapshot->header.magic != skydiag::kMagic) {
    return std::nullopt;
  }

  const std::size_t availableEventBytes = snapshotBytes - offsetof(skydiag::SharedLayout, events);
  const std::size_t availableEvents = std::min<std::size_t>(
    skydiag::kEventCapacity,
    availableEventBytes / sizeof(skydiag::BlackboxEvent));
  std::uint32_t capacity = snapshot->header.capacity;
  if (capacity == 0u || capacity > availableEvents) {
    capacity = static_cast<std::uint32_t>(availableEvents);
  }
  if (capacity == 0u) {
    return std::nullopt;
  }

  const std::uint32_t writeIndex = snapshot->header.write_index;
  const std::uint32_t begin = (writeIndex > capacity) ? (writeIndex - capacity) : 0u;
  // Scan newest-to-oldest so the latest Heartbeat/SessionStart returns immediately
  // without copying up to 65,536 older events.
  for (std::uint32_t remaining = writeIndex - begin; remaining > 0u; --remaining) {
    const std::uint32_t i = begin + remaining - 1u;
    const auto& source = snapshot->events[i % capacity];
    const std::uint32_t seq1 = source.seq;
    if ((seq1 & 1u) != 0u) {
      continue;
    }
    skydiag::BlackboxEvent event{};
    std::memcpy(&event, &source, sizeof(event));
    const std::uint32_t seq2 = source.seq;
    if (seq1 != seq2 || (seq2 & 1u) != 0u || event.tid == 0u) {
      continue;
    }
    // The newest event that names it (SessionStart or a Heartbeat).
    if (const auto named = skydiag::MainThreadIdFromEvent(event.type, event.tid, event.payload.b); named != 0u) {
      return named;
    }
  }
  return std::nullopt;
}

namespace {

bool ShouldShapePreferredThread(const DumpCallbackContext& ctx)
{
  return !ctx.preferredThreadIds.empty() && (ctx.profile.preferCrashContext || ctx.profile.preferMainThread ||
                                             ctx.profile.preferWctThreads);
}

bool IsPreferredThread(const DumpCallbackContext& ctx, DWORD threadId)
{
  return std::find(ctx.preferredThreadIds.begin(), ctx.preferredThreadIds.end(), threadId) !=
         ctx.preferredThreadIds.end();
}

MINIDUMP_TYPE ApplyProfileToDumpType(const DumpProfile& dumpProfile)
{
  MINIDUMP_TYPE t = MiniDumpNormal;
  if (dumpProfile.includeThreadInfo) {
    t = static_cast<MINIDUMP_TYPE>(t | MiniDumpWithThreadInfo);
  }
  if (dumpProfile.includeHandleData) {
    t = static_cast<MINIDUMP_TYPE>(t | MiniDumpWithHandleData);
  }
  if (dumpProfile.includeUnloadedModules) {
    t = static_cast<MINIDUMP_TYPE>(t | MiniDumpWithUnloadedModules);
  }
  if (dumpProfile.includeCodeSegments) {
    t = static_cast<MINIDUMP_TYPE>(t | MiniDumpWithCodeSegs);
  }
  if (dumpProfile.includeProcessThreadData) {
    t = static_cast<MINIDUMP_TYPE>(t | MiniDumpWithProcessThreadData);
  }
  if (dumpProfile.includeFullMemoryInfo) {
    t = static_cast<MINIDUMP_TYPE>(t | MiniDumpWithFullMemoryInfo);
  }
  if (dumpProfile.includeModuleHeaders) {
    t = static_cast<MINIDUMP_TYPE>(t | MiniDumpWithModuleHeaders);
  }
  if (dumpProfile.includeIndirectMemory) {
    t = static_cast<MINIDUMP_TYPE>(t | MiniDumpWithIndirectlyReferencedMemory);
  }
  if (dumpProfile.ignoreInaccessibleMemory) {
    t = static_cast<MINIDUMP_TYPE>(t | MiniDumpIgnoreInaccessibleMemory);
  }
  if (dumpProfile.includeFullMemory) {
    t = static_cast<MINIDUMP_TYPE>(t | MiniDumpWithFullMemory);
  }
  return t;
}

BOOL CALLBACK MiniDumpCallback(
  PVOID callbackParam,
  const PMINIDUMP_CALLBACK_INPUT callbackInput,
  PMINIDUMP_CALLBACK_OUTPUT callbackOutput)
{
  auto* ctx = static_cast<DumpCallbackContext*>(callbackParam);
  (void)callbackOutput;
  if (!ctx || !callbackInput) {
    return TRUE;
  }

  const auto callbackType = callbackInput->CallbackType;
  if (ctx->traceIo && callbackOutput) {
    // Kept out of lastCallbackType so that field still names the dump phase.
    if (callbackType == IoStartCallback) {
      ctx->progress.ioTraced = true;
      callbackOutput->Status = S_FALSE;  // the callback performs every write
      return TRUE;
    }
    if (callbackType == IoWriteAllCallback) {
      callbackOutput->Status = TracedWriteAll(callbackInput->Io, ctx->progress);
      return TRUE;
    }
    if (callbackType == IoFinishCallback) {
      callbackOutput->Status = S_OK;
      return TRUE;
    }
  }
  if (callbackType == ReadMemoryFailureCallback) {
    // Record the read and let the writer continue without that memory. The
    // record shows up in the failure message if the dump still fails.
    auto& progress = ctx->progress;
    if (progress.readFailureCount == 0) {
      progress.firstFailedReadOffset = callbackInput->ReadMemoryFailure.Offset;
      progress.firstFailedReadBytes = callbackInput->ReadMemoryFailure.Bytes;
      progress.firstFailedReadStatus = callbackInput->ReadMemoryFailure.FailureStatus;
    }
    ++progress.readFailureCount;
    if (callbackOutput) {
      callbackOutput->Status = S_OK;
    }
    return TRUE;
  }
  ctx->progress.lastCallbackType = static_cast<ULONG>(callbackType);
  ctx->progress.lastCallbackSubject = CallbackSubject(*callbackInput);
  if ((ctx->hangObjects || ctx->stackCode) && (callbackType == ThreadCallback || callbackType == ThreadExCallback)) {
    // The context the dump stores for this thread (both callbacks start alike).
    const auto& thread = callbackInput->Thread;
    if (ctx->hangObjects) {
      ctx->hangObjects->OnThreadContext(thread.ThreadId, thread.Context);
    }
    if (ctx->stackCode) {
      ctx->stackCode->OnThread(thread.ThreadId, thread.Context, thread.StackBase, thread.StackEnd);
    }
    return TRUE;
  }
  if (ctx->stackCode && callbackType == ModuleCallback) {
    const auto& module = callbackInput->Module;
    ctx->stackCode->OnModule(module.BaseOfImage, module.SizeOfImage, module.FullPath);
    if (callbackOutput && module.BaseOfImage != ctx->gameImageBase) {
      callbackOutput->ModuleWriteFlags &= ~static_cast<ULONG>(ModuleWriteCodeSegs);
    }
    return TRUE;
  }
  if (callbackType == MemoryCallback && (ctx->hangObjects || ctx->stackCode) && !ctx->lateMemoryAdded) {
    // Every thread has been reported by now, and the writer still holds them
    // suspended.
    ctx->lateMemoryAdded = true;
    if (ctx->hangObjects) {
      const auto& ranges = ctx->hangObjects->Collect();
      ctx->extraMemory.insert(ctx->extraMemory.end(), ranges.begin(), ranges.end());
    }
    if (ctx->stackCode) {
      const auto& ranges = ctx->stackCode->Collect();
      ctx->extraMemory.insert(ctx->extraMemory.end(), ranges.begin(), ranges.end());
    }
    ctx->extraMemory = internal::MergeExtraDumpMemory(std::move(ctx->extraMemory));
  }
  if (callbackType == MemoryCallback && callbackOutput && !ctx->extraMemory.empty()) {
    // Called until it returns FALSE; each TRUE adds one range.
    if (ctx->nextExtraMemory >= ctx->extraMemory.size()) {
      return FALSE;
    }
    const auto& range = ctx->extraMemory[ctx->nextExtraMemory++];
    callbackOutput->MemoryBase = range.base;
    callbackOutput->MemorySize = range.size;
    return TRUE;
  }
  if (callbackType == IsProcessSnapshotCallback && callbackOutput) {
    callbackOutput->Status = ctx->isProcessSnapshot ? S_FALSE : S_OK;
    return TRUE;
  }
  if (callbackType == IncludeThreadCallback && callbackOutput && ShouldShapePreferredThread(*ctx)) {
    const DWORD threadId = callbackInput->IncludeThread.ThreadId;
    if (IsPreferredThread(*ctx, threadId)) {
      callbackOutput->ThreadWriteFlags |= ThreadWriteInstructionWindow;
    } else if (ctx->profile.preferCrashContext || ctx->profile.preferWctThreads) {
      callbackOutput->ThreadWriteFlags &= ~ThreadWriteInstructionWindow;
    }
    return TRUE;
  }
  return TRUE;
}

inline MINIDUMP_USER_STREAM MakeTextStream(ULONG type, std::string_view text) noexcept
{
  MINIDUMP_USER_STREAM stream{};
  stream.Type = type;
  stream.BufferSize = static_cast<ULONG>(text.size());
  stream.Buffer = const_cast<char*>(text.data());
  return stream;
}

}  // namespace

namespace internal {

std::wstring FormatDumpRetryFailure(const std::optional<DumpWriteFailure>& firstFailure)
{
  if (!firstFailure) {
    return {};
  }
  return L"; first try failed with " + std::to_wstring(firstFailure->error) + L" (" + Hex(firstFailure->error) +
    L", " + DescribeDumpProgress(firstFailure->progress) + L") and was retried with MiniDumpIgnoreInaccessibleMemory";
}

// Context that only adds to a dump. With no memory left to build it, the dump
// is written without it.
template <class Build>
std::string OptionalStreamText(Build&& build)
{
  try {
    return build();
  } catch (const std::exception&) {
    OutputDebugStringW(L"[SkyrimDiagHelper] Left an optional stream out of the dump.\n");
    return {};
  }
}

bool WriteDumpWithStreams(
  HANDLE process,
  std::uint32_t pid,
  const std::wstring& dumpPath,
  const skydiag::SharedLayout* shmSnapshot,
  std::size_t shmSnapshotBytes,
  const std::string& wctJsonUtf8,
  const std::string& pluginScanJson,
  bool isCrash,
  const DumpProfile& dumpProfile,
  bool isProcessSnapshot,
  std::wstring* err,
  DumpObjectMemoryStats* objectMemory,
  SecondFaultDumpInput* secondFault,
  std::uint64_t* gameImageBase,
  DWORD* writeError)
{
  const skydiag::progress::ScopedStage progressStage(skydiag::progress::Stage::Dump);
  if (writeError) {
    *writeError = ERROR_SUCCESS;
  }
  if (objectMemory) {
    *objectMemory = DumpObjectMemoryStats{};
  }
  if (gameImageBase) {
    *gameImageBase = 0;
  }
  if (!process) {
    if (writeError) *writeError = ERROR_INVALID_HANDLE;
    if (err) *err = L"Invalid process handle";
    return false;
  }

  // ---- build user streams ----
  std::vector<std::uint8_t> blackboxBytes;
  if (shmSnapshot) {
    const std::size_t want = shmSnapshotBytes >= sizeof(skydiag::ExtendedLayout)
      ? sizeof(skydiag::ExtendedLayout) : sizeof(skydiag::SharedLayout);
    const std::size_t got = (shmSnapshotBytes > 0) ? std::min<std::size_t>(want, shmSnapshotBytes) : want;
    blackboxBytes.resize(got);
    std::memcpy(blackboxBytes.data(), shmSnapshot, got);
  }
  // vector<uint8_t> is not formally aligned for SharedLayout. Copy only the
  // header into an aligned local object instead of type-punning the byte
  // buffer; both streams still derive from the same immutable byte copy.
  skydiag::SharedHeader committedHeader{};
  const bool hasCommittedHeader = blackboxBytes.size() >= sizeof(committedHeader);
  if (hasCommittedHeader) {
    std::memcpy(&committedHeader, blackboxBytes.data(), sizeof(committedHeader));
  }

  std::vector<MINIDUMP_USER_STREAM> streams;
  streams.reserve(7 + (secondFault ? 1 : 0));

  MINIDUMP_USER_STREAM s1{};
  s1.Type = skydiag::protocol::kMinidumpUserStream_Blackbox;
  s1.BufferSize = static_cast<ULONG>(blackboxBytes.size());
  s1.Buffer = blackboxBytes.empty() ? nullptr : blackboxBytes.data();
  streams.push_back(s1);

  if (!wctJsonUtf8.empty()) {
    streams.push_back(MakeTextStream(skydiag::protocol::kMinidumpUserStream_WctJson, wctJsonUtf8));
  }

  if (!pluginScanJson.empty()) {
    streams.push_back(MakeTextStream(skydiag::protocol::kMinidumpUserStream_PluginInfo, pluginScanJson));
  }

  // RAM and commit come with the dump itself (SystemMemoryInfo and
  // ProcessVmCounters streams); the game's VRAM use does not.
  const std::string gpuMemoryJson =
    OptionalStreamText([&] { return internal::GpuMemoryJson(internal::QueryProcessGpuMemory(pid)); });
  if (!gpuMemoryJson.empty()) {
    streams.push_back(MakeTextStream(skydiag::protocol::kMinidumpUserStream_GpuMemory, gpuMemoryJson));
  }

  // ADR-0024: a jump into freed code finds here whose hook stub it was.
  const std::string hookPagesJson =
    OptionalStreamText([] { return internal::HookPages().ToJson(GetTickCount64()); });
  if (!hookPagesJson.empty()) {
    streams.push_back(MakeTextStream(skydiag::protocol::kMinidumpUserStream_HookPages, hookPagesJson));
  }

  // ADR-0026: a freeze can be the GPU: a driver fault or reset leaves the game
  // waiting on it with nothing in any game log. The driver errors since the
  // game started go with a freeze or manual capture; a crash is written
  // before the process exits, so it does not wait for the event log.
  std::string gpuDriverEventsJson;
  if (!isCrash && (dumpProfile.captureKind == CaptureKind::Hang || dumpProfile.captureKind == CaptureKind::Manual)) {
    const auto now = static_cast<std::uint64_t>(std::time(nullptr));
    gpuDriverEventsJson = OptionalStreamText([&] {
      return internal::GpuDriverEventsJson(internal::QueryGpuDriverEvents(internal::ProcessStartUnix(pid), now));
    });
  }
  if (!gpuDriverEventsJson.empty()) {
    streams.push_back(MakeTextStream(skydiag::protocol::kMinidumpUserStream_GpuDriverEvents, gpuDriverEventsJson));
  }

  // ADR-0027: the game version's Address Library file, so the analyzer can
  // label game frames with Address Library IDs (read once, at attach).
  const std::string_view addressLibrary = internal::GameAddressLibraryBytes(pid);
  if (!addressLibrary.empty()) {
    streams.push_back(MakeTextStream(skydiag::protocol::kMinidumpUserStream_AddressLibrary, addressLibrary));
  }
  if (secondFault) {
    MINIDUMP_USER_STREAM stream{};
    stream.Type = skydiag::second_fault::kStreamType;
    stream.BufferSize = sizeof(secondFault->stream);
    stream.Buffer = &secondFault->stream;
    streams.push_back(stream);
  }

  MINIDUMP_USER_STREAM_INFORMATION usi{};
  usi.UserStreamCount = static_cast<ULONG>(streams.size());
  usi.UserStreamArray = streams.empty() ? nullptr : streams.data();

  // ---- exception info (crash only) ----
  MINIDUMP_EXCEPTION_INFORMATION mei{};
  EXCEPTION_POINTERS ep{};
  EXCEPTION_RECORD er{};
  CONTEXT ctx{};
  std::vector<BYTE> xstateContextStorage;

  MINIDUMP_EXCEPTION_INFORMATION* meiPtr = nullptr;
  std::vector<internal::ExtraDumpMemory> crashObjectMemory;
  // The game executable's range, read once: the FormID table (ADR-0033) and
  // the stack code (ADR-0023) both need it. A PSS snapshot handle cannot be
  // read for it.
  std::uint64_t gameBase = 0;
  std::uint64_t gameEnd = 0;
  const bool gameImageKnown =
    !isProcessSnapshot && internal::GameImageRange(process, gameBase, gameEnd) && gameBase != 0;
  if (gameImageBase && gameImageKnown) {
    *gameImageBase = gameBase;
  }
  if (secondFault || (isCrash && hasCommittedHeader &&
      committedHeader.crash_seq != 0u &&
      (committedHeader.crash_seq & 1u) == 0u)) {
    // The exception stream and the blackbox user stream must originate from
    // this same immutable byte copy. Reading the live mapping again here can
    // combine a later exception with an earlier event/resource history.
    er = secondFault ? secondFault->slot.exception_record : committedHeader.crash.exception_record;
    ctx = secondFault ? secondFault->slot.context : committedHeader.crash.context;
    ep.ExceptionRecord = &er;
    // See CopyIntoXStateSizedContext; the bare copy is only a fallback, and
    // it must not claim extended state it does not have.
    PCONTEXT sized = CopyIntoXStateSizedContext(ctx, xstateContextStorage);
    if (!sized) {
      ctx.ContextFlags &= ~static_cast<DWORD>(0x00000040);  // CONTEXT_XSTATE's own bit
    }
    ep.ContextRecord = sized ? sized : &ctx;
    if (!isProcessSnapshot) {
      // The crashing thread is held in its crash handler, so the objects it
      // points at stay put (other threads run on). ADR-0033: where the
      // game's FormID table is, for a register holding a FormID.
      std::uint64_t allFormsSlot = 0;
      const auto allFormsOffset = internal::GameAllFormsOffset(pid);
      if (allFormsOffset && gameImageKnown && *allFormsOffset < gameEnd - gameBase) {
        allFormsSlot = gameBase + *allFormsOffset;
      }
      crashObjectMemory = internal::CollectCrashObjectMemory(process, ctx, allFormsSlot);
      g_crashObjectMemoryBytes.fetch_add(TotalBytes(crashObjectMemory), std::memory_order_relaxed);
    }

    mei.ThreadId = secondFault ? secondFault->stream.tid : committedHeader.crash.faulting_tid;
    mei.ExceptionPointers = &ep;
    mei.ClientPointers = FALSE;  // pointers are in this process address space
    meiPtr = &mei;
  }

  const DumpProfile effectiveProfile =
    ResolveDumpProfile(dumpProfile.baseMode, dumpProfile.captureKind, dumpProfile.allModuleCode);
  MINIDUMP_TYPE dumpType = ApplyProfileToDumpType(effectiveProfile);
  DumpCallbackContext callbackContext{};
  callbackContext.profile = effectiveProfile;
  // ADR-0011: Windows modules' headers, exports and unwind data, so the dump
  // still walks and names system frames after a Windows or driver update.
  // A PSS snapshot handle is not a process handle; those dumps go without.
  std::vector<internal::ExtraDumpMemory> moduleUnwindMemory;
  if (!isProcessSnapshot) {
    moduleUnwindMemory = internal::CollectModuleUnwindMemory(process);
  }
  crashObjectMemory.insert(crashObjectMemory.end(), moduleUnwindMemory.begin(), moduleUnwindMemory.end());
  callbackContext.extraMemory = internal::MergeExtraDumpMemory(std::move(crashObjectMemory));
  callbackContext.preferredThreadId = mei.ThreadId;
  AppendPreferredThreadId(callbackContext.preferredThreadIds, callbackContext.preferredThreadId);
  const bool snapshotKind = effectiveProfile.captureKind == CaptureKind::Hang ||
    effectiveProfile.captureKind == CaptureKind::Manual;
  const bool needHangObjects = !isCrash && snapshotKind && !isProcessSnapshot && !effectiveProfile.includeFullMemory;
  const std::optional<DWORD> inferredMainTid = (effectiveProfile.preferMainThread || needHangObjects)
    ? InferMainThreadIdFromSnapshot(shmSnapshot, shmSnapshotBytes)
    : std::nullopt;
  if (effectiveProfile.preferMainThread && inferredMainTid) {
    AppendPreferredThreadId(callbackContext.preferredThreadIds, *inferredMainTid);
  }
  if (effectiveProfile.preferWctThreads) {
    for (const DWORD tid : ExtractPreferredWctThreadIds(wctJsonUtf8)) {
      AppendPreferredThreadId(callbackContext.preferredThreadIds, tid);
    }
  }
  // Freeze and manual dumps of the live process hold no heap unless they are
  // full-memory dumps; a PSS snapshot handle cannot be read from here.
  std::optional<internal::HangObjectMemoryCollector> hangObjects;
  if (needHangObjects) {
    auto gameThreads = internal::GameThreadIds(process);
    hangObjects.emplace(process, internal::SelectHangObjectThreads(inferredMainTid, wctJsonUtf8, gameThreads));
    // ADR-0021: the engine-lock windows of game threads waiting in a delay.
    hangObjects->EnableGameLocks(std::move(gameThreads), internal::GameDelayStubAddress(process));
    callbackContext.hangObjects = &*hangObjects;
  }
  // ADR-0023: a PSS snapshot handle cannot be read for the stack code, and
  // without the game executable's base the writer could not tell its code
  // apart; both write every module's code.
  std::optional<internal::StackCodeMemoryCollector> stackCode;
  DumpCodeMemoryStats codeWithoutCollector{};
  if (effectiveProfile.gameAndStackCodeOnly && !isProcessSnapshot) {
    if (gameImageKnown) {
      stackCode.emplace(process, gameBase, callbackContext.preferredThreadIds, meiPtr ? ctx.Rip : 0u);
      callbackContext.gameImageBase = gameBase;
      callbackContext.stackCode = &*stackCode;
    } else {
      codeWithoutCollector.all_modules_fallback = true;
    }
  }
  callbackContext.isProcessSnapshot = isProcessSnapshot;
  callbackContext.traceIo = DumpIoTraceRequested();
  MINIDUMP_CALLBACK_INFORMATION callbackInfo{};
  callbackInfo.CallbackRoutine = MiniDumpCallback;
  callbackInfo.CallbackParam = &callbackContext;

  static_assert(kMiniDumpIgnoreInaccessibleMemoryFlag == static_cast<std::uint32_t>(MiniDumpIgnoreInaccessibleMemory));

  // See ShouldRetryDumpIgnoringInaccessibleMemory: an ERROR_PARTIAL_COPY
  // failure is retried once at once with unreadable regions skipped.
  // All captures are private until MiniDumpWriteDump has succeeded. A
  // collision at either step must leave the other writer's files untouched.
  const auto finalPath = skydiag::PathForIo(dumpPath);
  const auto temporaryPath = skydiag::PathForIo(dumpPath + L".partial");
  if (!secondFault && skydiag::IsDirectoryForIo(finalPath)) {
    if (writeError) *writeError = ERROR_ACCESS_DENIED;
    if (err) *err = L"CreateFileW failed: " + std::to_wstring(ERROR_ACCESS_DENIED);
    return false;
  }
  DWORD lastErr = ERROR_SUCCESS;
  std::optional<DumpWriteFailure> firstFailure;
  for (int attempt = 0; attempt < 2; ++attempt) {
    HANDLE file = CreateFileW(
      temporaryPath.c_str(),
      GENERIC_WRITE,
      0,
      nullptr,
      CREATE_NEW,
      FILE_ATTRIBUTE_NORMAL,
      nullptr);
    if (file == INVALID_HANDLE_VALUE) {
      const DWORD openError = GetLastError();
      if (writeError) *writeError = openError;
      if (err) {
        *err = L"CreateFileW failed: " + std::to_wstring(openError) + FormatDumpRetryFailure(firstFailure);
      }
      return false;
    }

    callbackContext.progress.Reset();
    // A retry hands the writer the same ranges again.
    callbackContext.nextExtraMemory = 0;
    if (secondFault) {
      LARGE_INTEGER now{};
      QueryPerformanceCounter(&now);
      secondFault->holdExpired = static_cast<std::uint64_t>(now.QuadPart) >= secondFault->slot.hold_until_qpc;
      secondFault->processExited = WaitForSingleObject(process, 0) != WAIT_TIMEOUT;
      if (secondFault->holdExpired || secondFault->processExited) {
        if (writeError) *writeError = ERROR_CANCELLED;
        CloseHandle(file);
        std::error_code removeEc;
        std::filesystem::remove(temporaryPath, removeEc);
        return false;
      }
    }
    if (secondFault) {
      secondFault->dumpCalled = true;
    }
    const BOOL ok = MiniDumpWriteDump(
      process,
      pid,
      file,
      dumpType,
      meiPtr,
      &usi,
      &callbackInfo);

    lastErr = GetLastError();
    if (!CloseHandle(file)) {
      // The handle was not confirmed closed. Never expose the partial as
      // a finished dump or try to remove it while a writer may own it.
      const DWORD closeError = GetLastError();
      if (writeError) *writeError = closeError;
      if (err) *err = L"CloseHandle failed for dump: " + std::to_wstring(closeError);
      return false;
    }

    if (ok) {
      if (!MoveFileExW(temporaryPath.c_str(), finalPath.c_str(), MOVEFILE_WRITE_THROUGH)) {
        const DWORD moveErr = GetLastError();
        if (writeError) *writeError = moveErr;
        std::error_code removeEc;
        std::filesystem::remove(temporaryPath, removeEc);
        if (err) *err = L"MoveFileExW failed: " + std::to_wstring(moveErr);
        return false;
      }
      internal::RecordSessionDump(dumpPath);
      if (err) {
        err->clear();
      }
      if (hangObjects) {
        g_hangObjectMemoryBytes.fetch_add(hangObjects->Stats().bytes, std::memory_order_relaxed);
        if (objectMemory) {
          *objectMemory = hangObjects->Stats();
        }
      }
      if (objectMemory) {
        objectMemory->code = stackCode ? stackCode->Stats() : codeWithoutCollector;
      }
      return true;
    }
    std::error_code removeEc;
    std::filesystem::remove(temporaryPath, removeEc);
    if (removeEc) {
      break;
    }
    if (!ShouldRetryDumpIgnoringInaccessibleMemory(static_cast<std::uint32_t>(dumpType), lastErr)) {
      break;
    }
    firstFailure = DumpWriteFailure{lastErr, callbackContext.progress};
    dumpType = static_cast<MINIDUMP_TYPE>(dumpType | MiniDumpIgnoreInaccessibleMemory);
  }

  if (writeError) {
    *writeError = HRESULT_FACILITY(lastErr) == FACILITY_WIN32 ? HRESULT_CODE(lastErr) : lastErr;
    if (*writeError == ERROR_SUCCESS) *writeError = ERROR_WRITE_FAULT;
  }
  if (err) {
    *err = L"MiniDumpWriteDump failed: " + std::to_wstring(lastErr) + L" (" + Hex(lastErr) + L", " +
      DescribeDumpProgress(callbackContext.progress) + L"; dbghelp " + DescribeLoadedDbgHelp() + L")" +
      FormatDumpRetryFailure(firstFailure);
  }
  return false;
}

}  // namespace internal

bool WriteDumpWithStreams(
  HANDLE process,
  std::uint32_t pid,
  const std::wstring& dumpPath,
  const skydiag::SharedLayout* shmSnapshot,
  std::size_t shmSnapshotBytes,
  const std::string& wctJsonUtf8,
  const std::string& pluginScanJson,
  bool isCrash,
  const DumpProfile& dumpProfile,
  bool isProcessSnapshot,
  std::wstring* err,
  DumpObjectMemoryStats* objectMemory,
  SecondFaultDumpInput* secondFault,
  DWORD* writeError)
{
  return internal::WriteDumpWithStreams(
    process, pid, dumpPath, shmSnapshot, shmSnapshotBytes, wctJsonUtf8, pluginScanJson, isCrash,
    dumpProfile, isProcessSnapshot, err, objectMemory, secondFault, nullptr, writeError);
}

std::uint64_t CrashObjectMemoryBytes() noexcept
{
  return g_crashObjectMemoryBytes.load(std::memory_order_relaxed);
}

std::uint64_t HangObjectMemoryBytes() noexcept
{
  return g_hangObjectMemoryBytes.load(std::memory_order_relaxed);
}

std::uint64_t XStateSizedContextCount() noexcept
{
  return g_xstateSizedContexts.load(std::memory_order_relaxed);
}

std::uint64_t TracedDumpWriteCount() noexcept
{
  return g_tracedDumpWrites.load(std::memory_order_relaxed);
}

}  // namespace skydiag::helper
