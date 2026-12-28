#include "AnalyzerInternals.h"

#include "AddressResolver.h"
#include "AnalyzerScoringPolicy.h"
#include "AnalyzerInternalsStackwalkPriv.h"
#include "ConsoleCommand.h"
#include "EarlierException.h"
#include "EngineSpinLoop.h"
#include "FaultInstruction.h"
#include "FreedHook.h"
#include "GameLockWait.h"
#include "MainThreadWait.h"
#include "ProcessExit.h"
#include "SkyrimDiagProtocol.h"
#include "ThreadEntryHooks.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <span>
#include <string>
#include <string_view>

namespace skydiag::dump_tool::internal {
namespace {

// The crash stack's window from two frames above the first plugin frame: the
// bucket key, signatures and the shown stack (from frame 0) all use this one
// window, which keeps buckets and signatures the same whatever is shown.
constexpr std::size_t kCrashStackWindowFrames = 12;
// A freeze stack is shown from frame 0, up to this many frames.
constexpr std::size_t kFreezeStackFrames = 16;
// ADR-0039: the earlier exception's own stack, from its faulting frame.
constexpr std::size_t kEarlierExceptionFrames = 8;
// One thread's walk, the part below a mod's hook code included.
constexpr std::size_t kMaxWalkFrames = 64;

using skydiag::dump_tool::internal::stackwalk_internal::DumpImageData;
using skydiag::dump_tool::internal::stackwalk_internal::EnsureDumpExportSymbolsForAddresses;
using skydiag::dump_tool::internal::stackwalk_internal::FindFunctionStart;
using skydiag::dump_tool::internal::stackwalk_internal::FindUnwindEntry;
using skydiag::dump_tool::internal::stackwalk_internal::LocalImageMemory;
using skydiag::dump_tool::internal::stackwalk_internal::MemoryStateAt;
using skydiag::dump_tool::internal::stackwalk_internal::MinidumpMemoryView;
using skydiag::dump_tool::internal::stackwalk_internal::PcForFunctionLookup;
using skydiag::dump_tool::internal::stackwalk_internal::StackWalkAddrsForContext;
using skydiag::dump_tool::internal::stackwalk_internal::StackWalkEnd;
using skydiag::dump_tool::internal::stackwalk_internal::StackWalkStop;
using skydiag::dump_tool::internal::stackwalk_internal::SymSession;

using skydiag::dump_tool::minidump::FindModuleIndexForAddress;
using skydiag::dump_tool::minidump::ModuleInfo;
using skydiag::dump_tool::minidump::ReadThreadContextWin64;
using skydiag::dump_tool::minidump::ThreadRecord;

// DbgHelp ended the walk itself (normally at the thread start), so the last
// frames are the bottom of the stack (ThreadEntryHooks.h relies on that).
bool WalkReachedThreadStart(const StackWalkEnd& end)
{
  return end.stop == StackWalkStop::kWalkEnded || end.stop == StackWalkStop::kNoProgress;
}

// Name of the SkyrimSE.exe function containing pc, with the offset into it
// ("BSReadWriteLock::LockForRead+0xf"), or empty. Only an exact match of
// the .pdata function start counts. Also records the name in
// out.resolved_functions under the frame's module offset.
std::wstring LabelGameFrame(
  const MinidumpMemoryView& mem,
  const std::vector<ModuleInfo>& modules,
  std::uint64_t pc,
  bool returnAddress,
  const AddressResolver& gameFunctions,
  AnalysisResult& out)
{
  const auto idx = FindModuleIndexForAddress(modules, pc);
  if (!idx || !modules[*idx].is_game_exe) {
    return {};
  }
  const auto& module = modules[*idx];
  const auto probe = PcForFunctionLookup(pc, module.base, returnAddress);
  const auto start = FindFunctionStart(mem, module.base, probe);
  if (!start) {
    return {};
  }
  const auto name = gameFunctions.Resolve(*start - module.base);
  // ADR-0027: the Address Library ID of that function start, from the
  // dump's Address Library ("ID 29895+0xe4"; with a name, ", ID 29924").
  const auto id = gameFunctions.ResolveId(*start - module.base);
  if (!name && !id) {
    return {};
  }
  wchar_t disp[32]{};
  swprintf_s(disp, L"+0x%llx", static_cast<unsigned long long>(pc - *start));
  if (!name) {
    return L"ID " + std::to_wstring(*id) + disp;
  }
  out.resolved_functions[pc - module.base] = *name;
  std::wstring label = std::wstring(name->begin(), name->end()) + disp;
  if (id) {
    label += L", ID " + std::to_wstring(*id);
  }
  return label;
}

// A handler may call ExitProcess while unwinding a breakpoint or another
// exception that ADR-0039 deliberately leaves out of suspect attribution.
constexpr std::string_view kExceptionHandlerNames[] = {
  "KiUserExceptionDispatcher",
  "KiRaiseUserExceptionDispatcher",
  "RtlDispatchException",
  "RtlRaiseException",
  "RtlpCallVectoredHandlers",
  "RtlpExecuteHandlerForException",
  "UnhandledExceptionFilter",
  "BasepUnhandledExceptionFilter",
  "__C_specific_handler",
  "__CxxFrameHandler3",
  "__CxxFrameHandler4",
};

bool HasExceptionHandlerSymbol(HANDLE process, std::uint64_t start)
{
  alignas(SYMBOL_INFO) char storage[sizeof(SYMBOL_INFO) + MAX_SYM_NAME]{};
  auto* symbol = reinterpret_cast<SYMBOL_INFO*>(storage);
  symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
  symbol->MaxNameLen = MAX_SYM_NAME;
  return process && SymFromAddr(process, start, nullptr, symbol) && symbol->Address == start &&
         std::ranges::find(kExceptionHandlerNames, std::string_view(symbol->Name, symbol->NameLen)) !=
           std::end(kExceptionHandlerNames);
}

}  // namespace

ProcessExitInfo stackwalk_internal::FindProcessExit(
  HANDLE process,
  const MinidumpMemoryView& mem,
  const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  const std::vector<earlier_exception::Frame>& exceptionFrames,
  const earlier_exception::ReadMemory& readStack,
  const AnalysisResult& out)
{
  const auto ntdll = std::find_if(modules.begin(), modules.end(), [](const ModuleInfo& module) {
    return _wcsicmp(module.filename.c_str(), L"ntdll.dll") == 0 &&
           minidump::IsLikelyWindowsSystemModulePath(module.path);
  });
  if (ntdll == modules.end() ||
      std::none_of(pcs.begin(), pcs.end(), [&](std::uint64_t pc) { return pc >= ntdll->base && pc < ntdll->end; })) {
    return {};
  }

  // The two actual export starts are independent of DbgHelp's display names.
  const DumpImageData images(mem, modules, /*allowLocalFallback=*/true);
  constexpr std::string_view exitNames[] = { "LdrShutdownProcess", "RtlExitUserProcess" };
  const auto exports = images.ReadExports(*ntdll, exitNames);
  const auto exportAddress = [&](std::string_view name) -> std::uint64_t {
    const auto entry = std::ranges::find(exports, name, &DumpImageData::Export::name);
    return entry != exports.end() ? ntdll->base + entry->rva : 0u;
  };
  const auto ldrShutdown = exportAddress(exitNames[0]);
  const auto rtlExit = exportAddress(exitNames[1]);
  if (ldrShutdown == 0u && rtlExit == 0u) {
    return {};
  }

  std::vector<ProcessExitFrame> frames(pcs.size());
  std::unordered_map<std::uint64_t, std::vector<DumpImageData::Export>> handlerExports;
  bool sawExit = false;
  for (std::size_t i = 0; i < pcs.size(); ++i) {
    const auto pc = pcs[i];
    const auto index = FindModuleIndexForAddress(modules, pc);
    if (!index) {
      continue;
    }
    const auto& module = modules[*index];
    auto& frame = frames[i];
    frame.module = module.filename;
    frame.mod = module.inferred_mod_name;
    frame.module_kind = ProcessExitModuleKind(module);
    const bool onCallerSide = sawExit && frame.module_kind == ProcessExitFrame::ModuleKind::kSystem;
    if (&module != &*ntdll && !onCallerSide) {
      continue;
    }

    const auto start = FindFunctionStart(mem, module.base, PcForFunctionLookup(pc, module.base, i != 0u));
    if (!start) {
      continue;
    }
    if (&module == &*ntdll) {
      frame.exit_function = IdentifyProcessExitFunction(start, ldrShutdown, rtlExit);
    }
    if (onCallerSide) {
      const auto [found, inserted] = handlerExports.try_emplace(module.base);
      if (inserted) {
        found->second = images.ReadExports(module, kExceptionHandlerNames);
      }
      const auto rva = *start - module.base;
      frame.exception_handler = std::ranges::find(found->second, rva, &DumpImageData::Export::rva) != found->second.end() ||
                                HasExceptionHandlerSymbol(process, *start);
    }
    sawExit = sawExit || frame.exit_function != ProcessExitFrame::ExitFunction::kNone;
  }
  if (!sawExit) {
    return {};
  }

  // The kernel record also identifies a dispatcher whose symbol is
  // unavailable. Unlike ADR-0039, every exception severity matters here.
  if (earlier_exception::FindEarliest(exceptionFrames, readStack, earlier_exception::Severity::kAny)) {
    return {};
  }
  return ClassifyProcessExit(frames, out);
}

namespace {

std::vector<earlier_exception::Frame> ExceptionFrames(
  const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  const std::vector<std::uint64_t>& sps)
{
  std::vector<earlier_exception::Frame> frames;
  frames.reserve(pcs.size());
  for (std::size_t i = 0; i < pcs.size(); ++i) {
    const auto index = FindModuleIndexForAddress(modules, pcs[i]);
    frames.push_back({ pcs[i], sps[i], index && _wcsicmp(modules[*index].filename.c_str(), L"ntdll.dll") == 0 });
  }
  return frames;
}

// Why a walk was cut short, or nullptr when it was not.
const char* CutReason(const StackWalkEnd& end)
{
  return end.stop == StackWalkStop::kOutsideModules ? "outside_modules"
         : end.stop == StackWalkStop::kNonCode      ? "non_code_address"
         : end.stop == StackWalkStop::kNoUnwind     ? "no_unwind_info"
                                                    : nullptr;
}

// ADR-0039: attribute an earlier error dispatched on this thread's stack.
// seam: the first frame after the last cut the walk was taken up again below
// (0: it was never cut); the frames before it did not call the ones after it.
EarlierExceptionInfo DescribeEarlierException(
  const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  std::size_t seam,
  const StackWalkEnd& end,
  const earlier_exception::Record& record)
{
  const auto moduleAt = [&](std::uint64_t address) -> const ModuleInfo* {
    const auto idx = FindModuleIndexForAddress(modules, address);
    return idx ? &modules[*idx] : nullptr;
  };

  EarlierExceptionInfo info{};
  info.detected = true;
  info.code = record.code;
  info.flags = record.flags;
  info.address = record.address;
  info.info = record.info;
  info.dispatcher_depth = static_cast<std::uint32_t>(record.dispatcher_index);
  info.context_address = record.context_address;
  info.record_address = record.record_address;
  info.below_cut = seam != 0u;
  info.handler_unseen = info.below_cut && record.dispatcher_index == seam;
  info.callers_cut = CutReason(end) != nullptr;
  if (const auto* module = moduleAt(record.address)) {
    info.module_filename = module->filename;
    info.module_path = module->path;
    info.module_offset = record.address - module->base;
    info.module_plus_offset = minidump::ModulePlusOffsetText(module->filename, info.module_offset);
    info.module_is_mod = !module->is_systemish && !module->is_game_exe && module->external_software.empty();
    if (info.module_is_mod) {
      info.inferred_mod_name = module->inferred_mod_name;
    }
  }
  // Windows code and frames outside every module (a hook's trampoline) are
  // passed over: the handler is the first module of a mod, the game or an
  // external program above the dispatcher.
  const auto passOver = [&](std::size_t i) {
    const auto* module = moduleAt(pcs[i]);
    return !module || (module->is_systemish && module->external_software.empty());
  };
  const auto handler = earlier_exception::FindHandlerFrame(record.dispatcher_index, passOver);
  if (handler && *handler >= seam) {
    const auto* module = moduleAt(pcs[*handler]);
    info.handler_module_filename = module->filename;
    if (!module->is_game_exe && module->external_software.empty()) {
      info.handler_inferred_mod_name = module->inferred_mod_name;
    }
  }
  // Modules seen above the dispatcher and nowhere below it (nor at the
  // earlier exception's own place).
  const auto* faulting = moduleAt(record.address);
  for (std::size_t i = 0; i < record.dispatcher_index; ++i) {
    if (passOver(i)) {
      continue;
    }
    const auto* module = moduleAt(pcs[i]);
    const auto sameModule = [&](std::uint64_t pc) { return moduleAt(pc) == module; };
    const bool below = module == faulting ||
                       std::any_of(pcs.begin() + static_cast<std::ptrdiff_t>(record.dispatcher_index) + 1, pcs.end(),
                         sameModule);
    if (!below && std::find(info.handler_only_modules.begin(), info.handler_only_modules.end(), module->filename) ==
                    info.handler_only_modules.end()) {
      info.handler_only_modules.push_back(module->filename);
    }
  }
  return info;
}

std::vector<std::wstring> LabelGameFrames(
  const MinidumpMemoryView& mem,
  const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  const AddressResolver* gameFunctions,
  AnalysisResult& out)
{
  std::vector<std::wstring> labels;
  if (!gameFunctions) {
    return labels;
  }
  labels.reserve(pcs.size());
  for (std::size_t i = 0; i < pcs.size(); ++i) {
    labels.push_back(LabelGameFrame(mem, modules, pcs[i], /*returnAddress=*/i > 0u, *gameFunctions, out));
  }
  return labels;
}

struct RunningConsoleCommand
{
  ConsoleCommandInfo info;
  std::optional<std::size_t> module;  // the mod the game called for it, in the module list
  // The frame of the function that carries it out, or of the game's call of it.
  std::size_t depth = 0;
};

// The mod whose function the game called at this frame, looked for up to the
// frame first. Hook code outside every module may lie between. Two mods in a row
// do not say whose command it is: the first may have hooked the call and handed
// it to the other. Nor does a mod that went on to a command of the game itself.
std::optional<std::size_t> ModCalledForCommand(
  const std::vector<ModuleInfo>& modules, const std::vector<std::uint64_t>& pcs, std::size_t callDepth,
  std::size_t first, const std::function<bool(std::size_t frame)>& mayBeGameCommand)
{
  std::optional<std::size_t> mod;
  for (std::size_t i = callDepth; i-- > first;) {
    const auto idx = FindModuleIndexForAddress(modules, pcs[i]);
    if (!idx || modules[*idx].is_systemish) {
      continue;
    }
    if (modules[*idx].is_game_exe) {
      if (mod && mayBeGameCommand(i)) {
        return std::nullopt;
      }
      break;
    }
    if (mod && *mod != *idx) {
      return std::nullopt;
    }
    mod = idx;
  }
  return mod && !minidump::IsSkseModule(modules[*mod].filename) ? mod : std::nullopt;
}

// ADR-0050: the innermost frame of pcs that carries out a console command: a
// function in the command table of the game's own file, or the game's call of
// any command's function, a mod's too. Frames before first are the handler's of
// an earlier exception (ADR-0039); first is then where that one happened.
std::optional<RunningConsoleCommand> FindRunningConsoleCommand(
  const MinidumpMemoryView& mem, const std::vector<ModuleInfo>& modules, const std::vector<std::uint64_t>& pcs,
  const AddressResolver* gameFunctions, std::size_t first)
{
  const auto game = std::ranges::find_if(modules, &ModuleInfo::is_game_exe);
  if (game == modules.end()) {
    return std::nullopt;
  }
  std::optional<std::size_t> callDepth;
  std::vector<std::uint64_t> functions;
  std::vector<std::size_t> depths;
  for (std::size_t i = first; i < pcs.size(); ++i) {
    const auto idx = FindModuleIndexForAddress(modules, pcs[i]);
    if (!idx || modules[*idx].base != game->base) {
      continue;
    }
    if (const auto start =
          FindFunctionStart(mem, game->base, PcForFunctionLookup(pcs[i], game->base, /*returnAddress=*/i > first))) {
      functions.push_back(*start - game->base);
      depths.push_back(i);
      const auto id = gameFunctions && i > first && !callDepth ? gameFunctions->ResolveId(functions.back()) : std::nullopt;
      if (id && ReturnsFromConsoleCommand(gameFunctions->Library().Format(), *id, pcs[i] - *start)) {
        callDepth = i;
      }
    }
  }
  const auto image = mem.image_fallback ? mem.image_fallback->ImageAt(game->base) : std::span<const std::uint8_t>{};
  auto match = FindConsoleCommand(image, functions);
  if (match && (!callDepth || depths[match->index] < *callDepth)) {
    return RunningConsoleCommand{ .info = std::move(match->command), .depth = depths[match->index] };
  }
  if (!callDepth) {
    return std::nullopt;
  }
  const auto mayBeGameCommand = [&](std::size_t frame) {
    const auto at = std::ranges::find(depths, frame);
    return at != depths.end() && MayCarryOutConsoleCommand(image, functions[static_cast<std::size_t>(at - depths.begin())]);
  };
  return RunningConsoleCommand{
    .module = ModCalledForCommand(modules, pcs, *callDepth, first, mayBeGameCommand), .depth = *callDepth };
}

// The plugins that are only below the command's frame: they hooked the console
// or ran the command, and what was at work on it is above them.
std::vector<std::wstring> ConsoleCommandPassers(
  const std::vector<ModuleInfo>& modules, const std::vector<std::uint64_t>& pcs, std::size_t commandDepth)
{
  std::vector<std::wstring> above;
  std::vector<std::wstring> passers;
  for (std::size_t i = 0; i < pcs.size(); ++i) {
    const auto idx = FindModuleIndexForAddress(modules, pcs[i]);
    if (!idx || modules[*idx].is_game_exe || modules[*idx].is_systemish || minidump::IsSkseModule(modules[*idx].filename)) {
      continue;
    }
    const auto& name = modules[*idx].filename;
    if (i < commandDepth) {
      above.push_back(name);
    } else if (std::find(above.begin(), above.end(), name) == above.end() &&
               std::find(passers.begin(), passers.end(), name) == passers.end()) {
      passers.push_back(name);
    }
  }
  return passers;
}

}  // namespace

namespace stackwalk {

std::vector<SuspectItem> ComputeCallstackSuspectsFromAddrs(
  const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  i18n::Language lang,
  bool walkReachedThreadStart = true);

std::vector<CrashBucketFrame> BuildCanonicalCallstackFrames(
  const std::vector<ModuleInfo>& modules,
  std::vector<std::uint64_t> pcs,
  std::size_t maxFrames,
  const std::vector<std::wstring>& frameLabels);

std::vector<ModalStackFrame> BuildModalProbeFrames(
  HANDLE process,
  const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  std::size_t maxFrames);

std::vector<std::wstring> FormatCallstackForDisplay(
  HANDLE process,
  const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  std::size_t maxFrames,
  std::uint32_t* outTotalFrames,
  std::uint32_t* outSymbolizedFrames,
  std::uint32_t* outSourceLineFrames,
  bool fromTop,
  const std::vector<std::wstring>* frameLabels);

// The crash stack shown in the report and the viewer. FormatCallstackForDisplay
// starts two frames above the first plugin frame (that list feeds signatures
// and the evidence line), but the frames above it are what the game was doing
// when it crashed (2026-11-09: LockForRead <- GetExtraData <-
// GetDisplayFullName <- IsInCombat, above a plugin's condition hook). They are
// shown from frame 0; more than 8 of them shrink to the first 4 (or the first
// keepFrames, when the report tells of a frame that far down) and a line
// saying how many are left out. windowFrames is what FormatCallstackForDisplay
// returned for the same pcs and maxFrames (not fromTop), and the counts are
// its counts: the frames put before the window are added to them, so they end
// up describing the frames shown.
std::vector<std::wstring> FormatCrashCallstackForReport(
  HANDLE process,
  const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  std::size_t maxFrames,
  const std::vector<std::wstring>* frameLabels,
  bool english,
  const std::vector<std::wstring>& windowFrames,
  std::uint32_t* totalFrames,
  std::uint32_t* symbolizedFrames,
  std::uint32_t* sourceLineFrames,
  std::size_t keepFrames);

}  // namespace stackwalk

StackScanChoice ChooseStackScan(const AnalysisResult& out, bool hangLike)
{
  if (out.suspects_from_stackwalk) {
    return StackScanChoice::kScan;  // nothing to skip; ComputeSuspects scans only without suspects
  }
  if (out.stackwalk_only_thread_entry_hook_plugins) {
    // No plugin is on the crashing path; a pointer scan would only add stale
    // return addresses (Crash Logger's own, the MO2 VFS).
    return StackScanChoice::kSkipThreadEntryHooksOnly;
  }
  // ADR-0034: the crashing thread's walk went down to its start through game
  // and system code only. Its stack slots that are no return address of the
  // walk hold what earlier calls left (Engine Fixes' allocator, a hook that
  // ran before), and the same crash leaves the same stale slots, so a repeat
  // only seemed to confirm them (2026-11-17 script loader crash).
  if (policy::SkipStackScanAfterCompleteWalk(
        hangLike, out.stackwalk_complete_without_plugin_frames, out.stackwalk_primary_tid, out.exc_tid)) {
    return StackScanChoice::kSkipCompleteWalk;
  }
  return StackScanChoice::kScan;
}

namespace {

void WalkSideThreads(
  void* dumpBase, std::uint64_t dumpSize, const std::vector<ModuleInfo>& modules,
  const std::vector<ThreadRecord>& threads, const std::vector<std::uint32_t>* sideTids,
  std::vector<ThreadTopFrames>* outSideFrames, const MinidumpMemoryView& mem, const SymSession& sym,
  const DumpImageData& dumpImages, std::unordered_set<std::uint64_t>& loadedVirtualExportBases,
  bool collectRegisters)
{
  // Other threads' top frames, walked in the same symbol session; they do
  // not compete for the suspects (FindBlockedGameThread reads them).
  if (sideTids && outSideFrames) {
    for (const auto tid : *sideTids) {
      const auto it = std::find_if(threads.begin(), threads.end(), [&](const ThreadRecord& tr) { return tr.tid == tid; });
      CONTEXT ctx{};
      if (it == threads.end() || !ReadThreadContextWin64(dumpBase, dumpSize, *it, ctx) || ctx.Rip == 0 || ctx.Rsp == 0) {
        continue;
      }
      ThreadTopFrames thread{};
      thread.pcs = StackWalkAddrsForContext(sym.process, mem, ctx, kSideWalkFrames, nullptr, nullptr,
        collectRegisters ? &thread.frame_registers : nullptr);
      const auto& pcs = thread.pcs;
      if (pcs.empty()) {
        continue;
      }
      EnsureDumpExportSymbolsForAddresses(
        sym, dumpImages, modules, pcs, loadedVirtualExportBases, kBlockedThreadTopFrames);
      thread.tid = tid;
      thread.frames = stackwalk::BuildModalProbeFrames(sym.process, modules, pcs, kBlockedThreadTopFrames);
      outSideFrames->push_back(std::move(thread));
    }
  }
}

void WalkOtherLockWaiters(
  void* dumpBase, std::uint64_t dumpSize, const std::vector<ModuleInfo>& modules,
  const std::vector<ThreadRecord>& threads, std::uint32_t mainTid, const std::vector<ModalStackFrame>* mainFrames,
  const std::vector<ThreadTopFrames>* sideFrames, const std::vector<std::uint32_t>* sideTids,
  const AddressResolver* gameFunctions, GameLockStackwalk& lockWalk,
  const MinidumpMemoryView& mem, const SymSession& sym, const DumpImageData& dumpImages,
  std::unordered_set<std::uint64_t>& loadedVirtualExportBases)
{
  using skydiag::game_locks::AddressRange;
  std::vector<AddressRange> waits;
  const auto addRange = [&](AddressRange range) {
    if (std::none_of(waits.begin(), waits.end(), [&](const auto& found) { return found.begin == range.begin; })) {
      waits.push_back(range);
    }
  };
  const auto exe = std::find_if(modules.begin(), modules.end(), [](const ModuleInfo& module) { return module.is_game_exe; });
  if (gameFunctions && exe != modules.end()) {
    for (const auto& function : kVerifiedLockFunctions) {
      if (function.kind != VerifiedLockFunctionKind::kLockRead && function.kind != VerifiedLockFunctionKind::kLockWrite) {
        continue;
      }
      const auto offset = gameFunctions->Library().OffsetOf(function.id);
      if (offset && *offset < exe->end - exe->base) {
        const auto address = exe->base + *offset;
        const auto match = lockWalk.functions.Find(address);
        if (match && match->range.begin == address && match->function->kind != VerifiedLockFunctionKind::kReadScope) {
          addRange(match->range);
        }
      }
    }
  }
  const auto addWaitSite = [&](const std::vector<ModalStackFrame>& frames) {
    if (const auto match = lockWalk.functions.FindWaitSite(frames)) {
      addRange(match->range);
    }
  };
  if (mainFrames) {
    addWaitSite(*mainFrames);
  }
  if (sideFrames) {
    for (const auto& thread : *sideFrames) {
      addWaitSite(thread.frames);
    }
  }
  if (waits.empty()) {
    return;
  }

  std::vector<std::uint32_t> otherTids;
  for (const auto& thread : threads) {
    if (thread.tid == mainTid || (sideTids && std::find(sideTids->begin(), sideTids->end(), thread.tid) != sideTids->end())) {
      continue;
    }
    CONTEXT ctx{};
    if (!ReadThreadContextWin64(dumpBase, dumpSize, thread, ctx) || ctx.Rip == 0 || ctx.Rsp == 0) {
      continue;
    }
    std::array<std::uint64_t, skydiag::game_locks::kStackBytes / sizeof(std::uint64_t)> slots{};
    std::size_t got = 0;
    if (!mem.ReadDump(ctx.Rsp, slots.data(), sizeof(slots), got)) {
      continue;
    }
    if (std::any_of(slots.begin(), slots.begin() + static_cast<std::ptrdiff_t>(got / sizeof(slots[0])),
          [&](std::uint64_t pc) {
            return std::any_of(waits.begin(), waits.end(), [pc](AddressRange range) {
              return range.begin < pc && pc <= range.end;
            });
          })) {
      otherTids.push_back(thread.tid);
    }
  }
  WalkSideThreads(dumpBase, dumpSize, modules, threads, &otherTids, &lockWalk.extra_threads,
    mem, sym, dumpImages, loadedVirtualExportBases, /*collectRegisters=*/true);
}

bool IsModuleCode(const MinidumpMemoryView& mem, const std::vector<ModuleInfo>& modules, std::uint64_t address)
{
  return FindModuleIndexForAddress(modules, address).has_value() &&
         !(mem.image_fallback && mem.image_fallback->IsKnownNonCodeAddress(address));
}

// The bytes right before address, enough for the call a return address
// follows; empty when they cannot be read.
std::vector<std::uint8_t> CodeBefore(
  const MinidumpMemoryView& mem, const std::vector<ModuleInfo>& modules, std::uint64_t address)
{
  std::vector<std::uint8_t> bytes;
  const auto mi = FindModuleIndexForAddress(modules, address);
  if (!mi) {
    return bytes;
  }
  const auto& module = modules[*mi];
  const auto wanted = std::min<std::uint64_t>(kMaxX64InstructionBytes, address - module.base);
  bytes.resize(static_cast<std::size_t>(wanted));
  const std::uint64_t from = address - bytes.size();
  std::size_t got = 0;
  // The game's bytes from the dump alone (its local file has the code
  // encrypted); other modules' local files fill in what the dump lacks.
  const bool read = !bytes.empty() && (module.is_game_exe ? mem.ReadDump(from, bytes.data(), bytes.size(), got)
                                                          : mem.Read(from, bytes.data(), bytes.size(), got));
  if (!read || got != bytes.size()) {
    bytes.clear();
  }
  return bytes;
}

bool ResumeNullJumpWalk(
  const MinidumpMemoryView& mem, const std::vector<ModuleInfo>& modules, HANDLE process,
  CONTEXT& ctx, std::optional<std::uint64_t>& nullJumpPc, bool& callerIsLastFrame)
{
  NullJumpCallerChecks checks;
  checks.readQword = [&](std::uint64_t address) -> std::optional<std::uint64_t> {
    std::uint64_t value = 0;
    std::size_t got = 0;
    if (!mem.Read(address, &value, sizeof(value), got) || got != sizeof(value)) {
      return std::nullopt;
    }
    return value;
  };
  checks.isCode = [&](std::uint64_t address) { return IsModuleCode(mem, modules, address); };
  checks.codeBefore = [&](std::uint64_t address) { return CodeBefore(mem, modules, address); };
  const auto caller = ResumeAtCallerOfNullJump(ctx.Rsp, checks);
  if (!caller) {
    return false;
  }
  nullJumpPc = ctx.Rip;
  ctx.Rip = caller->pc;
  ctx.Rsp = caller->sp;
  // A caller without unwind data (a module whose .pdata no source has,
  // hand-written code) is still the caller, but nothing below it can be
  // found: the walk would guess from the next stack slot.
  callerIsLastFrame = FindUnwindEntry(process, mem, caller->pc) == nullptr;
  return true;
}

void ProbeEarlierExceptionStack(
  std::uint32_t tid, const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs, const std::vector<std::uint64_t>& sps, std::size_t seam,
  const std::optional<std::uint64_t>& nullJumpPc, const StackWalkEnd& end,
  const MinidumpMemoryView& mem, const SymSession& sym, const DumpImageData& dumpImages,
  std::unordered_set<std::uint64_t>& loadedVirtualExportBases, const AddressResolver* gameFunctions,
  std::optional<std::size_t>& dispatcherIndex, EarlierExceptionInfo& excEarlier, AnalysisResult& out)
{
  const auto exceptionFrames = ExceptionFrames(modules, pcs, sps);
  const auto readStack = DumpOnlyReader(mem);
  if (const auto record = earlier_exception::FindEarliest(exceptionFrames, readStack)) {
    auto earlier = DescribeEarlierException(modules, pcs, seam, end, *record);
    dispatcherIndex = earlier.dispatcher_depth;
    std::vector<std::uint64_t> earlierPcs(
      pcs.begin() + static_cast<std::ptrdiff_t>(earlier.dispatcher_depth) + 1, pcs.end());
    if (earlierPcs.empty()) {
      earlierPcs.push_back(earlier.address);
    }
    const auto labels = LabelGameFrames(mem, modules, earlierPcs, gameFunctions, out);
    EnsureDumpExportSymbolsForAddresses(
      sym, dumpImages, modules, earlierPcs, loadedVirtualExportBases, kEarlierExceptionFrames);
    earlier.frames = stackwalk::FormatCallstackForDisplay(sym.process, modules, earlierPcs, kEarlierExceptionFrames,
      nullptr, nullptr, nullptr, /*fromTop=*/true, &labels);
    excEarlier = std::move(earlier);
  }
  // Only this crash's unmodified exception context can identify
  // process-exit frames, and only a walk down to the thread's start
  // shows that no exception handler called for the end.
  if (CanClassifyProcessExit(out, tid, !nullJumpPc && WalkReachedThreadStart(end), dispatcherIndex.has_value())) {
    out.process_exit = stackwalk_internal::FindProcessExit(sym.process, mem, modules, pcs, exceptionFrames, readStack, out);
  }
}

void ReadModalProbeFrames(
  const std::vector<ModuleInfo>& modules, const std::vector<std::uint64_t>& pcs,
  const MinidumpMemoryView& mem, const SymSession& sym, const DumpImageData& dumpImages,
  std::unordered_set<std::uint64_t>& loadedVirtualExportBases, std::vector<ModalStackFrame>* outModalProbeFrames)
{
  // The whole walk: a graphics driver's own frames can fill the top of it, and
  // who called the driver decides what the thread was doing.
  EnsureDumpExportSymbolsForAddresses(sym, dumpImages, modules, pcs, loadedVirtualExportBases, pcs.size());
  *outModalProbeFrames = stackwalk::BuildModalProbeFrames(sym.process, modules, pcs, pcs.size());
  // The calls the top frames made, for ClassifyMainThreadWait. Only the
  // dump's own memory: a local SkyrimSE.exe has its code encrypted on disk.
  constexpr std::size_t kCodeBeforeBytes = 0x60;
  constexpr std::size_t kCodeFrames = 12;
  for (std::size_t i = 0; i < outModalProbeFrames->size() && i < kCodeFrames; ++i) {
    auto& frame = (*outModalProbeFrames)[i];
    if (!frame.has_module || frame.is_system || frame.pc < kCodeBeforeBytes) {
      continue;
    }
    std::vector<std::uint8_t> bytes(kCodeBeforeBytes);
    std::size_t got = 0;
    if (mem.ReadDump(frame.pc - kCodeBeforeBytes, bytes.data(), bytes.size(), got) && got == bytes.size()) {
      frame.code_before = std::move(bytes);
    }
  }
}

HookPageRecordInfo LoadHookPages(void* dumpBase, std::uint64_t dumpSize)
{
  void* ptr = nullptr;
  ULONG size = 0;
  HookPageRecordInfo record{};
  if (minidump::ReadStreamSized(dumpBase, dumpSize, skydiag::protocol::kMinidumpUserStream_HookPages, &ptr, &size) &&
      ptr && size != 0u) {
    (void)ParseHookPageRecordJson(std::string_view(static_cast<const char*>(ptr), size), &record);
  }
  return record;
}

bool IsInNtdll(const std::vector<ModuleInfo>& modules, std::uint64_t pc)
{
  const auto index = FindModuleIndexForAddress(modules, pc);
  return index && _wcsicmp(modules[*index].filename.c_str(), L"ntdll.dll") == 0;
}

// The walk ends where Windows starts a thread.
bool EndsAtThreadStart(
  const std::vector<ModuleInfo>& modules, const std::vector<std::uint64_t>& pcs, const StackWalkEnd& end)
{
  return !pcs.empty() && WalkReachedThreadStart(end) && IsInNtdll(modules, pcs.back());
}

// ADR-0050: a thread's walk that goes on below a mod's hook code. A hook in
// the middle of a function jumps from there into code the mod made, which
// runs in the function's own stack frame and jumps back. That code has no
// unwind data, so a walk that comes to a call in it ends there, but the
// registers there are the function's: from the jump back in the helper's
// record the function's unwind data takes over. The record does not say that
// the code runs on to that jump or leaves the stack pointer as it was, so
// the frames below count only when they end where Windows starts a thread; a
// wrong stack pointer does not lead there. Otherwise the walk stays cut.
std::vector<std::uint64_t> WalkThroughHookCode(
  HANDLE process, const MinidumpMemoryView& mem, const std::vector<ModuleInfo>& modules,
  const HookPageRecordInfo& hookPages, const CONTEXT& ctx, StackWalkEnd& end,
  std::vector<std::uint64_t>* sps, std::vector<FrameRegisters>* registers)
{
  auto pcs = StackWalkAddrsForContext(process, mem, ctx, kMaxWalkFrames, &end, sps, registers);
  std::vector<std::uint64_t> below;
  std::vector<std::uint64_t> belowSps;
  auto belowEnd = end;
  while (belowEnd.stop == StackWalkStop::kOutsideModules && pcs.size() + below.size() + 1u < kMaxWalkFrames) {
    const auto hook = FindHookCodeAt(hookPages, belowEnd.address);
    if (!hook.has_next_stub || !FindModuleIndexForAddress(modules, hook.next_stub.target)) {
      return pcs;
    }
    below.push_back(belowEnd.address);
    belowSps.push_back(belowEnd.caller.Rsp);
    auto resumed = belowEnd.caller;
    resumed.Rip = hook.next_stub.target;
    std::vector<std::uint64_t> partSps;
    const auto part = StackWalkAddrsForContext(
      process, mem, resumed, kMaxWalkFrames - pcs.size() - below.size(), &belowEnd, &partSps);
    below.insert(below.end(), part.begin(), part.end());
    belowSps.insert(belowSps.end(), partSps.begin(), partSps.end());
  }
  if (!EndsAtThreadStart(modules, below, belowEnd)) {
    return pcs;
  }
  end = belowEnd;
  pcs.insert(pcs.end(), below.begin(), below.end());
  if (sps) {
    sps->insert(sps->end(), belowSps.begin(), belowSps.end());
  }
  if (registers) {
    // The hook's own code may have changed them.
    for (std::size_t i = 0; i < below.size(); ++i) {
      registers->push_back({ false, below[i], belowSps[i], {} });
    }
  }
  return pcs;
}

// What was walked below a cut: the frames from an earlier exception's
// dispatcher on.
struct LowerStack
{
  std::vector<std::uint64_t> pcs;
  std::vector<std::uint64_t> sps;
  StackWalkEnd end;
  std::size_t seam = 0;  // the first frame after the last cut in between
};

// Whether a dispatch found on the stack is still going on, for a stack cut at
// atCut. If it is, the dispatcher called all that runs above it, and a return
// address in between unwinds to that very frame. If it is long over and lies
// in a buffer nobody has written since, the function with the buffer is still
// running, and a return address into it unwinds past it to its caller.
bool DispatchIsGoingOn(
  void* dumpBase, std::uint64_t dumpSize, HANDLE process, const MinidumpMemoryView& mem,
  const std::vector<ModuleInfo>& modules, const CONTEXT& atCut,
  const earlier_exception::Record& dispatched)
{
  const auto dispatcherSp = dispatched.context_address;
  const auto recordEnd = dispatched.record_address + earlier_exception::kRecordSize;
  const auto read = DumpOnlyReader(mem);
  // Whether a call returns to pc. Empty when nothing tells: memory that a dump
  // without a memory list does not hold, or a module's code that can be read
  // nowhere.
  const auto isReturnAddress = [&](std::uint64_t pc) -> std::optional<bool> {
    if (pc < earlier_exception::kMinUserAddress || pc > earlier_exception::kMaxUserAddress) {
      return false;
    }
    if (!FindModuleIndexForAddress(modules, pc)) {
      const auto state = MemoryStateAt(dumpBase, dumpSize, pc);
      if (!state.empty()) {
        return state == "executable";
      }
      std::array<std::uint8_t, kMaxX64InstructionBytes> before{};
      return read(pc - before.size(), before.data(), before.size())
        ? std::optional(EndsWithCall(before.data(), before.size()))
        : std::nullopt;
    }
    if (!IsModuleCode(mem, modules, pc)) {
      return false;
    }
    const auto before = CodeBefore(mem, modules, pc);
    return before.empty() ? std::nullopt : std::optional(EndsWithCall(before.data(), before.size()));
  };
  bool leadsThere = false;
  for (std::uint64_t slot = atCut.Rsp; slot + 16u <= dispatcherSp; slot += 8u) {
    std::uint64_t pc = 0;
    if (!read(slot, &pc, sizeof(pc)) || !FindModuleIndexForAddress(modules, pc)) {
      continue;
    }
    const auto returnsHere = isReturnAddress(pc);
    if (!returnsHere.value_or(true)) {
      continue;
    }
    auto caller = atCut;
    caller.Rip = pc;
    caller.Rsp = slot + 8u;
    StackWalkEnd end;
    std::vector<std::uint64_t> sps;
    const auto pcs = StackWalkAddrsForContext(process, mem, caller, kMaxWalkFrames, &end, &sps);
    const auto at = static_cast<std::size_t>(
      std::ranges::find_if(sps, [&](std::uint64_t sp) { return sp >= dispatcherSp; }) - sps.begin());
    // Where the walk first is no longer above the dispatcher, if it came there.
    const auto landed = at < sps.size()                             ? sps[at]
                        : end.stop == StackWalkStop::kOutsideModules ? end.caller.Rsp
                                                                     : 0u;
    if (landed == dispatcherSp) {
      leadsThere = leadsThere || returnsHere.has_value();
      continue;
    }
    // A return address left over from before the exception unwinds to
    // anywhere, but not to a caller: no frame ends in the CONTEXT and the
    // record, which are whole. Where nothing tells, the dispatch does not
    // count: naming nobody is better than naming the wrong mod.
    if (landed > recordEnd && isReturnAddress(at < sps.size() ? pcs[at] : end.address).value_or(true)) {
      return false;
    }
  }
  return leadsThere;
}

// ADR-0051: the first exception below a cut. The handler of an exception
// called into code the walk cannot get through, and the crash came there
// (2026-12-23: the vectored handler of a frame generation DLL called a Windows
// function that usvfs_x64.dll had hooked). The walk ends above the
// dispatcher, but the kernel left the CONTEXT it dispatches on the stack, and
// the dispatcher's frame is where that lies: a second walk starts there.
// Returns no frames when there is none. The frames between the cut and the
// dispatcher stay unknown.
LowerStack WalkFromEarlierException(
  void* dumpBase, std::uint64_t dumpSize, HANDLE process, const MinidumpMemoryView& mem,
  const std::vector<ModuleInfo>& modules, const HookPageRecordInfo& hookPages, const StackWalkEnd& end,
  std::uint64_t stackEnd)
{
  const auto mayBeDispatcher = [&](std::uint64_t pc) { return IsInNtdll(modules, pc); };
  const auto read = DumpOnlyReader(mem);
  LowerStack lower;
  lower.end = end;
  // The handler can fault itself, so the walk from its dispatcher may be cut
  // in the same way.
  while (CutReason(lower.end) && lower.pcs.size() < kMaxWalkFrames) {
    const auto atCut = lower.end.caller;
    auto dispatch = earlier_exception::FindDispatchAbove(atCut.Rsp, stackEnd, mayBeDispatcher, read);
    while (dispatch &&
           !DispatchIsGoingOn(dumpBase, dumpSize, process, mem, modules, atCut, dispatch->record)) {
      dispatch = earlier_exception::FindDispatchAbove(dispatch->record.context_address, stackEnd, mayBeDispatcher, read);
    }
    if (!dispatch) {
      break;
    }
    CONTEXT dispatcher{};  // its unwind data takes the registers from the CONTEXT
    dispatcher.ContextFlags = CONTEXT_FULL;
    dispatcher.Rip = dispatch->pc;
    dispatcher.Rsp = dispatch->record.context_address;
    StackWalkEnd next;
    std::vector<std::uint64_t> sps;
    const auto pcs = WalkThroughHookCode(process, mem, modules, hookPages, dispatcher, next, &sps, nullptr);
    // The walk ends at the dispatcher when the exception came at an address in
    // no module.
    if (pcs.empty() || (pcs.size() == 1u ? next.address : pcs[1]) != dispatch->record.address) {
      break;
    }
    lower.seam = lower.pcs.size();
    lower.end = next;
    lower.pcs.insert(lower.pcs.end(), pcs.begin(), pcs.end());
    lower.sps.insert(lower.sps.end(), sps.begin(), sps.end());
  }
  return lower;
}

void RecordStackwalkTruncation(
  const HookPageRecordInfo& hookPages, const std::vector<ModuleInfo>& modules,
  const std::vector<minidump::UnloadedModule>& unloaded, const MinidumpMemoryView& mem,
  const AddressResolver* gameFunctions, const std::vector<std::uint64_t>& pcs, const StackWalkEnd& end,
  AnalysisResult& out)
{
  const char* reason = CutReason(end);
  if (!reason || pcs.empty()) {
    return;
  }
  out.stackwalk_truncation = reason;
  out.stackwalk_truncation_depth = static_cast<std::uint32_t>(pcs.size());
  out.stackwalk_truncation_address = end.address;
  if (end.stop == StackWalkStop::kNoUnwind) {
    if (const auto mi = minidump::FindModuleIndexForAddress(modules, end.address)) {
      out.stackwalk_truncation_module = modules[*mi].filename;
    }
  } else if (const auto* gone = minidump::FindUnloadedModule(unloaded, end.address)) {
    out.stackwalk_truncation_unloaded_module = gone->filename;
  } else if (end.stop == StackWalkStop::kOutsideModules) {
    // ADR-0027: a mod's hook code (no unwind data) the helper recorded;
    // name the next jump recorded there (2026-11-09: a cut at 0x244c6e94012
    // was a detour returning to SkyrimSE.exe+0x37f9e6).
    const auto hook = FindHookCodeAt(hookPages, end.address);
    if (!hook.found) {
      return;
    }
    out.stackwalk_truncation_hook_page = hook.page_base;
    if (hook.has_next_stub && !hook.next_stub.module.empty()) {
      wchar_t offset[32]{};
      swprintf_s(offset, L"+0x%llx", static_cast<unsigned long long>(hook.next_stub.module_offset));
      std::wstring target = hook.next_stub.module + offset;
      if (gameFunctions) {
        const auto label =
          LabelGameFrame(mem, modules, hook.next_stub.target, /*returnAddress=*/false, *gameFunctions, out);
        if (!label.empty()) {
          target += L" (" + label + L")";
        }
      }
      out.stackwalk_truncation_hook_next_jump = std::move(target);
      out.stackwalk_truncation_hook_next_jump_distance = hook.next_stub_distance;
    }
  }
}

void RecordThreadEntryHooks(
  const std::vector<ModuleInfo>& modules, const std::vector<std::uint64_t>& pcs, const StackWalkEnd& end,
  const std::optional<RunningConsoleCommand>& command, AnalysisResult& out)
{
  const bool reachedStart = WalkReachedThreadStart(end);
  const auto marked = stackwalk::MarkThreadEntryHookPcs(modules, pcs, reachedStart);
  auto offThePath = marked;
  if (command) {
    // ADR-0050: what is below a console command's function handed it on.
    const auto depth = std::min(command->depth, offThePath.size());
    std::fill(offThePath.begin() + static_cast<std::ptrdiff_t>(depth), offThePath.end(), true);
  }
  out.stackwalk_complete_without_plugin_frames =
    stackwalk::CompleteWalkWithoutPluginFrames(modules, pcs, offThePath, reachedStart);
  out.stackwalk_only_thread_entry_hook_plugins =
    stackwalk::CompleteWalkWithoutPluginFrames(modules, pcs, marked, reachedStart) &&
    std::find(marked.begin(), marked.end(), true) != marked.end();
  std::vector<std::wstring> frameModules;
  frameModules.reserve(pcs.size());
  for (const auto pc : pcs) {
    const auto mi = minidump::FindModuleIndexForAddress(modules, pc);
    frameModules.push_back(mi ? modules[*mi].filename : std::wstring{});
  }
  for (const auto& module : ThreadEntryHookOnlyModules(frameModules, marked)) {
    if (std::find(out.thread_entry_hook_modules.begin(), out.thread_entry_hook_modules.end(), module) ==
        out.thread_entry_hook_modules.end()) {
      out.thread_entry_hook_modules.push_back(module);
    }
  }
}

// Keeps the first mod a deadlocked thread's stack points to (ADR-0054), and puts
// it before the other suspects. False when it points to none: only hooks that
// every thread runs through (usvfs, Crash Logger) or the graphics driver.
bool RecordWaitCycleMod(
  WaitCycleInfo& info, std::uint32_t tid, bool callPathOnly, std::vector<SuspectItem>& suspects)
{
  const auto mod = std::ranges::find_if(suspects, [](const SuspectItem& s) {
    return !minidump::IsPassiveHookModule(s.module_filename) && !IsGraphicsDriverModule(s.module_filename);
  });
  if (mod == suspects.end()) {
    return false;
  }
  for (auto& cycle : info.cycles) {
    for (auto& thread : cycle) {
      if (thread.tid == tid) {
        thread.module_filename = mod->module_filename;
        thread.mod_name = mod->inferred_mod_name;
        thread.call_path_only = callPathOnly;
      }
    }
  }
  std::rotate(suspects.begin(), mod, mod + 1);
  return true;
}

}  // namespace

bool TryComputeStackwalkSuspects(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint32_t>& targetTids,
  std::uint32_t preferredTid,
  std::uint32_t excTid,
  const std::optional<CONTEXT>& excCtx,
  const std::vector<ThreadRecord>& threads,
  i18n::Language lang,
  AnalysisResult& out,
  std::uint32_t modalProbeTid,
  std::vector<ModalStackFrame>* outModalProbeFrames,
  const std::vector<std::uint32_t>* sideTids,
  std::vector<ThreadTopFrames>* outSideFrames,
  const AddressResolver* gameFunctions,
  const MinidumpMemoryView* sharedDumpMemory,
  GameLockStackwalk* lockWalk)
{
  if (!dumpBase || modules.empty() || targetTids.empty() || threads.empty()) {
    return false;
  }

  MinidumpMemoryView mem;
  if (!InitStackwalkMemory(sharedDumpMemory, mem, dumpBase, dumpSize, threads)) {
    return false;
  }
  // Dumps usually omit module images, so unwind data for frames in system
  // DLLs and plugins has to come from matching local files.
  const LocalImageMemory localImages(modules);
  mem.image_fallback = &localImages;

  SymSession sym(modules, out.online_symbol_source_allowed);
  out.symbol_search_path = sym.searchPath;
  out.symbol_cache_path = sym.cachePath;
  out.dbghelp_path = sym.dbghelpPath;
  out.dbghelp_version = sym.dbghelpVersion;
  out.msdia_path = sym.msdiaPath;
  out.msdia_available = sym.msdiaAvailable;
  out.symbol_cache_ready = sym.symbolCacheReady;
  out.symbol_runtime_degraded = sym.runtimeDegraded;
  out.online_symbol_source_used = sym.usedOnlineSymbolSource;
  for (const auto& diagnostic : sym.runtimeDiagnostics) {
    out.diagnostics.push_back(diagnostic);
  }
  if (!sym.ok) {
    return false;
  }
  // ADR-0011: unwind entries and export names from the dump itself, for
  // modules whose local file does not match. Exports are loaded lazily per
  // virtual module when symbolization actually hits that module.
  const DumpImageData dumpImages(mem, modules);
  mem.dump_images = &dumpImages;
  std::unordered_set<std::uint64_t> loadedVirtualExportBases;

  // The faulting game function, for the evidence line, whichever thread's
  // stack is shown.
  if (gameFunctions && excCtx) {
    (void)LabelGameFrame(mem, modules, excCtx->Rip, /*returnAddress=*/false, *gameFunctions, out);
  }

  struct Candidate
  {
    std::uint32_t tid = 0;
    std::vector<std::uint64_t> pcs;
    std::vector<SuspectItem> suspects;
    std::uint32_t topScore = 0;
    StackWalkEnd end;
    // ADR-0051: not part of the shown stack, which stays cut at end.
    LowerStack lower;
    std::optional<RunningConsoleCommand> command;  // its frame counted through pcs and lower
  };
  const auto withLower = [](const std::vector<std::uint64_t>& pcs, const LowerStack& lower) {
    auto all = pcs;
    all.insert(all.end(), lower.pcs.begin(), lower.pcs.end());
    return all;
  };

  WalkSideThreads(dumpBase, dumpSize, modules, threads, sideTids, outSideFrames, mem, sym, dumpImages,
    loadedVirtualExportBases, lockWalk != nullptr);

  Candidate best{};
  Candidate bestAny{};
  bool mainThreadIsBystander = false;
  const auto preference = [&](std::uint32_t tid) {
    using policy::ThreadPreference;
    const bool authoritative = tid != 0u && tid == preferredTid;
    if (out.wait_cycle.cycles.empty()) {
      return authoritative ? ThreadPreference::kAuthoritative : ThreadPreference::kOther;
    }
    // Modules under an engine or driver wait are only its call path (ADR-0009),
    // so every other deadlocked thread's stack says more.
    if (!FindWaitCycleThread(out.wait_cycle, tid) || (authoritative && mainThreadIsBystander)) {
      return ThreadPreference::kOther;
    }
    return authoritative ? ThreadPreference::kAuthoritative : ThreadPreference::kDeadlocked;
  };
  const auto hookPages = LoadHookPages(dumpBase, dumpSize);
  // ADR-0039: what the exception thread's walk found, kept when that walk is
  // the one the analysis uses.
  EarlierExceptionInfo excEarlier{};
  for (const auto tid : targetTids) {
    CONTEXT ctx{};
    bool haveCtx = false;
    if (tid != 0 && tid == excTid && excCtx) {
      ctx = *excCtx;
      haveCtx = true;
    } else {
      const auto it = std::find_if(threads.begin(), threads.end(), [&](const ThreadRecord& tr) { return tr.tid == tid; });
      if (it != threads.end() && ReadThreadContextWin64(dumpBase, dumpSize, *it, ctx)) {
        haveCtx = true;
      }
    }
    if (!haveCtx) {
      continue;
    }
    // A null function-pointer call (null_jump) stopped at an address with
    // no code, so the walk starts at the caller the call left on the stack
    // (2026-11-15: a call [rax+0x18] in po3_LightPlacer.dll went to 0 and
    // the crash stack was empty, while Crash Logger showed the caller). The
    // fault address stays frame 0, so later frames remain return addresses.
    // When the stack's top is not such a return address (also a caller in
    // hook code outside the modules), the thread gets no crash stack. That
    // has to be said here: a fault address other than 0 is a frame without
    // unwind data to DbgHelp, a leaf, and it would take the stack's top for
    // the return address whatever it holds.
    std::optional<std::uint64_t> nullJumpPc;
    bool callerIsLastFrame = false;
    if (tid == excTid && excCtx && out.fault_instruction.verdict == "null_jump" && ctx.Rip == out.exc_addr) {
      if (!ResumeNullJumpWalk(mem, modules, sym.process, ctx, nullJumpPc, callerIsLastFrame)) {
        continue;
      }
    }
    if (ctx.Rip == 0 || ctx.Rsp == 0) {
      continue;
    }

    StackWalkEnd end{};
    std::vector<std::uint64_t> pcs;
    std::vector<std::uint64_t> sps;
    if (callerIsLastFrame) {
      pcs.push_back(ctx.Rip);
      end = { StackWalkStop::kNoUnwind, ctx.Rip, ctx };
    } else {
      pcs = WalkThroughHookCode(sym.process, mem, modules, hookPages, ctx, end, tid == excTid ? &sps : nullptr,
        lockWalk && tid == modalProbeTid && !nullJumpPc ? &lockWalk->main_registers : nullptr);
    }
    if (pcs.empty()) {
      continue;
    }
    if (nullJumpPc) {
      pcs.insert(pcs.begin(), *nullJumpPc);
      if (!sps.empty() && excCtx) {
        sps.insert(sps.begin(), excCtx->Rsp);
      }
    }
    // ADR-0039: the crash happened while this thread handled an earlier
    // exception; its suspects come from that exception's stack first. Only a
    // walk from the exception's own context: the thread's current context
    // waits in a crash handler, whose dispatcher holds the reported
    // exception itself.
    std::optional<std::size_t> dispatcherIndex;
    LowerStack lower;
    if (tid == excTid && excCtx && sps.size() == pcs.size()) {
      const auto thread = std::ranges::find(threads, tid, &ThreadRecord::tid);
      if (CutReason(end) && thread != threads.end()) {
        lower = WalkFromEarlierException(dumpBase, dumpSize, sym.process, mem, modules, hookPages, end,
          thread->stack.StartOfMemoryRange + thread->stack.Memory.DataSize);
      }
      sps.insert(sps.end(), lower.sps.begin(), lower.sps.end());
      ProbeEarlierExceptionStack(
        tid, modules, withLower(pcs, lower), sps, lower.pcs.empty() ? 0u : pcs.size() + lower.seam, nullJumpPc,
        lower.pcs.empty() ? end : lower.end, mem, sym, dumpImages, loadedVirtualExportBases,
        gameFunctions, dispatcherIndex, excEarlier, out);
    }
    const auto walked = withLower(pcs, lower);
    const auto& walkedEnd = lower.pcs.empty() ? end : lower.end;
    if (outModalProbeFrames && modalProbeTid != 0u && tid == modalProbeTid) {
      ReadModalProbeFrames(modules, pcs, mem, sym, dumpImages, loadedVirtualExportBases, outModalProbeFrames);
      mainThreadIsBystander = IsBystanderWait(ClassifyMainThreadWait(*outModalProbeFrames));
    }

    const auto command =
      FindRunningConsoleCommand(mem, modules, walked, gameFunctions, dispatcherIndex ? *dispatcherIndex + 1u : 0u);
    if (policy::ShouldSelectStackwalkCandidate(
          !bestAny.pcs.empty(),
          preference(bestAny.tid),
          static_cast<std::uint32_t>(bestAny.pcs.size()),
          !pcs.empty(),
          preference(tid),
          static_cast<std::uint32_t>(pcs.size()))) {
      bestAny.tid = tid;
      bestAny.pcs = pcs;
      bestAny.end = end;
      bestAny.lower = lower;
      bestAny.command = command;
    }

    // ADR-0050: only the frames down to a console command's function are
    // suspected; the ones below it handed the command on.
    auto suspected = walked;
    if (command) {
      suspected.resize(command->depth + 1u);
    }
    // A mod that hooks the game in many places is not there as a hook when the
    // game called it for a command of its own.
    std::vector<ModuleInfo> withoutHookMark;
    if (command && command->module && modules[*command->module].is_known_hook_framework) {
      withoutHookMark = modules;
      withoutHookMark[*command->module].is_known_hook_framework = false;
    }
    const auto& scored = withoutHookMark.empty() ? modules : withoutHookMark;
    auto suspects = dispatcherIndex
      ? stackwalk::ComputeEarlierExceptionSuspects(
          scored, suspected, *dispatcherIndex, excEarlier.address, lang, WalkReachedThreadStart(walkedEnd))
      : stackwalk::ComputeCallstackSuspectsFromAddrs(scored, suspected, lang, WalkReachedThreadStart(walkedEnd));
    if (suspects.empty()) {
      continue;
    }

    if (FindWaitCycleThread(out.wait_cycle, tid) &&
        !RecordWaitCycleMod(out.wait_cycle, tid, tid == preferredTid && mainThreadIsBystander, suspects)) {
      continue;
    }

    const std::uint32_t topScore = suspects[0].score;
    if (policy::ShouldSelectStackwalkCandidate(
          !best.suspects.empty(),
          preference(best.tid),
          best.topScore,
          !suspects.empty(),
          preference(tid),
          topScore)) {
      best.tid = tid;
      best.pcs = std::move(pcs);
      best.end = end;
      best.lower = std::move(lower);
      best.command = command;
      best.suspects = std::move(suspects);
      best.topScore = topScore;
    }
  }

  // Where the shown thread's walk was cut short, for the report: the frames
  // below the cut (often the mod that started the call) are not visible.
  const auto unloaded = minidump::LoadUnloadedModules(dumpBase, dumpSize);
  // Only when fetching the instruction itself faulted: code that ran there
  // and faulted on data is something mapped since (a trampoline, JIT code).
  const bool instructionFetchFault =
    out.exc_code == 0xC0000005u && out.exc_info.size() >= 2u && excCtx && out.exc_info[1] == excCtx->Rip;
  if (instructionFetchFault && !minidump::FindModuleIndexForAddress(modules, excCtx->Rip)) {
    if (const auto* gone = minidump::FindUnloadedModule(unloaded, excCtx->Rip)) {
      out.fault_unloaded_module = gone->filename;
    }
  }

  // Plugins that only wrap the entry of the shown thread, for the report.
  const auto emitPrimaryStack = [&](Candidate& candidate, bool hasSuspects) {
    RecordThreadEntryHooks(modules, candidate.pcs, candidate.end, candidate.command, out);
    RecordStackwalkTruncation(hookPages, modules, unloaded, mem, gameFunctions, candidate.pcs, candidate.end, out);
    if (hasSuspects) {
      out.suspects_from_stackwalk = true;
      out.suspects = std::move(candidate.suspects);
    }
    out.stackwalk_primary_tid = candidate.tid;
    out.stackwalk_primary_pcs = candidate.pcs;
    out.stackwalk_reached_thread_start = WalkReachedThreadStart(candidate.end);
    out.stackwalk_primary_modules.clear();
    out.stackwalk_primary_modules.reserve(candidate.pcs.size());
    for (const auto pc : candidate.pcs) {
      const auto index = FindModuleIndexForAddress(modules, pc);
      out.stackwalk_primary_modules.push_back(index ? modules[*index].filename : std::wstring{});
    }
    // What the report tells of: shown even when the plugin frames are far below.
    std::size_t toldOf = 0;
    if (candidate.command) {
      const auto& command = *candidate.command;
      out.console_command = command.info;
      out.console_command_frame = command.depth;
      out.console_command_module = command.module ? modules[*command.module].filename : std::wstring{};
      out.console_command_passers = ConsoleCommandPassers(modules, withLower(candidate.pcs, candidate.lower), command.depth);
      if (command.depth < candidate.pcs.size()) {
        toldOf = command.depth + 1u;
      }
    }
    auto labels = LabelGameFrames(mem, modules, candidate.pcs, gameFunctions, out);
    labels.resize(candidate.pcs.size());
    for (std::size_t i = 1; i < candidate.pcs.size(); ++i) {
      if (out.stackwalk_primary_modules[i].empty()) {
        labels[i] = lang == i18n::Language::kEnglish ? L"a mod's hook code" : L"모드의 후킹 코드";
        toldOf = std::max(toldOf, i + 1u);
      }
    }
    out.stackwalk_primary_bucket_frames = stackwalk::BuildCanonicalCallstackFrames(
      modules,
      candidate.pcs,
      kCrashStackWindowFrames,
      labels);
    const bool fromTop = modalProbeTid != 0u && candidate.tid == modalProbeTid;
    EnsureDumpExportSymbolsForAddresses(sym, dumpImages, modules, candidate.pcs, loadedVirtualExportBases);
    out.stackwalk_primary_frames = stackwalk::FormatCallstackForDisplay(
      sym.process,
      modules,
      candidate.pcs,
      fromTop ? kFreezeStackFrames : kCrashStackWindowFrames,
      &out.stackwalk_total_frames,
      &out.stackwalk_symbolized_frames,
      &out.stackwalk_source_line_frames,
      fromTop,
      &labels);
    if (!fromTop) {
      out.stackwalk_display_frames = stackwalk::FormatCrashCallstackForReport(
        sym.process, modules, candidate.pcs, kCrashStackWindowFrames, &labels, lang == i18n::Language::kEnglish,
        out.stackwalk_primary_frames, &out.stackwalk_total_frames, &out.stackwalk_symbolized_frames,
        &out.stackwalk_source_line_frames, toldOf);
    }
  };

  const auto walkExtraLockWaiters = [&] {
    if (lockWalk) {
      WalkOtherLockWaiters(dumpBase, dumpSize, modules, threads, modalProbeTid, outModalProbeFrames, outSideFrames,
        sideTids, gameFunctions, *lockWalk, mem, sym, dumpImages, loadedVirtualExportBases);
    }
  };
  if (best.suspects.empty()) {
    if (excEarlier.detected && !bestAny.pcs.empty() && bestAny.tid == excTid) {
      out.earlier_exception = std::move(excEarlier);
    }
    if (!bestAny.pcs.empty()) {
      emitPrimaryStack(bestAny, /*hasSuspects=*/false);
    }
    walkExtraLockWaiters();
    return false;
  }

  if (excEarlier.detected && best.tid == excTid) {
    out.earlier_exception = std::move(excEarlier);
  }
  emitPrimaryStack(best, /*hasSuspects=*/true);
  walkExtraLockWaiters();
  return true;
}

CrashLoggerThreadDumpProbe ProbeCrashLoggerThreadDump(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<ModuleInfo>& modules,
  const std::vector<ThreadRecord>& threads,
  std::uint32_t mainTid,
  std::uint32_t ownerTid,
  const MinidumpMemoryView* sharedDumpMemory)
{
  CrashLoggerThreadDumpProbe probe{};
  MinidumpMemoryView mem;
  if (!dumpBase || threads.empty()) {
    return probe;
  }
  if (!InitStackwalkMemory(sharedDumpMemory, mem, dumpBase, dumpSize, threads)) {
    return probe;
  }
  // Code the dump left out (it usually keeps ntdll's) is read from the
  // matching local file.
  const LocalImageMemory localImages(modules);
  mem.image_fallback = &localImages;
  const auto codeBefore = [&](std::uint64_t addr, std::size_t n) {
    std::vector<std::uint8_t> bytes(n);
    std::size_t got = 0;
    if (addr < n || !mem.Read(addr - n, bytes.data(), n, got) || got != n) {
      bytes.clear();
    }
    return bytes;
  };

  if (ownerTid != 0u) {
    const auto it = std::find_if(threads.begin(), threads.end(), [&](const ThreadRecord& tr) { return tr.tid == ownerTid; });
    CONTEXT ctx{};
    if (it != threads.end() && ReadThreadContextWin64(dumpBase, dumpSize, *it, ctx) && ctx.Rip != 0) {
      const auto bytes = codeBefore(ctx.Rip, 2u);
      if (!bytes.empty()) {
        probe.owner_ip_state = EndsWithSyscall(bytes) ? "after_syscall" : "not_after_syscall";
      }
    }
  }

  std::vector<const ModuleInfo*> crashLogger;
  for (const auto& m : modules) {
    if (IsCrashLoggerModuleName(m.filename) && m.end > m.base) {
      crashLogger.push_back(&m);
    }
  }
  if (crashLogger.empty()) {
    return probe;
  }
  constexpr std::size_t kMaxScanBytes = 0x10000;
  std::uint32_t bestCount = 0;
  for (const auto& thread : threads) {
    if (thread.tid == 0u || thread.tid == mainTid || thread.tid == ownerTid) {
      continue;
    }
    CONTEXT ctx{};
    const std::uint8_t* stackBytes = nullptr;
    std::size_t stackSize = 0;
    std::uint64_t stackBase = 0;
    if (!ReadThreadContextWin64(dumpBase, dumpSize, thread, ctx) ||
        !minidump::GetThreadStackBytes(dumpBase, dumpSize, thread, stackBytes, stackSize, stackBase)) {
      continue;
    }
    std::size_t start = 0;
    if (ctx.Rsp >= stackBase && ctx.Rsp - stackBase < stackSize) {
      start = static_cast<std::size_t>(ctx.Rsp - stackBase);
    }
    const std::size_t end = start + std::min<std::size_t>(stackSize - start, kMaxScanBytes);
    std::uint32_t count = 0;
    const ModuleInfo* hitModule = nullptr;
    for (std::size_t off = start; off + sizeof(std::uint64_t) <= end; off += sizeof(std::uint64_t)) {
      std::uint64_t value = 0;
      std::memcpy(&value, stackBytes + off, sizeof(value));
      const auto moduleIt = std::find_if(crashLogger.begin(), crashLogger.end(), [&](const ModuleInfo* m) {
        return value >= m->base && value < m->end;
      });
      if (moduleIt != crashLogger.end() && EndsWithCallInstruction(codeBefore(value, 7u))) {
        ++count;
        hitModule = *moduleIt;
      }
    }
    if (count > bestCount && hitModule) {
      bestCount = count;
      probe.crash_logger_tid = thread.tid;
      probe.crash_logger_module = hitModule->filename;
    }
  }
  return probe;
}

FloatCompareSpinProbe ProbeFloatCompareSpin(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<ModuleInfo>& modules,
  const std::vector<ThreadRecord>& threads,
  std::uint32_t tid,
  const MinidumpMemoryView* sharedDumpMemory)
{
  FloatCompareSpinProbe probe{};
  const auto it = std::find_if(threads.begin(), threads.end(), [&](const ThreadRecord& tr) { return tr.tid == tid; });
  CONTEXT ctx{};
  const std::uint8_t* contextBytes = nullptr;
  std::size_t contextSize = 0;
  if (tid == 0u || it == threads.end() || !ReadThreadContextWin64(dumpBase, dumpSize, *it, ctx) || ctx.Rip == 0 ||
      !minidump::GetThreadContextBytes(dumpBase, dumpSize, *it, contextBytes, contextSize)) {
    return probe;
  }
  probe.rip = ctx.Rip;
  MinidumpMemoryView mem;
  if (!InitStackwalkMemory(sharedDumpMemory, mem, dumpBase, dumpSize, threads)) {
    return probe;
  }
  // The dump's own code bytes first (a local SkyrimSE.exe has its code
  // encrypted on disk), then the matching local image.
  const LocalImageMemory localImages(modules);
  const auto readWindow = [&](const MinidumpMemoryView& view, std::size_t before, std::size_t after,
                              std::vector<std::uint8_t>& out) {
    if (ctx.Rip < before) {
      return false;
    }
    out.assign(before + after, 0);
    std::size_t got = 0;
    return view.Read(ctx.Rip - before, out.data(), out.size(), got) && got == out.size();
  };
  MinidumpMemoryView withImages;
  withImages.InitFromShared(mem);
  withImages.image_fallback = &localImages;
  std::vector<std::uint8_t> code;
  std::size_t ripOffset = 0;
  // A shorter window when the full one crosses the end of what is readable.
  for (const std::size_t divisor : { 1u, 2u }) {
    const std::size_t before = kSpinLoopWindowBefore / divisor;
    const std::size_t after = kSpinLoopWindowAfter / divisor;
    if (readWindow(mem, before, after, code) || readWindow(withImages, before, after, code)) {
      ripOffset = before;
      break;
    }
    code.clear();
  }
  if (code.empty()) {
    return probe;
  }
  const auto loop = FindFloatCompareLoop(code, ripOffset);
  if (!loop.found) {
    return probe;
  }
  probe.loop_found = true;
  probe.compare = FloatCompareMnemonic(loop);
  probe.mxcsr = ReadContextMxCsr(contextBytes, contextSize).value_or(0u);
  std::uint64_t bits = 0;
  if (const auto reg = FindNaNCompareRegister(loop, contextBytes, contextSize, &bits)) {
    probe.nan = true;
    probe.nan_register = "xmm" + std::to_string(static_cast<unsigned>(*reg));
    probe.nan_bits = bits;
  }
  return probe;
}

}  // namespace skydiag::dump_tool::internal
