#include "EvidenceBuilderPrivate.h"

#include <algorithm>
#include <unordered_map>

#include "AnalyzerScoringPolicy.h"
#include "CandidateConsensus.h"
#include "CrashLoggerParseCore.h"
#include "MainThreadWait.h"
#include "MinidumpUtil.h"
#include "Utf.h"

namespace skydiag::dump_tool::internal {
namespace {

constexpr std::size_t kMaxObjectRefs = 3;
constexpr std::size_t kMaxActionableStackSignals = 3;
constexpr std::size_t kMaxHistorySignals = 5;
constexpr std::size_t kMaxFirstChanceSignals = 4;

std::uint32_t CrashLoggerWeight(const AnalysisResult::CrashLoggerModReference& ref)
{
  if (ref.relevance_score >= 16u) {
    return 6u;
  }
  if (ref.relevance_score >= 10u) {
    return 5u;
  }
  if (ref.relevance_score >= 6u) {
    return 4u;
  }
  return 3u;
}

std::wstring WideLowerLocal(std::wstring_view value)
{
  std::wstring out;
  out.reserve(value.size());
  for (const wchar_t ch : value) {
    out.push_back(static_cast<wchar_t>(towlower(ch)));
  }
  return out;
}

void PopulateFrameSignalCandidate(const AnalysisResult& r, std::wstring_view module, CandidateSignal* signal)
{
  if (!signal) {
    return;
  }

  const std::wstring moduleLower = WideLowerLocal(module);
  for (const auto& suspect : r.suspects) {
    if (!IsActionableSuspect(suspect)) {
      continue;
    }
    if (WideLowerLocal(suspect.module_filename) != moduleLower) {
      continue;
    }

    signal->candidate_key = CanonicalCandidateKey(
      !suspect.inferred_mod_name.empty() ? suspect.inferred_mod_name : suspect.module_filename);
    signal->display_name = !suspect.inferred_mod_name.empty() ? suspect.inferred_mod_name : suspect.module_filename;
    signal->mod_name = suspect.inferred_mod_name;
    signal->module_filename = suspect.module_filename;
    return;
  }

  signal->candidate_key = CanonicalCandidateKey(module);
  signal->display_name = std::wstring(module);
  signal->module_filename = std::wstring(module);
}

void AddCrashLoggerFrameSignal(
  const AnalysisResult& r,
  std::wstring_view module,
  std::uint32_t weight,
  std::wstring&& detail,
  std::vector<CandidateSignal>* out)
{
  if (!out || module.empty() || weight == 0u) {
    return;
  }

  CandidateSignal signal{};
  signal.family_id = "crash_logger_frame";
  PopulateFrameSignalCandidate(r, module, &signal);
  signal.detail = std::move(detail);
  signal.weight = weight;
  if (!signal.candidate_key.empty()) {
    out->push_back(std::move(signal));
  }
}

void AddCrashLoggerFrameSignals(const AnalysisResult& r, bool en, std::vector<CandidateSignal>* out)
{
  // A log that may belong to another crash (an ambiguous time pairing, or a
  // different exception location) stays in the evidence as a Low clue but
  // raises no candidate (Analyzer.cpp, DowngradeCrashLoggerLogForOtherLocation).
  if (!out || r.crash_logger_pairing_ambiguous) {
    return;
  }

  if (r.crash_logger_direct_fault_eligible && !r.crash_logger_direct_fault_module.empty()) {
    AddCrashLoggerFrameSignal(
      r,
      r.crash_logger_direct_fault_module,
      8u,
      en
        ? (L"CrashLogger direct-fault frame: " + r.crash_logger_direct_fault_module)
        : (L"CrashLogger direct-fault 프레임: " + r.crash_logger_direct_fault_module),
      out);
  }

  if (r.crash_logger_first_actionable_probable_eligible &&
      !r.crash_logger_first_actionable_probable_module.empty() &&
      r.crash_logger_first_actionable_probable_depth <= policy::kMaxActionableFrameDepth) {
    const std::uint32_t firstWeight =
      (r.crash_logger_first_actionable_probable_depth <= 2u) ? 6u
      : (r.crash_logger_first_actionable_probable_depth <= 5u) ? 4u
                                                               : 2u;
    AddCrashLoggerFrameSignal(
      r,
      r.crash_logger_first_actionable_probable_module,
      firstWeight,
      en
        ? (L"CrashLogger first actionable probable frame: " + r.crash_logger_first_actionable_probable_module)
        : (L"Crash Logger 첫 번째 유력 DLL 프레임: " + r.crash_logger_first_actionable_probable_module),
      out);
  }

  if (r.crash_logger_probable_streak_eligible &&
      r.crash_logger_probable_streak_length >= 2u &&
      !r.crash_logger_probable_streak_module.empty() &&
      r.crash_logger_probable_streak_start_depth <= policy::kMaxActionableFrameDepth) {
    const std::uint32_t streakWeight =
      (r.crash_logger_probable_streak_start_depth <= 2u)
        ? ((r.crash_logger_probable_streak_length >= 3u) ? 6u : 5u)
      : (r.crash_logger_probable_streak_start_depth <= 5u)
        ? ((r.crash_logger_probable_streak_length >= 3u) ? 4u : 3u)
        : 2u;
    AddCrashLoggerFrameSignal(
      r,
      r.crash_logger_probable_streak_module,
      streakWeight,
      en
        ? (L"CrashLogger probable frame streak (" + std::to_wstring(r.crash_logger_probable_streak_length) +
           L"x): " + r.crash_logger_probable_streak_module)
        : (L"CrashLogger probable 프레임 streak (" + std::to_wstring(r.crash_logger_probable_streak_length) +
           L"회): " + r.crash_logger_probable_streak_module),
      out);
  }
}

std::uint32_t HistoryWeight(std::size_t priorCount)
{
  if (priorCount >= 3u) {
    return 3u;
  }
  if (priorCount >= 1u) {
    return 2u;
  }
  return 0u;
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

std::uint32_t FirstChanceWeight(const FirstChanceSummary& summary)
{
  if (summary.repeated_signature_count > 0u) {
    return 3u;
  }
  if (HasDenseFirstChanceLoadingWindow(summary)) {
    return 2u;
  }
  return 0u;
}

void AddCrashLoggerSignals(const AnalysisResult& r, bool en, std::vector<CandidateSignal>* out)
{
  // As for the frames: an ambiguous pairing raises no candidate.
  if (!out || r.crash_logger_pairing_ambiguous) {
    return;
  }

  std::size_t added = 0;
  for (std::size_t i = 0; i < r.crash_logger_object_refs.size() && added < kMaxObjectRefs; ++i) {
    const auto& ref = r.crash_logger_object_refs[i];
    // A cell or worldspace is where the player was; the plugin that defines
    // it (often a large location overhaul) is not a candidate on that alone.
    if (crashlogger_core::IsLocationObjectTypeAscii(WideToUtf8(ref.best_object_type))) {
      continue;
    }
    CandidateSignal signal{};
    signal.family_id = "crash_logger_object_ref";
    signal.candidate_key = CanonicalCandidateKey(ref.esp_name);
    signal.display_name = ref.esp_name;
    signal.plugin_name = ref.esp_name;
    signal.detail = en
      ? (L"CrashLogger object ref: " + ref.esp_name)
      : (L"CrashLogger 오브젝트 참조: " + ref.esp_name);
    signal.weight = CrashLoggerWeight(ref);
    if (!signal.candidate_key.empty()) {
      out->push_back(std::move(signal));
      ++added;
    }
  }
}

void AddStackSignals(const AnalysisResult& r, const EvidenceBuildContext& ctx, std::vector<CandidateSignal>* out)
{
  if (!out) {
    return;
  }

  const bool weakHangPointerScan = r.is_hang_like && !r.suspects_from_stackwalk;
  const std::size_t signalLimit = weakHangPointerScan ? 1u : kMaxActionableStackSignals;
  std::size_t added = 0;
  for (std::size_t i = 0; i < r.suspects.size() && added < signalLimit; ++i) {
    const auto& suspect = r.suspects[i];
    // Hook frameworks are normally excluded because a CTD can merely surface
    // through their hooks. For a hang, however, the top module on the
    // authoritative main-thread scan is the owner of the observed wait path.
    // Keep that one weak clue, while still excluding system/game modules and
    // all secondary pointer-density noise. The SKSE runtime, Crash Logger and
    // MO2's usvfs sit under nearly every stack without owning a wait, so they
    // never take it (a hook framework such as hdtsmp64.dll still can).
    const bool topHangMainThreadOwner =
      weakHangPointerScan && i == 0u &&
      !minidump::IsSystemishModuleAt(suspect.module_filename, suspect.module_path) &&
      !minidump::IsGameExeModule(suspect.module_filename) &&
      !minidump::IsPassiveHookModule(suspect.module_filename);
    if (!IsActionableSuspect(suspect) && !topHangMainThreadOwner) {
      continue;
    }

    CandidateSignal signal{};
    signal.family_id = "actionable_stack";
    signal.candidate_key = CanonicalCandidateKey(!suspect.inferred_mod_name.empty() ? suspect.inferred_mod_name : suspect.module_filename);
    signal.display_name = !suspect.inferred_mod_name.empty() ? suspect.inferred_mod_name : suspect.module_filename;
    signal.mod_name = suspect.inferred_mod_name;
    signal.module_filename = suspect.module_filename;
    signal.detail = ctx.en
      ? (L"Actionable stack candidate: " + signal.display_name)
      : (L"스택 분석 후보: " + signal.display_name);
    // When the main thread's wait caller is known, an outer plugin on that
    // call path gets only the weak stack signal, even if it has several frames.
    const bool outerWaitCaller = ctx.mainThreadWaiter && r.suspects_from_main_thread &&
      std::ranges::any_of(r.main_thread_wait.path_modules, [&](const std::wstring& file) {
        return WideLowerLocal(file) == WideLowerLocal(suspect.module_filename);
      });
    const bool suspectAtLeastMedium = !outerWaitCaller &&
      (suspect.confidence_level == i18n::ConfidenceLevel::kHigh ||
       suspect.confidence_level == i18n::ConfidenceLevel::kMedium);
    const bool deepOuterLoopCallerOnly =
      r.suspects_from_stackwalk &&
      !suspectAtLeastMedium &&
      suspect.first_depth.has_value() &&
      *suspect.first_depth > policy::kMaxActionableFrameDepth;
    signal.weight = deepOuterLoopCallerOnly
      ? 1u
      : policy::ActionableStackSignalWeight(
          r.suspects_from_stackwalk,
          r.symbol_runtime_degraded,
          suspectAtLeastMedium,
          added == 0u);
    if (!signal.candidate_key.empty()) {
      out->push_back(std::move(signal));
      ++added;
    }
  }
}

// ADR-0009 addendum: when the main thread waited in the engine for a game
// thread that was inside a plugin's code, that plugin leads. It is the only
// stack candidate; the main thread's own call path stays out (bystanders).
void AddBlockedGameThreadSignal(const AnalysisResult& r, bool en, std::vector<CandidateSignal>* out)
{
  if (!out || !HasBlockedGameThread(r.main_thread_wait)) {
    return;
  }
  const auto& wait = r.main_thread_wait;
  const std::wstring name = !wait.blocked_mod_name.empty() ? wait.blocked_mod_name : wait.blocked_module;
  CandidateSignal signal{};
  signal.family_id = "actionable_stack";
  signal.candidate_key = CanonicalCandidateKey(name);
  signal.display_name = name;
  signal.mod_name = wait.blocked_mod_name;
  signal.module_filename = wait.blocked_module;
  signal.detail = en
    ? (L"The game thread the main thread waited for was inside " + name)
    : (L"메인 스레드가 기다린 게임 스레드가 " + name + L" 코드 안에 있었음");
  // The blocked thread was found by walking that thread's stack, whether or
  // not the main thread's own walk produced the other suspects (review L7).
  signal.weight = policy::ActionableStackSignalWeight(
    /*fromStackwalk=*/true,
    r.symbol_runtime_degraded,
    /*suspectAtLeastMedium=*/!IsBlockedGameThreadActivelyRunning(wait),
    /*firstVisibleSuspect=*/true);
  if (!signal.candidate_key.empty()) {
    out->push_back(std::move(signal));
  }
}

void AddResourceSignals(const AnalysisResult& r, bool en, std::vector<CandidateSignal>* out)
{
  if (!out) {
    return;
  }
  // Providers looked up in the MO2 installation at analysis time may come
  // from another profile than the one the game ran with (audit F05). The
  // resource evidence still lists them, labelled and Low; they must not
  // raise a candidate's score or add "resource provider" to its support.
  if (r.mo2_providers_source == "analysis_time") {
    return;
  }

  const auto anchorMs = InferCaptureAnchorMs(r);
  if (!anchorMs) {
    return;
  }

  constexpr double kWindowBeforeMs = 1000.0;
  constexpr double kWindowAfterMs = 150.0;
  const auto hits = FindResourcesNearAnchor(r.resources, *anchorMs, kWindowBeforeMs, kWindowAfterMs);
  if (hits.empty()) {
    return;
  }

  struct ProviderRow
  {
    std::wstring provider;
    double bestDistanceMs = 0.0;
    std::uint32_t hitCount = 0;
  };
  std::unordered_map<std::wstring, ProviderRow> byProvider;
  for (const auto* hit : hits) {
    if (!hit) {
      continue;
    }
    const double distanceMs = std::abs(hit->t_ms - *anchorMs);
    for (const auto& provider : hit->providers) {
      if (provider.empty()) {
        continue;
      }
      auto& row = byProvider[provider];
      row.provider = provider;
      row.hitCount += 1u;
      if (row.hitCount == 1u || distanceMs < row.bestDistanceMs) {
        row.bestDistanceMs = distanceMs;
      }
    }
  }

  std::vector<ProviderRow> rows;
  rows.reserve(byProvider.size());
  for (auto& [provider, row] : byProvider) {
    (void)provider;
    rows.push_back(std::move(row));
  }
  std::sort(rows.begin(), rows.end(), [](const ProviderRow& a, const ProviderRow& b) {
    if (a.hitCount != b.hitCount) {
      return a.hitCount > b.hitCount;
    }
    return a.bestDistanceMs < b.bestDistanceMs;
  });

  const std::size_t limit = std::min<std::size_t>(rows.size(), 3);
  for (std::size_t i = 0; i < limit; ++i) {
    const auto& row = rows[i];
    CandidateSignal signal{};
    signal.family_id = "resource_provider";
    signal.candidate_key = CanonicalCandidateKey(row.provider);
    signal.display_name = row.provider;
    signal.mod_name = row.provider;
    signal.detail = en
      ? (L"Near-timestamp resources from " + row.provider)
      : (row.provider + L" 제공 리소스가 사고 직전 감지됨");
    signal.weight = (row.hitCount >= 2u && row.bestDistanceMs <= 150.0) ? 5u
                  : (((row.bestDistanceMs <= 300.0) || row.hitCount >= 2u) ? 4u : 3u);
    if (!signal.candidate_key.empty()) {
      out->push_back(std::move(signal));
    }
  }
}

void AddHangThreadGroupSignal(const AnalysisResult& r, bool en, std::vector<CandidateSignal>* out)
{
  const auto& consensus = r.hang_thread_module_consensus;
  if (!out || !consensus.has_consensus || consensus.module_filename.empty()) {
    return;
  }

  CandidateSignal signal{};
  signal.family_id = "hang_thread_group";
  signal.candidate_key = CanonicalCandidateKey(consensus.module_filename);
  signal.display_name = consensus.module_filename;
  signal.module_filename = consensus.module_filename;
  for (const auto& suspect : r.suspects) {
    if (WideLowerLocal(suspect.module_filename) == WideLowerLocal(consensus.module_filename)) {
      signal.candidate_key = CanonicalCandidateKey(
        !suspect.inferred_mod_name.empty() ? suspect.inferred_mod_name : suspect.module_filename);
      signal.display_name = !suspect.inferred_mod_name.empty() ? suspect.inferred_mod_name : suspect.module_filename;
      signal.mod_name = suspect.inferred_mod_name;
      break;
    }
  }
  signal.detail = en
    ? (L"Main thread and " + std::to_wstring(consensus.matching_thread_count - 1u) +
        L" other stable threads retained the same module near their active stacks")
    : (L"메인 스레드와 다른 " + std::to_wstring(consensus.matching_thread_count - 1u) +
        L"개 정지 스레드의 현재 스택 상단에 동일 모듈이 반복됨");
  signal.weight = 5u;
  if (!signal.candidate_key.empty()) {
    out->push_back(std::move(signal));
  }
}

void AddModalDialogOwnerSignal(const AnalysisResult& r, bool en, std::vector<CandidateSignal>* out)
{
  const auto& modal = r.modal_dialog_wait;
  // SKSE runtime, hook framework, and game EXE owners are explained in the
  // summary instead; promoting a module further down the stack would repeat
  // the bystander attribution this signal exists to prevent.
  if (!out || !modal.detected || modal.caller_kind != "plugin" || modal.caller_module_filename.empty()) {
    return;
  }

  CandidateSignal signal{};
  signal.family_id = "modal_dialog_owner";
  signal.display_name = !modal.caller_inferred_mod_name.empty() ? modal.caller_inferred_mod_name : modal.caller_module_filename;
  signal.candidate_key = CanonicalCandidateKey(signal.display_name);
  signal.mod_name = modal.caller_inferred_mod_name;
  signal.module_filename = modal.caller_module_filename;
  signal.detail = en
    ? (L"Directly called " + modal.wait_api + L" on the game main thread")
    : (L"게임 메인 스레드에서 " + modal.wait_api + L"을(를) 직접 호출함");
  signal.weight = 6u;
  if (!signal.candidate_key.empty()) {
    out->push_back(std::move(signal));
  }
}

void AddHookStubOwnerSignal(const AnalysisResult& r, bool en, std::vector<CandidateSignal>* out)
{
  const auto& race = r.hook_stub_race;
  if (!out || !race.detected || race.target_module.empty()) {
    return;
  }

  CandidateSignal signal{};
  signal.family_id = "hook_stub_owner";
  signal.display_name = !race.target_mod_name.empty() ? race.target_mod_name : race.target_module;
  signal.candidate_key = CanonicalCandidateKey(signal.display_name);
  signal.mod_name = race.target_mod_name;
  signal.module_filename = race.target_module;
  signal.detail = en
    ? L"The crash ran this plugin's hook stub before it was completely written"
    : L"크래시가 다 써지기 전의 이 플러그인 후킹 점프 코드를 실행함";
  signal.weight = 8u;
  if (!signal.candidate_key.empty()) {
    out->push_back(std::move(signal));
  }
}

// ADR-0024: the helper's record names whose hook the freed code was. Exact (a
// recorded stub started at the address) outweighs a page's stubs mostly
// going to the module (CandidateConsensus: Medium / Low).
void AddFreedHookOwnerSignal(const AnalysisResult& r, bool en, std::vector<CandidateSignal>* out)
{
  const auto& freed = r.freed_hook;
  if (!out || !freed.detected || freed.owner_module.empty()) {
    return;
  }

  CandidateSignal signal{};
  signal.family_id = "freed_hook_owner";
  signal.display_name = !freed.owner_mod_name.empty() ? freed.owner_mod_name : freed.owner_module;
  signal.candidate_key = CanonicalCandidateKey(signal.display_name);
  signal.mod_name = freed.owner_mod_name;
  signal.module_filename = freed.owner_module;
  signal.detail = freed.exact
    ? (en ? L"The crash jumped into this plugin's hook code after it was freed (recorded while the game ran)"
          : L"해제된 이 플러그인의 후킹 코드로 크래시가 이동함(게임 중 기록)")
    : (en ? L"The freed memory the crash jumped into held hook jumps into this plugin (recorded while the game ran)"
          : L"크래시가 이동한 해제된 메모리에 이 플러그인으로 가는 후킹 점프 코드가 있었음(게임 중 기록)");
  signal.weight = freed.exact ? 6u : 3u;
  if (!signal.candidate_key.empty()) {
    out->push_back(std::move(signal));
  }
}

void AddHistorySignals(const AnalysisResult& r, bool en, std::vector<CandidateSignal>* out)
{
  if (!out) {
    return;
  }

  std::size_t added = 0;
  for (const auto& repeat : r.bucket_candidate_repeats) {
    if (added >= kMaxHistorySignals) {
      break;
    }

    const auto weight = HistoryWeight(repeat.prior_count);
    if (weight == 0u || repeat.candidate_key.empty()) {
      continue;
    }

    CandidateSignal signal{};
    signal.family_id = "history_repeat";
    signal.candidate_key = Utf8ToWide(repeat.candidate_key);
    signal.display_name = signal.candidate_key;
    signal.detail = en
      ? (L"Repeated in the same crash bucket (" + std::to_wstring(repeat.prior_count + 1u) + L" incidents total)")
      : (L"같은 크래시 버킷에서 반복됨 (" + std::to_wstring(repeat.prior_count + 1u) + L"건)");
    signal.weight = weight;
    out->push_back(std::move(signal));
    ++added;
  }
}

void AddFirstChanceSignalForCandidate(
  std::wstring_view candidateKey,
  std::wstring_view displayName,
  std::wstring_view pluginName,
  std::wstring_view modName,
  std::wstring_view moduleFilename,
  std::uint32_t weight,
  const std::wstring& detail,
  std::unordered_map<std::wstring, CandidateSignal>* byKey)
{
  if (!byKey || candidateKey.empty() || weight == 0u) {
    return;
  }

  CandidateSignal signal{};
  signal.family_id = "first_chance_context";
  signal.candidate_key = std::wstring(candidateKey);
  signal.display_name = std::wstring(displayName);
  signal.plugin_name = std::wstring(pluginName);
  signal.mod_name = std::wstring(modName);
  signal.module_filename = std::wstring(moduleFilename);
  signal.detail = detail;
  signal.weight = weight;

  auto [it, inserted] = byKey->emplace(signal.candidate_key, signal);
  if (!inserted && weight > it->second.weight) {
    it->second = std::move(signal);
  }
}

void AddFirstChanceSignals(
  const AnalysisResult& r,
  bool en,
  const EvidenceBuildContext& ctx,
  std::vector<CandidateSignal>* out)
{
  if (!out) {
    return;
  }
  if (!(ctx.isGameExe || ctx.isSystem) || !ctx.isCrashLike || ctx.isHangLike || ctx.isSnapshotLike) {
    return;
  }
  if (!HasScorableFirstChanceContext(r.first_chance_summary)) {
    return;
  }

  const auto weight = FirstChanceWeight(r.first_chance_summary);
  if (weight == 0u) {
    return;
  }

  std::unordered_map<std::wstring, CandidateSignal> byKey;
  byKey.reserve(kMaxFirstChanceSignals);
  for (const auto& moduleName : r.first_chance_summary.recent_non_system_modules) {
    if (byKey.size() >= kMaxFirstChanceSignals) {
      break;
    }

    const auto moduleKey = CanonicalCandidateKey(moduleName);
    if (moduleKey.empty()) {
      continue;
    }

    const std::wstring detail = en
      ? (L"Repeated suspicious first-chance context matched " + moduleName)
      : (L"반복 suspicious first-chance 문맥이 " + moduleName + L" 과(와) 연결됨");

    AddFirstChanceSignalForCandidate(
      moduleKey,
      moduleName,
      L"",
      L"",
      moduleName,
      weight,
      detail,
      &byKey);

    for (const auto& ref : r.crash_logger_object_refs) {
      if (CanonicalCandidateKey(ref.esp_name) != moduleKey) {
        continue;
      }
      AddFirstChanceSignalForCandidate(
        CanonicalCandidateKey(ref.esp_name),
        ref.esp_name,
        ref.esp_name,
        L"",
        moduleName,
        weight,
        detail,
        &byKey);
    }

    for (const auto& suspect : r.suspects) {
      if (!IsActionableSuspect(suspect)) {
        continue;
      }
      const auto suspectModuleKey = CanonicalCandidateKey(suspect.module_filename);
      const auto suspectModKey = CanonicalCandidateKey(suspect.inferred_mod_name);
      if (suspectModuleKey != moduleKey && suspectModKey != moduleKey) {
        continue;
      }
      const auto candidateKey = CanonicalCandidateKey(
        !suspect.inferred_mod_name.empty() ? suspect.inferred_mod_name : suspect.module_filename);
      AddFirstChanceSignalForCandidate(
        candidateKey,
        !suspect.inferred_mod_name.empty() ? suspect.inferred_mod_name : suspect.module_filename,
        L"",
        suspect.inferred_mod_name,
        suspect.module_filename,
        weight,
        detail,
        &byKey);
    }
  }

  std::vector<CandidateSignal> ranked;
  ranked.reserve(byKey.size());
  for (auto& [_, signal] : byKey) {
    ranked.push_back(std::move(signal));
  }
  std::sort(ranked.begin(), ranked.end(), [](const CandidateSignal& lhs, const CandidateSignal& rhs) {
    if (lhs.weight != rhs.weight) {
      return lhs.weight > rhs.weight;
    }
    return lhs.display_name < rhs.display_name;
  });

  const auto limit = std::min<std::size_t>(ranked.size(), kMaxFirstChanceSignals);
  for (std::size_t i = 0; i < limit; ++i) {
    out->push_back(std::move(ranked[i]));
  }
}

}  // namespace

void BuildActionableCandidates(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx)
{
  r.actionable_candidates.clear();

  if (ctx.isSnapshotLike) {
    return;
  }

  const bool en = (lang == i18n::Language::kEnglish);
  std::vector<CandidateSignal> signals;
  signals.reserve(16);
  if (r.modal_dialog_wait.detected) {
    // Execution-location families (frames, stack density, thread groups,
    // nearby resources) all describe bystanders of the dialog wait.
    AddModalDialogOwnerSignal(r, en, &signals);
    AddHistorySignals(r, en, &signals);
    r.actionable_candidates = BuildCandidateConsensus(signals, lang);
    SortActionableCandidates(r.actionable_candidates);
    return;
  }
  if (IsLockOwnerFreezeState(r.freeze_analysis.state_id) ||
      (r.crash_logger_thread_dump_deadlock.detected && r.main_thread_lock_owner.tid != 0u) ||
      r.engine_spin.nan_detected || r.engine_lock_deadlock.detected) {
    // The stall is on the lock owner (or Crash Logger's thread dump, an engine
    // loop on a NaN value, or a deadlock on the engine's own locks): frames,
    // stack density, thread groups and
    // nearby resources all describe bystanders, and the viewer would lead
    // with them.
    AddHistorySignals(r, en, &signals);
    r.actionable_candidates = BuildCandidateConsensus(signals, lang);
    SortActionableCandidates(r.actionable_candidates);
    return;
  }
  if (r.hook_stub_race.detected) {
    // ADR-0016: the crash address is a hook stub outside every module, so
    // Crash Logger frames, object refs and the stack scan describe whatever
    // else was on that thread's stack (2026-10-13: SkyrimUpscaler.dll and a
    // music record, while the stub belonged to zzzz_TypeMode.dll).
    AddHookStubOwnerSignal(r, en, &signals);
    AddHistorySignals(r, en, &signals);
    r.actionable_candidates = BuildCandidateConsensus(signals, lang);
    SortActionableCandidates(r.actionable_candidates);
    return;
  }
  if (FaultJumpedIntoFreedCode(r)) {
    // The same for a jump into freed code (FaultJumpedIntoFreedCode): the
    // frames and the stack scan start at the caller, which only used the
    // address; whoever freed it is not in the dump, only in the helper's
    // record (ADR-0024). That and repeats remain.
    AddFreedHookOwnerSignal(r, en, &signals);
    AddHistorySignals(r, en, &signals);
    r.actionable_candidates = BuildCandidateConsensus(signals, lang);
    SortActionableCandidates(r.actionable_candidates);
    return;
  }
  if (ctx.mainThreadWaiter) {
    const auto& waiter = *ctx.mainThreadWaiter;
    CandidateSignal signal{};
    signal.family_id = "main_thread_waiter";
    signal.module_filename = waiter.module_filename;
    signal.mod_name = waiter.inferred_mod_name;
    signal.display_name = signal.mod_name.empty() ? signal.module_filename : signal.mod_name;
    // Frame signals for a hook framework use its DLL key. A mod can ship
    // several DLLs, so only this DLL owns the observed wait.
    signal.candidate_key = CanonicalCandidateKey(signal.module_filename);
    signal.detail = DescribePluginWait(r.main_thread_wait, en);
    signal.weight = 4u;
    signals.push_back(std::move(signal));
  }
  AddCrashLoggerFrameSignals(r, en, &signals);
  AddCrashLoggerSignals(r, en, &signals);
  // A main thread waiting in the engine or the graphics driver says nothing
  // about the plugins further down its stack (ADR-0009). Suspects from another
  // thread (a WCT cycle member) still count.
  if (!IsBystanderWait(r.main_thread_wait) || !r.suspects_from_main_thread) {
    AddStackSignals(r, ctx, &signals);
  } else {
    AddBlockedGameThreadSignal(r, en, &signals);
  }
  AddHangThreadGroupSignal(r, en, &signals);
  AddResourceSignals(r, en, &signals);
  AddHistorySignals(r, en, &signals);
  AddFirstChanceSignals(r, en, ctx, &signals);

  r.actionable_candidates = BuildCandidateConsensus(signals, lang);
  // A Crash Logger frame in the fault DLL names the place the exception
  // happened, which the fault (and the stack, when it lands there) already
  // names: it adds nothing, and it must take nothing away either. Such a
  // candidate gets what the consensus gives its own signals without that
  // frame (a strong stack Medium, a weak one Low), or stays a Low reference
  // clue when the frame was all there was. Only its own signals: the other
  // candidates, such as an object ref from the same Crash Logger log, would
  // turn the frame's absence into a split that a run without Crash Logger
  // never shows. Low for every one of them made a crash in a mod's DLL weaker
  // for players who run Crash Logger (2026-11-15).
  for (auto& candidate : r.actionable_candidates) {
    if (!IsWeakFaultLocationActionableCandidate(r, candidate, ctx)) {
      continue;
    }

    const bool hasStackSupport =
      std::find(candidate.supporting_families.begin(), candidate.supporting_families.end(), "actionable_stack") !=
      candidate.supporting_families.end();
    std::wstring ownKey;
    for (const auto& signal : signals) {
      if (signal.family_id == "crash_logger_frame" &&
          minidump::WideLower(signal.module_filename) == minidump::WideLower(candidate.module_filename)) {
        ownKey = CanonicalCandidateKey(signal.candidate_key);
        break;
      }
    }
    std::vector<CandidateSignal> ownWithoutFrame;
    for (const auto& signal : signals) {
      if (!ownKey.empty() && signal.family_id != "crash_logger_frame" &&
          CanonicalCandidateKey(signal.candidate_key) == ownKey) {
        ownWithoutFrame.push_back(signal);
      }
    }
    const auto alone = BuildCandidateConsensus(ownWithoutFrame, lang);
    const bool aloneRated = !alone.empty() && !alone.front().status_id.empty() &&
      alone.front().confidence_level != i18n::ConfidenceLevel::kUnknown;
    candidate.status_id = aloneRated ? alone.front().status_id : std::string("reference_clue");
    candidate.confidence_level = aloneRated ? alone.front().confidence_level : i18n::ConfidenceLevel::kLow;
    candidate.confidence = i18n::ConfidenceText(lang, candidate.confidence_level);
    candidate.cross_validated = false;
    candidate.explanation = en
      ? (hasStackSupport
          ? L"Crash Logger frame and the same-dump stack both land in this DLL, but this is still only the current fault location."
          : L"Crash Logger frame support for this DLL is still limited to the current fault location.")
      : (hasStackSupport
          ? L"Crash Logger 프레임과 같은 덤프의 스택이 모두 이 DLL에 걸리지만, 여전히 현재 fault location 단서에 머뭅니다."
          : L"이 DLL에 대한 Crash Logger 프레임 근거는 여전히 현재 fault location 단서에 머뭅니다.");
  }
  SortActionableCandidates(r.actionable_candidates);
}

}  // namespace skydiag::dump_tool::internal
