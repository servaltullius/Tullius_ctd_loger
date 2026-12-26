#include "AnalyzerPipeline.h"

#include "AddressResolver.h"
#include "AnalyzerInternals.h"
#include "AnalyzerInternalsStackwalkPriv.h"
#include "CrashLogger.h"
#include "CrashLoggerParseCore.h"
#include "DumpObjects.h"
#include "GameLockWait.h"
#include "GpuDriverLog.h"
#include "MainThreadWait.h"
#include "MinidumpThreadNames.h"
#include "ModalDialogWait.h"
#include "Mo2Index.h"
#include "FileRead.h"
#include "PluginRules.h"
#include "Utf.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <array>
#include <filesystem>
#include <limits>
#include <memory>
#include <string_view>
#include <unordered_map>

#include <nlohmann/json.hpp>

#include "SkyrimDiagGameLocks.h"
#include "SkyrimDiagHangObjectThreads.h"
#include "SkyrimDiagCrashLoggerDumpFault.h"
#include "SkyrimDiagLongPath.h"
#include "SkyrimDiagProtocol.h"
#include "SkyrimDiagSecondFault.h"
#include "SkyrimDiagShared.h"

namespace skydiag::dump_tool {

using skydiag::dump_tool::minidump::ExternalSoftwareName;
using skydiag::dump_tool::minidump::FindModuleIndexForAddress;
using skydiag::dump_tool::minidump::IsExternalSoftwareModule;
using skydiag::dump_tool::minidump::IsGameExeModule;
using skydiag::dump_tool::minidump::IsKnownHookFramework;
using skydiag::dump_tool::minidump::IsSystemishModule;
using skydiag::dump_tool::minidump::IsSystemishModuleAt;
using skydiag::dump_tool::minidump::LoadThreads;
using skydiag::dump_tool::minidump::ModuleForAddress;
using skydiag::dump_tool::minidump::ModuleInfo;
using skydiag::dump_tool::minidump::ReadStreamSized;
using skydiag::dump_tool::minidump::WideLower;

std::optional<CONTEXT> ParseExceptionInfo(
  void* dumpBase,
  std::uint64_t dumpSize,
  AnalysisResult& out)
{
  void* excPtr = nullptr;
  ULONG excSize = 0;
  if (!ReadStreamSized(dumpBase, dumpSize, ExceptionStream, &excPtr, &excSize) || !excPtr || excSize < sizeof(MINIDUMP_EXCEPTION_STREAM)) {
    return std::nullopt;
  }
  const auto* es = static_cast<const MINIDUMP_EXCEPTION_STREAM*>(excPtr);
  out.exc_code = es->ExceptionRecord.ExceptionCode;
  out.exc_flags = es->ExceptionRecord.ExceptionFlags;
  out.exc_tid = es->ThreadId;
  out.exc_addr = es->ExceptionRecord.ExceptionAddress;
  out.exc_info.clear();
  {
    const ULONG n = es->ExceptionRecord.NumberParameters;
    constexpr ULONG kMaxN =
      static_cast<ULONG>(sizeof(es->ExceptionRecord.ExceptionInformation) / sizeof(es->ExceptionRecord.ExceptionInformation[0]));
    const ULONG take = (n < kMaxN) ? n : kMaxN;
    out.exc_info.reserve(take);
    for (ULONG i = 0; i < take; i++) {
      out.exc_info.push_back(static_cast<std::uint64_t>(es->ExceptionRecord.ExceptionInformation[i]));
    }
  }
  CONTEXT ctx{};
  if (minidump::TryReadContextFromLocation(dumpBase, dumpSize, es->ThreadContext, ctx)) {
    return ctx;
  }
  return std::nullopt;
}

static bool IsCrashLoggerImage(std::wstring_view moduleFilename)
{
  const auto filename = WideLower(moduleFilename);
  return filename == L"crashlogger.dll" || filename == L"crashloggersse.dll";
}

static bool IsCrashLoggerThreadRuntime(std::wstring_view moduleFilename)
{
  const auto filename = WideLower(moduleFilename);
  return filename == L"ntdll.dll" || filename == L"kernel32.dll" ||
    filename == L"kernelbase.dll" || filename == L"ucrtbase.dll" || filename == L"concrt140.dll" ||
    (filename.ends_with(L".dll") && (filename.starts_with(L"vcruntime140") || filename.starts_with(L"msvcp140")));
}

// A Crash Logger return address in stack[first, last): the word after a
// direct call (E8) inside a Crash Logger function whose target is the start of
// a Crash Logger function. Returns its offset in the stack copy.
static std::optional<std::uint64_t> FindCrashLoggerCallReturn(
  const internal::stackwalk_internal::MinidumpMemoryView& memory,
  const internal::stackwalk_internal::DumpImageData& images,
  const std::vector<ModuleInfo>& modules,
  const std::uint8_t* stack,
  std::uint64_t base,
  std::uint64_t first,
  std::uint64_t last,
  std::optional<std::uint64_t> excluded)
{
  constexpr auto kWord = sizeof(std::uint64_t);
  const auto align = (kWord - (base + first) % kWord) % kWord;
  for (auto offset = first + align; offset + kWord <= last; offset += kWord) {
    if (offset == excluded) {
      continue;
    }
    std::uint64_t address = 0;
    std::memcpy(&address, stack + offset, sizeof(address));
    const auto index = FindModuleIndexForAddress(modules, address);
    if (!index) {
      continue;
    }
    const auto& module = modules[*index];
    if (!IsCrashLoggerImage(module.filename) || address - module.base < 5u) {
      continue;
    }
    std::array<std::uint8_t, 5> instruction{};
    std::size_t read = 0;
    if (!memory.ReadDump(address - instruction.size(), instruction.data(), instruction.size(), read) ||
        read != instruction.size() || instruction.front() != 0xE8u ||
        !images.FindFunctionEntry(address - instruction.size())) {
      continue;
    }
    std::int32_t displacement = 0;
    std::memcpy(&displacement, instruction.data() + 1, sizeof(displacement));
    const auto target = address + static_cast<std::uint64_t>(displacement);
    if (target < module.base || target >= module.end) {
      continue;
    }
    const auto* const targetEntry = images.FindFunctionEntry(target);
    if (targetEntry && targetEntry->BeginAddress == target - module.base) {
      return offset;
    }
  }
  return std::nullopt;
}

// Whether the dump's copy of the thread's stack ends at its TEB StackBase, so
// its outermost frames are the thread's own and not a clipped middle.
static bool StackCopyReachesStackBase(
  const internal::stackwalk_internal::MinidumpMemoryView& memory,
  const minidump::ThreadRecord& thread,
  std::uint64_t base,
  std::uint64_t size)
{
  NT_TIB tib{};
  std::size_t read = 0;
  return thread.teb != 0 && memory.ReadDump(thread.teb, &tib, sizeof(tib), read) && read == sizeof(tib) &&
         reinterpret_cast<std::uintptr_t>(tib.StackBase) == base + size;
}

constexpr std::uint64_t kCrashLoggerOuterStackBytes = std::uint64_t{4} * 1024u;

CrashLoggerSoftwareExceptionStack InspectCrashLoggerSoftwareExceptionStack(
  void* dumpBase, std::uint64_t dumpSize, const std::vector<ModuleInfo>& modules,
  const CONTEXT& context, const AnalysisResult& out)
{
  if (!crashlogger_dump_fault::IsProbeCode(out.exc_code, out.exc_flags) || out.exc_tid == 0 ||
      context.Rip != out.exc_addr || WideLower(out.fault_module_filename) != L"kernelbase.dll") {
    return {};
  }
  const auto faultModule = FindModuleIndexForAddress(modules, out.exc_addr);
  if (!faultModule) {
    return {};
  }
  namespace stackwalk = internal::stackwalk_internal;
  stackwalk::MinidumpMemoryView memory;
  const auto threads = LoadThreads(dumpBase, dumpSize);
  if (!memory.Init(dumpBase, dumpSize, &threads)) {
    return {};
  }
  const stackwalk::DumpImageData images(memory, modules);
  const auto& kernelBase = modules[*faultModule];
  constexpr std::array<std::string_view, 1> wanted{ "RaiseException" };
  const auto exports = images.ReadExports(kernelBase, wanted);
  const auto* const entry = images.FindFunctionEntry(out.exc_addr);
  if (exports.empty() || !entry || entry->BeginAddress != exports.front().rva) {
    return {};
  }

  const auto thread = std::ranges::find(threads, out.exc_tid, &minidump::ThreadRecord::tid);
  const std::uint8_t* stack = nullptr;
  std::size_t size = 0;
  std::uint64_t base = 0;
  if (thread == threads.end() || !minidump::GetThreadStackBytes(dumpBase, dumpSize, *thread, stack, size, base)) {
    return {};
  }
  // Dump-first captures may hold the thread's later stack. The first signal
  // requires a Crash Logger call/return pair within 16 KiB above the fault RSP.
  if (size > (std::numeric_limits<std::uint64_t>::max)() - base) {
    return {};
  }
  const auto begin = (std::max)(base, context.Rsp);
  if (context.Rsp == 0 || begin - context.Rsp >= crashlogger_dump_fault::kStackBytes || begin - base >= size) {
    return {};
  }

  const auto findCrashLoggerReturn = [&](std::uint64_t first, std::uint64_t last,
                                         std::optional<std::uint64_t> excluded) -> std::optional<std::uint64_t> {
    return FindCrashLoggerCallReturn(memory, images, modules, stack, base, first, last, excluded);
  };

  const auto nearEnd = (std::min<std::uint64_t>)(size, begin - base +
    (crashlogger_dump_fault::kStackBytes - (begin - context.Rsp)));
  const auto nearReturn = findCrashLoggerReturn(begin - base, nearEnd, std::nullopt);
  if (!nearReturn) {
    return {};
  }

  // Only use this ownership signal if the dump includes the top of the
  // real thread stack. A clipped stack could end inside an unrelated call.
  // Scan the outermost 4 KiB for a worker entry/callback frame.
  const bool hasStackBase = StackCopyReachesStackBase(memory, *thread, base, size);
  const auto outerBegin =
    (std::max)(begin - base, size - (std::min<std::uint64_t>)(size, kCrashLoggerOuterStackBytes));
  return { true, hasStackBase && findCrashLoggerReturn(outerBegin, size, nearReturn).has_value() };
}

// A return address an earlier call left on the stack does not decide: the
// whole walk of the faulting thread (not the shown window) must have ended at
// its start, in ntdll or kernel32; the outermost frame before the Windows and
// C runtime frames there must be Crash Logger's; and the fault must be in
// Crash Logger, its DIA/DbgHelp, or the C++ runtime it calls (vcruntime,
// msvcp). A fault in ntdll's heap or the C runtime's allocator can come from
// any mod's corruption, and one in the game or a mod stays a crash.
void ConfirmCrashLoggerFreezeDumpFault(AnalysisResult& out)
{
  if (!out.crash_logger_freeze_dump_fault) {
    return;
  }
  const auto fault = WideLower(out.fault_module_filename);
  const bool faultInCrashLoggerCode = IsCrashLoggerImage(fault) || fault == L"msdia140.dll" ||
    fault == L"dbghelp.dll" || (fault.ends_with(L".dll") &&
      (fault.starts_with(L"vcruntime140") || fault.starts_with(L"msvcp140")));
  const auto& modules = out.stackwalk_primary_modules;
  bool confirmed = false;
  if (faultInCrashLoggerCode && out.exc_tid != 0u && out.stackwalk_primary_tid == out.exc_tid &&
      out.stackwalk_reached_thread_start && !modules.empty()) {
    const auto last = WideLower(modules.back());
    if (last == L"ntdll.dll" || last == L"kernel32.dll") {
      for (auto it = modules.rbegin(); it != modules.rend(); ++it) {
        if (!it->empty() && IsCrashLoggerThreadRuntime(*it)) {
          continue;
        }
        confirmed = IsCrashLoggerImage(*it);
        break;
      }
    }
  }
  if (!confirmed) {
    out.crash_logger_freeze_dump_fault = false;
    out.diagnostics.push_back(
      L"[CrashLogger] the walked stack does not confirm a fault on a Crash Logger thread; left as a crash.");
  }
}

bool InspectCrashLoggerThreadFault(
  void* dumpBase, std::uint64_t dumpSize, const std::vector<ModuleInfo>& modules,
  const CONTEXT& context, const AnalysisResult& out)
{
  if (out.exc_code == 0u || out.exc_tid == 0u || (out.exc_flags & crashlogger_dump_fault::kSoftwareOrigin) != 0u ||
      context.Rip != out.exc_addr || context.Rsp == 0u) {
    return false;
  }
  namespace stackwalk = internal::stackwalk_internal;
  stackwalk::MinidumpMemoryView memory;
  const auto threads = LoadThreads(dumpBase, dumpSize);
  if (!memory.Init(dumpBase, dumpSize, &threads)) {
    return false;
  }
  const auto thread = std::ranges::find(threads, out.exc_tid, &minidump::ThreadRecord::tid);
  const std::uint8_t* stack = nullptr;
  std::size_t size = 0;
  std::uint64_t base = 0;
  if (thread == threads.end() || !minidump::GetThreadStackBytes(dumpBase, dumpSize, *thread, stack, size, base) ||
      size > (std::numeric_limits<std::uint64_t>::max)() - base || context.Rsp < base ||
      context.Rsp - base >= size || !StackCopyReachesStackBase(memory, *thread, base, size)) {
    return false;
  }
  const stackwalk::DumpImageData images(memory, modules);
  // Above the fault only: Crash Logger's handler frames run below it on any
  // thread that faults.
  const auto outerBegin =
    (std::max)(context.Rsp - base, size - (std::min<std::uint64_t>)(size, kCrashLoggerOuterStackBytes));
  return FindCrashLoggerCallReturn(memory, images, modules, stack, base, outerBegin, size, std::nullopt).has_value();
}

void ParseSecondFaultStream(void* dumpBase, std::uint64_t dumpSize, AnalysisResult& out)
{
  void* bytes = nullptr;
  ULONG size = 0;
  skydiag::second_fault::Stream stream{};
  if (!ReadStreamSized(dumpBase, dumpSize, skydiag::second_fault::kStreamType, &bytes, &size) ||
      size != sizeof(stream)) {
    return;
  }
  std::memcpy(&stream, bytes, sizeof(stream));
  if (stream.version != skydiag::second_fault::kVersion || stream.size != sizeof(stream) ||
      stream.code == 0u || stream.code != out.exc_code || stream.tid != out.exc_tid ||
      stream.address != out.exc_addr) {
    return;
  }
  out.is_second_fault_capture = true;
  out.second_fault_qpc = stream.qpc;
}

void ResolveFaultModule(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<ModuleInfo>& allModules,
  AnalysisResult& out)
{
  if (out.exc_addr == 0) {
    return;
  }
  if (auto idx = FindModuleIndexForAddress(allModules, out.exc_addr)) {
    const auto& m = allModules[*idx];
    out.fault_module_path = m.path;
    out.fault_module_filename = m.filename;
    const std::uint64_t off = out.exc_addr - m.base;
    out.fault_module_offset = off;
    out.fault_module_plus_offset = minidump::ModulePlusOffsetText(m.filename, off);
    out.inferred_mod_name = m.inferred_mod_name;
  } else if (auto m = ModuleForAddress(dumpBase, dumpSize, out.exc_addr)) {
    out.fault_module_path = m->path;
    out.fault_module_filename = m->filename;
    out.fault_module_plus_offset = m->plusOffset;
    if (out.exc_addr >= m->base) {
      out.fault_module_offset = (out.exc_addr - m->base);
    }
    out.inferred_mod_name = InferMo2ModNameFromPath(out.fault_module_path);
  }
  out.fault_module_external_software = ExternalSoftwareName(out.fault_module_filename, out.fault_module_path);

  if (!out.inferred_mod_name.empty()) {
    const std::wstring inferredLower = WideLower(out.inferred_mod_name);
    const std::wstring faultLower = WideLower(out.fault_module_filename);
    const bool inferredLooksBinaryName =
      (inferredLower.size() >= 4 && inferredLower.substr(inferredLower.size() - 4) == L".dll") ||
      (inferredLower.size() >= 4 && inferredLower.substr(inferredLower.size() - 4) == L".exe");
    const bool faultIsSystem = IsSystemishModuleAt(out.fault_module_filename, out.fault_module_path);
    if (faultIsSystem || IsGameExeModule(out.fault_module_filename) || inferredLooksBinaryName || inferredLower == faultLower) {
      out.inferred_mod_name.clear();
    }
  }
}

void ParseBlackboxStream(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::optional<Mo2Index>& mo2Index,
  const std::vector<std::wstring>& modulePaths,
  AnalysisResult& out,
  Mo2FolderCache* sharedMo2FolderCache)
{
  void* bbPtr = nullptr;
  ULONG bbSize = 0;
  if (!ReadStreamSized(dumpBase, dumpSize, skydiag::protocol::kMinidumpUserStream_Blackbox, &bbPtr, &bbSize) || !bbPtr ||
      bbSize < offsetof(skydiag::SharedLayout, resources)) {
    return;
  }
  const auto* snap = static_cast<const skydiag::SharedLayout*>(bbPtr);
  const auto ver = snap->header.version;
  if (snap->header.magic != skydiag::kMagic ||
      (ver != 1u && ver != 2u && ver != 3u && ver != skydiag::kVersion)) {
    return;
  }

  out.has_blackbox = true;
  out.pid = snap->header.pid;
  out.blackbox_start_qpc = snap->header.start_qpc;
  out.blackbox_qpc_freq = snap->header.qpc_freq;
  out.state_flags = snap->header.state_flags;
  const bool en = out.language == i18n::Language::kEnglish;
  if (out.state_flags & skydiag::kState_MessagingMissing) {
    out.diagnostics.emplace_back(en ? L"[Plugin] SKSE messaging was unavailable. Menu and save/load events are missing."
                                    : L"[플러그인] SKSE 메시지 인터페이스가 없어 메뉴와 저장·불러오기 이벤트를 기록할 수 없습니다.");
  }
  if (out.state_flags & skydiag::kState_ListenerRejected) {
    out.diagnostics.emplace_back(en ? L"[Plugin] SKSE listener registration failed. Menu and save/load events are missing."
                                    : L"[플러그인] SKSE 리스너 등록에 실패해 메뉴와 저장·불러오기 이벤트를 기록할 수 없습니다.");
  }
  if (out.state_flags & skydiag::kState_MenuSinkUnavailable) {
    out.diagnostics.emplace_back(en ? L"[Plugin] Menu event registration failed. Loading and menu state may be incomplete."
                                    : L"[플러그인] 메뉴 이벤트 등록에 실패해 로딩 및 메뉴 상태가 불완전할 수 있습니다.");
  }
  if (out.state_flags & skydiag::kState_HelperProgressDelayed) {
    out.diagnostics.emplace_back(en ? L"[Helper] The capture loop was delayed. Check the session log for its last stage."
                                    : L"[헬퍼] 수집 처리가 지연됐습니다. 세션 로그에서 마지막 진행 단계를 확인하세요.");
  }
  out.blackbox_crash_seq = snap->header.crash_seq;
  out.blackbox_exception_code = snap->header.crash.exception_code;
  out.blackbox_faulting_tid = snap->header.crash.faulting_tid;
  out.blackbox_exception_addr = snap->header.crash.exception_addr;

  std::uint32_t cap = snap->header.capacity;
  if (cap == 0 || cap > skydiag::kEventCapacity) {
    cap = skydiag::kEventCapacity;
  }
  const std::uint64_t freq = snap->header.qpc_freq ? snap->header.qpc_freq : 1;
  const std::uint64_t start = snap->header.start_qpc;
  if (out.is_second_fault_capture && snap->header.qpc_freq != 0u &&
      out.second_fault_qpc != 0u && out.second_fault_qpc >= start) {
    out.second_fault_time_ms = 1000.0 * (static_cast<double>(out.second_fault_qpc - start) / static_cast<double>(freq));
  }
  // The counters start equal. The heartbeat task updates the latter when it first runs.
  out.blackbox_heartbeat_not_started =
    start != 0u && snap->header.qpc_freq != 0u && snap->header.last_heartbeat_qpc == start;
  out.blackbox_last_heartbeat_ms = (start && snap->header.qpc_freq && snap->header.last_heartbeat_qpc > start)
    ? (1000.0 * (static_cast<double>(snap->header.last_heartbeat_qpc - start) / static_cast<double>(freq)))
    : -1.0;
  if (start && snap->header.qpc_freq && snap->header.last_heartbeat_qpc > start) {
    out.freeze_episode_key = std::to_string(bucket::Fnv1a64(
      std::to_string(start) + "|" + std::to_string(snap->header.last_heartbeat_qpc)));
  }
  const std::uint32_t writeIndex = snap->header.write_index;
  const std::uint32_t begin = (writeIndex > cap) ? (writeIndex - cap) : 0;

  out.events.clear();
  out.events.reserve(static_cast<std::size_t>(std::min<std::uint32_t>(writeIndex, cap)));
  for (std::uint32_t i = begin; i < writeIndex; i++) {
    const auto& ev = snap->events[i % cap];
    const std::uint32_t seq1 = ev.seq;
    // The writer commits ring index i as seq i*2. Any other even value is a
    // slot a lap behind or one that two writers of different laps spliced.
    if ((seq1 & 1u) != 0u || seq1 != i * 2u) {
      continue;
    }

    skydiag::BlackboxEvent tmp{};
    std::memcpy(&tmp, &ev, sizeof(tmp));
    const std::uint32_t seq2 = ev.seq;
    if (seq1 != seq2 || (seq2 & 1u) != 0u) {
      continue;
    }

    if (tmp.type == static_cast<std::uint16_t>(skydiag::EventType::kInvalid)) {
      continue;
    }

    EventRow row{};
    row.i = i;
    row.tid = tmp.tid;
    row.type = tmp.type;
    row.type_name = internal::EventTypeName(tmp.type);
    row.a = tmp.payload.a;
    row.b = tmp.payload.b;
    row.c = tmp.payload.c;
    row.d = tmp.payload.d;
    row.detail = internal::FormatEventDetail(row.type, row.a, row.b, row.c, row.d);
    row.t_ms = (tmp.qpc >= start)
      ? (1000.0 * (static_cast<double>(tmp.qpc - start) / static_cast<double>(freq)))
      : 0.0;
    out.events.push_back(std::move(row));
  }

  out.resources.clear();
  if (bbSize < sizeof(skydiag::SharedLayout)) {
    return;
  }

  const auto& rl = snap->resources;
  const std::uint32_t rCap = skydiag::kResourceCapacity;
  const std::uint32_t rWrite = rl.write_index;
  const std::uint32_t rBegin = (rWrite > rCap) ? (rWrite - rCap) : 0;

  out.resources.reserve(static_cast<std::size_t>(std::min<std::uint32_t>(rWrite, rCap)));

  for (std::uint32_t i = rBegin; i < rWrite; i++) {
    const auto& ent = rl.entries[i % rCap];
    const std::uint32_t seq1 = ent.seq;
    // Committed as seq i*2, as in the event ring above.
    if ((seq1 & 1u) != 0u || seq1 != i * 2u) {
      continue;
    }

    skydiag::ResourceEntry tmp{};
    std::memcpy(&tmp, &ent, sizeof(tmp));
    const std::uint32_t seq2 = ent.seq;
    if (seq1 != seq2 || (seq2 & 1u) != 0u) {
      continue;
    }

    const std::size_t maxN = sizeof(tmp.path_utf8);
    std::size_t len = 0;
    while (len < maxN && tmp.path_utf8[len] != '\0') {
      len++;
    }
    if (len == 0) {
      continue;
    }

    ResourceRow rr{};
    rr.tid = tmp.tid;
    rr.t_ms = (tmp.qpc >= start)
      ? (1000.0 * (static_cast<double>(tmp.qpc - start) / static_cast<double>(freq)))
      : 0.0;
    // Plugins before v0.2.68 stored the game's ANSI path bytes as they came.
    rr.path = Utf8OrAnsiToWide(std::string_view(tmp.path_utf8, len));
    rr.kind = internal::ResourceKindFromPath(rr.path);
    out.resources.push_back(std::move(rr));
  }

  constexpr std::size_t kMaxKeep = 120;
  if (out.resources.size() > kMaxKeep) {
    out.resources.erase(out.resources.begin(), out.resources.end() - kMaxKeep);
  }

  out.recent_scripts.clear();
  if (bbSize >= sizeof(skydiag::ExtendedLayout)) {
    const auto& scripts = static_cast<const skydiag::ExtendedLayout*>(bbPtr)->scripts;
    if (scripts.magic == skydiag::kScriptTraceMagic) {
      const std::uint32_t count = scripts.write_index;
      for (auto i = count > skydiag::kScriptCapacity ? count - skydiag::kScriptCapacity : 0u; i < count; ++i) {
        const auto& entry = scripts.entries[i % skydiag::kScriptCapacity];
        if (entry.seq != i * 2u || !entry.tid || entry.qpc < start) continue;
        const auto n = strnlen(entry.path_utf8, sizeof(entry.path_utf8));
        if (!n || n == sizeof(entry.path_utf8)) continue;
        auto path = Utf8ToWide(std::string_view(entry.path_utf8, n));
        if (!path.ends_with(L".pex") || path.find_first_of(L":\r\n") != std::wstring::npos ||
            path.find(L"..") != std::wstring::npos || path.starts_with(L"\\") || path.starts_with(L"/")) continue;
        auto& row = out.recent_scripts.emplace_back();
        row.path = std::move(path);
        row.kind = L"pex";
        row.tid = entry.tid;
        row.t_ms = 1000.0 * static_cast<double>(entry.qpc - start) / static_cast<double>(freq);
      }
    }
  }

  if (mo2Index && (!out.resources.empty() || !out.recent_scripts.empty())) {
    std::unordered_map<std::wstring, std::vector<std::wstring>> mo2ProvidersCache;
    Mo2FolderCache localMo2FolderCache;
    Mo2FolderCache& mo2FolderCache = sharedMo2FolderCache ? *sharedMo2FolderCache : localMo2FolderCache;

    const auto normMo2Key = [](std::wstring_view relPath) {
      std::wstring key(relPath);
      while (!key.empty() && (key.front() == L'\\' || key.front() == L'/')) {
        key.erase(key.begin());
      }
      for (auto& ch : key) {
        if (ch == L'/') {
          ch = L'\\';
        }
        ch = static_cast<wchar_t>(towlower(ch));
      }
      return key;
    };

    auto resolve = [&](ResourceRow& rr) {
      const std::wstring key = normMo2Key(rr.path);
      auto it = mo2ProvidersCache.find(key);
      if (it == mo2ProvidersCache.end()) {
        rr.providers = FindMo2ProvidersForDataPath(*mo2Index, rr.path, /*maxProviders=*/8, &mo2FolderCache);
        it = mo2ProvidersCache.emplace(key, rr.providers).first;
      } else {
        rr.providers = it->second;
      }
      rr.is_conflict = rr.providers.size() >= 2;
    };
    for (auto& rr : out.resources) resolve(rr);
    for (auto& rr : out.recent_scripts) resolve(rr);
  }
}

void LoadPluginScanJson(
  const std::wstring& dumpPath,
  void* dumpBase,
  std::uint64_t dumpSize,
  AnalysisResult& out)
{
  void* pluginPtr = nullptr;
  ULONG pluginSize = 0;
  if (ReadStreamSized(dumpBase, dumpSize, skydiag::protocol::kMinidumpUserStream_PluginInfo, &pluginPtr, &pluginSize) &&
      pluginPtr && pluginSize > 0) {
    out.has_plugin_scan = true;
    out.plugin_scan_json_utf8.assign(static_cast<const char*>(pluginPtr), static_cast<std::size_t>(pluginSize));
  }
  if (!out.has_plugin_scan) {
    const std::filesystem::path dumpFs(dumpPath);
    const auto sidecarPath = dumpFs.parent_path() / (dumpFs.stem().wstring() + L"_PluginScan.json");
    std::string sidecarJson;
    if (ReadTextFileUtf8(skydiag::PathForIo(sidecarPath), &sidecarJson) && !sidecarJson.empty()) {
      out.has_plugin_scan = true;
      out.plugin_scan_json_utf8 = std::move(sidecarJson);
    }
  }
}

void LoadGpuDriverLog(
  const std::wstring& dumpPath,
  void* dumpBase,
  std::uint64_t dumpSize,
  AnalysisResult& out)
{
  ReadGpuDriverLog(dumpBase, dumpSize, out.gpu_driver_log);
  if (out.gpu_driver_log.recorded) {
    return;
  }
  const std::filesystem::path dumpFs(dumpPath);
  const auto sidecarPath = dumpFs.parent_path() / (dumpFs.stem().wstring() + L"_GpuDriverEvents.json");
  std::string sidecarJson;
  if (ReadTextFileUtf8(skydiag::PathForIo(sidecarPath), &sidecarJson) && !sidecarJson.empty()) {
    ApplyGpuDriverLogJson(sidecarJson, out.gpu_driver_log);
  }
}

namespace {

// The MO2 and game folders below come from the dump: its module paths and
// the helper's plugin scan. Like the module files themselves (review M16),
// they are read only on a local fixed disk, so a crafted dump cannot make
// the analyzer list or open files on a UNC share.
bool IsLocalFixedDriveFolder(const std::filesystem::path& dir)
{
  return minidump::IsLocalFixedDrivePath(dir.native());
}

// The first module path under an MO2 "mods" folder on a local fixed disk, as
// the list the Mo2Index helpers take; empty when there is none. *refused (if
// given) is set when a module path names an MO2 folder elsewhere.
std::vector<std::wstring> LocalMo2ModulePath(const std::vector<std::wstring>& modulePaths, bool* refused)
{
  for (const auto& path : modulePaths) {
    const auto base = TryInferMo2BaseDirFromModulePaths({ path });
    if (!base) {
      continue;
    }
    if (IsLocalFixedDriveFolder(*base)) {
      return { path };
    }
    if (refused) {
      *refused = true;
    }
  }
  return {};
}

bool CapturedMo2FoldersAreLocal(const CapturedMo2State& state)
{
  for (const auto* dir : { &state.base, &state.modsDir, &state.overwriteDir, &state.profilesDir }) {
    if (!dir->empty() && !IsLocalFixedDriveFolder(*dir)) {
      return false;
    }
  }
  return true;
}

// engine_spin_nan (Analyzer.h EngineSpinInfo): the threads the main thread may
// be waiting on (the game thread FindBlockedGameThread named, the lock owner,
// game threads running engine code while the main thread waits on a sync
// object) and the main thread itself, in that order; only those WCT saw
// running in both passes are probed. The code pattern and the NaN are the
// gate: a NaN in such a loop never lets it end.
void DetectEngineSpin(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<ModuleInfo>& allModules,
  const std::vector<minidump::ThreadRecord>& threads,
  std::uint32_t mainTid,
  const std::vector<ModalStackFrame>& mainThreadFrames,
  const std::vector<ThreadTopFrames>& gameThreadFrames,
  const std::vector<ModalStackFrame>& lockOwnerFrames,
  AnalysisResult& out,
  const internal::stackwalk_internal::MinidumpMemoryView* sharedDumpMemory)
{
  const auto& wait = out.main_thread_wait;
  std::vector<std::uint32_t> tids;
  if (wait.blocked_thread_tid != 0u) {
    tids.push_back(wait.blocked_thread_tid);
  }
  if (out.main_thread_lock_owner.tid != 0u) {
    tids.push_back(out.main_thread_lock_owner.tid);
  }
  if (wait.kind == "engine_wait" && wait.wait_class == "sync") {
    for (const auto& thread : gameThreadFrames) {
      if (!thread.frames.empty() && thread.frames.front().is_game_exe) {
        tids.push_back(thread.tid);
      }
    }
  }
  tids.push_back(mainTid);
  const auto running = internal::FindWctThreadsRunningInBothPasses(out.wct_json_utf8, tids);
  for (const auto tid : running) {
    const auto probe = internal::ProbeFloatCompareSpin(dumpBase, dumpSize, allModules, threads, tid, sharedDumpMemory);
    if (!probe.loop_found) {
      continue;
    }
    const auto mi = FindModuleIndexForAddress(allModules, probe.rip);
    if (!mi || !allModules[*mi].is_game_exe) {
      continue;  // a loop in a plugin is that plugin running, as before
    }
    if (out.engine_spin.loop_found && (out.engine_spin.nan_detected || !probe.nan)) {
      continue;  // the first NaN loop wins, else the first loop
    }
    const std::vector<ModalStackFrame>* frames = nullptr;
    if (tid == mainTid) {
      frames = &mainThreadFrames;
    } else if (tid == out.main_thread_lock_owner.tid && !lockOwnerFrames.empty()) {
      frames = &lockOwnerFrames;
    } else {
      const auto it = std::find_if(gameThreadFrames.begin(), gameThreadFrames.end(),
        [&](const ThreadTopFrames& t) { return t.tid == tid; });
      frames = it != gameThreadFrames.end() ? &it->frames : nullptr;
    }
    auto& spin = out.engine_spin;
    spin = EngineSpinInfo{};
    spin.loop_found = true;
    spin.nan_detected = probe.nan;
    spin.tid = tid;
    spin.is_main_thread = tid == mainTid;
    spin.rip_module = allModules[*mi].filename;
    spin.rip_offset = probe.rip - allModules[*mi].base;
    spin.compare = probe.compare;
    spin.nan_register = probe.nan_register;
    spin.nan_bits = probe.nan_bits;
    spin.mxcsr = probe.mxcsr;
    spin.call_path_modules = frames ? CallPathModules(*frames) : std::vector<std::wstring>{};
  }
}

// ADR-0021: the game executable as the dump holds it: its writable data
// sections (from the image header the helper keeps with the lock windows) and
// a reader of the dump's own memory. Dumps without that header give no
// writable data, so no lock is read from them.
struct DumpGameData
{
  std::shared_ptr<const internal::stackwalk_internal::MinidumpMemoryView> memory;
  GameLockImage image;
};

DumpGameData ReadDumpGameData(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<ModuleInfo>& allModules,
  const std::vector<minidump::ThreadRecord>* threads,
  const std::shared_ptr<const internal::stackwalk_internal::MinidumpMemoryView>& sharedDumpMemory = nullptr)
{
  DumpGameData data;
  if (sharedDumpMemory) {
    if (sharedDumpMemory->ActiveRanges().empty()) {
      return data;
    }
    data.memory = sharedDumpMemory;
  } else {
    auto memory = std::make_shared<internal::stackwalk_internal::MinidumpMemoryView>();
    if (!memory->Init(dumpBase, dumpSize, threads)) {
      return data;
    }
    data.memory = std::move(memory);
  }
  const auto exe = std::find_if(allModules.begin(), allModules.end(), [](const ModuleInfo& m) { return m.is_game_exe; });
  if (exe == allModules.end()) {
    return data;
  }
  data.image.module = exe->filename;
  data.image.base = exe->base;
  data.image.end = exe->end;
  std::vector<std::uint8_t> header(skydiag::game_locks::kHeaderBytes);
  std::size_t got = 0;
  if (data.memory->ReadDump(exe->base, header.data(), header.size(), got) && got == header.size()) {
    data.image.writable = skydiag::game_locks::WritableSections(header.data(), header.size(), exe->base);
    // A section the header puts outside the module is not trusted.
    std::erase_if(data.image.writable, [&](const skydiag::game_locks::AddressRange& r) {
      return r.begin < exe->base || r.end > exe->end || r.begin >= r.end;
    });
  }
  return data;
}

std::vector<GameFrameRef> FrameRefs(const std::vector<ModuleInfo>& allModules, const std::vector<std::uint64_t>& pcs)
{
  std::vector<GameFrameRef> refs;
  refs.reserve(pcs.size());
  for (const auto pc : pcs) {
    GameFrameRef ref{};
    if (const auto index = FindModuleIndexForAddress(allModules, pc)) {
      ref.module = allModules[*index].filename;
      ref.offset = pc - allModules[*index].base;
    } else {
      ref.offset = pc;
    }
    refs.push_back(std::move(ref));
  }
  return refs;
}

// The registers and stack slots the helper looked at
// (shared/SkyrimDiagGameLocks.h), from the thread's dump context.
std::vector<std::pair<std::wstring, std::uint64_t>> GameLockRoots(
  const internal::stackwalk_internal::MinidumpMemoryView& memory,
  const CONTEXT& c)
{
  const std::array<std::uint64_t, skydiag::game_locks::kRegisterNames.size()> registers = {
    c.Rbx, c.Rbp, c.Rsi, c.Rdi, c.R12, c.R13, c.R14, c.R15,
  };
  std::vector<std::pair<std::wstring, std::uint64_t>> roots;
  for (std::size_t i = 0; i < registers.size(); ++i) {
    const std::string_view name = skydiag::game_locks::kRegisterNames[i];
    roots.emplace_back(std::wstring(name.begin(), name.end()), registers[i]);
  }
  for (std::size_t offset = 0; offset < skydiag::game_locks::kStackBytes; offset += 8) {
    std::uint64_t value = 0;
    std::size_t got = 0;
    if (!memory.Read(c.Rsp + offset, &value, sizeof(value), got) || got != sizeof(value)) {
      break;
    }
    wchar_t location[32]{};
    swprintf_s(location, L"RSP+%llX", static_cast<unsigned long long>(offset));
    roots.emplace_back(location, value);
  }
  return roots;
}

// The signature input's engine-lock facts, from game data already read.
void FillGameLockSignatureInputFrom(const DumpGameData& data, const AnalysisResult& out, SignatureMatchInput& input)
{
  input.game_lock_threads.clear();
  for (const auto& wait : out.game_lock_waits) {
    if (wait.lock_only_thread) {
      continue;
    }
    SignatureGameLockThread thread{};
    thread.tid = wait.tid;
    for (const auto& frame : wait.frames) {
      thread.frames.emplace_back(frame.module, frame.offset);
    }
    input.game_lock_threads.push_back(std::move(thread));
  }
  input.game_lock_cycle_tids.clear();
  if (out.engine_lock_deadlock.kind != "confirmed_cycle") {
    for (const auto& link : out.engine_lock_deadlock.cycle) {
      input.game_lock_cycle_tids.push_back(link.tid);
    }
  }
  input.read_game_lock = nullptr;
  if (input.game_lock_threads.empty() || !data.memory || data.image.writable.empty()) {
    return;
  }
  input.read_game_lock = [memory = data.memory, image = data.image](
                           std::uint64_t rva, std::uint32_t& word0, std::uint32_t& word1) {
    if (rva > UINT64_MAX - image.base) {
      return false;
    }
    const std::uint64_t address = image.base + rva;
    if (!skydiag::game_locks::PointsIntoWritable(image.writable, address)) {
      return false;
    }
    std::uint32_t words[2]{};
    std::size_t got = 0;
    if (!memory->Read(address, words, sizeof(words), got) || got != sizeof(words)) {
      return false;
    }
    word0 = words[0];
    word1 = words[1];
    return true;
  };
}

// ADR-0021: the game threads (and the main thread) waiting in a delay under
// game code, the held engine locks they point at, and a wait-for cycle among
// them. Without one, a known deadlock pattern whose stacks and lock memory a
// signature matches is the deadlock instead (a lock held for read names no
// owner, so such a cycle cannot be read from memory alone).
void DetectGameLockWaits(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<ModuleInfo>& allModules,
  const std::vector<minidump::ThreadRecord>& threads,
  std::uint32_t mainTid,
  const std::vector<ModalStackFrame>& mainThreadFrames,
  const std::vector<ThreadTopFrames>& gameThreadFrames,
  const DumpGameData& data,
  const DumpMemoryReader& read,
  internal::GameLockStackwalk& lockWalk,
  const AnalyzeOptions& opt,
  AnalysisResult& out,
  SharedSignatureDbCache* sharedSigDb)
{
  if (!data.memory || data.image.module.empty()) {
    return;
  }
  std::vector<GameLockThreadInput> inputs;
  const auto addInput = [&](std::uint32_t tid, bool isMain, const std::vector<ModalStackFrame>& top,
                          const std::vector<std::uint64_t>& pcs, const std::vector<FrameRegisters>& registers) {
    const auto record = std::find_if(threads.begin(), threads.end(), [tid](const auto& t) { return t.tid == tid; });
    CONTEXT context{};
    if (top.empty() || record == threads.end() ||
        !minidump::ReadThreadContextWin64(dumpBase, dumpSize, *record, context)) {
      return;
    }
    GameLockThreadInput input{};
    input.tid = tid;
    input.is_main_thread = isMain;
    input.top_frames = top;
    input.frames = FrameRefs(allModules, pcs);
    input.roots = GameLockRoots(*data.memory, context);
    input.frame_registers = registers;
    inputs.push_back(std::move(input));
  };
  {
    std::vector<std::uint64_t> pcs;
    pcs.reserve(mainThreadFrames.size());
    for (const auto& frame : mainThreadFrames) {
      pcs.push_back(frame.pc);
    }
    addInput(mainTid, true, mainThreadFrames, pcs, lockWalk.main_registers);
  }
  for (const auto& thread : gameThreadFrames) {
    if (thread.tid != mainTid) {
      addInput(thread.tid, false, thread.frames, thread.pcs, thread.frame_registers);
    }
  }
  std::vector<std::uint32_t> dumpTids;
  dumpTids.reserve(threads.size());
  for (const auto& t : threads) {
    dumpTids.push_back(t.tid);
  }
  out.game_lock_waits = FindGameLockWaits(inputs, data.image, read, dumpTids);
  auto& deadlock = out.engine_lock_deadlock;
  deadlock.module = data.image.module;
  deadlock.cycle = FindEngineLockCycle(out.game_lock_waits);
  deadlock.detected = !deadlock.cycle.empty();
  if (deadlock.detected) {
    deadlock.kind = "cycle";
    return;
  }
  if (!out.game_lock_waits.empty() && !data.image.writable.empty() && !opt.data_dir.empty()) {
    SignatureDatabase localSigDb;
    const SignatureDatabase* sigDb = sharedSigDb ? sharedSigDb->Get(opt.data_dir) : nullptr;
    if (!sharedSigDb && localSigDb.LoadFromJson(std::filesystem::path(opt.data_dir) / L"crash_signatures.json")) {
      sigDb = &localSigDb;
    }
    if (sigDb) {
      SignatureMatchInput input{};
      input.game_version = out.game_version;
      input.freeze_state = "engine_lock_deadlock";
      FillGameLockSignatureInputFrom(data, out, input);
      // Only a pattern that names the threads and their locks proves a deadlock.
      const auto match = sigDb->Match(input, /*useKorean=*/false);
      if (match && !match->game_lock_tids.empty()) {
        deadlock.detected = true;
        deadlock.kind = "known_pattern";
        deadlock.known_pattern = match->id;
        deadlock.pattern_tids = match->game_lock_tids;
        return;
      }
    }
  }

  // The modal probe retains only the top frames for ADR-0021. A read scope
  // can be deeper, so use all of the parallel PCs for the confirmed graph.
  if (!inputs.empty() && inputs.front().is_main_thread && !lockWalk.main_registers.empty()) {
    std::vector<std::uint64_t> pcs;
    pcs.reserve(lockWalk.main_registers.size());
    for (const auto& frame : lockWalk.main_registers) {
      pcs.push_back(frame.pc);
    }
    inputs.front().frames = FrameRefs(allModules, pcs);
  }
  for (const auto& thread : lockWalk.extra_threads) {
    GameLockThreadInput input{};
    input.tid = thread.tid;
    input.top_frames = thread.frames;
    input.frames = FrameRefs(allModules, thread.pcs);
    input.frame_registers = thread.frame_registers;
    inputs.push_back(std::move(input));
  }
  ApplyConfirmedGameLockWaits(inputs, data.image, lockWalk.functions, read, dumpTids, out);
}

// ADR-0010 addendum (2026-10-22): the objects the threads that matter in a
// freeze pointed at (shared/SkyrimDiagHangObjectThreads.h, plus the threads
// the verdicts name), read from the memory the helper kept for them. Dumps
// without that memory give none. A clue, never a candidate.
void ReadFreezeThreadObjects(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<ModuleInfo>& allModules,
  const std::vector<minidump::ThreadRecord>& threads,
  std::uint32_t mainTid,
  const std::vector<std::uint32_t>& gameThreadTids,
  AnalysisResult& out,
  const internal::stackwalk_internal::MinidumpMemoryView* sharedDumpMemory)
{
  auto tids = skydiag::hang_objects::SelectThreadIds(mainTid, out.wct_json_utf8, gameThreadTids);
  const auto chain = skydiag::hang_objects::WaitChainThreadIds(mainTid, out.wct_json_utf8);
  const std::uint32_t ownerTid = out.main_thread_lock_owner.tid;
  const std::uint32_t blockedTid = out.main_thread_wait.blocked_thread_tid;
  const std::uint32_t spinTid = out.engine_spin.loop_found ? out.engine_spin.tid : 0u;
  for (const auto tid : { ownerTid, blockedTid, spinTid }) {
    if (tid != 0u && std::find(tids.begin(), tids.end(), tid) == tids.end()) {
      tids.push_back(tid);
    }
  }
  const auto& participants = out.engine_lock_deadlock.participants;
  for (const auto tid : participants) {
    if (std::find(tids.begin(), tids.end(), tid) == tids.end()) {
      tids.push_back(tid);
    }
  }
  for (const auto tid : tids) {
    const auto record = std::find_if(threads.begin(), threads.end(), [tid](const auto& t) { return t.tid == tid; });
    CONTEXT context{};
    if (record == threads.end() || !minidump::ReadThreadContextWin64(dumpBase, dumpSize, *record, context)) {
      continue;
    }
    auto objects = ReadDumpObjects(dumpBase, dumpSize, threads, allModules, context, sharedDumpMemory);
    if (objects.empty()) {
      continue;
    }
    FreezeThreadObjects entry{};
    entry.tid = tid;
    if (tid == mainTid) {
      entry.roles.emplace_back("main");
    }
    if (tid != ownerTid && std::find(chain.begin(), chain.end(), tid) != chain.end()) {
      entry.roles.emplace_back("wait_chain");
    }
    if (tid == ownerTid) {
      entry.roles.emplace_back("lock_owner");
    }
    if (tid == blockedTid) {
      entry.roles.emplace_back("blocked_thread");
    }
    if (tid == spinTid) {
      entry.roles.emplace_back("engine_spin");
    }
    if (std::find(participants.begin(), participants.end(), tid) != participants.end()) {
      entry.roles.emplace_back("engine_lock_deadlock");
    }
    if (entry.roles.empty()) {
      entry.roles.emplace_back("running");
    }
    entry.objects = std::move(objects);
    out.freeze_thread_objects.push_back(std::move(entry));
  }
}

}  // namespace

namespace internal {

void FillGameLockSignatureInput(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<minidump::ModuleInfo>& modules,
  const AnalysisResult& out,
  SignatureMatchInput& input,
  const std::shared_ptr<const internal::stackwalk_internal::MinidumpMemoryView>& sharedDumpMemory)
{
  // The dump is read again only when there are waits to match and no shared index was built.
  if (out.game_lock_waits.empty()) {
    FillGameLockSignatureInputFrom(DumpGameData{}, out, input);
    return;
  }
  if (sharedDumpMemory) {
    FillGameLockSignatureInputFrom(
      ReadDumpGameData(dumpBase, dumpSize, modules, nullptr, sharedDumpMemory),
      out,
      input);
    return;
  }
  const auto threads = LoadThreads(dumpBase, dumpSize);
  FillGameLockSignatureInputFrom(
    ReadDumpGameData(dumpBase, dumpSize, modules, &threads, nullptr),
    out,
    input);
}

}  // namespace internal

std::optional<Mo2Index> BuildMo2IndexForDump(const std::vector<std::wstring>& modulePaths, AnalysisResult& out)
{
  std::optional<Mo2Index> idx;
  bool refused = false;
  auto captured = TryParseCapturedMo2State(out.plugin_scan_json_utf8);
  if (captured && !CapturedMo2FoldersAreLocal(*captured)) {
    refused = true;
    captured.reset();
  }
  if (captured) {
    idx = BuildMo2IndexFromCapture(*captured);
  } else {
    // A dump captured before the helper recorded MO2 state, or state it could
    // not read: what is on disk now may be another profile or changed mods.
    idx = TryBuildMo2IndexFromModulePaths(LocalMo2ModulePath(modulePaths, &refused));
  }
  if (refused && !idx) {
    out.diagnostics.push_back(L"[MO2] the dump names an MO2 folder that is not on a local fixed disk; not read");
  }
  if (idx) {
    out.mo2_providers_source = idx->source == Mo2Index::Source::kCrashTime ? "crash_time" : "analysis_time";
    out.mo2_profile_name = idx->profileName;
  }
  return idx;
}

void IntegratePluginScan(
  const std::wstring& dumpPath,
  const std::vector<ModuleInfo>& allModules,
  void* dumpBase,
  std::uint64_t dumpSize,
  const AnalyzeOptions& opt,
  AnalysisResult& out)
{
  if (!out.has_plugin_scan) {
    LoadPluginScanJson(dumpPath, dumpBase, dumpSize, out);
  }

  ParsedPluginScan parsedPluginScan{};
  bool parsedPluginScanOk = false;
  if (out.has_plugin_scan && !out.plugin_scan_json_utf8.empty()) {
    parsedPluginScanOk = ParsePluginScanJson(out.plugin_scan_json_utf8, &parsedPluginScan);
    if (parsedPluginScanOk) {
      out.missing_masters = ComputeMissingMasters(parsedPluginScan);
      out.skse_log = parsedPluginScan.skse_log;

      const bool hasHeader171 = AnyPluginHeaderVersionGte(parsedPluginScan, 1.71);
      // BEES ships SKSE\Plugins\BackportedESLSupport.dll; "bees.dll" is kept
      // for any build named after the mod (the Helper preflight checks both).
      bool hasBees = false;
      for (const auto& m : allModules) {
        const auto name = WideLower(m.filename);
        if (name == L"backportedeslsupport.dll" || name == L"bees.dll") {
          hasBees = true;
          break;
        }
      }
      bool gameVersionLt1130 = false;
      if (!out.game_version.empty()) {
        gameVersionLt1130 = IsGameVersionLessThan(out.game_version, "1.6.1130");
      }
      out.needs_bees = hasHeader171 && gameVersionLt1130 && !hasBees;
    }
  }

  if (parsedPluginScanOk && !opt.data_dir.empty()) {
    PluginRules pluginRules;
    const auto rulesPath = std::filesystem::path(opt.data_dir) / L"plugin_rules.json";
    if (!pluginRules.LoadFromJson(rulesPath)) {
      out.diagnostics.push_back(L"[Data] failed to load plugin_rules.json");
    } else {
      PluginRulesContext ctx{};
      ctx.scan = &parsedPluginScan;
      ctx.game_version = out.game_version;
      ctx.use_korean = (opt.language == i18n::Language::kKorean);
      ctx.missing_masters = out.missing_masters;
      ctx.missing_masters_computed = true;
      ctx.loaded_module_filenames.reserve(allModules.size());
      for (const auto& m : allModules) {
        if (!m.filename.empty()) {
          ctx.loaded_module_filenames.push_back(m.filename);
        }
      }
      out.plugin_diagnostics = pluginRules.Evaluate(ctx);
    }
  }
}

bool DetermineHangLike(
  bool nameHang,
  const AnalysisResult& out)
{
  if (out.is_second_fault_capture) {
    return false;
  }
  bool hasHangEvent = false;
  for (const auto& ev : out.events) {
    if (ev.type == static_cast<std::uint16_t>(skydiag::EventType::kHangMark)) {
      hasHangEvent = true;
      break;
    }
  }

  bool hangLike = false;
  bool capSaysHang = false;
  if (out.has_wct) {
    if (auto wct = internal::TryParseWctFreezeSummary(out.wct_json_utf8)) {
      const bool wctHasCycle = wct->cycles > 0;
      if (wct->has_capture) {
        capSaysHang = wctHasCycle || wct->suggestsHang;
        hangLike = capSaysHang;
      } else {
        capSaysHang = wctHasCycle;
        hangLike = wctHasCycle || nameHang;
      }
    } else {
      hangLike = nameHang;
    }

    if (hasHangEvent) {
      hangLike = true;
    }

    if (!capSaysHang && !hasHangEvent) {
      if (out.has_blackbox) {
        if (auto hbAge = internal::InferHeartbeatAgeFromEventsSec(out.events)) {
          if (*hbAge < internal::kNotHangHeartbeatAgeSec) {
            hangLike = false;
          }
        }
      }
    }
  } else {
    hangLike = nameHang || hasHangEvent;
  }

  return hangLike;
}

crashlogger_core::CrashLoggerSystemNamedModFn CrashLoggerSystemNamedModTest(
  const std::vector<ModuleInfo>& allModules)
{
  struct ModuleCopyFlags
  {
    bool has_mod_copy = false;
    bool has_non_mod_copy = false;
  };
  const auto isModCopy = [](const ModuleInfo& m) {
    return !IsSystemishModuleAt(m.filename, m.path) && m.external_software.empty();
  };
  auto byFilenameLower = std::make_shared<std::unordered_map<std::wstring, ModuleCopyFlags>>();
  byFilenameLower->reserve(allModules.size());
  for (const auto& m : allModules) {
    if (m.filename.empty()) {
      continue;
    }
    auto& flags = (*byFilenameLower)[WideLower(m.filename)];
    if (isModCopy(m)) {
      flags.has_mod_copy = true;
    } else {
      flags.has_non_mod_copy = true;
    }
  }

  return [&allModules, byFilenameLower = std::move(byFilenameLower), isModCopy](
           std::string_view moduleUtf8,
           std::uint64_t address) {
    const std::wstring module = Utf8ToWide(std::string(moduleUtf8));
    const std::wstring moduleLower = WideLower(module);
    if (moduleLower.empty() || IsGameExeModule(module) || IsKnownHookFramework(module) ||
        IsExternalSoftwareModule(module)) {
      return false;
    }
    const auto it = byFilenameLower->find(moduleLower);
    // Only modules whose filename would otherwise be treated as a Windows or
    // external DLL (hardcoded system names like d3d11.dll, or any name that
    // also has a system/external copy loaded, like a game-folder winmm.dll
    // proxy alongside System32\winmm.dll).
    const bool sharesSystemOrExternalName =
      IsSystemishModule(module) || (it != byFilenameLower->end() && it->second.has_non_mod_copy);
    if (!sharesSystemOrExternalName) {
      return false;
    }
    // Such a proxy loads the Windows DLL of the same name too, so the frame
    // address picks the copy.
    if (address != 0) {
      if (const auto index = FindModuleIndexForAddress(allModules, address)) {
        const auto& m = allModules[*index];
        return WideLower(m.filename) == moduleLower && isModCopy(m);
      }
    }
    // Without one, only a name no Windows copy shares.
    return it != byFilenameLower->end() && it->second.has_mod_copy && !it->second.has_non_mod_copy;
  };
}

void IntegrateCrashLoggerLog(
  const std::wstring& dumpPath,
  const std::vector<ModuleInfo>& allModules,
  const std::vector<std::wstring>& modulePaths,
  const std::optional<Mo2Index>& mo2Index,
  AnalysisResult& out,
  PreloadedCrashLoggerData* outPreloaded,
  const Mo2FolderCache* mo2FolderCache,
  bool hasCrashLoggerSoftwareStack,
  std::uint64_t exceptionThreadStart,
  bool hasOuterCrashLoggerFrame,
  bool crashLoggerThreadFault)
{
  if (outPreloaded) {
    *outPreloaded = {};
  }
  std::wstring clErr;
  const auto dumpFs = std::filesystem::path(dumpPath);
  std::optional<std::filesystem::path> gameRootDir;
  for (const auto& m : allModules) {
    if (m.path.empty() || m.filename.empty()) {
      continue;
    }
    if (minidump::IsGameExeModule(m.filename)) {
      // CrashLogger.ini and a relative Crashlog Directory are read from here.
      if (const auto dir = std::filesystem::path(m.path).parent_path(); IsLocalFixedDriveFolder(dir)) {
        gameRootDir = dir;
      }
      break;
    }
  }

  const auto mo2Base = TryInferMo2BaseDirFromModulePaths(LocalMo2ModulePath(modulePaths, nullptr));
  std::optional<CrashLoggerFreezeDumpThread> freezeDumpThread;
  bool startsInCrashLogger = false;
  if (hasCrashLoggerSoftwareStack && out.exc_tid != 0u) {
    const auto startModule = FindModuleIndexForAddress(allModules, exceptionThreadStart);
    startsInCrashLogger = startModule && IsCrashLoggerImage(allModules[*startModule].filename);
    hasOuterCrashLoggerFrame = hasOuterCrashLoggerFrame &&
      (!startModule || startsInCrashLogger || IsCrashLoggerThreadRuntime(allModules[*startModule].filename));
    freezeDumpThread = CrashLoggerFreezeDumpThread{ out.exc_tid, startsInCrashLogger || hasOuterCrashLoggerFrame };
  } else if (crashLoggerThreadFault && out.exc_tid != 0u) {
    // ADR-0045: owned by its stack (InspectCrashLoggerThreadFault), unless
    // the game or a mod started the thread, as above.
    const auto startModule = FindModuleIndexForAddress(allModules, exceptionThreadStart);
    if (!startModule || IsCrashLoggerImage(allModules[*startModule].filename) ||
        IsCrashLoggerThreadRuntime(allModules[*startModule].filename)) {
      freezeDumpThread = CrashLoggerFreezeDumpThread{ out.exc_tid, true };
    }
  }
  out.crash_logger_searched = true;
  CrashLoggerPairingMetadata pairing{};
  auto logPath = TryFindCrashLoggerLogForDump(
    dumpFs,
    mo2Base,
    mo2Index ? &*mo2Index : nullptr,
    gameRootDir,
    &clErr,
    &pairing,
    out.is_second_fault_capture,
    mo2FolderCache,
    freezeDumpThread, out.pid, out.exc_tid);
  out.crash_logger_candidates = std::move(pairing.candidates);
  out.crash_logger_inventory_sha256 = std::move(pairing.visible_inventory_sha256);
  if (pairing.excluded_count > 0) {
    out.diagnostics.push_back(L"[CrashLogger] Ignored competing logs with incompatible process or report headers: " +
      std::to_wstring(pairing.excluded_count));
  }
  if (pairing.unreadable_count > 0) {
    out.diagnostics.push_back(L"[CrashLogger] Unreadable logs or logs beyond the validation limit: " +
      std::to_wstring(pairing.unreadable_count));
  }
  auto logUtf8 = std::move(pairing.selected_bytes);
  crashlogger_core::CrashLoggerIds ids{};
  if (logUtf8) {
    out.crash_logger_log_sha256 = ContentSha256(*logUtf8);
    const auto report = crashlogger_core::SelectCrashLoggerReportAscii(*logUtf8, out.pid, out.exc_tid);
    ids = report.ids;
    if (report.isolated) {
      out.crash_logger_report_sha256 = ContentSha256(report.text);
      *logUtf8 = std::string(report.text);
      out.crash_logger_report_isolated = true;
    }
  }
  const auto exceptionLine = logUtf8 && !ids.conflicting_reports
    ? crashlogger_core::ParseCrashLoggerExceptionLineAscii(*logUtf8) : std::nullopt;
  const bool matchingCrashReport = pairing.selected_kind == "crash" && exceptionLine &&
    (ids.exception_tid == 0u || ids.exception_tid == out.exc_tid) &&
    crashlogger_core::CrashLoggerLocationIs(
      Utf8ToWide(exceptionLine->location), out.fault_module_filename, out.fault_module_offset);
  if (pairing.nearby_automatic_freeze_dump && !hasCrashLoggerSoftwareStack && crashLoggerThreadFault &&
      (!exceptionLine || matchingCrashReport)) {
    // ADR-0045: Crash Logger's own fault. A crash log it wrote of that fault
    // agrees with this, so it stays paired below; one of another crash means
    // Crash Logger was reporting that one, and this is left as it was.
    out.crash_logger_freeze_dump_fault = true;
    out.diagnostics.push_back(
      L"[CrashLogger] hardware fault on a Crash Logger thread (Crash Logger return address near the stack base) "
      L"during a nearby automatic freeze dump.");
  } else if (pairing.nearby_automatic_freeze_dump && hasCrashLoggerSoftwareStack && !matchingCrashReport) {
    out.crash_logger_log_sha256.clear();
    out.crash_logger_report_sha256.clear();
    out.crash_logger_report_isolated = false;
    out.crash_logger_freeze_dump_exception = true;
    const wchar_t* ownership = L"matching [CURRENT THREAD] ID";
    if (startsInCrashLogger) {
      ownership = L"Crash Logger thread start address";
    } else if (hasOuterCrashLoggerFrame) {
      ownership = L"Crash Logger return address near the stack base";
    }
    out.diagnostics.push_back(
      std::wstring(L"[CrashLogger] software RaiseException, nearby automatic freeze dump, and ") + ownership + L".");
    return;
  }
  if (!logPath) {
    if (!clErr.empty()) {
      out.diagnostics.push_back(L"[CrashLogger] log not found: " + clErr);
    }
    return;
  }

  const bool processMismatch = out.pid != 0u && ids.process_id != 0u && out.pid != ids.process_id;
  out.crash_logger_log_path = logPath->wstring();
  out.crash_logger_pairing_log_time_from_name = pairing.selected_name_time != 0;
  out.crash_logger_pairing_time_delta_ms = pairing.time_delta_ms;
  out.crash_logger_pairing_runner_up_time_delta_ms = pairing.runner_up_time_delta_ms;
  out.crash_logger_pairing_eligible_candidate_count = pairing.eligible_candidate_count;
  out.crash_logger_pairing_nearby_competitor_count = pairing.nearby_competitor_count;
  out.crash_logger_pairing_selected_kind = pairing.selected_kind;
  out.crash_logger_pairing_same_directory = pairing.selected_same_directory;
  out.crash_logger_process_mismatch = processMismatch;
  out.crash_logger_conflicting_reports = ids.conflicting_reports;
  out.crash_logger_pairing_ambiguous = pairing.ambiguous || processMismatch || ids.conflicting_reports;
  out.crash_logger_pairing_confidence = out.crash_logger_pairing_ambiguous
    ? "low"
    : (pairing.time_delta_ms <= 10'000ull ? "high" : "medium");
  if (ids.conflicting_reports) {
    out.diagnostics.push_back(L"[CrashLogger] Conflicting reports in the same log. Excluded as evidence.");
    return;
  }
  if (pairing.ambiguous) {
    out.diagnostics.push_back(
      L"[CrashLogger] ambiguous log pairing; nearby competing logs=" +
      std::to_wstring(pairing.nearby_competitor_count));
  }
  if (processMismatch) {
    out.diagnostics.push_back(
      L"[CrashLogger] log PID " + std::to_wstring(ids.process_id) +
      L" differs from dump PID " + std::to_wstring(out.pid) + L". Excluding the log as evidence for this dump.");
  }

  if (!logUtf8) {
    out.diagnostics.push_back(L"[CrashLogger] log bytes unavailable.");
    return;
  }

  if (auto ver = crashlogger_core::ParseCrashLoggerVersionAscii(*logUtf8)) {
    out.crash_logger_version = Utf8ToWide(*ver);
  }

  std::unordered_map<std::wstring, std::wstring> canonicalByLower;
  canonicalByLower.reserve(allModules.size());
  for (const auto& m : allModules) {
    if (!m.filename.empty()) {
      canonicalByLower.emplace(WideLower(m.filename), m.filename);
    }
  }
  // A thread dump holds every thread's call stack, so its module ranking is a
  // tally over all of them, not the stack of the thread that faulted or
  // stalled: it names no suspect and feeds no evidence or advice.
  out.crash_logger_pairing_log_before_dump = pairing.selected_before_dump;
  out.crash_logger_log_name_time = pairing.selected_name_time;
  out.crash_logger_log_last_write_time = pairing.selected_last_write_time;
  out.crash_logger_pairing_dump_time = pairing.dump_time;
  std::optional<crashlogger_core::CrashLoggerFrameSignals> parsedFrameSignals;
  if (pairing.selected_kind == "thread_dump" || crashlogger_core::IsCrashLoggerThreadDumpLogAscii(*logUtf8)) {
    out.diagnostics.push_back(
      L"[CrashLogger] paired log is a thread dump; its call-stack modules are not used as suspects");
    // How far the dump got, for crash_logger_thread_dump_deadlock.
    const auto progress = crashlogger_core::ParseCrashLoggerThreadDumpProgressAscii(*logUtf8);
    out.crash_logger_is_thread_dump = progress.is_thread_dump;
    out.crash_logger_thread_dump_records = progress.thread_records;
    out.crash_logger_thread_dump_total_threads = progress.total_threads;
    out.crash_logger_thread_dump_has_current_thread = progress.has_current_thread;
  } else {
    parsedFrameSignals =
      crashlogger_core::ParseCrashLoggerFrameSignalsAscii(*logUtf8, CrashLoggerSystemNamedModTest(allModules));
    out.crash_logger_top_modules =
      ParseCrashLoggerTopModulesFromSignals(*logUtf8, *parsedFrameSignals, canonicalByLower);
  }

  if (auto cpp = crashlogger_core::ParseCrashLoggerCppExceptionDetailsAscii(*logUtf8)) {
    if (!cpp->type.empty()) {
      out.crash_logger_cpp_exception_type = Utf8ToWide(cpp->type);
    }
    if (!cpp->info.empty()) {
      out.crash_logger_cpp_exception_info = Utf8ToWide(cpp->info);
    }
    if (!cpp->throw_location.empty()) {
      out.crash_logger_cpp_exception_throw_location = Utf8ToWide(cpp->throw_location);
    }
    if (!cpp->module.empty()) {
      std::wstring mod = Utf8ToWide(cpp->module);
      const auto it = canonicalByLower.find(WideLower(mod));
      out.crash_logger_cpp_exception_module = (it != canonicalByLower.end()) ? it->second : mod;
    }
  }

  for (const auto& type : crashlogger_core::ParseCrashLoggerObjectTypesAscii(*logUtf8)) {
    out.crash_logger_object_types.push_back(Utf8ToWide(type));
  }

  if (exceptionLine) {
    out.crash_logger_exception_type = Utf8ToWide(exceptionLine->type);
    out.crash_logger_exception_location = Utf8ToWide(exceptionLine->location);
    out.crash_logger_exception_instruction = Utf8ToWide(exceptionLine->instruction);
    out.crash_logger_exception_address = exceptionLine->address;
  }
  out.crash_logger_process_id = ids.process_id;
  out.crash_logger_exception_tid = ids.exception_tid;
  for (const auto& object : crashlogger_core::ParseCrashLoggerUnattributedObjectsAscii(*logUtf8)) {
    AnalysisResult::CrashLoggerModReference ref;
    ref.best_object_type = Utf8ToWide(object.object_type);
    ref.best_location = Utf8ToWide(object.location);
    ref.object_name = Utf8ToWide(object.object_name);
    ref.form_id = Utf8ToWide(object.form_id);
    ref.ref_count = 1;
    ref.relevance_score = object.relevance_score;
    out.crash_logger_unattributed_objects.push_back(std::move(ref));
  }

  auto rawRefs = crashlogger_core::ParseCrashLoggerObjectRefsAscii(*logUtf8, &out.ambiguous_spell_argument);
  auto aggRefs = crashlogger_core::AggregateCrashLoggerObjectRefs(rawRefs);
  std::unordered_map<std::string, std::uint32_t> espCount;
  for (const auto& raw : rawRefs) {
    espCount[crashlogger_core::AsciiLower(raw.esp_name)]++;
  }
  for (const auto& agg : aggRefs) {
    AnalysisResult::CrashLoggerModReference modRef;
    modRef.esp_name = Utf8ToWide(agg.esp_name);
    modRef.best_object_type = Utf8ToWide(agg.object_type);
    modRef.best_location = Utf8ToWide(agg.location);
    modRef.object_name = Utf8ToWide(agg.object_name);
    modRef.form_id = Utf8ToWide(agg.form_id);
    auto cit = espCount.find(crashlogger_core::AsciiLower(agg.esp_name));
    modRef.ref_count = (cit != espCount.end()) ? cit->second : 1;
    modRef.relevance_score = agg.relevance_score;
    out.crash_logger_object_refs.push_back(std::move(modRef));
  }

  if (outPreloaded) {
    outPreloaded->log_utf8 = std::move(*logUtf8);
    outPreloaded->canonical_by_lower = std::move(canonicalByLower);
    outPreloaded->raw_signals = std::move(parsedFrameSignals);
  }
}

namespace {

void DowngradeSuspectsToLow(std::vector<SuspectItem>& suspects, i18n::Language language, const auto& reasonSuffix)
{
  for (auto& suspect : suspects) {
    suspect.confidence_level = i18n::ConfidenceLevel::kLow;
    suspect.confidence = i18n::ConfidenceText(language, suspect.confidence_level);
    suspect.reason += reasonSuffix();
  }
}

void ApplyStackScanFallback(
  void* dumpBase, std::uint64_t dumpSize, const std::vector<ModuleInfo>& allModules,
  const std::optional<CONTEXT>& excCtx, const std::vector<std::uint32_t>& tids,
  const std::optional<std::uint32_t>& mainTid, bool hangLike, const AnalyzeOptions& opt, AnalysisResult& out)
{
  const auto scanChoice = internal::ChooseStackScan(out, hangLike);
  if (scanChoice == internal::StackScanChoice::kSkipThreadEntryHooksOnly) {
    out.diagnostics.push_back(
      L"[Stackwalk] complete walk; its only plugin frames wrap the thread entry, so no stack scan");
  } else if (scanChoice == internal::StackScanChoice::kSkipCompleteWalk) {
    out.diagnostics.push_back(L"[Stackwalk] complete walk through game and system code only, so no stack scan");
  } else if (!out.suspects_from_stackwalk) {
    // The helper treats the "failed" diagnostic as degraded capture quality,
    // so keep it for walks that produced no caller frames at all.
    out.diagnostics.push_back(out.stackwalk_total_frames >= 2u
      ? L"[Stackwalk] formal stackwalk found no actionable module, falling back to stack scan"
      : L"[Stackwalk] DbgHelp stackwalk failed, falling back to stack scan");
    const std::vector<std::uint32_t> scanTids =
      (hangLike && mainTid.has_value()) ? std::vector<std::uint32_t>{ *mainTid } : tids;
    out.suspects = internal::ComputeStackScanSuspects(
      dumpBase,
      dumpSize,
      allModules,
      scanTids,
      out.exc_tid,
      opt.language,
      excCtx ? &*excCtx : nullptr);
    // The walk or Crash Logger already showed these only wrap the thread's
    // entry; a raw stack slot holding their return address says no more.
    // Nor does it of a plugin that handed a console command on (ADR-0050).
    std::erase_if(out.suspects, [&](const SuspectItem& suspect) {
      const auto isSuspect = [&](const std::wstring& module) {
        return _wcsicmp(module.c_str(), suspect.module_filename.c_str()) == 0;
      };
      return std::ranges::any_of(out.thread_entry_hook_modules, isSuspect) ||
             std::ranges::any_of(out.console_command_passers, isSuspect);
    });
    if (hangLike) {
      DowngradeSuspectsToLow(out.suspects, opt.language, [&opt] {
        return opt.language == i18n::Language::kEnglish
          ? L" (main-thread pointer scan only; weak freeze clue)"
          : L" (메인 스레드 포인터 스캔만 사용한 약한 프리징 단서)";
      });
    }
  }
}

void ProbeFreezeModalWait(
  std::uint32_t modalProbeTid, const std::vector<ModalStackFrame>& mainThreadFrames,
  const std::vector<ModuleInfo>& allModules, AnalysisResult& out)
{
  if (modalProbeTid != 0u) {
    const auto wctSummary = internal::TryParseWctFreezeSummary(out.wct_json_utf8);
    ModalDialogWaitInput modalInput{};
    modalInput.main_thread_id = modalProbeTid;
    modalInput.wct = wctSummary ? &*wctSummary : nullptr;
    modalInput.main_thread_frames = &mainThreadFrames;
    std::vector<ModalLoadedModule> loadedModules;
    loadedModules.reserve(allModules.size());
    for (const auto& m : allModules) {
      loadedModules.push_back(ModalLoadedModule{ m.filename, m.inferred_mod_name, m.is_systemish, m.is_game_exe });
    }
    modalInput.loaded_modules = &loadedModules;
    out.modal_dialog_wait = ResolveModalDialogWait(modalInput);
  }
}

void AnalyzeMainThreadWait(
  void* dumpBase, std::uint64_t dumpSize, const std::vector<ModuleInfo>& allModules,
  const std::vector<minidump::ThreadRecord>& threads, std::uint32_t modalProbeTid,
  const std::vector<ModalStackFrame>& mainThreadFrames, const std::vector<ModalStackFrame>& lockOwnerFrames,
  const std::optional<internal::WctLockOwner>& lockOwner, std::uint32_t lockOwnerTid,
  const std::vector<std::uint32_t>& gameThreadTids,
  const std::unordered_map<std::uint32_t, std::uint64_t>& gameThreadStarts,
  std::vector<ThreadTopFrames>& gameThreadFrames,
  const std::shared_ptr<internal::stackwalk_internal::MinidumpMemoryView>& sharedDumpMemory, AnalysisResult& out)
{
  if (modalProbeTid != 0u) {
    // WCT can name a thread the dump does not hold (one in another process,
    // or one that exited between the WCT pass and the dump): no owner then.
    const bool ownerInDump = std::any_of(threads.begin(), threads.end(),
      [&](const auto& tr) { return tr.tid == lockOwnerTid; });
    const bool hasLockOwner =
      lockOwner.has_value() && lockOwnerTid != 0u && lockOwnerTid != modalProbeTid && ownerInDump;
    out.main_thread_wait = ClassifyMainThreadWait(mainThreadFrames);
    auto& wait = out.main_thread_wait;
    if (!wait.wait_api.empty() && !wait.waiting_module.empty()) {
      for (const auto& frame : mainThreadFrames) {
        if (frame.module_filename != wait.waiting_module) continue;
        if (const auto index = FindModuleIndexForAddress(allModules, frame.pc)) {
          wait.wait_site_rva = frame.pc - allModules[*index].base;
        }
        break;
      }
    }
    if (!gameThreadFrames.empty()) {
      // Pool membership reads every game-started thread: a running pool peer
      // can be missing from the side walk.
      const auto activeTids = internal::FindWctActivelyRunningThreads(out.wct_json_utf8, gameThreadTids);
      SetGameThreadWctActivity(gameThreadFrames, gameThreadStarts, activeTids);
    }
    FindBlockedGameThread(out.main_thread_wait, gameThreadFrames, hasLockOwner ? lockOwnerTid : 0u);
    // The pointer-scan fallback reads only the main thread for freezes.
    out.suspects_from_main_thread =
      !out.suspects_from_stackwalk || out.stackwalk_primary_tid == modalProbeTid;

    if (hasLockOwner) {
      auto& owner = out.main_thread_lock_owner;
      owner.tid = lockOwnerTid;
      owner.lock_type =
        lockOwner->object_type == internal::kWctObjectTypeMutex ? "mutex" : "critical_section";
      owner.confirmed = lockOwner->confirmed;
      owner.blocked_without_wait_object = lockOwner->owner_blocked_without_wait_object;
      owner.context_switches_stable = lockOwner->owner_context_switches_stable;
      owner.thread_name = minidump::ThreadNameForDisplay(minidump::FindThreadName(dumpBase, dumpSize, lockOwnerTid));
      DescribeLockOwnerFrames(owner, lockOwnerFrames);

      const auto probe =
        internal::ProbeCrashLoggerThreadDump(
          dumpBase, dumpSize, allModules, threads, modalProbeTid, lockOwnerTid, sharedDumpMemory.get());
      owner.ip_state = probe.owner_ip_state;
      CrashLoggerThreadDumpSignals signals{};
      signals.crash_logger_tid = probe.crash_logger_tid;
      signals.crash_logger_module = probe.crash_logger_module;
      signals.is_thread_dump_log = out.crash_logger_is_thread_dump;
      signals.pairing_ambiguous = out.crash_logger_pairing_ambiguous;
      signals.thread_dump_records = out.crash_logger_thread_dump_records;
      signals.thread_dump_total_threads = out.crash_logger_thread_dump_total_threads;
      signals.thread_dump_has_current_thread = out.crash_logger_thread_dump_has_current_thread;
      signals.log_before_dump = out.crash_logger_pairing_log_before_dump;
      if (const auto wct = internal::TryParseWctFreezeSummary(out.wct_json_utf8); wct && wct->has_capture) {
        signals.freeze_started_after_thread_dump = FreezeStartedAfterThreadDump(
          out.crash_logger_pairing_dump_time, wct->secondsSinceHeartbeat, out.crash_logger_log_name_time);
      }
      signals.log_stopped_before_capture =
        ThreadDumpLogStoppedBeforeCapture(out.crash_logger_log_last_write_time, out.crash_logger_pairing_dump_time);
      out.crash_logger_thread_dump_deadlock = EvaluateCrashLoggerThreadDumpDeadlock(owner, signals);
    }
  }
}

void ApplyEngineFreezeVerdicts(const AnalyzeOptions& opt, AnalysisResult& out)
{
  if (out.engine_lock_deadlock.detected) {
    // The game's own threads deadlocked on engine locks: no plugin on the
    // stacks leads, and the game thread the main thread waited for is one of
    // them or waits behind them.
    ApplyEngineLockDeadlockVerdict(out.main_thread_wait);
    const auto& deadlock = out.engine_lock_deadlock;
    std::wstring tids;
    if (!deadlock.cycle.empty()) {
      for (const auto& link : deadlock.cycle) {
        tids += (tids.empty() ? L"" : L",") + std::to_wstring(link.tid);
      }
    } else {
      for (const auto tid : deadlock.pattern_tids) {
        tids += (tids.empty() ? L"" : L",") + std::to_wstring(tid);
      }
    }
    out.diagnostics.push_back(L"[Freeze] engine_lock_deadlock: threads=" + tids +
      (deadlock.known_pattern.empty() ? std::wstring{} : (L" pattern=" + Utf8ToWide(deadlock.known_pattern))) +
      L"; stack-module suspects kept as call path only");
    DowngradeSuspectsToLow(out.suspects, opt.language, [&opt] {
      return opt.language == i18n::Language::kEnglish
        ? L" (game threads were deadlocked on the engine's own locks; modules on the stacks are on the call path, "
          L"not shown to be the freeze cause)"
        : L" (게임 스레드들이 엔진 자체 잠금에서 서로를 기다리며 멈췄으므로 스택의 모듈은 호출 경로일 뿐 프리징 원인으로 "
          L"확인된 것이 아님)";
    });
  }
  if (out.engine_spin.nan_detected) {
    // The engine looped on a NaN value: no plugin on the stacks leads, and the
    // game thread the main thread waited for keeps only its call path.
    ApplyEngineSpinNanVerdict(out.main_thread_wait, out.engine_spin);
    const auto& spin = out.engine_spin;
    out.diagnostics.push_back(L"[Freeze] engine_spin_nan: tid=" + std::to_wstring(spin.tid) + L" rip=" +
      EngineSpinLocation(spin) + L" " + Utf8ToWide(spin.nan_register) +
      L"=NaN; stack-module suspects kept as call path only");
    DowngradeSuspectsToLow(out.suspects, opt.language, [&opt] {
      return opt.language == i18n::Language::kEnglish
        ? L" (the game engine was looping on a NaN value; modules on the stacks are on the call path, not shown to "
          L"be the freeze cause)"
        : L" (게임 엔진이 NaN 값으로 같은 계산을 반복하고 있었으므로 스택의 모듈은 호출 경로일 뿐 프리징 원인으로 확인된 것이 "
          L"아님)";
    });
  }
}

// The deadlocks WCT read, and where the main thread stood to them (ADR-0054).
void ReadWaitCycleInfo(
  void* dumpBase, std::uint64_t dumpSize, const internal::WctFreezeSummary& wct,
  const std::optional<std::uint32_t>& mainTid, WaitCycleInfo& info)
{
  if (wct.wait_cycles.empty()) {
    return;
  }
  const auto lockType = [](std::uint32_t objectType) -> std::string {
    switch (objectType) {
      case 0u: return {};
      case internal::kWctObjectTypeCriticalSection: return "critical_section";
      case internal::kWctObjectTypeMutex: return "mutex";
      default: return "other";
    }
  };
  for (const auto& wctCycle : wct.wait_cycles) {
    auto& cycle = info.cycles.emplace_back();
    for (const auto& link : wctCycle) {
      WaitCycleThread thread{};
      thread.tid = link.tid;
      thread.lock_type = lockType(link.object_type);
      thread.thread_name = minidump::ThreadNameForDisplay(minidump::FindThreadName(dumpBase, dumpSize, link.tid));
      cycle.push_back(std::move(thread));
    }
  }
  if (mainTid) {
    using MainThread = WaitCycleInfo::MainThread;
    info.main_thread = FindWaitCycleThread(info, *mainTid) ? MainThread::kInCycle
      : std::ranges::find(wct.behind_cycle_tids, *mainTid) != wct.behind_cycle_tids.end() ? MainThread::kBehindCycle
                                                                                         : MainThread::kNotLinked;
  }
}

void UpdateFreezeSuspects(
  void* dumpBase, std::uint64_t dumpSize, const std::vector<ModuleInfo>& allModules,
  bool hangLike, const std::optional<std::uint32_t>& mainTid, const AnalyzeOptions& opt, AnalysisResult& out)
{
  const bool engineVerdict = out.engine_spin.nan_detected || out.engine_lock_deadlock.detected;
  if (out.suspects_from_main_thread && MainThreadIsOutsideDeadlock(out.wait_cycle) && !engineVerdict) {
    DowngradeSuspectsToLow(out.suspects, opt.language, [&opt] {
      return opt.language == i18n::Language::kEnglish
        ? L" (other threads were deadlocked and the main thread was not one of them; modules on its stack are on the "
          L"call path, not shown to be the freeze cause)"
        : L" (서로를 기다리며 멈춘 것은 다른 스레드들이고 메인 스레드는 그중에 없었으므로 스택의 모듈은 호출 경로일 뿐 프리징 "
          L"원인으로 확인된 것이 아님)";
    });
  } else if (out.suspects_from_main_thread && IsBystanderWait(out.main_thread_wait) && !engineVerdict) {
    // The main thread was sitting in a wait it did not get from these
    // modules, or in the graphics driver's own work: the engine's sleep/wait or
    // the driver. Plugins on its stack were only on the call path (ADR-0009).
    DowngradeSuspectsToLow(out.suspects, opt.language, [&opt, &out] {
      const auto& wait = out.main_thread_wait;
      const bool running = wait.kind == "graphics_driver_running";
      return opt.language == i18n::Language::kEnglish
        ? (running ? L" (main thread was running code in " : L" (main thread was waiting in ") + wait.waiting_module +
            L"; modules on its stack are on the call path, not shown to be the freeze cause)"
        : L" (메인 스레드가 " + wait.waiting_module +
            (running ? L" 안에서 코드를 실행 중이었으므로" : L" 안에서 대기 중이었으므로") +
            L" 스택의 모듈은 호출 경로일 뿐 프리징 원인으로 확인된 것이 아님)";
    });
  }

  if (!out.wait_cycle.cycles.empty()) {
    // A deadlocked thread's stack shows a mod that waited, not that it is the
    // one at fault.
    for (auto& suspect : out.suspects) {
      if (suspect.confidence_level == i18n::ConfidenceLevel::kHigh) {
        suspect.confidence_level = i18n::ConfidenceLevel::kMedium;
        suspect.confidence = i18n::ConfidenceText(opt.language, suspect.confidence_level);
      }
    }
  }

  const bool deadlockedThreadLeads = !out.wait_cycle.cycles.empty() && !out.suspects_from_main_thread;
  if (HasBlockedGameThread(out.main_thread_wait) &&
      (!deadlockedThreadLeads || FindWaitCycleThread(out.wait_cycle, out.main_thread_wait.blocked_thread_tid))) {
    // The main thread waited for a game thread that was inside this plugin's
    // code; that plugin, not the main thread's call path, is the lead. It is
    // not put before the module of a deadlocked thread when it is none itself.
    const auto& wait = out.main_thread_wait;
    const bool en = opt.language == i18n::Language::kEnglish;
    SuspectItem lead{};
    lead.confidence_level = IsBlockedGameThreadActivelyRunning(wait)
      ? i18n::ConfidenceLevel::kLow
      : i18n::ConfidenceLevel::kMedium;
    lead.confidence = i18n::ConfidenceText(opt.language, lead.confidence_level);
    lead.module_filename = wait.blocked_module;
    lead.module_path = wait.blocked_module_path;
    lead.inferred_mod_name = wait.blocked_mod_name;
    lead.score = out.suspects.empty() ? 1u : out.suspects.front().score + 1u;
    lead.reason = en
      ? (L"The main thread was waiting for game thread " + std::to_wstring(wait.blocked_thread_tid) +
          L", which was inside this plugin's code (top: " + wait.blocked_top + L")")
      : (L"메인 스레드가 기다린 게임 스레드(tid " + std::to_wstring(wait.blocked_thread_tid) +
          L")가 이 플러그인 코드 안에 있었음(맨 위: " + wait.blocked_top + L")");
    std::erase_if(out.suspects, [&](const SuspectItem& s) {
      return _wcsicmp(s.module_filename.c_str(), wait.blocked_module.c_str()) == 0;
    });
    out.suspects.insert(out.suspects.begin(), std::move(lead));
  }

  if (hangLike && mainTid.has_value() && !out.suspects.empty() && !engineVerdict && !SuspectsAreOutsideDeadlock(out)) {
    constexpr std::size_t kNearStackSlots = 32u;
    constexpr std::size_t kMinimumThreadGroup = 4u;
    const auto matchingTids = internal::FindThreadsWithNearStackModule(
      dumpBase,
      dumpSize,
      allModules,
      out.suspects[0].module_filename,
      kNearStackSlots,
      out.suspects[0].module_path);
    const std::uint32_t stableCount = internal::CountWctThreadsWithStableContextSwitches(
      out.wct_json_utf8,
      matchingTids);
    const bool includesMainThread =
      std::find(matchingTids.begin(), matchingTids.end(), *mainTid) != matchingTids.end();
    if (includesMainThread && matchingTids.size() >= kMinimumThreadGroup &&
        static_cast<std::size_t>(stableCount) == matchingTids.size()) {
      out.hang_thread_module_consensus.has_consensus = true;
      out.hang_thread_module_consensus.main_thread_id = *mainTid;
      out.hang_thread_module_consensus.module_filename = out.suspects[0].module_filename;
      out.hang_thread_module_consensus.matching_thread_count = static_cast<std::uint32_t>(matchingTids.size());
      out.hang_thread_module_consensus.stable_thread_count = stableCount;
      out.hang_thread_module_consensus.os_lock_cycle_proven = false;
      out.suspects[0].reason += opt.language == i18n::Language::kEnglish
        ? (L" (same module appeared near the active stack of " + std::to_wstring(matchingTids.size()) +
            L" threads; all had zero context-switch delta across WCT passes)")
        : (L" (동일 모듈이 " + std::to_wstring(matchingTids.size()) +
            L"개 스레드의 현재 스택 상단에 반복되고 모두 WCT 간 context-switch 변화가 없음)");
    }
  }
}

}  // namespace

void ComputeSuspects(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<ModuleInfo>& allModules,
  const std::optional<CONTEXT>& excCtx,
  bool hangLike,
  const AnalyzeOptions& opt,
  AnalysisResult& out,
  const AddressResolver* gameFunctions,
  std::shared_ptr<const internal::stackwalk_internal::MinidumpMemoryView>* outSharedDumpMemory,
  SharedSignatureDbCache* sharedSigDb)
{
  const bool shouldAnalyzeStacks = (out.exc_tid != 0) || hangLike;
  if (!shouldAnalyzeStacks) {
    return;
  }

  std::vector<std::uint32_t> tids;
  std::optional<std::uint32_t> mainTid;
  if (hangLike && out.has_blackbox) {
    mainTid = internal::InferMainThreadIdFromEvents(out.events);
    if (mainTid) {
      tids.push_back(*mainTid);
    }
  }
  // The thread holding the critical section or mutex the main thread waits
  // on (WCT: main thread -> owned lock -> owner).
  std::optional<internal::WctLockOwner> lockOwner;
  if (out.exc_tid == 0u && mainTid.has_value()) {
    lockOwner = internal::FindWctLockOwner(out.wct_json_utf8, *mainTid);
  }
  const std::uint32_t lockOwnerTid = lockOwner ? lockOwner->owner_tid : 0u;
  if (out.exc_tid == 0u) {
    if (const auto wct = internal::TryParseWctFreezeSummary(out.wct_json_utf8)) {
      ReadWaitCycleInfo(dumpBase, dumpSize, *wct, mainTid, out.wait_cycle);
    }
  }
  if (out.exc_tid != 0) {
    tids.push_back(out.exc_tid);
  } else if (!out.wait_cycle.cycles.empty()) {
    // ADR-0054: the freeze is about the deadlocked threads. The owner of a lock
    // the main thread waits on is none of them, or is here already.
    for (const auto& cycle : out.wait_cycle.cycles) {
      for (const auto& thread : cycle) {
        tids.push_back(thread.tid);
      }
    }
  } else if (mainTid.has_value()) {
    // ADR-0005: a freeze is judged from the game main thread. Another thread
    // joins only when WCT proves it holds the lock the main thread waits on;
    // long-waiting worker threads (a plugin's own idle loop) are not evidence
    // of the stall.
    if (lockOwnerTid != 0u) {
      tids.push_back(lockOwnerTid);
    }
  } else if (out.has_wct) {
    for (const auto tid : internal::ExtractWctCandidateThreadIds(out.wct_json_utf8, /*maxN=*/8)) {
      tids.push_back(tid);
    }
  }
  if (tids.empty()) {
    return;
  }

  std::vector<std::uint32_t> uniqueTids;
  uniqueTids.reserve(tids.size());
  for (const auto tid : tids) {
    if (tid != 0u && std::find(uniqueTids.begin(), uniqueTids.end(), tid) == uniqueTids.end()) {
      uniqueTids.push_back(tid);
    }
  }
  tids = std::move(uniqueTids);
  const auto threads = LoadThreads(dumpBase, dumpSize);
  // Build one immutable dump-only MinidumpMemoryView index per dump and share
  // it across all dump-only and fallback readers.
  std::shared_ptr<internal::stackwalk_internal::MinidumpMemoryView> sharedDumpMemory;
  {
    auto view = std::make_shared<internal::stackwalk_internal::MinidumpMemoryView>();
    if (view->Init(dumpBase, dumpSize, &threads)) {
      sharedDumpMemory = std::move(view);
    }
  }
  if (outSharedDumpMemory) {
    *outSharedDumpMemory = sharedDumpMemory;
  }
  if (out.exc_tid != 0u && excCtx) {
    out.dump_objects = ReadDumpObjects(dumpBase, dumpSize, threads, allModules, *excCtx, sharedDumpMemory.get());
  }
  if (!hangLike) {
    out.hook_stub_race =
      internal::DetectHookStubRace(dumpBase, dumpSize, allModules, threads, out, excCtx, sharedDumpMemory.get());
  }
  out.fault_instruction =
    internal::ProbeFaultInstruction(dumpBase, dumpSize, allModules, threads, out, excCtx, sharedDumpMemory.get());
  internal::ResolveFormIdBaseValue(
    dumpBase, dumpSize, allModules, threads, gameFunctions ? &gameFunctions->Library() : nullptr, out,
    sharedDumpMemory.get());
  if (out.fault_instruction.verdict == "bad_jump" && out.fault_instruction.target_state == "freed") {
    // ADR-0024: the freed page is gone from the dump; the helper's record
    // while the game ran says whose hook it was.
    internal::ResolveFreedHookOwner(dumpBase, dumpSize, allModules, out);
  }
  const std::uint32_t preferredTid = out.exc_tid != 0u ? out.exc_tid : mainTid.value_or(0u);
  const std::uint32_t modalProbeTid = (hangLike && mainTid.has_value()) ? *mainTid : 0u;
  std::vector<ModalStackFrame> mainThreadFrames;
  // Threads the game itself started (BSJobs job threads and the like): the
  // main thread may be waiting for one of them (FindBlockedGameThread).
  std::vector<std::uint32_t> gameThreadTids;
  std::unordered_map<std::uint32_t, std::uint64_t> gameThreadStarts;
  std::vector<ThreadTopFrames> gameThreadFrames;
  // ADR-0021: an engine-lock deadlock between game threads needs no main
  // thread, so a freeze whose main thread is unknown still walks them, for
  // DetectGameLockWaits only (gameThreadTids stays for the main-thread checks).
  std::vector<std::uint32_t> lockOnlyTids;
  if (hangLike) {
    const auto gameExe = std::find_if(allModules.begin(), allModules.end(), [](const ModuleInfo& m) { return m.is_game_exe; });
    if (gameExe != allModules.end()) {
      for (const auto& [tid, start] : minidump::LoadThreadStartAddresses(dumpBase, dumpSize)) {
        if (tid != modalProbeTid && start >= gameExe->base && start < gameExe->end) {
          (modalProbeTid != 0u ? gameThreadTids : lockOnlyTids).push_back(tid);
          gameThreadStarts.emplace(tid, start);
        }
      }
    }
  }
  // The lock owner's top frames come from the same side walk.
  std::vector<std::uint32_t> sideTids = modalProbeTid != 0u ? gameThreadTids : lockOnlyTids;
  const bool lockOwnerIsGameThread =
    std::find(gameThreadTids.begin(), gameThreadTids.end(), lockOwnerTid) != gameThreadTids.end();
  if (modalProbeTid != 0u && lockOwnerTid != 0u && lockOwnerTid != modalProbeTid && !lockOwnerIsGameThread) {
    sideTids.push_back(lockOwnerTid);
  }
  auto lockData = hangLike
    ? ReadDumpGameData(dumpBase, dumpSize, allModules, &threads, sharedDumpMemory) : DumpGameData{};
  DumpMemoryReader readLockMemory;
  std::optional<internal::stackwalk_internal::DumpImageData> lockDumpImages;
  if (lockData.memory && !lockData.image.module.empty()) {
    lockDumpImages.emplace(*lockData.memory, allModules);
    readLockMemory = internal::stackwalk_internal::DumpOnlyReader(*lockData.memory);
    const auto base = lockData.image.base;
    lockData.image.function_range = [base, &lockDumpImages](std::uint64_t pc)
      -> std::optional<skydiag::game_locks::AddressRange> {
      if (const auto* entry = lockDumpImages->FindFunctionEntry(pc)) {
        return skydiag::game_locks::AddressRange{ base + entry->BeginAddress, base + entry->EndAddress };
      }
      return std::nullopt;
    };
    if (gameFunctions) {
      lockData.image.function_id = [base, gameFunctions](std::uint64_t start) {
        return gameFunctions->ResolveId(start - base);
      };
    }
  }
  GameLockFunctionMatcher lockFunctions(lockData.image, readLockMemory);
  internal::GameLockStackwalk lockWalk{ lockFunctions };
  if (!internal::TryComputeStackwalkSuspects(
        dumpBase,
        dumpSize,
        allModules,
        tids,
        preferredTid,
        out.exc_tid,
        excCtx,
        threads,
        opt.language,
        out,
        modalProbeTid,
        &mainThreadFrames,
        sideTids.empty() ? nullptr : &sideTids,
        &gameThreadFrames,
        gameFunctions,
        sharedDumpMemory.get(),
        readLockMemory ? &lockWalk : nullptr)) {
    out.suspects_from_stackwalk = false;
  }
  std::vector<ModalStackFrame> lockOwnerFrames;
  if (lockOwnerTid != 0u) {
    const auto it = std::find_if(gameThreadFrames.begin(), gameThreadFrames.end(),
      [&](const ThreadTopFrames& t) { return t.tid == lockOwnerTid; });
    if (it != gameThreadFrames.end()) {
      lockOwnerFrames = it->frames;
      if (!lockOwnerIsGameThread) {
        // Only game-started threads are FindBlockedGameThread's to judge.
        if (lockFunctions.FindWaitSite(it->frames)) {
          lockWalk.extra_threads.push_back(std::move(*it));
        }
        gameThreadFrames.erase(it);
      }
    }
  }
  ApplyStackScanFallback(dumpBase, dumpSize, allModules, excCtx, tids, mainTid, hangLike, opt, out);

  ProbeFreezeModalWait(modalProbeTid, mainThreadFrames, allModules, out);

  if (out.modal_dialog_wait.detected) {
    // The heartbeat stopped because the main thread is pumping a dialog.
    // Modules on that stack (or left over in its memory) are bystanders.
    DowngradeSuspectsToLow(out.suspects, opt.language, [&opt] {
      return opt.language == i18n::Language::kEnglish
        ? L" (main thread is waiting in a modal dialog; stack modules are not the hang cause)"
        : L" (메인 스레드가 modal 대화상자에서 대기 중이므로 스택 모듈은 프리징 원인이 아님)";
    });
    return;
  }

  AnalyzeMainThreadWait(
    dumpBase, dumpSize, allModules, threads, modalProbeTid, mainThreadFrames, lockOwnerFrames, lockOwner,
    lockOwnerTid, gameThreadTids, gameThreadStarts, gameThreadFrames, sharedDumpMemory, out);
  if (out.crash_logger_thread_dump_deadlock.detected) {
    // Crash Logger's thread dump stopped the lock owner; the plugins on the
    // main thread's stack were only on its call path.
    out.diagnostics.push_back(
      L"[Freeze] crash_logger_thread_dump_deadlock: stack-module suspects dropped (main-thread call path only)");
    ApplyCrashLoggerThreadDumpDeadlockVerdict(out);
  }
  if (modalProbeTid != 0u && !out.crash_logger_thread_dump_deadlock.detected) {
    DetectEngineSpin(
      dumpBase, dumpSize, allModules, threads, modalProbeTid, mainThreadFrames, gameThreadFrames, lockOwnerFrames, out,
      sharedDumpMemory.get());
  }
  if (hangLike && !out.crash_logger_thread_dump_deadlock.detected) {
    DetectGameLockWaits(
      dumpBase, dumpSize, allModules, threads, modalProbeTid, mainThreadFrames, gameThreadFrames,
      lockData, readLockMemory, lockWalk, opt, out, sharedSigDb);
  }
  ApplyEngineFreezeVerdicts(opt, out);
  if (hangLike && out.exc_tid == 0u) {
    ReadFreezeThreadObjects(
      dumpBase, dumpSize, allModules, threads, modalProbeTid, gameThreadTids, out, sharedDumpMemory.get());
  }
  UpdateFreezeSuspects(dumpBase, dumpSize, allModules, hangLike, mainTid, opt, out);
}

}  // namespace skydiag::dump_tool
