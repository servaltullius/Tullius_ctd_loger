#include "EvidenceBuilderEvidencePipeline.h"
#include "SkyrimDiagShared.h"
#include "Utf.h"

#include <cwchar>

namespace skydiag::dump_tool::internal {
namespace {

void AppendDumpCompletenessEvidence(AnalysisResult& r, i18n::Language lang, bool en)
{
  if (!r.dump_missing_exception_thread) {
    return;
  }
  EvidenceItem e{};
  e.confidence_level = i18n::ConfidenceLevel::kMedium;
  e.confidence = ConfidenceText(lang, e.confidence_level);
  e.title = en ? L"The dump does not contain the thread that raised the exception" : L"덤프에 예외를 낸 스레드가 없음";
  const auto count = std::to_wstring(r.dump_thread_count);
  const auto tid = std::to_wstring(r.exc_tid);
  e.details = en
    ? L"The dump lists " + count + L" thread(s). The thread named in the exception record (tid " + tid +
      L") is missing. For that thread's call stack, only the exception location is available."
    : L"덤프의 스레드 목록에 " + count + L"개가 있고, 예외 기록에 적힌 스레드(tid " + tid +
      L")는 없습니다. 그 스레드의 콜스택은 예외 위치만 볼 수 있습니다.";
  if (!r.incident_process_exited_during_dump.has_value()) {
    e.details += en ? L" The game may have exited while the dump was being written, or that thread may have ended before it."
                    : L" 게임이 덤프를 쓰는 도중 끝났거나, 그 스레드가 덤프 전에 끝났을 수 있습니다.";
  } else if (*r.incident_process_exited_during_dump) {
    e.details += en
      ? L" Helper recorded that the game had already exited when the dump write finished (it appears to have exited during the write)."
      : L" 덤프 쓰기가 끝났을 때 게임이 이미 끝나 있었다고 Helper가 기록했습니다(게임이 덤프 도중 끝난 것으로 보입니다).";
  } else {
    e.details += en
      ? L" Helper recorded that the game was still running immediately after the dump write."
      : L" Helper는 덤프 직후 게임이 아직 실행 중이었다고 기록했습니다.";
  }
  if (r.dump_thread_count <= 1u) {
    e.details += en ? L" There is also very little information about other threads."
                    : L" 다른 스레드 정보도 거의 없습니다.";
  }
  r.evidence.push_back(std::move(e));
}

void AppendCrashDiagnosisEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx, bool en)
{
  if (r.earlier_exception.detected && ctx.isCrashLike) {
    // ADR-0039: seen directly on the crashing thread's stack; which of the two
    // modules is at fault is the judgment, hence Medium.
    const auto& earlier = r.earlier_exception;
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kMedium;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en ? L"Crash while handling another exception" : L"다른 예외를 처리하던 중 난 크래시";
    e.details = earlier_exception::DescribeTechnical(earlier, r.exc_code, en);
    if (!earlier.inferred_mod_name.empty()) {
      e.details += (en ? L" | Mod of the exception being handled: " : L" | 처리 중이던 예외가 난 모드: ") +
                   earlier.inferred_mod_name;
    }
    if (!earlier.handler_inferred_mod_name.empty() &&
        _wcsicmp(earlier.handler_module_filename.c_str(), earlier.module_filename.c_str()) != 0) {
      e.details += (en ? L" | Handler's mod: " : L" | 처리기 모드: ") + earlier.handler_inferred_mod_name;
    }
    if (earlier.below_cut) {
      e.details += en
        ? (L" | The call stack of the reported exception is cut before it gets there. Windows had saved the first "
           L"exception's CONTEXT and EXCEPTION_RECORD further down the crashing thread's stack (at " +
           WideHexLower(earlier.context_address) +
           L"), and its own call stack was walked from there. The frames between the cut and that place" +
           (earlier.handler_unseen ? L", the exception handler's among them," : L"") + L" are not visible.")
        : (L" | 보고된 예외의 콜스택은 그 전에 끊깁니다. Windows가 크래시 스레드 스택의 더 아래쪽(" +
           WideHexLower(earlier.context_address) +
           L")에 먼저 난 예외의 CONTEXT와 EXCEPTION_RECORD를 남겨 두었고, 거기서부터 그 예외의 콜스택을 따로 "
           L"풀었습니다. 끊긴 곳과 그 자리 사이의 프레임" + (earlier.handler_unseen ? L"(예외 처리기 포함)" : L"") +
           L"은 보이지 않습니다.");
    } else {
      e.details += en
        ? (L" | Windows saved that exception's CONTEXT and EXCEPTION_RECORD on the crashing thread's stack at frame " +
           std::to_wstring(earlier.dispatcher_depth) +
           L" (KiUserExceptionDispatcher); the frames after it are the call stack of the exception being handled.")
        : (L" | Windows가 그 예외의 CONTEXT와 EXCEPTION_RECORD를 크래시 스레드 스택의 " +
           std::to_wstring(earlier.dispatcher_depth) +
           L"번 프레임(KiUserExceptionDispatcher)에 남겼고, 그 다음 프레임부터가 처리 중이던 예외의 콜스택입니다.");
    }
    r.evidence.push_back(std::move(e));
  }

  if (r.signature_match.has_value()) {
    const auto& sig = *r.signature_match;
    EvidenceItem e{};
    e.confidence_level = sig.confidence_level;
    e.confidence = sig.confidence.empty() ? ConfidenceText(lang, sig.confidence_level) : sig.confidence;
    e.title = ctx.en
      ? ((sig.scope == "root_cause" ? L"Known root-cause pattern: " : L"Known crash mechanism: ") + WidenBytes(sig.id))
      : ((sig.scope == "root_cause" ? L"알려진 근본 원인 패턴: " : L"알려진 크래시 메커니즘: ") + WidenBytes(sig.id));
    e.details = sig.cause;
    r.evidence.push_back(std::move(e));
  }

  if (r.graphics_diag.has_value()) {
    const auto& gd = *r.graphics_diag;
    EvidenceItem e{};
    e.confidence_level = gd.confidence_level;
    e.confidence = gd.confidence.empty() ? ConfidenceText(lang, gd.confidence_level) : gd.confidence;
    e.title = en
      ? (L"Graphics injection crash: " + WidenBytes(gd.rule_id))
      : (L"그래픽 인젝션 크래시: " + WidenBytes(gd.rule_id));
    e.details = gd.cause;
    r.evidence.push_back(std::move(e));
  }

  if (!r.plugin_diagnostics.empty()) {
    for (const auto& pd : r.plugin_diagnostics) {
      EvidenceItem e{};
      e.confidence_level = pd.confidence_level;
      e.confidence = pd.confidence.empty() ? ConfidenceText(lang, pd.confidence_level) : pd.confidence;
      e.title = en
        ? (L"Plugin diagnostics: " + WidenBytes(pd.rule_id))
        : (L"플러그인 진단: " + WidenBytes(pd.rule_id));
      // A slot limit is the load order, not this incident; a missing master or
      // a header the game cannot read may be the cause itself.
      const std::string_view ruleId = pd.rule_id;
      e.setup_note = ruleId.size() > 16 && ruleId.substr(ruleId.size() - 16) == "_SLOT_NEAR_LIMIT";
      e.details = pd.cause;
      // One item for missing masters: the rule's and the list below said the
      // same thing twice, both High.
      if (pd.rule_id == "MISSING_MASTER" && !r.missing_masters.empty()) {
        e.details += (en ? L" | Missing: " : L" | 누락: ") + JoinList(r.missing_masters, 4, L", ");
        if (GameReachedWorld(r)) {
          e.details += en
            ? L" | The game finished loading a save or cell in this session, so it had these masters; the scanned plugin list may be stale."
            : L" | 이번 실행에서 세이브나 셀 로드가 끝났으므로 게임은 이 마스터를 읽었습니다. 스캔한 플러그인 목록이 오래됐을 수 있습니다.";
        }
      }
      r.evidence.push_back(std::move(e));
    }
  }

  if (!r.missing_masters.empty() && !FindMissingMasterDiagnosis(r)) {
    EvidenceItem e{};
    e.confidence_level = GameReachedWorld(r) ? i18n::ConfidenceLevel::kLow : i18n::ConfidenceLevel::kHigh;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en
      ? L"Missing plugin masters detected"
      : L"누락된 마스터 플러그인 감지";
    e.details = JoinList(r.missing_masters, 4, L", ");
    r.evidence.push_back(std::move(e));
  }
}

void AppendSetupAndCaptureEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx, bool en)
{
  // Context only: SKSE refused these DLLs at startup, so they were not running
  // when the incident happened and never become cause candidates.
  if (r.skse_log.status == "matched" && r.skse_log.issue_count > 0) {
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kLow;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    // Only a log written after the game started is known to be this session's;
    // otherwise it merely shares the image base, as an earlier launch can.
    const bool thisSession = r.skse_log.time_checked;
    e.title = en
      ? (L"SKSE did not load " + std::to_wstring(r.skse_log.issue_count) +
          (thisSession ? L" DLL(s) correctly in this session"
                       : L" DLL(s) correctly, per the skse64.log with this session's image base (not confirmed by time)"))
      : ((thisSession ? L"이번 실행에서" : L"이미지 베이스가 같은 skse64.log 기준(이번 실행인지 시각으로 확인 못 함)") +
          std::wstring(L" SKSE가 정상적으로 로드하지 못한 DLL ") + std::to_wstring(r.skse_log.issue_count) + L"개");
    e.details = SummarizeSkseLogIssues(r.skse_log, en, 6, L" | ");
    e.setup_note = true;
    r.evidence.push_back(std::move(e));
  }

  if (r.needs_bees && ctx.isCrashLike) {
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kHigh;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en
      ? L"BEES requirement detected"
      : L"BEES 필요 조건 감지";
    e.details = en
      ? L"Header 1.71 plugin(s) found on pre-1.6.1130 runtime without BEES (BackportedESLSupport.dll) loaded."
      : L"1.71 헤더 플러그인이 있으나 1.6.1130 미만 런타임에서 BEES(BackportedESLSupport.dll)가 로드되지 않았습니다.";
    r.evidence.push_back(std::move(e));
  }

  if (r.incident_capture_profile_present) {
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kMedium;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en
      ? L"Capture profile metadata"
      : L"캡처 프로필 메타데이터";
    e.details = DescribeCaptureProfileEvidence(r, en);
    e.setup_note = true;
    r.evidence.push_back(std::move(e));
  }

  if (r.incident_recapture_evaluation_present && r.incident_recapture_triggered) {
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kMedium;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en ? L"Capture recapture context" : L"재수집 캡처 문맥";
    e.details = DescribeRecaptureEvaluationEvidence(r, en);
    r.evidence.push_back(std::move(e));
  }

  if (r.symbol_runtime_degraded) {
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kMedium;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en
      ? L"Symbol/runtime environment limited stackwalk quality"
      : L"심볼/런타임 환경 때문에 스택워크 품질이 제한됨";
    e.details = DescribeSymbolRuntimeEvidence(r, en);
    r.evidence.push_back(std::move(e));
  }
}

void AppendIncidentStateEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx, bool en)
{
  if (ctx.hasException) {
    if (auto info = TryExplainExceptionInfo(r, en)) {
      EvidenceItem e{};
      e.confidence_level = i18n::ConfidenceLevel::kHigh;
      e.confidence = ConfidenceText(lang, e.confidence_level);
      e.title = en ? L"Exception parameter analysis" : L"예외 파라미터 분석";
      e.details = *info;
      r.evidence.push_back(std::move(e));
    }
    // ADR-0019: what the faulting instruction did, in plain words.
    if (const auto text = DescribeFaultInstruction(r.fault_instruction, r.fault_module_plus_offset, en); !text.empty()) {
      const auto& fi = r.fault_instruction;
      const bool proven = fi.address_matches || fi.access == "execute";
      EvidenceItem e{};
      e.confidence_level = proven ? i18n::ConfidenceLevel::kHigh : i18n::ConfidenceLevel::kMedium;
      e.confidence = ConfidenceText(lang, e.confidence_level);
      e.title = en ? L"What the faulting instruction did (decoded from the dump)" : L"예외를 낸 명령어가 한 일(덤프에서 해독)";
      e.details = text;
      r.evidence.push_back(std::move(e));
    }
  }

  if (ctx.isSnapshotLike) {
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kHigh;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en
      ? L"This dump looks like a state snapshot (not a crash/hang dump)"
      : L"이 덤프는 크래시 덤프가 아니라 '상태 스냅샷'으로 보임";
    e.details = en
      ? (ctx.isManualCapture
          ? L"Likely a manual snapshot. This alone does not prove there is a problem. (For state inspection)"
          : L"Captured without crash/hang signals. Treat it as a snapshot, not a root-cause dump.")
      : (ctx.isManualCapture
          ? L"수동 캡처로 추정됩니다. 이 결과만으로 '문제가 있다'고 단정할 수 없습니다. (상태 확인용)"
          : L"크래시/행 신호 없이 캡처된 덤프입니다. 원인 확정용이 아니라 '상태 확인용'입니다.");
    r.evidence.push_back(std::move(e));
  }

  if (r.freeze_analysis.has_analysis) {
    EvidenceItem e{};
    e.confidence_level = r.freeze_analysis.confidence_level;
    e.confidence = r.freeze_analysis.confidence.empty()
      ? ConfidenceText(lang, r.freeze_analysis.confidence_level)
      : r.freeze_analysis.confidence;
    e.title = en ? L"Freeze analysis" : L"프리징 분석";
    std::wstring details = WidenBytes(r.freeze_analysis.state_id);
    details += L" | " + DescribeFreezeSupportQuality(r.freeze_analysis.support_quality, en);
    if (!r.freeze_analysis.primary_reasons.empty()) {
      details += L" | " + JoinList(r.freeze_analysis.primary_reasons, 3, L" | ");
    }
    if (r.freeze_analysis.blackbox_context.has_context) {
      details += L" | blackbox module churn=" + std::to_wstring(r.freeze_analysis.blackbox_context.module_churn_score) +
        L", thread churn=" + std::to_wstring(r.freeze_analysis.blackbox_context.thread_churn_score);
      if (!r.freeze_analysis.blackbox_context.recent_non_system_modules.empty()) {
        details += en
          ? (L" | recent non-system modules: " + JoinList(r.freeze_analysis.blackbox_context.recent_non_system_modules, 3, L", "))
          : (L" | 최근 비시스템 모듈: " + JoinList(r.freeze_analysis.blackbox_context.recent_non_system_modules, 3, L", "));
      }
    }
    if (r.freeze_analysis.first_chance_context.has_context) {
      details += en
        ? (L" | repeated suspicious first-chance=" + std::to_wstring(r.freeze_analysis.first_chance_context.repeated_signature_count) +
            L", loading-window count=" + std::to_wstring(r.freeze_analysis.first_chance_context.loading_window_count))
        : (L" | 반복 suspicious first-chance=" + std::to_wstring(r.freeze_analysis.first_chance_context.repeated_signature_count) +
            L", loading-window count=" + std::to_wstring(r.freeze_analysis.first_chance_context.loading_window_count));
      if (!r.freeze_analysis.first_chance_context.recent_non_system_modules.empty()) {
        details += en
          ? (L" | first-chance modules: " + JoinList(r.freeze_analysis.first_chance_context.recent_non_system_modules, 3, L", "))
          : (L" | first-chance 모듈: " + JoinList(r.freeze_analysis.first_chance_context.recent_non_system_modules, 3, L", "));
      }
    }
    e.details = std::move(details);
    r.evidence.push_back(std::move(e));
  }

  if (ctx.isCrashLike &&
      !ctx.isHangLike &&
      !ctx.isSnapshotLike &&
      (ctx.isGameExe || ctx.isSystem) &&
      !r.actionable_candidates.empty() &&
      CandidateHasFamily(r.actionable_candidates[0], "first_chance_context") &&
      HasScorableFirstChanceContext(r.first_chance_summary)) {
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kMedium;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en
      ? L"Actionable candidate is supported by repeated suspicious first-chance context"
      : L"행동 우선 후보가 반복 suspicious first-chance 문맥으로 보강됨";
    e.details = DescribeFirstChanceSupport(r.first_chance_summary, en);
    r.evidence.push_back(std::move(e));
  }
}

void AppendLoadingAndSaveEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx, bool en)
{
  if (!r.inferred_mod_name.empty()) {
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kMedium;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en
      ? L"Inferred mod name from MO2 mod path"
      : L"MO2 모드 폴더 경로에서 모드명 추정";
    e.details = en
      ? (L"Detected a \\mods\\<modname>\\ path pattern; inferred '" + r.inferred_mod_name + L"'.")
      : (L"모듈 경로에 \\mods\\<모드명>\\ 패턴이 있어 '" + r.inferred_mod_name + L"' 로 추정했습니다.");
    r.evidence.push_back(std::move(e));
  }

  if ((r.state_flags & skydiag::kState_Loading) != 0u) {
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kMedium;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en
      ? L"Capture appears to have happened during loading"
      : L"캡처 당시 로딩 상태로 추정";
    e.details = en
      ? L"The Loading flag is set in state_flags. (Likely mesh/texture/script init stage)"
      : L"state_flags에 Loading 플래그가 설정되어 있습니다. (메쉬/텍스처/스크립트 초기화 단계일 수 있음)";
    r.evidence.push_back(std::move(e));
  }

  // ADR-0025: the save being loaded, and its earlier failed loads.
  if (const auto& save = r.save_load; save.in_progress) {
    EvidenceItem e{};
    e.confidence_level = ctx.isDamagedSaveSuspected ? i18n::ConfidenceLevel::kMedium : i18n::ConfidenceLevel::kLow;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en ? L"Captured while a save was loading" : L"캡처 당시 세이브를 불러오는 중";
    wchar_t seconds[32]{};
    std::swprintf(seconds, sizeof(seconds) / sizeof(seconds[0]), L"%.1f", save.seconds_loading);
    const std::wstring name = save.name.empty() ? (en ? L"A save" : L"세이브") : save.name;
    // Without a Crash event the newest event is all there is: a stuck game may
    // have stopped writing long before the capture.
    e.details = save.timed_to_crash
      ? (en ? (name + L": crashed " + seconds + L" s after its load started, before the load finished.")
            : (name + L": 불러오기를 시작한 지 " + seconds + L"초 뒤, 불러오기가 끝나기 전에 튕겼습니다."))
      : (en ? (name + L": captured before the load finished; the last record is " + seconds +
                L" s after its load started.")
            : (name + L": 불러오기가 끝나기 전에 캡처됐습니다. 마지막 기록은 불러오기를 시작한 지 " + seconds + L"초 뒤입니다."));
    if (save.earlier_crashes > 0) {
      e.details += en
        ? (L" Earlier failed loads of the same save: " + std::to_wstring(save.earlier_crashes) + L" (in " +
            std::to_wstring(save.crash_places) + L" places with this one).")
        : (L" 같은 세이브를 불러오다 난 이전 사고: " + std::to_wstring(save.earlier_crashes) + L"번(이번까지 난 곳 " +
            std::to_wstring(save.crash_places) + L"곳).");
      if (!save.all_places_known) {
        e.details += en ? L" This counts only the locations recorded in the dumps' history."
                        : L" 위치를 확인한 사고만 장소 수에 포함했습니다.";
      }
    }
    if (save.other_save_crashes > 0) {
      e.details += en
        ? (L" Failed loads of other saves since then: " + std::to_wstring(save.other_save_crashes) + L".")
        : (L" 그 뒤 다른 세이브를 불러오다 난 사고: " + std::to_wstring(save.other_save_crashes) + L"번.");
    }
    if (const auto otherLoaded = OtherSaveLoadedSentence(save, en); !otherLoaded.empty()) {
      e.details += L" " + otherLoaded;
    }
    r.evidence.push_back(std::move(e));
  }
}

}  // namespace

void BuildEvidenceItems(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx)
{
  const bool en = ctx.en;

  if (ctx.isFilteredCleanExit) {
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kHigh;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en
      ? L"Validated clean-exit quarantine"
      : L"검증된 정상 종료 격리";
    e.details = en
      ? (L"The helper's finalized evidence record matches this dump and its exception/blackbox identity "
         L"(state=" + Utf8ToWide(r.clean_exit_dump_state) + L", sidecar=" +
         r.clean_exit_evidence_filename + L").")
      : (L"헬퍼의 최종 증거 레코드가 이 덤프 및 예외/블랙박스 식별값과 정확히 일치합니다"
         L"(상태=" + Utf8ToWide(r.clean_exit_dump_state) + L", 사이드카=" +
         r.clean_exit_evidence_filename + L").");
    r.evidence.push_back(std::move(e));
    AppendDumpCompletenessEvidence(r, lang, en);
    return;
  }

  if (ctx.isForcedClose) {
    const auto& fc = r.forced_close;
    std::wstring request;
    if (fc.kind == "alt_f4") {
      request = en ? L"Alt+F4" : L"Alt+F4 입력";
    } else if (fc.kind == "game_quit") {
      request = en ? L"quitting from the game's menu" : L"게임 메뉴의 종료 선택";
    } else if (fc.kind == "forced_quit") {
      request = en ? L"the game being force-quit (Alt+F4 or similar)" : L"게임 강제 종료(Alt+F4 등)";
    } else if (fc.kind == "close_message") {
      request = en ? L"a request to close the game window (WM_CLOSE)" : L"게임 창 닫기 요청(WM_CLOSE)";
    } else {
      request = en ? L"closing the game window (X button)" : L"게임 창 닫기(X 버튼 등)";
    }
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kHigh;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en ? L"Error during a forced close (not a CTD)" : L"강제 종료 중 오류(CTD 아님)";
    e.details = en
      ? (L"The blackbox recorded " + request + L" " + FormatDecimal(fc.seconds_before_crash, 1) +
         L" s before this error, so it happened while the game was being closed. It is not classified as a CTD and "
         L"is left out of the crash history and bucket statistics; the analysis below is kept for mod authors.")
      : (L"블랙박스에 이 오류 " + FormatDecimal(fc.seconds_before_crash, 1) + L"초 전 " + request +
         L"이 기록돼 있어, 게임을 닫는 과정에서 난 오류입니다. CTD로 분류하지 않고 크래시 이력과 버킷 통계에서 뺍니다. "
         L"아래 분석은 모드 제작자를 위해 그대로 둡니다.");
    r.evidence.push_back(std::move(e));
  }

  if (r.process_exit.detected) {
    EvidenceItem item{};
    item.confidence_level = i18n::ConfidenceLevel::kHigh;
    item.confidence = ConfidenceText(lang, item.confidence_level);
    item.title = en ? L"Error while the game was closing" : L"게임 종료 중 오류";
    item.details = en ? L"The crashing thread's call stack contains a Windows process shutdown function."
                      : L"오류가 난 스레드의 콜스택에 Windows 프로세스 종료 함수가 있습니다.";
    if (!r.fault_module_filename.empty()) {
      item.details += (en ? L" Error during cleanup in " : L" 종료 정리 중 오류가 난 곳은 ") +
        r.fault_module_filename + (en ? L"." : L"입니다.");
    }
    r.evidence.push_back(std::move(item));
    AppendDumpCompletenessEvidence(r, lang, en);
    return;
  }

  if (ctx.isSlowShutdown) {
    // Which quit it was is in the summary sentence's lead (SlowShutdownLead).
    const std::wstring kind = WidenBytes(r.quit_before_freeze.kind);
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kHigh;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en ? L"A freeze after the game was told to quit (not a freeze in play)"
                 : L"게임 종료 뒤의 멈춤(플레이 중 프리징 아님)";
    e.details = en
      ? (L"The blackbox recorded the game's quit flag (" + kind +
         L") before this freeze. The game's main loop ends there, so the game was closing; it is left out of the "
         L"crash history and bucket statistics, and the analysis below shows what was still running.")
      : (L"블랙박스에 이 멈춤 전에 게임의 종료 플래그(" + kind +
         L")가 기록돼 있습니다. 게임의 메인 루프는 거기서 끝나므로 게임이 닫히는 중이었습니다. 크래시 이력과 버킷 "
         L"통계에서 빼고, 아래 분석은 그때 무엇이 돌고 있었는지 보여 줍니다.");
    r.evidence.push_back(std::move(e));
  }

  AppendDumpCompletenessEvidence(r, lang, en);

  AppendCrashDiagnosisEvidence(r, lang, ctx, en);

  AppendSetupAndCaptureEvidence(r, lang, ctx, en);

  AppendIncidentStateEvidence(r, lang, ctx, en);

  BuildCrashLoggerEvidence(r, lang, ctx);
  BuildSuspectEvidence(r, lang, ctx);
  BuildResourceEvidence(r, lang, ctx);
  BuildProblematicModuleEvidence(r, lang, ctx);
  BuildMemoryEvidence(r, lang, ctx);
  BuildGpuDriverEvidence(r, lang, ctx);
  BuildDisplayChangeEvidence(r, lang, ctx);
  BuildHitchAndFreezeEvidence(r, lang, ctx);
  BuildModuleClassificationEvidence(r, lang, ctx);

  AppendLoadingAndSaveEvidence(r, lang, ctx, en);

  BuildWctEvidence(r, lang, ctx);
  BuildHistoryEvidence(r, lang, ctx);
}

}  // namespace skydiag::dump_tool::internal
