#include "EvidenceBuilderEvidencePipeline.h"

#include "DisplayChanges.h"
#include "GpuDriverLog.h"
#include "MainThreadWait.h"
#include "MemorySnapshot.h"
#include "ProblematicModules.h"
#include "Utf.h"

#include <algorithm>
#include <cwchar>
#include <vector>

namespace skydiag::dump_tool::internal {

namespace {

std::vector<std::wstring> CollectCaptureProfileCapabilities(const AnalysisResult& r)
{
  std::vector<std::wstring> parts;
  if (r.incident_capture_profile_code_segments) {
    parts.push_back(L"code_segments=1");
  }
  if (r.incident_capture_profile_process_thread_data) {
    parts.push_back(L"process_thread_data=1");
  }
  if (r.incident_capture_profile_full_memory_info) {
    parts.push_back(L"full_memory_info=1");
  }
  if (r.incident_capture_profile_module_headers) {
    parts.push_back(L"module_headers=1");
  }
  if (r.incident_capture_profile_indirect_memory) {
    parts.push_back(L"indirect_memory=1");
  }
  if (r.incident_capture_profile_ignore_inaccessible_memory) {
    parts.push_back(L"ignore_inaccessible_memory=1");
  }
  parts.push_back(L"full_memory=" + std::wstring(r.incident_capture_profile_full_memory ? L"1" : L"0"));
  return parts;
}

}  // namespace

std::wstring DescribeCaptureProfileEvidence(const AnalysisResult& r, bool en)
{
  if (!r.incident_capture_profile_present) {
    return {};
  }

  const std::wstring captureKind = WidenBytes(r.incident_capture_kind);
  const std::wstring baseMode = WidenBytes(r.incident_capture_profile_base_mode);
  const auto capabilityParts = CollectCaptureProfileCapabilities(r);
  const std::wstring capabilitySummary = JoinList(capabilityParts, capabilityParts.size(), L", ");
  if (r.incident_capture_kind == "crash_recapture") {
    return en
      ? (L"Dump was collected by the crash_recapture profile (base_mode=" + baseMode +
          L", " + capabilitySummary +
          L") after earlier analysis weakness or repeated bucket activity.")
      : (L"이 덤프는 crash_recapture 프로필로 다시 수집되었습니다 (base_mode=" + baseMode +
          L", " + capabilitySummary +
          L"). 앞선 분석 약점 또는 반복 버킷 때문에 재수집된 것입니다.");
  }

  return en
    ? (L"Dump used capture profile " + captureKind + L" (base_mode=" + baseMode +
        L", " + capabilitySummary + L").")
    : (L"이 덤프는 " + captureKind + L" 캡처 프로필로 수집되었습니다 (base_mode=" + baseMode +
        L", " + capabilitySummary + L").");
}

std::wstring DescribeRecaptureReason(std::string_view reasonId, bool en)
{
  if (reasonId == "unknown_fault_module") {
    return en ? L"unknown fault module" : L"fault module 미확정";
  }
  if (reasonId == "candidate_conflict") {
    return en ? L"candidate conflict" : L"후보 충돌";
  }
  if (reasonId == "reference_clue_only") {
    return en ? L"reference clue only" : L"참조 단서 단독";
  }
  if (reasonId == "stackwalk_degraded") {
    return en ? L"stackwalk degraded" : L"stackwalk 저하";
  }
  if (reasonId == "symbol_runtime_degraded") {
    return en ? L"symbol runtime degraded" : L"심볼 런타임 저하";
  }
  if (reasonId == "first_chance_candidate_weak") {
    return en ? L"first-chance candidate weak" : L"first-chance 후보 약함";
  }
  if (reasonId == "freeze_ambiguous") {
    return en ? L"freeze ambiguous" : L"프리징 해석 애매";
  }
  if (reasonId == "freeze_snapshot_fallback") {
    return en ? L"freeze snapshot fallback" : L"프리징 snapshot fallback";
  }
  if (reasonId == "freeze_candidate_weak") {
    return en ? L"freeze candidate weak" : L"프리징 후보 약함";
  }
  return WidenBytes(reasonId);
}

std::wstring DescribeRecaptureEvaluationEvidence(const AnalysisResult& r, bool en)
{
  std::vector<std::wstring> parts;
  parts.push_back(L"target_profile=" + WidenBytes(r.incident_recapture_target_profile));
  parts.push_back(L"escalation_level=" +
                  std::to_wstring(r.incident_recapture_escalation_level));
  if (!r.incident_recapture_reasons.empty()) {
    std::vector<std::wstring> reasonLabels;
    reasonLabels.reserve(r.incident_recapture_reasons.size());
    for (const auto& reason : r.incident_recapture_reasons) {
      reasonLabels.push_back(DescribeRecaptureReason(reason, en));
    }
    parts.push_back(L"reasons=" + JoinList(reasonLabels, reasonLabels.size(), L", "));
  }
  return JoinList(parts, parts.size(), L" | ");
}

std::wstring DescribeSymbolRuntimeEvidence(const AnalysisResult& r, bool en)
{
  std::vector<std::wstring> parts;
  if (r.dbghelp_path.empty()) {
    parts.push_back(en ? L"dbghelp.dll runtime unresolved" : L"dbghelp.dll 런타임 경로 미확인");
  } else if (r.dbghelp_version.empty()) {
    parts.push_back(en ? L"dbghelp.dll version unreadable" : L"dbghelp.dll 버전 미확인");
  } else {
    parts.push_back(L"dbghelp " + r.dbghelp_version);
  }

  if (!r.msdia_available) {
    parts.push_back(en ? L"msdia140.dll missing" : L"msdia140.dll 누락");
  }
  if (!r.symbol_cache_ready && !r.symbol_cache_path.empty()) {
    parts.push_back(en ? L"symbol cache unavailable" : L"심볼 캐시 준비 실패");
  }
  if (!r.online_symbol_source_allowed) {
    parts.push_back(en ? L"offline symbol policy active" : L"오프라인 심볼 정책 적용");
  }

  return JoinList(parts, parts.size(), L" | ");
}

std::wstring DescribeFreezeSupportQuality(std::string_view supportQuality, bool en)
{
  if (supportQuality == "snapshot_consensus_backed") {
    return en
      ? L"PSS snapshot-backed freeze capture with repeated WCT consensus"
      : L"반복 WCT 합의가 붙은 PSS 스냅샷 기반 프리징 캡처";
  }
  if (supportQuality == "snapshot_backed") {
    return en ? L"PSS snapshot-backed freeze capture" : L"PSS 스냅샷 기반 프리징 캡처";
  }
  if (supportQuality == "snapshot_fallback") {
    return en ? L"PSS snapshot requested but live-process fallback was used" : L"PSS snapshot 요청 후 live-process fallback 사용";
  }
  if (supportQuality == "live_process") {
    return en ? L"live-process capture quality" : L"live-process 캡처 품질";
  }
  return en ? L"unknown capture quality" : L"캡처 품질 정보 없음";
}

bool CandidateHasScorableFirstChanceSupport(const AnalysisResult& r, const ActionableCandidate& candidate)
{
  return CandidateHasFamily(candidate, "first_chance_context") &&
         HasScorableFirstChanceContext(r.first_chance_summary);
}

bool CandidateHasScorableHistorySupport(const AnalysisResult& r, const ActionableCandidate& candidate)
{
  return CandidateHasFamily(candidate, "history_repeat") &&
         (r.history_correlation.count > 1 || !r.bucket_candidate_repeats.empty());
}

bool HasDenseFirstChanceLoadingWindow(const FirstChanceSummary& summary)
{
  return summary.recent_count >= 3u &&
         summary.loading_window_count >= 2u &&
         summary.loading_window_count * 2u >= summary.recent_count;
}

bool HasScorableFirstChanceContext(const FirstChanceSummary& summary)
{
  return summary.has_context &&
         !summary.recent_non_system_modules.empty() &&
         (summary.repeated_signature_count > 0u || HasDenseFirstChanceLoadingWindow(summary));
}

std::wstring DescribeFirstChanceSupport(const FirstChanceSummary& summary, bool en)
{
  std::wstring detail = en
    ? (L"Repeated suspicious first-chance exceptions were observed")
    : (L"반복 suspicious first-chance 예외가 관측되었습니다");
  detail += en
    ? (L" (repeated=" + std::to_wstring(summary.repeated_signature_count) +
        L", loading-window=" + std::to_wstring(summary.loading_window_count) + L")")
    : (L" (반복=" + std::to_wstring(summary.repeated_signature_count) +
        L", 로딩창=" + std::to_wstring(summary.loading_window_count) + L")");
  if (!summary.recent_non_system_modules.empty()) {
    detail += en
      ? (L" | modules: " + JoinList(summary.recent_non_system_modules, 3, L", "))
      : (L" | 모듈: " + JoinList(summary.recent_non_system_modules, 3, L", "));
  }
  return detail;
}

void BuildHistoryEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx)
{
  if (!r.history_stats.empty()) {
    std::wstring details;
    const std::size_t showN = std::min<std::size_t>(r.history_stats.size(), 3);
    for (std::size_t i = 0; i < showN; ++i) {
      const auto& ms = r.history_stats[i];
      if (ms.module_name.empty()) {
        continue;
      }
      if (!details.empty()) {
        details += L"\n";
      }
      // History stores module names as UTF-8 (a Korean DLL name stays readable).
      const std::wstring modW = Utf8ToWide(ms.module_name);
      if (ctx.en) {
        details += modW + L": " + std::to_wstring(ms.total_appearances) + L"/" +
          std::to_wstring(ms.total_crashes) + L" captures, top " + std::to_wstring(ms.as_top_suspect) + L"x";
      } else {
        details += modW + L": " + std::to_wstring(ms.total_crashes) + L"회 중 " +
          std::to_wstring(ms.total_appearances) + L"회 등장, 1위 " + std::to_wstring(ms.as_top_suspect) + L"회";
      }
    }
    if (!details.empty()) {
      EvidenceItem e{};
      e.confidence_level = i18n::ConfidenceLevel::kMedium;
      e.confidence = ConfidenceText(lang, e.confidence_level);
      e.title = ctx.en ? L"Crash history pattern" : L"크래시 이력 패턴";
      e.details = details;
      r.evidence.push_back(std::move(e));
    }
  }

  // Hangs get a distinct episode count once the final wait has been classified.
  if (r.history_correlation.count > 1 && !(r.is_hang_like && !r.crash_bucket_key.empty())) {
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kHigh;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = ctx.en ? L"Repeated crash pattern" : L"반복 크래시 패턴";
    // No fixed buffer: first_seen is read back from crash_history.json.
    const std::wstring count = std::to_wstring(r.history_correlation.count);
    const std::wstring firstSeen = WidenBytes(r.history_correlation.first_seen);
    e.details = ctx.en
      ? (L"Same bucket_key matched " + count + L" times (first: " + firstSeen + L")")
      : (L"동일 패턴이 " + count + L"회 발생 (최초: " + firstSeen + L")");
    r.evidence.push_back(std::move(e));
  }
}

void BuildProblematicModuleEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx)
{
  for (const auto& module : r.problematic_modules) {
    const auto* rule = FindProblematicModuleRule(module.filename);
    if (!rule) {
      continue;
    }
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kMedium;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = ctx.en
      ? (L"A module that makes crash evidence unreliable is loaded: " + std::wstring(rule->name))
      : (L"크래시 근거를 믿기 어렵게 만드는 모듈이 로드됨: " + std::wstring(rule->name));
    e.details = DescribeProblematicModule(module, ctx.en) + L": " +
      std::wstring(ctx.en ? rule->reason_en : rule->reason_ko) + L". " + std::wstring(rule->link);
    r.evidence.push_back(std::move(e));
  }
}

void BuildMemoryEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx)
{
  const auto& memory = r.memory;
  if (!memory.has_system && !memory.has_process && !memory.has_gpu) {
    return;
  }
  const bool en = ctx.en;
  const MemoryPressure pressure = AssessMemoryPressure(memory);

  std::vector<std::wstring> parts;
  if (pressure.commit_high) {
    parts.push_back(en
      ? (L"system commit at " + std::to_wstring(pressure.commit_percent) + L"% of the commit limit")
      : (L"시스템 커밋이 한도의 " + std::to_wstring(pressure.commit_percent) + L"%"));
  }
  if (pressure.vram_high) {
    parts.push_back(en
      ? (L"VRAM at " + std::to_wstring(pressure.vram_percent) + L"% of the game's budget")
      : (L"VRAM이 게임 예산의 " + std::to_wstring(pressure.vram_percent) + L"%"));
  }
  if (const auto system = DescribeSystemMemory(memory, en); !system.empty()) {
    parts.push_back(system);
  }
  if (const auto gpu = DescribeGpuMemory(memory, en); !gpu.empty()) {
    parts.push_back(gpu);
  }

  EvidenceItem e{};
  e.confidence_level = pressure.Any() ? i18n::ConfidenceLevel::kMedium : i18n::ConfidenceLevel::kLow;
  e.confidence = ConfidenceText(lang, e.confidence_level);
  e.title = pressure.Any()
    ? (en ? L"Memory was close to its limit at capture time" : L"캡처 당시 메모리가 한도에 가까웠음")
    : (en ? L"Memory at capture time" : L"캡처 당시 메모리");
  e.details = JoinList(parts, parts.size(), L" | ");
  r.evidence.push_back(std::move(e));
}

// ADR-0042: Windows' display settings changed about when the game froze. Only
// evidence: most such changes are harmless.
void BuildDisplayChangeEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx)
{
  if (!r.display_changes || !ctx.isHangLike || ctx.isCrashLike || ctx.isSlowShutdown) {
    return;
  }
  const auto* change = LastDisplayChangeBeforeResponse(*r.display_changes);
  if (!change || change->bySec < -kDisplayChangeNearFreezeSec) {
    return;
  }

  EvidenceItem item{};
  item.confidence_level = IsGpuWait(r.main_thread_wait) ? i18n::ConfidenceLevel::kMedium : i18n::ConfidenceLevel::kLow;
  item.confidence = ConfidenceText(lang, item.confidence_level);
  item.title = ctx.en ? L"Display settings changed about when the game froze" : L"게임이 멈출 무렵 화면 설정이 바뀜";
  item.details = DescribeDisplayChange(*change, ctx.en) + (ctx.en
    ? L". A remote connection, plugging in a monitor, or switching to or from fullscreen changes them. The timing alone "
      L"does not make it the cause. To check, finish such changes before you start the game and see whether it still freezes."
    : L". 원격 접속, 모니터 연결, 전체 화면 전환이 화면 설정을 바꿉니다. 시각이 겹친다는 것만으로 원인이라고 단정할 수 "
      L"없습니다. 확인하려면 그런 변경을 게임을 켜기 전에 마치고 같은 프리징이 나는지 보세요.");
  r.evidence.push_back(std::move(item));
}

// ADR-0026: what the display drivers logged while the game ran. None is worth
// saying too: a freeze without driver errors is less likely the GPU's.
void BuildGpuDriverEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx)
{
  const auto& log = r.gpu_driver_log;
  if (!log.recorded) {
    return;
  }
  const bool en = ctx.en;
  const bool problems = GpuDriverProblemCount(log) > 0u;
  // "None" says something about a freeze (less likely the GPU's). A crash
  // names its place, so there it would be one more line on every report.
  if (!problems && ctx.isCrashLike) {
    return;
  }
  EvidenceItem e{};
  e.confidence_level = problems ? i18n::ConfidenceLevel::kMedium : i18n::ConfidenceLevel::kLow;
  e.confidence = ConfidenceText(lang, e.confidence_level);
  e.title = problems
    ? (en ? L"The graphics driver logged errors while the game ran" : L"게임 중 그래픽 드라이버 오류가 기록됨")
    : (en ? L"Graphics driver events while the game ran" : L"게임 중 그래픽 드라이버 기록");
  e.details = DescribeGpuDriverLog(log, r.dump_capture_unix, en) + L"." +
    (ctx.gpuDriverErrorNearFreeze ? (L" " + DescribeGpuDriverFreezeProblem(*ctx.gpuDriverErrorNearFreeze, en))
                                  : std::wstring{}) +
    (problems ? (en ? L" Windows System log; happening in the same game does not make it the cause."
                    : L" Windows 시스템 로그 기록이며, 같은 게임 중에 났다는 것만으로 원인이라고 단정할 수는 없습니다.")
              : (en ? L" Windows System log." : L" Windows 시스템 로그 기록입니다."));
  r.evidence.push_back(std::move(e));
}

}  // namespace skydiag::dump_tool::internal
