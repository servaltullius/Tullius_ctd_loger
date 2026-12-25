#include "OutputWriterPipeline.h"
#include "TextFormat.h"

#include "CandidateConsensus.h"
#include "CrashLoggerParseCore.h"
#include "DisplayChanges.h"
#include "DumpObjects.h"
#include "EvidenceBuilderPrivate.h"
#include "GameLockWait.h"
#include "MainThreadWait.h"
#include "GpuDriverLog.h"
#include "MemorySnapshot.h"
#include "ModNames.h"
#include "SkyrimDiagShared.h"
#include "SkyrimDiagStringUtil.h"
#include "ProblematicModules.h"
#include "NextAction.h"
#include "OutputWriterInternals.h"
#include "QuickAnswer.h"
#include "Utf.h"
#include "WctTypes.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace skydiag::dump_tool {

using skydiag::dump_tool::internal::JoinList;
using skydiag::dump_tool::internal::output_writer::MaybeRedactPath;
using skydiag::dump_tool::internal::output_writer::RedactPathsInText;

namespace {

std::wstring StripRecommendationTag(const std::wstring& recommendation)
{
  if (recommendation.empty() || recommendation.front() != L'[') {
    return recommendation;
  }

  const auto end = recommendation.find(L']');
  if (end == std::wstring::npos || end + 1 >= recommendation.size()) {
    return recommendation;
  }

  std::size_t start = end + 1;
  while (start < recommendation.size() && iswspace(recommendation[start])) {
    ++start;
  }
  return recommendation.substr(start);
}

std::wstring BuildCrashLoggerReadingPath(const AnalysisResult& r, bool en)
{
  const auto firstActionableFrameText = [&] {
    return en
      ? (L"Crash Logger frame first (first actionable probable DLL frame): " + r.crash_logger_first_actionable_probable_module)
      : (L"Crash Logger 프레임 우선(첫 번째 유력 DLL 프레임): " + r.crash_logger_first_actionable_probable_module);
  };
  const auto probableStreakText = [&] {
    return en
      ? (L"Crash Logger frame first (probable frame streak x" + std::to_wstring(r.crash_logger_probable_streak_length) + L"): " +
         r.crash_logger_probable_streak_module)
      : (L"Crash Logger 프레임 우선(유력 DLL 프레임 연속 x" + std::to_wstring(r.crash_logger_probable_streak_length) + L"): " +
         r.crash_logger_probable_streak_module);
  };
  if (r.process_exit.detected || r.crash_logger_pairing_ambiguous) {
    return {};
  }
  if (r.crash_logger_direct_fault_eligible && !r.crash_logger_direct_fault_module.empty()) {
    return en
      ? (L"Crash Logger frame first (direct DLL fault): " + r.crash_logger_direct_fault_module)
      : (L"Crash Logger frame 우선 (direct DLL fault): " + r.crash_logger_direct_fault_module);
  }
  const bool nearFirstActionable =
    r.crash_logger_first_actionable_probable_eligible &&
    !r.crash_logger_first_actionable_probable_module.empty() &&
    r.crash_logger_first_actionable_probable_depth <= 5u;
  if (nearFirstActionable) {
    return firstActionableFrameText();
  }
  const bool nearProbableStreak =
    r.crash_logger_probable_streak_eligible &&
    !r.crash_logger_probable_streak_module.empty() &&
    r.crash_logger_probable_streak_length > 0u &&
    r.crash_logger_probable_streak_start_depth <= 5u;
  if (nearProbableStreak) {
    return probableStreakText();
  }
  // Cells and worldspaces only say where the player was.
  for (const auto& topRef : r.crash_logger_object_refs) {
    if (crashlogger_core::IsLocationObjectTypeAscii(WideToUtf8(topRef.best_object_type))) {
      continue;
    }
    if (!topRef.esp_name.empty()) {
      return en
        ? (L"Crash Logger object ref: " + topRef.esp_name)
        : (L"Crash Logger 오브젝트 참조: " + topRef.esp_name);
    }
    break;
  }
  if (r.crash_logger_first_actionable_probable_eligible &&
      !r.crash_logger_first_actionable_probable_module.empty()) {
    return firstActionableFrameText();
  }
  if (r.crash_logger_probable_streak_eligible &&
      !r.crash_logger_probable_streak_module.empty() &&
      r.crash_logger_probable_streak_length > 0u) {
    return probableStreakText();
  }
  return {};
}

void WriteReportHeader(std::ostringstream& rpt, const AnalysisResult& r, bool en, bool redactPaths)
{
  rpt << (en ? "SkyrimDiag Report\n" : "SkyrimDiag 리포트\n");
  // Players read the first lines: the quick answer comes before any
  // technical metadata, and the rest of the report is the detailed part.
  if (const auto quick = QuickAnswerReportLines(r.quick_answer, en); !quick.empty()) {
    for (const auto& line : quick) {
      rpt << WideToUtf8(line) << "\n";
    }
    rpt << "\n" << (en ? "Details" : "자세한 분석") << "\n";
  }
  rpt << (en ? "Dump: " : "덤프: ") << WideToUtf8(MaybeRedactPath(r.dump_path, redactPaths)) << "\n";
  rpt << (en ? "Summary: " : "결론: ") << WideToUtf8(r.summary_sentence) << "\n";
  if (r.dump_missing_exception_thread) {
    if (en) {
      rpt << "Dump completeness: the exception's thread is missing (" << r.dump_thread_count << " thread(s))\n";
    } else {
      rpt << "덤프 완전성: 예외 기록의 스레드 없음(스레드 " << r.dump_thread_count << "개)\n";
    }
  }
  if (r.forced_close.detected) {
    // ADR-0022: classified as a forced close, not a CTD.
    char seconds[32]{};
    std::snprintf(seconds, sizeof(seconds), "%.1f", r.forced_close.seconds_before_crash);
    rpt << (en ? "Classification: FORCED_CLOSE (not a CTD; " : "분류: 강제 종료 (CTD 아님; ") << r.forced_close.kind
        << (en ? ", " : ", 오류 ") << seconds << (en ? " s before the error)" : "초 전)") << "\n";
  }
  if (r.process_exit.detected) {
    rpt << (en ? "Classification: PROCESS_EXIT_CRASH"
               : "분류: 프로세스 종료 중 오류") << "\n";
  }
  if (const auto& group = r.freeze_recurrence; !group.key.empty()) {
    rpt << "Freeze group " << group.key << " match=" << group.match << " occurrences=" << group.occurrences
        << " first_capture_unix=" << group.first_capture_unix;
    if (group.previous_capture_unix) rpt << " previous_capture_unix=" << group.previous_capture_unix;
    rpt << "\n";
  }
  if (const auto& close = r.freeze_close; !close.relation.empty()) {
    rpt << "Freeze close request " << close.kind << " relation=" << close.relation;
    if (close.seconds_after_heartbeat) {
      rpt << " seconds_after_heartbeat=" << *close.seconds_after_heartbeat << " threshold_sec=" << close.threshold_sec;
    }
    rpt << "\n";
  }
  if (r.quit_before_freeze.detected) {
    // ADR-0035: a freeze after the game's quit flag, not a freeze in play.
    rpt << (en ? "Classification: SLOW_SHUTDOWN (not a freeze in play; " : "분류: 느린 종료 (플레이 중 프리징 아님; ")
        << r.quit_before_freeze.kind << ")\n";
  }
  if (r.save_load.seen) {
    // ADR-0025: the save the newest load started with.
    const auto& save = r.save_load;
    rpt << (en ? "Save: " : "세이브: ") << WideToUtf8(save.name);
    if (save.in_progress) {
      char seconds[32]{};
      std::snprintf(seconds, sizeof(seconds), "%.1f", save.seconds_loading);
      rpt << (en ? " (loading, " : " (불러오는 중, ") << (save.timed_to_crash ? "" : (en ? "last record " : "마지막 기록 "))
          << seconds << (en ? " s in" : "초째");
      if (save.earlier_crashes > 0) {
        rpt << (en ? "; earlier failed loads " : "; 이전에 불러오다 난 사고 ") << save.earlier_crashes
            << (en ? ", places " : "번, 난 곳 ") << save.crash_places << (en ? "" : "곳");
      }
      if (save.other_save_crashes > 0) {
        rpt << (en ? "; other saves since " : "; 그 뒤 다른 세이브 ") << save.other_save_crashes << (en ? "" : "번");
      }
      if (!save.other_loaded_name.empty()) {
        rpt << (en ? "; another save loaded: " : "; 정상적으로 열린 다른 세이브: ") << WideToUtf8(save.other_loaded_name);
      }
      rpt << ")";
    } else {
      rpt << (en ? " (loaded before the capture)" : " (캡처 전에 불러오기 끝남)");
    }
    rpt << "\n";
  }
  rpt << (en ? "PathRedactionApplied: " : "경로 마스킹 적용: ") << (redactPaths ? "1" : "0") << "\n";
  rpt << (en ? "OnlineSymbolSourceAllowed: " : "온라인 심볼 소스 허용: ") << (r.online_symbol_source_allowed ? "1" : "0") << "\n";
  rpt << (en ? "OnlineSymbolSourceUsed: " : "온라인 심볼 소스 사용: ") << (r.online_symbol_source_used ? "1" : "0") << "\n";
  rpt << (en ? "DbgHelpPath: " : "DbgHelp 경로: ") << WideToUtf8(MaybeRedactPath(r.dbghelp_path, redactPaths)) << "\n";
  rpt << (en ? "DbgHelpVersion: " : "DbgHelp 버전: ") << WideToUtf8(r.dbghelp_version) << "\n";
  rpt << (en ? "DIAAvailable: " : "DIA 사용 가능: ") << (r.msdia_available ? "1" : "0") << "\n";
  rpt << (en ? "DIAPath: " : "DIA 경로: ") << WideToUtf8(MaybeRedactPath(r.msdia_path, redactPaths)) << "\n";
  rpt << (en ? "SymbolCacheReady: " : "심볼 캐시 준비: ") << (r.symbol_cache_ready ? "1" : "0") << "\n";
  rpt << (en ? "SymbolRuntimeDegraded: " : "심볼 런타임 저하: ") << (r.symbol_runtime_degraded ? "1" : "0") << "\n";
}

void WriteIncidentReport(std::ostringstream& rpt, const nlohmann::json& summary, bool en)
{
  if (summary.contains("incident") && summary["incident"].is_object()) {
    const auto& inc = summary["incident"];
    if (inc.contains("incident_id") && inc["incident_id"].is_string()) {
      rpt << "IncidentId: " << inc["incident_id"].get<std::string>() << "\n";
    }
    if (inc.contains("capture_kind") && inc["capture_kind"].is_string()) {
      rpt << "CaptureKind: " << inc["capture_kind"].get<std::string>() << "\n";
    }
    if (inc.contains("capture_profile") && inc["capture_profile"].is_object()) {
      const auto& captureProfile = inc["capture_profile"];
      if (captureProfile.contains("base_mode") && captureProfile["base_mode"].is_string()) {
        rpt << "CaptureProfileBaseMode: "
            << captureProfile["base_mode"].get<std::string>() << "\n";
      }
      if (captureProfile.contains("include_code_segments") && captureProfile["include_code_segments"].is_boolean()) {
        rpt << "CaptureProfileCodeSegments: "
            << (captureProfile["include_code_segments"].get<bool>() ? "1" : "0");
        // ADR-0023: which modules' code ("game_and_stacks", "all", "none").
        if (captureProfile.contains("code_segments_scope") && captureProfile["code_segments_scope"].is_string()) {
          rpt << " (" << captureProfile["code_segments_scope"].get<std::string>() << ")";
        }
        rpt << "\n";
      }
      if (captureProfile.contains("include_process_thread_data") &&
          captureProfile["include_process_thread_data"].is_boolean()) {
        rpt << "CaptureProfileProcessThreadData: "
            << (captureProfile["include_process_thread_data"].get<bool>() ? "1" : "0") << "\n";
      }
      if (captureProfile.contains("include_full_memory_info") &&
          captureProfile["include_full_memory_info"].is_boolean()) {
        rpt << "CaptureProfileFullMemoryInfo: "
            << (captureProfile["include_full_memory_info"].get<bool>() ? "1" : "0") << "\n";
      }
      if (captureProfile.contains("include_module_headers") && captureProfile["include_module_headers"].is_boolean()) {
        rpt << "CaptureProfileModuleHeaders: "
            << (captureProfile["include_module_headers"].get<bool>() ? "1" : "0") << "\n";
      }
      if (captureProfile.contains("include_indirect_memory") && captureProfile["include_indirect_memory"].is_boolean()) {
        rpt << "CaptureProfileIndirectMemory: "
            << (captureProfile["include_indirect_memory"].get<bool>() ? "1" : "0") << "\n";
      }
      if (captureProfile.contains("ignore_inaccessible_memory") &&
          captureProfile["ignore_inaccessible_memory"].is_boolean()) {
        rpt << "CaptureProfileIgnoreInaccessibleMemory: "
            << (captureProfile["ignore_inaccessible_memory"].get<bool>() ? "1" : "0") << "\n";
      }
      if (captureProfile.contains("include_full_memory") && captureProfile["include_full_memory"].is_boolean()) {
        rpt << "CaptureProfileFullMemory: "
            << (captureProfile["include_full_memory"].get<bool>() ? "1" : "0") << "\n";
      }
    }
    if (inc.contains("recapture_evaluation") && inc["recapture_evaluation"].is_object()) {
      const auto& recapture = inc["recapture_evaluation"];
      if (recapture.contains("triggered") && recapture["triggered"].is_boolean()) {
        rpt << "RecaptureTriggered: "
            << (recapture["triggered"].get<bool>() ? "1" : "0") << "\n";
      }
      const auto field = [&](const char* key, const char* label) {
        const auto it = recapture.find(key);
        if (it == recapture.end()) {
          return;
        }
        if (it->is_string() && !it->get_ref<const std::string&>().empty()) {
          rpt << label << it->get_ref<const std::string&>() << "\n";
        } else if (it->is_boolean()) {
          rpt << label << (it->get<bool>() ? "1" : "0") << "\n";
        } else if (it->is_number_unsigned()) {
          rpt << label << it->get<std::uint64_t>() << "\n";
        }
      };
      field("status", "RecaptureStatus: ");
      field("status_reason", "RecaptureStatusReason: ");
      field("policy_matched", "RecapturePolicyMatched: ");
      field("requested", "RecaptureRequested: ");
      field("attempted", "RecaptureAttempted: ");
      field("written", "RecaptureWritten: ");
      field("dump", "RecaptureDump: ");
      field("win32_error", "RecaptureWin32Error: ");
      if (recapture.contains("target_profile") && recapture["target_profile"].is_string()) {
        rpt << "RecaptureTargetProfile: "
            << recapture["target_profile"].get<std::string>() << "\n";
      }
      if (recapture.contains("reasons") && recapture["reasons"].is_array()) {
        std::vector<std::wstring> reasons;
        for (const auto& reason : recapture["reasons"]) {
          if (reason.is_string()) {
            reasons.push_back(Utf8ToWide(reason.get<std::string>()));
          }
        }
        rpt << "RecaptureReasons: "
            << WideToUtf8(JoinList(reasons, reasons.size(), L", ")) << "\n";
      }
      if (recapture.contains("escalation_level") && recapture["escalation_level"].is_number_unsigned()) {
        rpt << "RecaptureEscalationLevel: "
            << recapture["escalation_level"].get<std::uint32_t>() << "\n";
      }
    }
    if (inc.contains("manifest_path") && inc["manifest_path"].is_string()) {
      rpt << (en ? "IncidentManifest: " : "Incident manifest: ") << inc["manifest_path"].get<std::string>() << "\n";
    }
    if (inc.contains("artifacts") && inc["artifacts"].is_object()) {
      const auto& art = inc["artifacts"];
      if (art.contains("etw") && art["etw"].is_string() && !art["etw"].get<std::string>().empty()) {
        rpt << "ETW: " << art["etw"].get<std::string>() << "\n";
      }
    }
  }
}

void WriteInstallContext(std::ostringstream& rpt, const AnalysisResult& r, bool en)
{
  if (!r.crash_bucket_key.empty()) {
    rpt << (en ? "CrashBucketKey: " : "크래시 버킷 키: ") << WideToUtf8(r.crash_bucket_key) << "\n";
    rpt << (en ? "CrashBucketVersion: " : "크래시 버킷 버전: ") << r.crash_bucket_version << "\n";
  }
  if (r.has_plugin_scan) {
    rpt << (en ? "PluginScan: 1" : "플러그인 스캔: 1") << "\n";
  }
  if (!r.skse_log.status.empty()) {
    rpt << (en ? "SkseLog: " : "SKSE 로그: ") << "status=" << r.skse_log.status;
    if (r.skse_log.status == "matched") {
      rpt << " skse=" << r.skse_log.skse_version
          << " checked=" << r.skse_log.checked_count
          << " loaded=" << r.skse_log.loaded_count
          << " not_loaded=" << r.skse_log.issue_count
          << " time_checked=" << (r.skse_log.time_checked ? 1 : 0);
    }
    rpt << "\n";
    for (const auto& issue : r.skse_log.issues) {
      rpt << "  - " << issue.dll_name;
      if (!issue.plugin_name.empty()) {
        rpt << " (" << issue.plugin_name << ")";
      }
      rpt << ": " << issue.status << " [" << issue.error_code << "]\n";
    }
  }
  if (!r.missing_masters.empty()) {
    rpt << (en ? "MissingMasters: " : "누락 마스터: ")
        << WideToUtf8(JoinList(r.missing_masters, 8, L", ")) << "\n";
  }
  if (r.needs_bees && r.is_crash_like) {
    rpt << (en ? "NeedsBEES: 1" : "BEES 필요: 1") << "\n";
  }
  if (!r.plugin_diagnostics.empty()) {
    std::vector<std::wstring> diagIds;
    diagIds.reserve(r.plugin_diagnostics.size());
    for (const auto& d : r.plugin_diagnostics) {
      diagIds.push_back(Utf8ToWide(d.rule_id));
    }
    rpt << (en ? "PluginRules: " : "플러그인 규칙: ")
        << WideToUtf8(JoinList(diagIds, 8, L", ")) << "\n";
  }
  rpt << "\n";
}

void WriteExceptionReport(std::ostringstream& rpt, const AnalysisResult& r, bool en)
{
  // A freeze or a manual capture has no exception: no block of zeros.
  if (r.exc_code != 0u) {
    rpt << "ExceptionCode: 0x" << std::hex << r.exc_code << std::dec << "\n";
    rpt << "ExceptionAddress: 0x" << std::hex << r.exc_addr << std::dec << "\n";
    rpt << "ThreadId: " << r.exc_tid << "\n";
    rpt << "Module+Offset: " << WideToUtf8(r.fault_module_plus_offset) << "\n";
    if (const auto& earlier = r.earlier_exception; earlier.detected && !r.is_filtered_clean_exit) {
      // ADR-0039: the exception the thread was handling when this one happened.
      const auto address = internal::HexLower(earlier.address);
      rpt << (en ? "ExceptionBeingHandled: 0x" : "처리 중이던 예외: 0x") << std::hex << earlier.code << std::dec
          << (en ? " at " : ", ")
          << (earlier.module_plus_offset.empty() ? std::string(address) : WideToUtf8(earlier.module_plus_offset));
      if (earlier.code == 0xC0000005u && earlier.info.size() >= 2u &&
          (earlier.info[0] == 0u || earlier.info[0] == 1u || earlier.info[0] == 8u)) {
        const char* kind = earlier.info[0] == 0u ? (en ? "read" : "읽기")
                         : earlier.info[0] == 1u ? (en ? "write" : "쓰기")
                                                 : (en ? "execute" : "실행");
        const auto accessed = internal::HexLower(earlier.info[1]);
        rpt << " (" << kind << " " << accessed << ")";
      }
      if (!earlier.handler_module_filename.empty()) {
        rpt << (en ? ", handler: " : ", 처리기: ") << WideToUtf8(earlier.handler_module_filename);
      }
      rpt << "\n";
    }
  }
  if (const auto instruction = FaultInstructionReportText(r.fault_instruction); !instruction.empty()) {
    // ADR-0019: the faulting instruction as decoded from the dump.
    rpt << (en ? "FaultInstruction: " : "예외 명령어: ") << instruction;
    if (!r.fault_instruction.call_site.empty()) {
      rpt << (en ? " (call at " : " (호출 위치 ") << WideToUtf8(r.fault_instruction.call_site) << ")";
    }
    if (!r.fault_instruction.base_value_form.empty()) {
      // ADR-0033
      rpt << (en ? " (" + r.fault_instruction.base_register + " holds the FormID of "
                 : " (" + r.fault_instruction.base_register + " 값은 이 폼의 FormID: ")
          << WideToUtf8(r.fault_instruction.base_value_form) << ")";
    }
    if (!r.fault_instruction.overwritten_text.empty()) {
      // ADR-0034
      rpt << " (" << r.fault_instruction.overwritten_text_register << (en ? " holds the text \"" : " 값은 글자 \"")
          << r.fault_instruction.overwritten_text << "\")";
    }
    rpt << "\n";
  }
  if (!r.inferred_mod_name.empty()) {
    const char* label = r.process_exit.detected
      ? (en ? "Cleanup fault mod: " : "정리 중 오류가 난 모드: ")
      : (r.quick_answer.case_id == "event_caller" || r.quick_answer.case_id == "spell_source" ||
         r.quick_answer.case_id == "papyrus_call")
        ? (en ? "Fault site mod: " : "오류가 난 파일의 모드: ")
        : (en ? "InferredMod: " : "추정 모드: ");
    rpt << label << WideToUtf8(r.inferred_mod_name) << "\n";
  }
}

void WriteCrashLoggerReport(std::ostringstream& rpt, const AnalysisResult& r, bool en, bool redactPaths)
{
  if (!r.crash_logger_log_path.empty()) {
    rpt << (en ? "CrashLoggerLog: " : "Crash Logger 로그: ") << WideToUtf8(MaybeRedactPath(r.crash_logger_log_path, redactPaths)) << "\n";
    rpt << (en ? "CrashLoggerPairing: " : "Crash Logger 쌍짓기: ")
        << "delta_ms=" << r.crash_logger_pairing_time_delta_ms
        << ", kind=" << r.crash_logger_pairing_selected_kind
        << ", candidates=" << r.crash_logger_pairing_eligible_candidate_count
        << ", nearby_competitors=" << r.crash_logger_pairing_nearby_competitor_count
        << ", ambiguous=" << (r.crash_logger_pairing_ambiguous ? 1 : 0)
        << ", location_mismatch=" << (r.crash_logger_location_mismatch ? 1 : 0)
        << ", process_mismatch=" << (r.crash_logger_process_mismatch ? 1 : 0)
        << ", confidence=" << r.crash_logger_pairing_confidence
        << ", later_crash=" << (r.crash_logger_later_crash ? 1 : 0) << "\n";
  }
  if (r.crash_logger_conflicting_reports) {
    rpt << (en ? "Excluded the log because the crash reports in it conflict.\n"
               : "한 로그에 섞인 사고 기록을 구분할 수 없어 제외했습니다.\n");
    return;
  }
  if (r.crash_logger_report_isolated) {
    rpt << (en ? "Only the report matching this process and exception thread was used.\n"
               : "같은 프로세스와 예외 스레드에 해당하는 보고서 한 건만 사용했습니다.\n");
  }
  if (r.crash_logger_process_mismatch) {
    // Keep the pairing diagnostics, but don't present another process's
    // modules, objects or exception as details of this incident.
    rpt << (en ? "Excluded the Crash Logger log because its process ID differs from the dump.\n"
               : "덤프와 프로세스 ID가 달라 Crash Logger 로그를 제외했습니다.\n");
    return;
  }
  if (!r.crash_logger_version.empty()) {
    rpt << (en ? "CrashLoggerVersion: " : "Crash Logger 버전: ") << WideToUtf8(r.crash_logger_version) << "\n";
  }
  if (!r.crash_logger_top_modules.empty()) {
    rpt << (en ? "CrashLoggerTopModules: " : "Crash Logger 상위 모듈: ")
        << WideToUtf8(JoinList(r.crash_logger_top_modules, 6, L", ")) << "\n";
  }
  if (!r.crash_logger_direct_fault_module.empty()) {
    rpt << (en ? "CrashLoggerDirectFaultModule: " : "Crash Logger direct fault 모듈: ")
        << WideToUtf8(r.crash_logger_direct_fault_module) << "\n";
  }
  if (!r.crash_logger_first_actionable_probable_module.empty()) {
    rpt << (en ? "CrashLoggerFirstActionableProbableModule: " : "Crash Logger 첫 actionable probable 모듈: ")
        << WideToUtf8(r.crash_logger_first_actionable_probable_module) << "\n";
  }
  if (!r.crash_logger_probable_streak_module.empty()) {
    rpt << (en ? "CrashLoggerProbableStreakModule: " : "Crash Logger probable streak 모듈: ")
        << WideToUtf8(r.crash_logger_probable_streak_module)
        << " x" << r.crash_logger_probable_streak_length << "\n";
  }
  if (r.crash_logger_frame_signal_strength > 0u) {
    rpt << (en ? "CrashLoggerFrameSignalStrength: " : "Crash Logger frame 신호 강도: ")
        << r.crash_logger_frame_signal_strength << "\n";
  }
  if (!r.crash_logger_cpp_exception_type.empty() ||
      !r.crash_logger_cpp_exception_info.empty() ||
      !r.crash_logger_cpp_exception_throw_location.empty() ||
      !r.crash_logger_cpp_exception_module.empty()) {
    rpt << (en ? "CrashLoggerCppExceptionType: " : "Crash Logger C++ 예외 Type: ") << WideToUtf8(r.crash_logger_cpp_exception_type) << "\n";
    rpt << (en ? "CrashLoggerCppExceptionInfo: " : "Crash Logger C++ 예외 Info: ") << WideToUtf8(r.crash_logger_cpp_exception_info) << "\n";
    rpt << (en ? "CrashLoggerCppExceptionThrowLocation: " : "Crash Logger C++ 예외 Throw Location: ") << WideToUtf8(r.crash_logger_cpp_exception_throw_location) << "\n";
    rpt << (en ? "CrashLoggerCppExceptionModule: " : "Crash Logger C++ 예외 Module: ") << WideToUtf8(r.crash_logger_cpp_exception_module) << "\n";
  }
  if (!r.crash_logger_object_refs.empty()) {
    rpt << (en ? "CrashLoggerObjectRefs: " : "Crash Logger 오브젝트 참조: ");
    bool first = true;
    for (const auto& ref : r.crash_logger_object_refs) {
      if (!first) rpt << ", ";
      rpt << WideToUtf8(ref.esp_name);
      if (!ref.form_id.empty()) {
        rpt << " [" << WideToUtf8(ref.form_id) << "]";
      }
      if (!ref.best_object_type.empty()) {
        rpt << " (" << WideToUtf8(ref.best_object_type) << ")";
      }
      first = false;
    }
    rpt << "\n";
  }
  if (!r.crash_logger_exception_type.empty()) {
    rpt << (en ? "CrashLoggerException: " : "Crash Logger 예외: ") << WideToUtf8(r.crash_logger_exception_type);
    if (!r.crash_logger_exception_location.empty()) {
      rpt << " at " << WideToUtf8(r.crash_logger_exception_location);
    }
    rpt << "\n";
  }
  if (!r.crash_logger_unattributed_objects.empty()) {
    rpt << (en ? "CrashLoggerObjectsWithoutPlugin: " : "Crash Logger 플러그인 없는 오브젝트: ");
    bool first = true;
    for (const auto& object : r.crash_logger_unattributed_objects) {
      rpt << (first ? "" : ", ") << WideToUtf8(object.best_object_type);
      if (!object.object_name.empty()) {
        rpt << " \"" << WideToUtf8(object.object_name) << "\"";
      }
      if (!object.form_id.empty()) {
        rpt << " [" << WideToUtf8(object.form_id) << "]";
      }
      first = false;
    }
    rpt << "\n";
  }
}

void WriteDumpObjectsReport(std::ostringstream& rpt, const AnalysisResult& r, bool en)
{
  if (!r.dump_objects.empty()) {
    // ADR-0010: objects read from the dump itself.
    rpt << (en ? "DumpObjects:\n" : "덤프 오브젝트:\n");
    for (const auto& object : r.dump_objects) {
      rpt << "  " << WideToUtf8(DescribeDumpObject(object)) << "\n";
    }
  }
}

void WriteCaptureContext(std::ostringstream& rpt, const AnalysisResult& r, bool en)
{
  if (const auto next = SelectNextActionIndex(r.recommendations, r.second_fault_note_last);
      next != std::wstring::npos) {
    rpt << "NextAction: "
        << WideToUtf8(StripRecommendationTag(r.recommendations[next])) << "\n";
  }
  rpt << "StateFlags: " << r.state_flags << "\n";
  rpt << "HasBlackbox: " << (r.has_blackbox ? "1" : "0") << "\n";
  rpt << "HasWCT: " << (r.has_wct ? "1" : "0") << "\n";
  if (const auto memory = DescribeSystemMemory(r.memory, en); !memory.empty()) {
    rpt << (en ? "Memory: " : "메모리: ") << WideToUtf8(memory) << "\n";
  }
  if (const auto gpu = DescribeGpuMemory(r.memory, en); !gpu.empty()) {
    rpt << "GPU: " << WideToUtf8(gpu) << "\n";
  }
  if (const auto driver = DescribeGpuDriverLog(r.gpu_driver_log, r.dump_capture_unix, en); !driver.empty()) {
    rpt << (en ? "GPU driver events: " : "그래픽 드라이버 기록: ") << WideToUtf8(driver) << "\n";
  }
  if (r.display_changes) {
    rpt << (en ? "Display settings changes: " : "화면 설정 변경: ")
        << WideToUtf8(DescribeDisplayChanges(*r.display_changes, en)) << "\n";
  }
  if (!r.problematic_modules.empty()) {
    rpt << (en ? "ProblematicModules: " : "문제 모듈: ");
    for (std::size_t i = 0; i < r.problematic_modules.size(); ++i) {
      rpt << (i ? ", " : "") << WideToUtf8(DescribeProblematicModule(r.problematic_modules[i], en));
    }
    rpt << "\n";
  }
  rpt << (en ? "Suspects: " : "후보 개수: ") << r.suspects.size() << "\n";
  if (!r.process_exit.detected) {
    rpt << (en ? "SuspectsFromStackwalk: " : "콜스택 기반 후보: ") << (r.suspects_from_stackwalk ? "1" : "0") << "\n";
  }
}

void WriteFreezeReport(std::ostringstream& rpt, const AnalysisResult& r, bool en)
{
  if (r.freeze_analysis.has_analysis) {
    const auto freezeWct = internal::TryParseWctFreezeSummary(r.wct_json_utf8);
    rpt << "FreezeAnalysis: "
        << r.freeze_analysis.state_id
        << " confidence=" << WideToUtf8(r.freeze_analysis.confidence)
        << " support_quality=" << r.freeze_analysis.support_quality
        << "\n";
    rpt << "  wct capture_passes=" << (freezeWct ? freezeWct->capture_passes : 0u)
        << " cycle_consensus=" << ((freezeWct && freezeWct->cycle_consensus) ? "1" : "0")
        << " repeated_cycle_thread_count=" << (freezeWct ? freezeWct->repeated_cycle_tids.size() : 0u)
        << " consistent_loading_signal=" << ((freezeWct && freezeWct->consistent_loading_signal) ? "1" : "0")
        << " longest_wait_tid_consensus=" << ((freezeWct && freezeWct->longest_wait_tid_consensus) ? "1" : "0")
        << "\n";
    if (r.freeze_analysis.thread_module_consensus.has_consensus) {
      rpt << "  thread_module_consensus module="
          << WideToUtf8(r.freeze_analysis.thread_module_consensus.module_filename)
          << " main_tid=" << r.freeze_analysis.thread_module_consensus.main_thread_id
          << " matching_threads=" << r.freeze_analysis.thread_module_consensus.matching_thread_count
          << " stable_threads=" << r.freeze_analysis.thread_module_consensus.stable_thread_count
          << " os_lock_cycle_proven="
          << (r.freeze_analysis.thread_module_consensus.os_lock_cycle_proven ? "1" : "0")
          << "\n";
    }
    if (!r.main_thread_wait.kind.empty()) {
      const auto& wait = r.main_thread_wait;
      rpt << "  main_thread_wait kind=" << wait.kind;
      if (!wait.engine_wait_detail.empty()) {
        rpt << " detail=" << wait.engine_wait_detail;
      }
      if (!wait.wait_api.empty()) {
        rpt << " api=" << WideToUtf8(wait.wait_api);
      }
      if (!wait.waiting_module.empty()) {
        rpt << " module=" << WideToUtf8(wait.waiting_module);
      }
      if (!wait.path_modules.empty()) {
        rpt << " path=" << WideToUtf8(JoinList(wait.path_modules, wait.path_modules.size(), L","));
      }
      if (wait.blocked_thread_tid != 0u) {
        rpt << " blocked_tid=" << wait.blocked_thread_tid << " blocked_module=" << WideToUtf8(wait.blocked_module)
            << " blocked_state=" << wait.blocked_state << " blocked_top=" << WideToUtf8(wait.blocked_top)
            << " blocked_threads=" << wait.blocked_thread_count;
        if (!wait.blocked_path_modules.empty()) {
          rpt << " blocked_path="
              << WideToUtf8(JoinList(wait.blocked_path_modules, wait.blocked_path_modules.size(), L","));
        }
      }
      rpt << "\n";
    }
    if (r.engine_spin.loop_found) {
      const auto& spin = r.engine_spin;
      rpt << "  engine_spin state=" << (spin.nan_detected ? "engine_spin_nan" : "float_compare_loop")
          << " tid=" << spin.tid << " main_thread=" << (spin.is_main_thread ? "1" : "0")
          << " rip=" << WideToUtf8(EngineSpinLocation(spin)) << " compare=" << spin.compare;
      if (spin.nan_detected) {
        const auto bits = internal::HexLower(spin.nan_bits);
        rpt << " nan_register=" << spin.nan_register << " nan_bits=" << bits;
      }
      char mxcsr[16]{};
      std::snprintf(mxcsr, sizeof(mxcsr), "0x%x", static_cast<unsigned>(spin.mxcsr));
      rpt << " mxcsr=" << mxcsr;
      if (!spin.call_path_modules.empty()) {
        rpt << " call_path=" << WideToUtf8(JoinList(spin.call_path_modules, spin.call_path_modules.size(), L","));
      }
      rpt << "\n";
    }
    for (const auto& cycle : r.wait_cycle.cycles) {
      rpt << "  wait_cycle main_thread=" << WaitCycleMainThreadId(r.wait_cycle.main_thread) << " "
          << WideToUtf8(DescribeWaitCycle(cycle, /*en=*/true)) << "\n";
    }
    if (r.main_thread_lock_owner.tid != 0u) {
      const auto& owner = r.main_thread_lock_owner;
      rpt << "  lock_owner tid=" << owner.tid << " lock=" << owner.lock_type
          << " confirmed=" << (owner.confirmed ? "1" : "0");
      if (!owner.thread_name.empty()) {
        rpt << " name=" << WideToUtf8(owner.thread_name);
      }
      if (!owner.top_module.empty()) {
        rpt << " top_module=" << WideToUtf8(owner.top_module);
      }
      rpt << " blocked_without_wait_object=" << (owner.blocked_without_wait_object ? "1" : "0")
          << " context_switches_stable=" << (owner.context_switches_stable ? "1" : "0")
          << " ip_state=" << (owner.ip_state.empty() ? "unknown" : owner.ip_state) << "\n";
      if (!owner.top_frames.empty()) {
        rpt << "  lock_owner_top=" << WideToUtf8(JoinList(owner.top_frames, owner.top_frames.size(), L" <- ")) << "\n";
      }
      const auto& deadlock = r.crash_logger_thread_dump_deadlock;
      if (deadlock.detected || deadlock.crash_logger_tid != 0u) {
        rpt << "  crash_logger_thread_dump detected=" << (deadlock.detected ? "1" : "0")
            << " crash_logger_tid=" << deadlock.crash_logger_tid
            << " module=" << WideToUtf8(deadlock.crash_logger_module)
            << " truncated=" << (deadlock.thread_dump_truncated ? "1" : "0")
            << " records=" << deadlock.thread_dump_records << "/" << deadlock.thread_dump_total_threads << "\n";
      }
    }
    // ADR-0021: game threads waiting on engine locks, and the deadlock.
    const auto& deadlock = r.engine_lock_deadlock;
    const bool confirmedCycle = deadlock.kind == "confirmed_cycle";
    for (const auto& wait : r.game_lock_waits) {
      if (!IsReportedGameLockWait(wait, r.engine_lock_deadlock)) {
        continue;
      }
      rpt << "  game_lock_wait tid=" << wait.tid << " main_thread=" << (wait.is_main_thread ? "1" : "0")
          << " site=" << WideToUtf8(GameFrameText(GameFrameRef{ wait.wait_module, wait.wait_offset }));
      const auto writeCandidate = [&](const GameLockCandidate& candidate) {
        const auto lock = internal::HexLower(candidate.rva.value_or(candidate.address));
        rpt << " lock=" << WideToUtf8(candidate.location) << ":" << lock << ":" << candidate.kind
            << ":owner=" << candidate.owner_tid << ":count=" << candidate.count
            << (candidate.owner_waiting ? ":owner_waiting" : "");
        if (confirmedCycle || wait.wait_lock.known) {
          rpt << ":" << candidate.evidence;
        }
      };
      for (const auto& candidate : wait.candidates) {
        writeCandidate(candidate);
      }
      for (const auto& candidate : wait.confirmed_candidates) {
        writeCandidate(candidate);
      }
      if (const auto& target = wait.wait_lock; target.known) {
        rpt << " wait_lock=" << target.function << ":" << internal::HexLower(target.address) << ":" << target.state;
      }
      rpt << "\n";
    }
    if (deadlock.detected) {
      rpt << "  engine_lock_deadlock threads="
          << WideToUtf8(JoinThreadIds(EngineLockDeadlockThreads(deadlock)));
      if (confirmedCycle) {
        rpt << " kind=confirmed_cycle bystanders=";
        for (std::size_t i = 0; i < deadlock.bystanders.size(); ++i) {
          rpt << (i == 0 ? "" : ",") << deadlock.bystanders[i].tid;
        }
        rpt << " cycle=" << WideToUtf8(DescribeConfirmedEngineLockCycle(deadlock, /*en=*/true, r.freeze_thread_objects));
      } else if (!deadlock.cycle.empty()) {
        rpt << " cycle=" << WideToUtf8(DescribeEngineLockCycle(deadlock, /*en=*/true));
      }
      if (!deadlock.known_pattern.empty()) {
        rpt << " pattern=" << deadlock.known_pattern;
      }
      rpt << "\n";
    }
    if (confirmedCycle) {
      for (const auto& link : deadlock.cycle) {
        rpt << "  waiter=" << link.tid << " wants=" << link.wants << " lock=" << internal::HexLower(link.lock_address)
            << " owner=" << link.owner_tid << " held_as=" << link.held_as << " evidence=" << link.evidence;
        if (!link.caller.module.empty()) rpt << " caller=" << WideToUtf8(GameFrameText(link.caller));
        if (link.holder_frame) rpt << " holder_frame=" << WideToUtf8(GameLockHolderFrameText(*link.holder_frame));
        const auto object = FindNearbyLockObject(link, r.freeze_thread_objects);
        if (object.ambiguous) rpt << " nearby_object=ambiguous";
        if (!object.type.empty()) {
          rpt << " possible_object=" << WideToUtf8(object.type) << "+" << internal::HexLower(object.offset)
              << " seen_by=" << (object.seen_by_waiter ? (object.seen_by_owner ? "both" : "waiter") : "owner");
        }
        rpt << "\n";
      }
    }
    // ADR-0010 addendum: the objects those threads pointed at (a clue).
    for (const auto& thread : r.freeze_thread_objects) {
      std::string roles;
      for (const auto& role : thread.roles) {
        roles += (roles.empty() ? "" : ",") + role;
      }
      rpt << "  thread_objects tid=" << thread.tid << " roles=" << roles << "\n";
      constexpr std::size_t kReportObjectsPerThread = 5;
      for (std::size_t i = 0; i < thread.objects.size() && i < kReportObjectsPerThread; ++i) {
        rpt << "    " << WideToUtf8(DescribeDumpObject(thread.objects[i])) << "\n";
      }
    }
    {
      const auto& state = r.blackbox_freeze_summary;
      if (!state.open_menus.empty() || state.seconds_since_load_end >= 0.0 || state.pause_gap_seconds > 0.0) {
        // Rounded like the evidence text (DescribeDuration), so both show the same number.
        rpt << "  game_state open_menus=" << WideToUtf8(JoinList(state.open_menus, state.open_menus.size(), L","))
            << " since_load_end_s=" << std::llround(state.seconds_since_load_end)
            << " pause_gap_s=" << std::llround(state.pause_gap_seconds)
            << " pause_gap_ended_s_before=" << std::llround(state.pause_gap_ended_seconds_before) << "\n";
      }
    }
    if (r.modal_dialog_wait.detected) {
      const auto& modal = r.modal_dialog_wait;
      rpt << "  modal_dialog_wait main_tid=" << modal.main_thread_id
          << " window_evidence=" << (modal.window_evidence ? "1" : "0")
          << " stack_evidence=" << (modal.stack_evidence ? "1" : "0")
          << " wait_api=" << WideToUtf8(modal.wait_api)
          << " caller=" << WideToUtf8(modal.caller_module_filename)
          << " caller_kind=" << modal.caller_kind;
      if (!modal.address_library_issue.empty()) {
        rpt << " address_library_issue=" << modal.address_library_issue;
      }
      if (!modal.named_module_filename.empty()) {
        rpt << " dialog_named_module=" << WideToUtf8(modal.named_module_filename)
            << " source=" << modal.named_module_source;
      }
      rpt << "\n";
      if (!modal.dialog_title.empty()) {
        rpt << "  modal_dialog_title=" << WideToUtf8(modal.dialog_title) << "\n";
      }
      if (!modal.dialog_text.empty()) {
        rpt << "  modal_dialog_text=" << WideToUtf8(modal.dialog_text) << "\n";
      }
    }
    rpt << "  blackbox loading_window="
        << (r.freeze_analysis.blackbox_context.loading_window ? "1" : "0")
        << " module churn=" << r.freeze_analysis.blackbox_context.module_churn_score
        << " thread churn=" << r.freeze_analysis.blackbox_context.thread_churn_score
        << "\n";
    if (!r.freeze_analysis.blackbox_context.recent_non_system_modules.empty()) {
      rpt << "  blackbox recent_non_system_modules="
          << WideToUtf8(JoinList(r.freeze_analysis.blackbox_context.recent_non_system_modules, 4, L", "))
          << "\n";
    }
    rpt << "  first_chance recent=" << r.freeze_analysis.first_chance_context.recent_count
        << " loading_window=" << r.freeze_analysis.first_chance_context.loading_window_count
        << " repeated=" << r.freeze_analysis.first_chance_context.repeated_signature_count
        << "\n";
    if (r.freeze_analysis.first_chance_context.repeated_signature_count > 0u) {
      rpt << "  repeated suspicious first-chance exceptions were observed before capture\n";
    }
    if (!r.freeze_analysis.first_chance_context.recent_non_system_modules.empty()) {
      rpt << "  first_chance recent_non_system_modules="
          << WideToUtf8(JoinList(r.freeze_analysis.first_chance_context.recent_non_system_modules, 4, L", "))
          << "\n";
    }
    for (const auto& reason : r.freeze_analysis.primary_reasons) {
      rpt << "  - " << WideToUtf8(reason) << "\n";
    }
    for (const auto& candidate : r.freeze_analysis.related_candidates) {
      rpt << "  * " << WideToUtf8(candidate.display_name)
          << " [" << WideToUtf8(candidate.confidence) << "]\n";
    }
  }
}

// Every line of a detail under its item, not only the first.
void WriteEvidenceItem(std::ostringstream& rpt, const EvidenceItem& e)
{
  rpt << "- [" << WideToUtf8(e.confidence) << "] " << WideToUtf8(e.title) << "\n";
  std::wstring details = e.details;
  for (std::size_t at = details.find(L'\n'); at != std::wstring::npos; at = details.find(L'\n', at + 3)) {
    details.replace(at, 1, L"\n  ");
  }
  rpt << "  " << WideToUtf8(details) << "\n";
}

void WriteEvidenceAndCallstack(std::ostringstream& rpt, const AnalysisResult& r, bool en)
{
  if (!r.actionable_candidates.empty()) {
    rpt << (en ? "\nActionable candidates:\n" : "\n행동 우선 후보:\n");
    for (const auto& candidate : r.actionable_candidates) {
      rpt << "  * " << WideToUtf8(candidate.primary_identifier.empty() ? candidate.display_name : candidate.primary_identifier);
      if (!candidate.secondary_label.empty()) {
        rpt << " (" << WideToUtf8(candidate.secondary_label) << ")";
      }
      rpt << " [" << WideToUtf8(candidate.confidence) << "]\n";
    }
  }
  rpt << (en ? "\nEvidence:\n" : "\n근거:\n");
  for (const auto& e : r.evidence) {
    if (!e.setup_note) {
      WriteEvidenceItem(rpt, e);
    }
  }
  // What to do comes before the long lists it refers to.
  rpt << (en ? "\nRecommendations (checklist):\n" : "\n권장 조치(체크리스트):\n");
  for (const auto& s : r.recommendations) {
    rpt << "- " << WideToUtf8(s) << "\n";
  }
  // From frame 0 for a crash (stackwalk_display_frames).
  const auto& shownFrames = r.ShownCallstackFrames();
  if (!shownFrames.empty()) {
    rpt << (en ? "\nCallstack (primary, tid=" : "\n콜스택(대표, tid=") << r.stackwalk_primary_tid << "):\n";
    for (const auto& f : shownFrames) {
      rpt << "  " << WideToUtf8(f) << "\n";
    }
  }
  // ADR-0039: the shown crash stack may end before the dispatcher.
  if (!r.earlier_exception.frames.empty() && !r.is_filtered_clean_exit) {
    rpt << (en ? "\nCallstack of the exception being handled (from where it happened):\n"
               : "\n처리 중이던 예외의 콜스택(그 예외가 난 곳부터):\n");
    for (const auto& f : r.earlier_exception.frames) {
      rpt << "  " << WideToUtf8(f) << "\n";
    }
  }
}

void WriteSuspectsAndResources(std::ostringstream& rpt, const AnalysisResult& r, bool en, bool redactPaths)
{
  if (!r.suspects.empty()) {
    const char* source = r.suspects_from_stackwalk ? "callstack" : "stack scan";
    const bool freezeWithModule = internal::IsFreezeWithModuleCause(r.quick_answer);
    const auto* freezeTop = freezeWithModule
      ? internal::FindStackSuspectForModule(r, r.quick_answer.suspect_file) : nullptr;
    if (internal::IsFreezeWithNonModuleCause(r.quick_answer) ||
        (freezeWithModule && !freezeTop && r.quick_answer.case_id != "main_thread_waiter")) {
      rpt << (en ? "\nModules on the stack (" : "\n스택에서 본 모듈(") << source
          << (en ? ", not cause candidates):\n" : ", 원인 후보 아님):\n");
    } else {
      rpt << (en ? "\nSuspects (" : "\n후보(") << source << "):\n";
    }
    const auto writeSuspect = [&](const SuspectItem& s) {
      auto confidence = s.confidence;
      auto level = s.confidence_level;
      if (&s == freezeTop) {
        level = internal::QuickAnswerConfidenceLevel(r.quick_answer.likelihood);
        confidence = i18n::ConfidenceText(r.language, level);
      } else if (const auto* candidate = FindActionableCandidateForModule(r, s.module_filename);
                 candidate && !candidate->confidence.empty() && candidate->confidence_level != level) {
        level = candidate->confidence_level;
        confidence = candidate->confidence;
      }
      rpt << "- [" << WideToUtf8(confidence) << "] " << WideToUtf8(s.module_filename);
      if (!s.inferred_mod_name.empty()) {
        rpt << " (" << WideToUtf8(s.inferred_mod_name) << ")";
      }
      rpt << " score=" << s.score;
      if (level != s.confidence_level) {
        rpt << (en ? " (callstack alone: " : " (콜스택만 보면 ") << WideToUtf8(s.confidence) << ")";
      }
      rpt << "\n";
      rpt << "  " << WideToUtf8(s.reason) << "\n";
      if (!s.module_path.empty()) {
        rpt << "  path=" << WideToUtf8(MaybeRedactPath(s.module_path, redactPaths)) << "\n";
      }
    };
    const auto freezeTopKey = freezeTop ? InvariantLower(freezeTop->module_filename) : std::wstring{};
    if (freezeTop) {
      writeSuspect(*freezeTop);
    }
    for (const auto& s : r.suspects) {
      if (freezeTopKey.empty() || InvariantLower(s.module_filename) != freezeTopKey) {
        writeSuspect(s);
      }
    }
  }
  if (!r.resources.empty()) {
    rpt << (en ? "\nRecent resources (.nif/.hkx/.tri):\n" : "\n최근 리소스(.nif/.hkx/.tri):\n");
    if (r.mo2_providers_source == "crash_time") {
      rpt << (en ? "  providers: MO2 profile at the time of the crash" : "  providers: 크래시 당시의 MO2 프로필 기준");
      rpt << (r.mo2_profile_name.empty() ? "" : " (" + WideToUtf8(r.mo2_profile_name) + ")") << "\n";
    } else if (r.mo2_providers_source == "analysis_time") {
      rpt << (en
        ? "  providers: candidates from the MO2 installation at analysis time; the crash-time profile or mods may differ"
        : "  providers: 분석 시점의 MO2 설치 기준 후보 (크래시 당시 프로필이나 모드와 다를 수 있음)");
      rpt << (r.mo2_profile_name.empty() ? "" : " (" + WideToUtf8(r.mo2_profile_name) + ")") << "\n";
    }
    // The newest ones; all of them are in the summary JSON.
    constexpr std::size_t kReportResources = 40;
    const std::size_t firstResource = r.resources.size() > kReportResources ? r.resources.size() - kReportResources : 0;
    if (firstResource > 0) {
      rpt << (en ? "  (last " : "  (마지막 ") << kReportResources << (en ? " of " : "개 / 전체 ") << r.resources.size()
          << (en ? "; all of them are in *_SkyrimDiagSummary.json)\n" : "개. 전체 목록은 *_SkyrimDiagSummary.json에 있습니다)\n");
    }
    for (std::size_t ri = firstResource; ri < r.resources.size(); ++ri) {
      const auto& rr = r.resources[ri];
      char time[32]{};
      std::snprintf(time, sizeof(time), "%.0f", rr.t_ms);  // never scientific notation (2.91565e+06)
      rpt << "- t_ms=" << time << " tid=" << rr.tid << " [" << WideToUtf8(rr.kind) << "] "
          << WideToUtf8(MaybeRedactPath(rr.path, redactPaths));
      if (!rr.providers.empty()) {
        std::vector<std::wstring> providers;
        providers.reserve(rr.providers.size());
        for (const auto& provider : rr.providers) {
          providers.push_back(ReadableModName(provider));
        }
        rpt << " providers=" << WideToUtf8(JoinList(providers, 10, L", "));
      }
      for (const auto& p : rr.archive_providers) {
        rpt << (en ? " BSA (analysis time)=" : " BSA (분석 시점)=")
            << WideToUtf8(p.mod) << " (" << WideToUtf8(p.archive) << ")";
      }
      if (rr.is_conflict) {
        rpt << " (conflict)";
      }
      rpt << "\n";
    }
  }
}

void WriteSetupNotesAndEvents(std::ostringstream& rpt, const AnalysisResult& r, bool en)
{
  // About the installation, not this incident: the same on every report.
  if (std::any_of(r.evidence.begin(), r.evidence.end(), [](const EvidenceItem& e) { return e.setup_note; })) {
    rpt << (en ? "\nSetup notes (about the installation; they can repeat on every report):\n"
               : "\n설치 환경 메모(이번 사고보다 설치에 관한 것이라 매번 나올 수 있음):\n");
    for (const auto& e : r.evidence) {
      if (e.setup_note) {
        WriteEvidenceItem(rpt, e);
      }
    }
  }
  if (!r.events.empty()) {
    // The full ring buffer (often over a thousand module loads) is in the
    // *_SkyrimDiagBlackbox.jsonl companion; the report keeps an overview and
    // the most recent events.
    std::vector<std::pair<std::wstring, std::size_t>> countsByType;
    for (const auto& ev : r.events) {
      const auto it = std::find_if(countsByType.begin(), countsByType.end(), [&](const auto& entry) {
        return entry.first == ev.type_name;
      });
      if (it == countsByType.end()) {
        countsByType.emplace_back(ev.type_name, 1u);
      } else {
        ++it->second;
      }
    }
    std::stable_sort(countsByType.begin(), countsByType.end(), [](const auto& a, const auto& b) {
      return a.second > b.second;
    });
    const auto [firstMs, lastMs] = std::minmax_element(r.events.begin(), r.events.end(), [](const auto& a, const auto& b) {
      return a.t_ms < b.t_ms;
    });
    char span[32]{};
    std::snprintf(span, sizeof(span), "%.1f", (lastMs->t_ms - firstMs->t_ms) / 1000.0);
    rpt << (en ? "\nEvents: " : "\n이벤트: ") << r.events.size() << (en ? " over " : "개, ") << span
        << (en ? " s (" : "초 (");
    for (std::size_t i = 0; i < countsByType.size(); ++i) {
      rpt << (i == 0 ? "" : ", ") << WideToUtf8(countsByType[i].first) << " " << countsByType[i].second;
    }
    rpt << ")\n";

    constexpr std::size_t kReportEvents = 60;
    const std::size_t shown = std::min(r.events.size(), kReportEvents);
    rpt << (en ? "\nLast events (most recent last):\n" : "\n최근 이벤트(최신이 마지막):\n");
    if (shown < r.events.size()) {
      rpt << (en ? "  (last " : "  (마지막 ") << shown << (en ? " of " : "개 / 전체 ") << r.events.size()
          << (en ? "; all of them are in *_SkyrimDiagBlackbox.jsonl)\n" : "개. 전체 목록은 *_SkyrimDiagBlackbox.jsonl에 있습니다)\n");
    }
    std::size_t i = r.events.size() - shown;
    while (i < r.events.size()) {
      const auto& ev = r.events[i];
      char time[32]{};
      std::snprintf(time, sizeof(time), "%.1f", ev.t_ms);  // never scientific notation
      // A run of thread or module churn says one thing: one line for it.
      const bool churn = ev.type == static_cast<std::uint16_t>(skydiag::EventType::kThreadCreate) ||
                         ev.type == static_cast<std::uint16_t>(skydiag::EventType::kThreadExit) ||
                         ev.type == static_cast<std::uint16_t>(skydiag::EventType::kModuleLoad);
      std::size_t run = 1;
      while (churn && i + run < r.events.size() && r.events[i + run].type == ev.type) {
        ++run;
      }
      if (run > 1) {
        char last[32]{};
        std::snprintf(last, sizeof(last), "%.1f", r.events[i + run - 1].t_ms);
        rpt << "[" << ev.i << "-" << r.events[i + run - 1].i << "] t_ms=" << time << "-" << last << " "
            << WideToUtf8(ev.type_name) << " x" << run;
        // Which DLLs loaded is worth keeping; thread ids are not.
        if (ev.type == static_cast<std::uint16_t>(skydiag::EventType::kModuleLoad)) {
          std::vector<std::wstring> names;
          for (std::size_t k = i; k < i + run; ++k) {
            names.push_back(r.events[k].detail);
          }
          rpt << ": " << WideToUtf8(JoinList(names, 8, L", "));
        }
        rpt << "\n";
        i += run;
        continue;
      }
      rpt << "[" << ev.i << "] t_ms=" << time << " tid=" << ev.tid << " " << WideToUtf8(ev.type_name);
      if (!ev.detail.empty()) {
        rpt << " | " << WideToUtf8(ev.detail);
      } else {
        rpt << " a=" << ev.a << " b=" << ev.b << " c=" << ev.c << " d=" << ev.d;
      }
      rpt << "\n";
      ++i;
    }
  }

  if (!r.diagnostics.empty()) {
    rpt << (en ? "\nDiagnostics:\n" : "\n진단 로그:\n");
    for (const auto& d : r.diagnostics) {
      rpt << "  " << WideToUtf8(d) << "\n";
    }
  }
}

}  // namespace

std::string BuildReportText(
  const AnalysisResult& r,
  const nlohmann::json& summary,
  bool redactPaths)
{
  const bool en = (r.language == i18n::Language::kEnglish);
  std::ostringstream rpt;
  WriteReportHeader(rpt, r, en, redactPaths);
  if (const auto heartbeat = summary.find("heartbeat"); heartbeat != summary.end() && heartbeat->is_object()) {
    rpt << (en ? "Heartbeat and thread activity" : "하트비트와 스레드 활동") << "\n";
    for (const auto& [key, value] : heartbeat->items()) {
      if (value.is_number() || value.is_boolean()) rpt << "  " << key << "=" << value << "\n";
    }
    if (heartbeat->contains("task_observed") && (*heartbeat)["task_observed"] == false) {
      rpt << (en ? "No heartbeat task was observed before capture.\n"
                 : "캡처 시점까지 하트비트 작업 실행이 확인되지 않았습니다.\n");
    }
    if (heartbeat->contains("main_thread_cpu_ms")) {
      rpt << (en ? "CPU time alone cannot establish whether the game was responding.\n"
                 : "CPU 사용 시간만으로 게임 응답 여부를 판단할 수 없습니다.\n");
    }
  }
  WriteIncidentReport(rpt, summary, en);
  WriteInstallContext(rpt, r, en);
  WriteExceptionReport(rpt, r, en);
  WriteCrashLoggerReport(rpt, r, en, redactPaths);
  WriteDumpObjectsReport(rpt, r, en);
  const auto crashLoggerReadingPath = BuildCrashLoggerReadingPath(r, en);
  if (!crashLoggerReadingPath.empty()) {
    rpt << "CrashLoggerReadingPath: "
        << WideToUtf8(crashLoggerReadingPath) << "\n";
  }
  WriteCaptureContext(rpt, r, en);
  WriteFreezeReport(rpt, r, en);
  WriteEvidenceAndCallstack(rpt, r, en);
  WriteSuspectsAndResources(rpt, r, en, redactPaths);
  WriteSetupNotesAndEvents(rpt, r, en);

  // The path fields are masked above; this also masks the paths quoted in
  // free text (Crash Logger's exception text, an error dialog, the evidence
  // and advice that repeat them), as the summary does.
  return redactPaths ? RedactPathsInText(rpt.str()) : rpt.str();
}

}  // namespace skydiag::dump_tool
