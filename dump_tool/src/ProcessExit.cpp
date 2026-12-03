#include "ProcessExit.h"

#include "EvidenceBuilderPrivate.h"
#include "MainThreadWait.h"
#include "SkyrimDiagShared.h"
#include "WctTypes.h"

#include <algorithm>

namespace skydiag::dump_tool::internal {

ProcessExitFrame::ModuleKind ProcessExitModuleKind(const minidump::ModuleInfo& module)
{
  using Module = ProcessExitFrame::ModuleKind;
  if (module.is_game_exe) {
    return Module::kGame;
  }
  if (IsGraphicsDriverModule(module.filename)) {
    return Module::kUnknown;
  }
  // MO2's usvfs, SKSE and Crash Logger only pass on someone else's call.
  if (minidump::IsSystemishModuleAt(module.filename, module.path) || minidump::IsPassiveHookModule(module.filename)) {
    return Module::kSystem;
  }
  if (module.is_systemish || !module.external_software.empty() || module.is_known_hook_framework ||
      !minidump::WideLower(module.filename).ends_with(L".dll")) {
    return Module::kUnknown;
  }
  auto path = minidump::WideLower(module.path);
  std::replace(path.begin(), path.end(), L'/', L'\\');
  const bool inSksePlugins = path.starts_with(L"skse\\plugins\\") || path.find(L"\\skse\\plugins\\") != std::wstring::npos;
  return !module.inferred_mod_name.empty() || inSksePlugins ? Module::kMod : Module::kUnknown;
}

ProcessExitFrame::ExitFunction IdentifyProcessExitFunction(
  std::optional<std::uint64_t> unwindStart,
  std::uint64_t ldrShutdownProcess,
  std::uint64_t rtlExitUserProcess)
{
  using Function = ProcessExitFrame::ExitFunction;
  if (!unwindStart || *unwindStart == 0u) {
    return Function::kNone;
  }
  if (*unwindStart == ldrShutdownProcess) {
    return Function::kLdrShutdownProcess;
  }
  if (*unwindStart == rtlExitUserProcess) {
    return Function::kRtlExitUserProcess;
  }
  return Function::kNone;
}

bool CanClassifyProcessExit(const AnalysisResult& r, std::uint32_t walkTid,
                            bool completeExceptionWalk, bool foundEarlierException)
{
  if (r.exc_code == 0u || walkTid == 0u || walkTid != r.exc_tid || !completeExceptionWalk ||
      r.is_filtered_clean_exit || r.forced_close.detected || foundEarlierException ||
      r.is_second_fault_capture || r.incident_second_fault ||
      r.incident_capture_kind == "manual" || r.incident_capture_kind == "hang") {
    return false;
  }
  // The WCT capture's kind is there even without a thread list.
  if (const auto wct = TryParseWctFreezeSummary(r.wct_json_utf8);
      wct && (wct->capture_kind == "manual" || wct->capture_kind == "hang")) {
    return false;
  }
  const auto capture = ClassifyCapture(r);
  return capture.crash_like && !capture.hang_like && !capture.manual_capture;
}

ProcessExitInfo ClassifyProcessExit(std::span<const ProcessExitFrame> frames, const AnalysisResult& r)
{
  using Function = ProcessExitFrame::ExitFunction;
  using Module = ProcessExitFrame::ModuleKind;
  using Initiator = ProcessExitInfo::Initiator;

  const auto firstExit = std::ranges::find_if(frames,
    [](const ProcessExitFrame& frame) { return frame.exit_function != Function::kNone; });
  if (firstExit == frames.end()) {
    return {};
  }
  const auto callers = frames.subspan(static_cast<std::size_t>(firstExit - frames.begin()) + 1);
  if (std::ranges::any_of(callers, &ProcessExitFrame::exception_handler)) {
    return {};
  }

  ProcessExitInfo result;
  result.detected = true;
  const auto rtl = std::ranges::find(callers, Function::kRtlExitUserProcess, &ProcessExitFrame::exit_function);
  const auto callerStart = firstExit->exit_function == Function::kRtlExitUserProcess ? callers.begin()
    : rtl != callers.end() ? rtl + 1 : callers.end();
  const auto caller = std::find_if(callerStart, callers.end(),
    [](const ProcessExitFrame& frame) { return frame.module_kind != Module::kSystem; });
  if (caller != callers.end() && (caller->module_kind == Module::kGame || caller->module_kind == Module::kMod)) {
    result.initiator = caller->module_kind == Module::kGame ? Initiator::kGame : Initiator::kModule;
    result.initiator_module = caller->module;
    result.initiator_mod = caller->mod;
  }

  if (r.has_blackbox && r.blackbox_heartbeat_not_started) {
    const bool sawSessionStart = std::ranges::any_of(r.events, [](const EventRow& event) {
      return event.type == static_cast<std::uint16_t>(skydiag::EventType::kSessionStart);
    });
    const bool sawGameActivity = std::ranges::any_of(r.events, [](const EventRow& event) {
      using skydiag::EventType;
      switch (static_cast<EventType>(event.type)) {
      case EventType::kHeartbeat:
      case EventType::kMenuOpen:
      case EventType::kMenuClose:
      case EventType::kLoadStart:
      case EventType::kLoadEnd:
      case EventType::kSaveLoadStart:
      case EventType::kSaveLoadEnd:
      case EventType::kCellChange:
        return true;
      default:
        return false;
      }
    });
    result.during_startup = sawSessionStart && !sawGameActivity;
  }
  return result;
}

std::string_view ProcessExitInitiatorId(ProcessExitInfo::Initiator initiator)
{
  switch (initiator) {
  case ProcessExitInfo::Initiator::kGame:
    return "game";
  case ProcessExitInfo::Initiator::kModule:
    return "module";
  default:
    return "unknown";
  }
}

}  // namespace skydiag::dump_tool::internal
