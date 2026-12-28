#include "EvidenceBuilder.h"

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <string_view>

#include "EvidenceBuilderPrivate.h"
#include "GpuDriverLog.h"
#include "MainThreadWait.h"
#include "MinidumpUtil.h"
#include "SkyrimDiagShared.h"
#include "Utf.h"
#include "WctTypes.h"

namespace skydiag::dump_tool {

internal::CaptureType internal::ClassifyCapture(const AnalysisResult& r)
{
  if (r.crash_logger_freeze_dump_exception) {
    CaptureType type{};
    type.snapshot_like = true;
    return type;
  }
  // Capture type (best-effort from filename / streams)
  std::wstring lowerName = minidump::WideLower(std::filesystem::path(r.dump_path).filename().wstring());
  const bool nameCrash = (lowerName.find(L"_crash_") != std::wstring::npos);
  const bool nameHang = (lowerName.find(L"_hang_") != std::wstring::npos);
  const bool nameManual = (lowerName.find(L"_manual_") != std::wstring::npos);

  bool hasCrashEvent = false;
  bool hasHangEvent = false;
  for (const auto& ev : r.events) {
    if (ev.type == static_cast<std::uint16_t>(skydiag::EventType::kCrash)) {
      hasCrashEvent = true;
    }
    if (ev.type == static_cast<std::uint16_t>(skydiag::EventType::kHangMark)) {
      hasHangEvent = true;
    }
  }

  auto wct = (r.has_wct && !r.wct_json_utf8.empty()) ? internal::TrySummarizeWct(r.wct_json_utf8) : std::nullopt;
  const auto hbAge = internal::InferHeartbeatAgeFromResultSec(r);
  const bool heartbeatSuggestsNotHang = hbAge && (*hbAge < internal::kNotHangHeartbeatAgeSec);
  const bool manualFromWct = wct && wct->has_capture && (wct->capture_kind == "manual");
  const bool wctSuggestsHang = wct && ((wct->cycles > 0) || wct->suggestsHang);
  const bool manualCaptureHint = nameManual || manualFromWct || r.incident_capture_kind == "manual";

  const bool hasException = (r.exc_code != 0u);
  const bool handledCppException = (r.exc_code == 0xE06D7363u);
  const bool likelyHandledExceptionFalsePositive =
    handledCppException && !wctSuggestsHang && (manualCaptureHint || heartbeatSuggestsNotHang || nameCrash);
  // A manual capture can include a "Crash" blackbox marker due to handled exceptions (or false triggers),
  // but that does not necessarily mean the game actually CTD'd. Prefer exception stream presence for crash classification.
  const bool isCrashLike = r.is_second_fault_capture ||
    (!r.is_filtered_clean_exit &&
     (nameCrash || (hasException && !likelyHandledExceptionFalsePositive) ||
      (hasCrashEvent && !manualCaptureHint && !handledCppException)));
  const bool nameHangEffective = nameHang && !manualCaptureHint && !heartbeatSuggestsNotHang;
  // ADR-0035: a slow shutdown was judged a freeze by the analyzer
  // (DetectSlowShutdown), so the result's flags say so too.
  const bool isHangLike =
    !r.is_second_fault_capture && !r.is_filtered_clean_exit &&
    (nameHangEffective || hasHangEvent || wctSuggestsHang || r.quit_before_freeze.detected);
  const bool isSnapshotLike = !isCrashLike && !isHangLike;
  const bool isManualCapture =
    !r.is_second_fault_capture && !r.is_filtered_clean_exit &&
    (manualCaptureHint || (nameHang && isSnapshotLike));

  return CaptureType{ nameHang, isCrashLike, isHangLike, isSnapshotLike, isManualCapture,
                      wctSuggestsHang, std::move(wct) };
}

namespace {

// Why the helper left no dump of a second fault (its record's "reason"), as a
// sentence. The identifiers are the helper's (CrashCapture ProcessSecondFault,
// DrainSecondFault).
std::wstring DescribeSecondFaultReason(std::string_view reason, bool en)
{
  struct Text
  {
    std::string_view id;
    const wchar_t* en;
    const wchar_t* ko;
  };
  static constexpr Text kTexts[] = {
    { "no_a_dump_yet", L"its hold ended before this exception's dump was written",
      L"이 예외의 덤프를 쓰기 전에 붙잡아 둘 수 있는 시간이 끝났습니다" },
    { "a_checked_first", L"Tullius was checking whether the game recovers before writing a dump of this exception",
      L"Tullius가 이 예외의 덤프를 쓰기 전에 게임이 회복하는지 확인하던 중이었습니다" },
    { "a_already_captured", L"this exception had already been kept as the crash",
      L"이 예외를 이미 크래시로 확정한 뒤였습니다" },
    { "a_released", L"this exception was being let go as one the game handled",
      L"이 예외를 게임이 처리한 것으로 보고 놓아 주던 중이었습니다" },
    { "a_superseded", L"a newer crash came in and was handled first",
      L"더 새로운 크래시가 들어와 그쪽을 먼저 처리했습니다" },
    { "a_dump_failed", L"this exception's own dump could not be written",
      L"이 예외의 덤프부터 쓰지 못했습니다" },
    { "a_mismatch", L"it was recorded for another exception than this one",
      L"이 예외가 아닌 다른 예외에 대해 적힌 기록이었습니다" },
    { "process_exited", L"the game had already ended", L"게임이 이미 끝난 뒤였습니다" },
    { "hold_expired", L"the plugin's hold time ran out before the dump could start",
      L"덤프를 시작하기 전에 플러그인이 붙잡아 둘 수 있는 시간이 끝났습니다" },
    { "second_fault_dumps_disabled", L"MaxSecondFaultDumps=0 turns these dumps off",
      L"MaxSecondFaultDumps=0으로 이 덤프를 끄도록 설정되어 있습니다" },
    { "snapshot_unavailable", L"the blackbox could not be read consistently",
      L"블랙박스를 일관되게 읽지 못했습니다" },
    { "dump_write_failed", L"writing the dump failed", L"덤프 쓰기에 실패했습니다" },
    { "capture_exception", L"an error occurred while writing it", L"기록하는 중 오류가 났습니다" },
    { "helper_stopped", L"the helper was stopping", L"Helper가 끝나는 중이었습니다" },
  };
  for (const auto& text : kTexts) {
    if (text.id == reason) {
      return en ? text.en : text.ko;
    }
  }
  return en ? L"the reason was not recorded" : L"이유가 기록되지 않았습니다";
}

void AppendSecondFaultEvidence(AnalysisResult& r, i18n::Language lang)
{
  const bool en = lang == i18n::Language::kEnglish;
  if (r.is_second_fault_capture) {
    r.summary_sentence = (en
      ? L"This dump is of an exception that reached the top-level exception filter unhandled while Tullius was checking an earlier exception. "
      : L"이 덤프는 Tullius가 다른 예외를 확인하던 동안 처리되지 않은 채 최상위 예외 필터에 닿은 예외의 것입니다. ") +
      r.summary_sentence;
    if (r.has_blackbox) {
      EvidenceItem item{};
      item.confidence_level = i18n::ConfidenceLevel::kHigh;
      item.confidence = i18n::ConfidenceText(lang, item.confidence_level);
      item.title = en ? L"Blackbox gap before the second fault" : L"두 번째 예외 직전의 블랙박스 공백";
      item.details = en
        ? L"The blackbox did not record ordinary events while the earlier exception held it frozen."
        : L"앞선 예외가 블랙박스를 동결한 동안에는 일반 이벤트가 기록되지 않았습니다.";
      if (!r.second_fault_time_ms) {
        // ParseBlackboxStream found no usable QPC for B.
        item.details += en
          ? L" When this exception happened is not known (its time is missing or before the session start), so the "
            L"times here are measured from the earlier exception's crash marker."
          : L" 이 예외가 난 시각은 알 수 없습니다(시각이 없거나 세션 시작 전). 그래서 여기의 시간은 앞선 예외의 크래시 "
            L"표시를 기준으로 했습니다.";
      }
      r.evidence.push_back(std::move(item));
    }
    return;
  }

  if (!r.incident_second_fault) {
    return;
  }
  const auto& second = *r.incident_second_fault;
  const std::wstring location = second.module_plus_offset.empty()
    ? internal::WideHexUpper(second.address)
    : second.module_plus_offset + (en ? L", from this dump's module list" : L", 이 덤프의 모듈 목록 기준");
  const auto tid = std::to_wstring(second.tid);
  EvidenceItem item{};
  item.confidence_level = i18n::ConfidenceLevel::kHigh;
  item.confidence = i18n::ConfidenceText(lang, item.confidence_level);
  item.title = en ? L"Second exception reached the top-level filter" : L"최상위 예외 필터에 닿은 두 번째 예외";
  item.details = en
    ? L"While Tullius was checking whether the game handled this exception, another exception (" + location +
        L", thread " + tid + L") reached the top-level exception filter unhandled."
    : L"Tullius가 이 예외를 게임이 처리했는지 확인하던 동안 다른 예외(" + location +
        L", 스레드 " + tid + L")가 처리되지 않은 채 최상위 예외 필터에 닿았습니다.";
  if (!second.dump_filename.empty() && second.dump_missing) {
    const auto filename = Utf8ToWide(second.dump_filename);
    const std::wstring gone = en
      ? L"A separate dump of that exception was saved as " + filename +
          L", but it is not in this folder any more (retention may have deleted it)."
      : L"그 예외의 덤프를 " + filename + L"에 따로 남겼지만 지금은 이 폴더에 없습니다(보존 정리로 지워졌을 수 있음).";
    item.details += L" " + gone;
    r.recommendations.push_back(gone);
    r.second_fault_note_last = true;
  } else if (!second.dump_filename.empty()) {
    const auto filename = Utf8ToWide(second.dump_filename);
    item.details += en ? L" A separate dump was saved as " + filename + L"."
                       : L" 그 예외의 덤프를 " + filename + L"에 따로 남겼습니다.";
    // As the lead, the first recommendation already points to that dump
    // (BuildRecommendations).
    if (!r.second_fault_lead) {
      r.recommendations.push_back(en
        ? L"That exception may have ended the game. Open " + filename + L" in the viewer to examine it."
        : L"게임을 끝낸 것은 그 예외일 수 있으니 뷰어에서 " + filename + L"도 열어 보세요.");
      r.second_fault_note_last = true;
    }
  } else {
    const std::wstring reason = DescribeSecondFaultReason(second.reason, en);
    const std::wstring noDump = en ? L"No dump was saved for that exception: " + reason + L"."
                                   : L"그 예외의 덤프는 남기지 못했습니다. " + reason + L".";
    item.details += L" " + noDump;
    r.recommendations.push_back(noDump);
    r.second_fault_note_last = true;
  }
  if (second.resumed) {
    item.details += en ? L" Execution resumed after that exception." : L" 그 예외는 그 뒤 실행이 이어졌습니다.";
  }
  if (second.crash_logger_log_is_second) {
    const auto logFile = std::filesystem::path(r.crash_logger_log_path).filename().wstring();
    item.details += en ? L" The Crash Logger log (" + logFile + L") is of that exception."
                       : L" Crash Logger 로그(" + logFile + L")는 그 예외의 것입니다.";
  }
  if (r.second_fault_lead) {
    r.evidence.insert(r.evidence.begin(), std::move(item));
  } else {
    r.evidence.push_back(std::move(item));
  }
}

int ConfidenceStrength(i18n::ConfidenceLevel level)
{
  switch (level) {
    case i18n::ConfidenceLevel::kHigh: return 3;
    case i18n::ConfidenceLevel::kMedium: return 2;
    case i18n::ConfidenceLevel::kLow: return 1;
    default: return 0;
  }
}

// ADR-0039: the candidates follow the suspects. Whatever else points to the
// module of the exception being handled, whether that exception would have
// been handled is not known: Medium at most. A module only on the handler's
// side stays Low, as on the stack.
void ApplyEarlierExceptionToCandidates(AnalysisResult& r, i18n::Language lang)
{
  const auto& earlier = r.earlier_exception;
  if (!earlier.detected) {
    return;
  }
  for (auto& candidate : r.actionable_candidates) {
    if (candidate.module_filename.empty()) {
      continue;
    }
    const bool earlierModule = earlier.module_is_mod &&
      _wcsicmp(candidate.module_filename.c_str(), earlier.module_filename.c_str()) == 0;
    const bool handlerOnly = earlier_exception::IsHandlerOnlyModule(earlier, candidate.module_filename);
    const auto cap = earlierModule ? i18n::ConfidenceLevel::kMedium
                   : handlerOnly   ? i18n::ConfidenceLevel::kLow
                                   : i18n::ConfidenceLevel::kUnknown;
    if (cap != i18n::ConfidenceLevel::kUnknown &&
        ConfidenceStrength(candidate.confidence_level) > ConfidenceStrength(cap)) {
      candidate.confidence_level = cap;
      candidate.confidence = i18n::ConfidenceText(lang, cap);
    }
  }
}

std::optional<SuspectItem> MainThreadHookWaiter(const AnalysisResult& r, const internal::EvidenceBuildContext& ctx)
{
  const auto& wait = r.main_thread_wait;
  if (!ctx.isHangLike || ctx.isCrashLike || ctx.hasException || ctx.hasModule ||
      !r.suspects_from_stackwalk || wait.kind != "plugin_wait" || wait.wait_class != "sync") {
    return std::nullopt;
  }
  if (ctx.isSlowShutdown || ctx.isForcedClose || r.crash_logger_later_crash || r.modal_dialog_wait.detected ||
      r.engine_lock_deadlock.detected || r.engine_spin.nan_detected || r.hang_thread_module_consensus.has_consensus ||
      r.main_thread_lock_owner.tid != 0u) {
    return std::nullopt;
  }
  // The first pass feeds actionable candidates into freeze consensus before
  // it names a deadlock or loader stall. Use consensus's capture metadata
  // even when WCT failed to collect its threads array.
  const auto wct = internal::TryParseWctFreezeSummary(r.wct_json_utf8);
  if (r.freeze_analysis.state_id == "deadlock_likely" || r.freeze_analysis.state_id == "loader_stall_likely" ||
      r.freeze_analysis.state_id == "engine_lock_deadlock" ||
      (wct && (wct->cycles > 0 || wct->isLoading)) || (r.state_flags & skydiag::kState_Loading) != 0u) {
    return std::nullopt;
  }
  const auto& file = wait.waiting_module;
  if (!minidump::IsKnownHookFramework(file) || minidump::IsPassiveHookModule(file) ||
      internal::DumpModuleIsSystemish(r, file) || minidump::IsGameExeModule(file) || IsGraphicsDriverModule(file)) {
    return std::nullopt;
  }
  SuspectItem waiter{};
  waiter.module_filename = file;
  waiter.inferred_mod_name = wait.waiting_mod_name;
  waiter.confidence_level = i18n::ConfidenceLevel::kMedium;
  waiter.confidence = i18n::ConfidenceText(r.language, waiter.confidence_level);
  return waiter;
}

// ADR-0034: the synthetic null instruction pointer at frame zero has no
// module. It is not a possible plugin trampoline. Keep the scan as context
// only when the faulting thread walked all the way back through the game
// and the Windows thread start, with no independent support for a suspect.
// A frame outside every module further down is a mod's hook code the walk
// went through (ADR-0050): whose it is, the scan's addresses do not say.
// What is below a console command's function only handed the command on.
bool GameOnlyNullCallWithScanClues(const AnalysisResult& r)
{
  const auto& modules = r.stackwalk_primary_modules;
  if (!r.is_crash_like || r.exc_addr != 0 || r.fault_instruction.verdict != "null_jump" ||
      !r.fault_module_filename.empty() || !r.stackwalk_reached_thread_start ||
      r.exc_tid == 0 || r.exc_tid != r.stackwalk_primary_tid ||
      modules.size() < 2 || !modules.front().empty() || !minidump::IsGameExeModule(modules[1]) ||
      r.suspects_from_stackwalk || r.suspects.empty() || r.earlier_exception.detected ||
      (!r.fault_instruction.call_site.empty() && !minidump::IsGameExeModule(internal::FaultCallSiteModule(r)))) {
    return false;
  }
  const std::size_t end =
    r.console_command_frame ? std::min(modules.size(), *r.console_command_frame + 1u) : modules.size();
  for (std::size_t i = 2; i < end; ++i) {
    const auto name = minidump::WideLower(modules[i]);
    if (!name.empty() && name != L"kernel32.dll" && name != L"ntdll.dll" && !minidump::IsGameExeModule(name)) {
      return false;
    }
  }
  return true;
}

void BuildEvidenceAndSummaryImpl(AnalysisResult& r, i18n::Language lang)
{
  r.language = lang;
  const bool en = (lang == i18n::Language::kEnglish);

  r.evidence.clear();
  r.recommendations.clear();
  // Rebuilding the result may add corroborating evidence.
  if (!r.null_jump_scan_context.empty()) {
    r.suspects.insert(r.suspects.end(), r.null_jump_scan_context.begin(), r.null_jump_scan_context.end());
    r.null_jump_scan_context.clear();
    std::stable_sort(r.suspects.begin(), r.suspects.end(), [](const SuspectItem& a, const SuspectItem& b) {
      return a.score > b.score;
    });
  }
  r.second_fault_lead = false;
  r.second_fault_note_last = false;
  r.is_freeze_in_handler = false;

  if (r.target_status == "other") {
    r.is_crash_like = r.is_hang_like = r.is_snapshot_like = r.is_manual_capture = false;
    r.suspects.clear();
    r.actionable_candidates.clear();
    r.quick_answer = {};
    auto& answer = r.quick_answer;
    answer.kind = "other_process";
    answer.case_id = "other_process";
    answer.headline = en
      ? L"This dump is from " + r.target_image + L". No Skyrim or SKSE module was identified."
      : r.target_image + L"의 덤프입니다. Skyrim 또는 SKSE 모듈을 확인할 수 없습니다.";
    answer.action = en
      ? L"Open the dump from the Skyrim session you want to diagnose. Native details are available below."
      : L"진단할 Skyrim 세션의 덤프를 열어 주세요. 이 파일의 원본 정보는 상세 분석에서 확인할 수 있습니다.";
    r.summary_sentence = answer.headline;
    r.recommendations.push_back(answer.action);
    return;
  }

  // A missing master stops the game while it loads plugins at startup. A
  // session that finished loading a save or cell had its masters, so the
  // scanned list is stale or not the one the game used: a clue, not a cause.
  if (internal::GameReachedWorld(r)) {
    for (auto& pd : r.plugin_diagnostics) {
      if (pd.rule_id == "MISSING_MASTER") {
        pd.confidence_level = i18n::ConfidenceLevel::kLow;
        pd.confidence = i18n::ConfidenceText(lang, pd.confidence_level);
      }
    }
  }

  const auto capture = internal::ClassifyCapture(r);
  const auto& wct = capture.wct;
  const bool hasException = r.exc_code != 0u;
  const bool isCrashLike = capture.crash_like;
  const bool isHangLike = capture.hang_like;
  const bool isSnapshotLike = capture.snapshot_like;
  const bool isManualCapture = capture.manual_capture;
  const bool wctSuggestsHang = capture.wct_suggests_hang;
  const bool nameHang = capture.name_hang;

  r.is_crash_like = isCrashLike;
  r.is_hang_like = isHangLike;
  r.is_snapshot_like = isSnapshotLike;
  r.is_manual_capture = isManualCapture;
  if (r.crash_logger_freeze_dump_exception) {
    internal::EvidenceBuildContext ctx{};
    ctx.hasException = hasException;
    ctx.isFilteredCleanExit = r.is_filtered_clean_exit;
    ctx.isForcedClose = r.forced_close.detected;
    ctx.isSlowShutdown = r.quit_before_freeze.detected;
    r.quick_answer = internal::BuildQuickAnswer(r, lang, ctx);
    r.summary_sentence = r.quick_answer.headline + L" " + r.quick_answer.action;
    r.second_fault_lead = internal::SecondFaultEndedGame(r, ctx, nameHang);
    if (r.second_fault_lead) {
      r.quick_answer = internal::BuildQuickAnswer(r, lang, ctx);
      const auto* const label = en ? L"[Different crash from dump] " : L"[덤프와 다른 크래시] ";
      r.summary_sentence.insert(0, label + internal::SecondFaultLeadDetails(r, en) + L" ");
      r.recommendations.push_back(label + r.quick_answer.action);
    }
    if (r.incident_second_fault) {
      AppendSecondFaultEvidence(r, lang);
    }
    return;
  }
  // Use the finalized capture kind after Analyzer.cpp checked the location mismatch.
  r.crash_logger_later_crash = internal::CrashLoggerShowsLaterCrash(r, nameHang);

  // A GPU vendor tool or overlay is not a mod to disable; it takes the system
  // DLL path with its own wording (FaultPlace).
  // An ENB/ReShade d3d11.dll in the game folder is a mod, not Windows.
  const bool isSystem = minidump::IsSystemishModuleAt(r.fault_module_filename, r.fault_module_path) ||
    !r.fault_module_external_software.empty();
  const bool hasModule = !r.fault_module_filename.empty();
  const bool isGameExe = minidump::IsGameExeModule(r.fault_module_filename);
  const bool isHookFramework = internal::SeenAsHookFramework(r, r.fault_module_filename);
  const auto hitch = internal::ComputeHitchSummary(r.events);
  const std::wstring suspectBasis = r.suspects_from_stackwalk
    ? (en ? L"callstack" : L"콜스택")
    : (en ? L"stack scan" : L"스택 스캔");

  internal::EvidenceBuildContext ctx{};
  ctx.en = en;
  ctx.hasException = hasException;
  ctx.isFilteredCleanExit = r.is_filtered_clean_exit;
  ctx.isForcedClose = r.forced_close.detected && !r.is_filtered_clean_exit;
  // Detected only for a freeze with no exception (Analyzer.cpp), so never with a forced close.
  ctx.isSlowShutdown = r.quit_before_freeze.detected && !ctx.isForcedClose;
  ctx.isCrashLike = isCrashLike;
  ctx.isHangLike = isHangLike;
  ctx.isSnapshotLike = isSnapshotLike;
  ctx.isManualCapture = isManualCapture;
  // A known cause with its own fix or a hook race leads the quick answer and
  // the next action; the summary sentence must not lead with the save then.
  const bool strongerLead =
    (r.signature_match.has_value() && r.signature_match->scope == "root_cause" &&
     !r.signature_match->recommendations.empty()) ||
    r.hook_stub_race.detected;
  ctx.isDamagedSaveSuspected = isCrashLike && !ctx.isForcedClose && !ctx.isFilteredCleanExit && !strongerLead &&
                               internal::SaveLoadSuggestsDamagedSave(r.save_load);
  if (isCrashLike && !ctx.isForcedClose && !ctx.isFilteredCleanExit) {
    if (const auto last = LastGpuDriverProblemBefore(r.gpu_driver_log, r.dump_capture_unix);
        last && last->seconds_before_capture <= kGpuDriverErrorNearCrashSec) {
      ctx.gpuDriverErrorSecBeforeCrash = last->seconds_before_capture;
      ctx.gpuDriverErrorName = last->name;
    }
  }
  // Before the first heartbeat, the age counts from the plugin's start instead.
  const bool neverResponded = r.has_blackbox && r.blackbox_heartbeat_not_started;
  if (isHangLike && !isCrashLike && !ctx.isSlowShutdown && wct && wct->heartbeat_age_known && !neverResponded) {
    ctx.gpuDriverErrorNearFreeze = GpuDriverProblemNearFreeze(
      r.gpu_driver_log, std::filesystem::path(r.dump_path).stem().wstring(), wct->secondsSinceHeartbeat);
  }
  ctx.hasModule = hasModule;
  ctx.isSystem = isSystem;
  ctx.externalSoftware = r.fault_module_external_software;
  ctx.isGameExe = isGameExe;
  ctx.isHookFramework = isHookFramework;
  ctx.wctSuggestsHang = wctSuggestsHang;
  ctx.hitch = hitch;
  ctx.wct = wct;
  if (!strongerLead) {
    ctx.mainThreadWaiter = MainThreadHookWaiter(r, ctx);
  }
  ctx.suspectBasis = suspectBasis;

  if (r.process_exit.detected) {
    // Shutdown frames explain when the error happened. The fault location
    // and the stack stay available as technical evidence.
    r.suspects.clear();
    r.actionable_candidates.clear();
    r.quick_answer = internal::BuildQuickAnswer(r, lang, ctx);
    r.summary_sentence = r.quick_answer.headline;
    r.recommendations = {
      (en ? L"[Process exit] " : L"[프로세스 종료] ") + r.quick_answer.action,
    };
    internal::BuildEvidenceItems(r, lang, ctx);
    return;
  }
  if (r.crash_logger_freeze_dump_fault) {
    // ADR-0045: Crash Logger's own fault while it wrote an automatic freeze
    // dump names no mod, as a crash in the process exit does not. Any other
    // lead the quick answer takes keeps the usual analysis.
    r.second_fault_lead = internal::SecondFaultEndedGame(r, ctx, nameHang);
    auto answer = internal::BuildQuickAnswer(r, lang, ctx);
    if (answer.case_id == "crash_logger_freeze_dump_fault") {
      r.suspects.clear();
      r.suspects_from_stackwalk = false;
      r.actionable_candidates.clear();
      r.quick_answer = std::move(answer);
      r.summary_sentence = r.quick_answer.headline + L" " + r.quick_answer.action;
      if (r.is_second_fault_capture) {
        // After the summary, which AppendSecondFaultEvidence marks itself.
        internal::MarkSecondFaultDumpAnswer(r.quick_answer, en);
      }
      r.recommendations = {
        (en ? L"[Known cause] " : L"[알려진 원인] ") + r.quick_answer.action,
        en ? L"[Interpretation] The exception is on a thread Crash Logger runs (its outermost call is Crash "
             L"Logger's) while it wrote an automatic freeze dump. Rather than a secondary fault of another crash it "
             L"was reporting, this looks like Crash Logger's own fault."
           : L"[해석] 예외가 Crash Logger가 돌리는 스레드(바깥쪽 호출이 Crash Logger)에서, 자동 프리징 덤프를 쓰는 "
             L"시각에 났습니다. 다른 크래시를 기록하다 낸 2차 예외보다는 Crash Logger 자체의 오류로 보입니다.",
      };
      internal::BuildEvidenceItems(r, lang, ctx);
      EvidenceItem own{};
      own.confidence_level = i18n::ConfidenceLevel::kHigh;
      own.confidence = i18n::ConfidenceText(lang, own.confidence_level);
      own.title = en ? L"A fault on Crash Logger's own thread during its automatic freeze dump"
                     : L"Crash Logger 자기 스레드의 오류(자동 프리징 덤프 중)";
      own.details = en
        ? L"The faulting thread's outermost call is Crash Logger's (walked stack), and Crash Logger was writing an "
          L"automatic freeze dump (freezedump-*.log) at the time. The fault is in Crash Logger or code it runs."
        : L"오류 난 스레드의 가장 바깥쪽 호출이 Crash Logger이고(스택 워크), 그때 Crash Logger가 자동 프리징 "
          L"덤프(freezedump-*.log)를 쓰고 있었습니다. 오류 위치는 Crash Logger 또는 Crash Logger가 부른 코드입니다.";
      r.evidence.insert(r.evidence.begin(), std::move(own));
      AppendSecondFaultEvidence(r, lang);
      return;
    }
  }

  internal::BuildActionableCandidates(r, lang, ctx);
  ApplyEarlierExceptionToCandidates(r, lang);
  if (GameOnlyNullCallWithScanClues(r)) {
    // A different module's frame or ESP reference does not corroborate a
    // raw address. Rebuild the ranking without just the unsupported DLLs.
    std::erase_if(r.suspects, [&](const SuspectItem& item) {
      const auto* candidate = FindActionableCandidateForModule(r, item.module_filename);
      if (item.first_depth || item.confidence_level != i18n::ConfidenceLevel::kLow ||
          (candidate && !internal::CandidateFromStackScanOnly(r, *candidate))) {
        return false;
      }
      r.null_jump_scan_context.push_back(item);
      return true;
    });
    if (!r.null_jump_scan_context.empty()) {
      internal::BuildActionableCandidates(r, lang, ctx);
    }
  }
  r.second_fault_lead = internal::SecondFaultEndedGame(r, ctx, nameHang);
  internal::PrioritizeInputOrigin(r, lang, ctx);
  for (auto& candidate : r.actionable_candidates) {
    candidate.standalone_callstack = internal::CandidateHasStandaloneCallstackSupport(r, candidate);
  }
  ctx.weakFaultLocationSuspect = internal::IsWeakFaultLocationOnlySuspect(r, ctx);
  ctx.weakFaultLocationTopCandidate = !r.actionable_candidates.empty() &&
    internal::IsWeakFaultLocationActionableCandidate(r, r.actionable_candidates[0], ctx);
  ctx.weakFaultLocationTopCandidateWithStack = ctx.weakFaultLocationTopCandidate &&
    internal::CandidateHasFamily(r.actionable_candidates[0], "actionable_stack");
  if (ctx.weakFaultLocationSuspect && !r.suspects.empty()) {
    auto& topSuspect = r.suspects[0];
    topSuspect.confidence_level = i18n::ConfidenceLevel::kLow;
    topSuspect.confidence = i18n::ConfidenceText(lang, topSuspect.confidence_level);
    const std::wstring_view suffix = en
      ? L" (fault-location clue only; may be victim location)"
      : L" (fault-location 단서만 있음; 피해 위치일 수 있음)";
    if (topSuspect.reason.find(suffix) == std::wstring::npos) {
      topSuspect.reason += suffix;
    }
  }
  if (internal::FaultJumpedIntoFreedCode(r)) {
    // The module that called the freed code only used its address
    // (FaultJumpedIntoFreedCode): low, whatever its frame weight.
    const auto caller = minidump::WideLower(internal::FaultCallSiteModule(r));
    for (auto& suspect : r.suspects) {
      if (caller.empty() || minidump::WideLower(suspect.module_filename) != caller) {
        continue;
      }
      suspect.confidence_level = i18n::ConfidenceLevel::kLow;
      suspect.confidence = i18n::ConfidenceText(lang, suspect.confidence_level);
      const std::wstring_view suffix = en
        ? L" (called code that had been freed; may be a victim of another plugin's removed hook)"
        : L" (해제된 코드를 호출했을 뿐; 다른 플러그인이 제거한 훅의 피해자일 수 있음)";
      if (suspect.reason.find(suffix) == std::wstring::npos) {
        suspect.reason += suffix;
      }
    }
  }
  r.quick_answer = internal::BuildQuickAnswer(r, lang, ctx);
  if (!r.script_evidence.file.empty() && r.quick_answer.case_id == "script_source" &&
      r.quick_answer.suspect_file == r.script_evidence.file && r.actionable_candidates.empty()) {
    auto& source = r.actionable_candidates.emplace_back();
    source.primary_identifier = r.script_evidence.file;
    source.display_name = source.primary_identifier;
    source.mod_name = r.script_evidence.provider.mod;
    source.status_id = "reference_clue";
    source.supporting_families = {"script_string_table"};
    source.family_count = 1;
    source.confidence_level = r.script_evidence.exact ? i18n::ConfidenceLevel::kMedium : i18n::ConfidenceLevel::kLow;
    source.confidence = i18n::ConfidenceText(lang, source.confidence_level);
    source.explanation = r.quick_answer.context_note + L" " + r.quick_answer.why_not_certain;
  }
  internal::BuildEvidenceItems(r, lang, ctx);
  if (!r.null_jump_scan_context.empty()) {
    EvidenceItem scan{};
    scan.confidence_level = i18n::ConfidenceLevel::kLow;
    scan.confidence = i18n::ConfidenceText(lang, scan.confidence_level);
    scan.title = en ? L"Addresses found only in stack memory" : L"스택 메모리에서만 발견한 주소";
    scan.details = en
      ? L"The game called a null pointer. These modules were absent from the recovered call stack. "
        L"Their addresses can remain from earlier calls."
      : L"게임이 비어 있는 함수 포인터를 호출했습니다. 복원된 호출 순서에 다음 모듈은 없었습니다. "
        L"이전 호출에서 남은 주소일 수 있습니다.";
    for (const auto& item : r.null_jump_scan_context) {
      scan.details += L" " + item.module_filename;
    }
    r.evidence.push_back(std::move(scan));
  }
  if (r.is_second_fault_capture) {
    internal::MarkSecondFaultDumpAnswer(r.quick_answer, en);
  }
  // Another crash that nothing handled ended the game rather than this stop.
  if (r.incident_stopped_in_handler && !r.crash_logger_later_crash &&
      (!r.incident_second_fault || r.incident_second_fault->resumed)) {
    r.is_freeze_in_handler = internal::MarkFreezeInHandlerAnswer(r.quick_answer, en);
  }
  internal::BuildRecommendations(r, lang, ctx);
  r.summary_sentence = internal::BuildSummarySentence(r, lang, ctx);
  if (r.freeze_close.relation == "close_after_stall" && !isManualCapture && isHangLike) {
    const std::wstring note = en
      ? L"The game had already stopped responding before the close request."
      : L"종료 요청이 들어오기 전에 이미 게임이 응답을 멈췄습니다.";
    auto& context = r.quick_answer.context_note;
    context = context.empty() ? note : note + L" " + context;
    r.summary_sentence += L" " + note;
  }
  if (r.earlier_exception.detected && ctx.isCrashLike && !ctx.isFilteredCleanExit) {
    // ADR-0039: what happened first on the crashing thread, before what the
    // reported exception alone says.
    r.summary_sentence = (en ? L"[Crash while handling an exception] " : L"[예외 처리 중 크래시] ") +
      earlier_exception::DescribeTechnical(r.earlier_exception, r.exc_code, en) + L" " + r.summary_sentence;
  }
  if (ctx.isForcedClose) {
    // The detail stays for mod authors; the player reads first that this is
    // no crash in play.
    r.summary_sentence = internal::ForcedCloseLead(r.forced_close, en) + L" " + r.summary_sentence;
  } else if (ctx.isSlowShutdown) {
    // ADR-0035: the freeze analysis stays below; the player reads first that
    // the game was quitting.
    r.summary_sentence = internal::SlowShutdownLead(r.quit_before_freeze, en) + L" " + r.summary_sentence;
  } else if (ctx.isDamagedSaveSuspected) {
    // ADR-0025: what the repeats say comes before what this one dump says.
    r.summary_sentence = internal::DamagedSaveLead(r.save_load, en) + L" " + r.summary_sentence;
  }
  if (r.second_fault_lead || r.crash_logger_later_crash) {
    r.summary_sentence = (en ? L"[Different crash from dump] " : L"[덤프와 다른 크래시] ") +
      (r.second_fault_lead ? internal::SecondFaultLeadDetails(r, en) : internal::CrashLoggerLaterCrashDetails(r, en)) +
      (en ? L" The analysis below is of the earlier exception in this dump. "
          : L" 아래는 이 덤프에 찍힌 앞선 예외의 분석입니다. ") +
      r.summary_sentence;
  }
  AppendSecondFaultEvidence(r, lang);
}

}  // namespace

void BuildEvidenceAndSummary(AnalysisResult& r, i18n::Language lang)
{
  BuildEvidenceAndSummaryImpl(r, lang);
}

}  // namespace skydiag::dump_tool
