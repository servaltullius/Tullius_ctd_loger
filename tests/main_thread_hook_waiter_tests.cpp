// ADR-0009. The wait caller on the game thread can itself be a hook framework.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string_view>

#include <nlohmann/json.hpp>

#include "AnalyzerPipeline.h"
#include "EvidenceBuilder.h"
#include "FreezeCandidateConsensus.h"
#include "MinidumpUtil.h"
#include "NextAction.h"
#include "OutputWriterPipeline.h"
#include "SkyrimDiagShared.h"
#include "Utf.h"

namespace {

using namespace skydiag::dump_tool;

void Require(bool ok, const char* message)
{
  if (!ok) {
    throw std::runtime_error(message);
  }
}

bool Contains(std::wstring_view text, std::wstring_view part)
{
  return text.find(part) != std::wstring_view::npos;
}

// Follow AnalyzeDump's two passes: related_candidates is built from the
// first candidate list, while the report and history use the second one.
void BuildFreezeReport(AnalysisResult& r, i18n::Language lang)
{
  for (auto& suspect : r.suspects) {
    suspect.confidence = i18n::ConfidenceText(lang, suspect.confidence_level);
  }
  BuildEvidenceAndSummary(r, lang);
  FreezeSignalInput input{};
  input.is_hang_like = r.is_hang_like;
  input.is_snapshot_like = r.is_snapshot_like;
  input.loading_context = (r.state_flags & skydiag::kState_Loading) != 0u;
  input.wct = internal::TryParseWctFreezeSummary(r.wct_json_utf8);
  input.main_thread_wait = r.main_thread_wait;
  if (r.main_thread_lock_owner.tid != 0u) {
    input.lock_owner = r.main_thread_lock_owner;
  }
  input.actionable_candidates = r.actionable_candidates;
  r.freeze_analysis = BuildFreezeCandidateConsensus(input, lang);
  BuildEvidenceAndSummary(r, lang);
}

void RequireHistory(AnalysisResult& r, const std::filesystem::path& dir,
                    std::string_view file, i18n::ConfidenceLevel grade)
{
  const auto history = dir / "crash_history.json";
  AppendCrashHistoryEntry(history, r.dump_path, "2026-12-06T03:07:05Z", r);
  std::ifstream in(history, std::ios::binary);
  const auto entries = nlohmann::json::parse(in).at("entries");
  const auto dump = WideToUtf8(std::filesystem::path(r.dump_path).filename().wstring());
  const auto entry = std::find_if(entries.begin(), entries.end(), [&](const nlohmann::json& item) {
    return item.at("dump_file") == dump;
  });
  Require(entry != entries.end() && entry->at("top_suspect").get<std::string>() == file &&
          entry->at("confidence") == WideToUtf8(i18n::ConfidenceText(r.language, grade)),
    "history stores the expected module and grade");
}

void MakeCapture(AnalysisResult& capture, const std::filesystem::path& dir)
{
  capture.dump_path = (dir / "SkyrimDiag_Hang_20261206_120705_832.dmp").wstring();
  capture.suspects_from_stackwalk = true;
  capture.suspects_from_main_thread = true;
  auto& wait = capture.main_thread_wait;
  wait.kind = "plugin_wait";
  wait.wait_class = "sync";
  wait.waiting_module = L"CommunityShaders.dll";
  wait.waiting_mod_name = L"Community Shaders";
  wait.wait_api = L"KERNELBASE.dll!SleepConditionVariableSRW";
  wait.path_modules = { L"SmoothCam.dll", L"FasterShadows.dll", L"BeamWalking.dll" };
  for (const auto* file : { L"CommunityShaders.dll", L"SmoothCam.dll", L"FasterShadows.dll", L"BeamWalking.dll" }) {
    SuspectItem suspect{};
    suspect.module_filename = file;
    suspect.confidence_level = i18n::ConfidenceLevel::kLow;
    capture.suspects.push_back(suspect);
  }
}

void TestMainThreadHookWaiter(const AnalysisResult& capture, const std::filesystem::path& dir)
{
  using i18n::ConfidenceLevel;
  const auto& wait = capture.main_thread_wait;
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = capture;
    BuildFreezeReport(r, lang);
    const auto& answer = r.quick_answer;
    Require(answer.case_id == "main_thread_waiter" && answer.suspect_file == wait.waiting_module &&
            answer.likelihood == "medium" && Contains(answer.headline, wait.waiting_mod_name),
      "the quick answer names the direct wait caller at Medium");
    const auto expectedDoubt = en
      ? L"The game's main thread was waiting in a call made from this mod. The dump alone cannot tell "
        L"whether it was waiting for heavy work the mod started or for another thread."
      : L"게임 메인 스레드가 이 모드의 코드에서 시작된 대기에 머물러 있었습니다. 이 모드가 시작한 무거운 작업을 "
        L"기다렸는지, 다른 스레드를 기다렸는지는 덤프만으로 알 수 없습니다.";
    Require(answer.why_not_certain == expectedDoubt, "the localized doubt describes the wait without asserting its duration");
    Require(Contains(answer.action, en ? L"Check whether Community Shaders repeats" : L"Community Shaders이(가) 반복해서 나오는지 확인하고") &&
            !Contains(answer.action, en ? L"disable it only to test" : L"끄는 것은 시험할 때만"),
      "the localized action explains what the player can try safely");
    const auto next = SelectNextActionIndex(r.recommendations);
    Require(next < r.recommendations.size() && r.recommendations[next] == (en ? L"[Main thread] " : L"[메인 스레드] ") + answer.action,
      "the viewer's next action follows the same framework update advice");
    const auto origin = en ? L"waiting in a call made from Community Shaders (CommunityShaders.dll)"
                           : L"Community Shaders (CommunityShaders.dll)의 코드에서 시작된 대기";
    Require(Contains(r.summary_sentence, origin) &&
            Contains(r.summary_sentence, en ? L"Medium" : L"중간"), "summary identifies the direct caller");
    const auto evidence = std::ranges::find(r.evidence,
      en ? L"Top suspect (callstack-based)" : L"콜스택 기반 유력 후보", &EvidenceItem::title);
    Require(evidence != r.evidence.end() && evidence->confidence_level == ConfidenceLevel::kMedium &&
            evidence->details == L"Community Shaders (CommunityShaders.dll), SmoothCam.dll, FasterShadows.dll",
      "the localized callstack evidence names the waiter first and only once");
    const std::wstring waitReason = en
      ? L"The game's main thread was waiting in a call made from Community Shaders (CommunityShaders.dll)."
      : L"게임 메인 스레드는 Community Shaders (CommunityShaders.dll)의 코드에서 시작된 대기에 머물러 있었습니다.";
    Require(r.freeze_analysis.confidence_level == ConfidenceLevel::kMedium &&
            !r.freeze_analysis.primary_reasons.empty() &&
            r.freeze_analysis.primary_reasons.front() == waitReason + L" (" + wait.wait_api + L")" &&
            !r.freeze_analysis.related_candidates.empty() && r.freeze_analysis.related_candidates.front().display_name == wait.waiting_module,
      "freeze reasons and related candidates lead with the direct wait caller");
    Require(r.actionable_candidates.size() == 4u && r.actionable_candidates.front().module_filename == wait.waiting_module &&
            r.actionable_candidates.front().status_id == "main_thread_waiter" &&
            Contains(r.actionable_candidates.front().explanation, origin) &&
            r.actionable_candidates.front().confidence_level == ConfidenceLevel::kMedium, "the wait caller leads the viewer list");
    for (std::size_t i = 0; i < wait.path_modules.size(); ++i) {
      const auto& caller = r.actionable_candidates[i + 1];
      Require(caller.module_filename == wait.path_modules[i] && caller.status_id == "reference_clue",
        "the Present chain keeps its reference clues in order");
    }
    RequireHistory(r, dir, "CommunityShaders.dll", ConfidenceLevel::kMedium);
  }
  // The wait classifier knows the caller even when the ranked list omits it.
  const auto lang = i18n::Language::kEnglish;
  auto missing = capture;
  missing.suspects.erase(missing.suspects.begin());
  missing.suspects.front().confidence_level = ConfidenceLevel::kHigh;
  BuildFreezeReport(missing, lang);
  Require(missing.quick_answer.suspect_file == wait.waiting_module &&
          missing.actionable_candidates.size() == 4u && missing.actionable_candidates.front().module_filename == wait.waiting_module &&
          missing.actionable_candidates[1].status_id == "reference_clue",
    "the wait DLL still leads when absent from the ranked stack list, even with a highly ranked outer caller");
  const auto evidence = std::ranges::find(missing.evidence, L"Top suspect (callstack-based)", &EvidenceItem::title);
  Require(evidence != missing.evidence.end() && evidence->confidence_level == ConfidenceLevel::kMedium &&
            evidence->confidence == L"Medium" && evidence->details.starts_with(L"Community Shaders (CommunityShaders.dll), "),
    "the callstack evidence leads with the Medium wait candidate even when the ranked stack omits it");
  const auto report = BuildReportText(missing, {}, false);
  Require(report.find("\nSuspects (callstack):\n") != std::string::npos,
    "the report keeps the stack suspect heading when the ranked stack omits the waiter");
}

void TestOrdinaryPluginWaitReason(const AnalysisResult& capture)
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    auto r = capture;
    auto& wait = r.main_thread_wait;
    wait.waiting_module = L"OrdinaryPlugin.dll";
    wait.waiting_mod_name = L"Ordinary Plugin";
    r.suspects.front().module_filename = wait.waiting_module;
    BuildFreezeReport(r, lang);

    const auto expected = lang == i18n::Language::kEnglish
      ? L"The main thread was waiting in " + wait.wait_api + L", called by OrdinaryPlugin.dll"
      : L"메인 스레드가 OrdinaryPlugin.dll이(가) 호출한 " + wait.wait_api + L"에서 대기 중이었음";
    Require(!r.freeze_analysis.primary_reasons.empty() && r.freeze_analysis.primary_reasons.front() == expected,
      "an ordinary plugin wait keeps the original wording in both languages");
  }
}

void TestPathlessWaiterMergesSameNamedStackCopies(const AnalysisResult& capture)
{
  auto r = capture;
  auto secondCopy = r.suspects.front();
  secondCopy.module_filename = L"communityshaders.dll";
  secondCopy.module_path = LR"(C:\Mods\Second\CommunityShaders.dll)";
  secondCopy.inferred_mod_name = L"Second copy";
  r.suspects.insert(r.suspects.begin() + 1, secondCopy);
  BuildFreezeReport(r, i18n::Language::kEnglish);

  const auto evidence = std::ranges::find(r.evidence, L"Top suspect (callstack-based)", &EvidenceItem::title);
  Require(r.quick_answer.case_id == "main_thread_waiter" && evidence != r.evidence.end() &&
          evidence->details == L"Community Shaders (CommunityShaders.dll), SmoothCam.dll, FasterShadows.dll",
    "the pathless wait candidate replaces all stack entries with the same filename");
}

void TestSameStem(const AnalysisResult& capture, const std::filesystem::path& dir)
{
  // The ordinary stack signal is keyed by MO2 mod name; an object reference
  // is keyed by ESP name. Both normalize to the same stem as the wait DLL.
  enum class Peer { SiblingDll, Esp, EspWithHistory };
  for (const auto scenario : { Peer::SiblingDll, Peer::Esp, Peer::EspWithHistory }) {
    const bool esp = scenario != Peer::SiblingDll;
    auto r = capture;
    r.main_thread_wait.waiting_module = L"EngineFixes.dll";
    r.main_thread_wait.waiting_mod_name = L"EngineFixes";
    r.suspects.front().module_filename = L"EngineFixes.dll";
    r.suspects.front().inferred_mod_name = L"EngineFixes";
    if (scenario == Peer::EspWithHistory) {
      // Read the stem-only key saved for this DLL in a previous freeze.
      r.crash_bucket_key = L"freeze:enginefixes";
      auto previous = r;
      previous.dump_path = (dir / "SkyrimDiag_Hang_20261206_120000_000.dmp").wstring();
      BuildFreezeReport(previous, i18n::Language::kEnglish);
      RequireHistory(previous, dir, "EngineFixes.dll", i18n::ConfidenceLevel::kMedium);
      LoadCrashHistoryContext(dir / "crash_history.json", r.dump_path, "2026-12-06T03:08:05Z", r);
    }
    if (esp) {
      AnalysisResult::CrashLoggerModReference reference{};
      reference.esp_name = L"EngineFixes.esp";
      r.crash_logger_object_refs.push_back(reference);
    } else {
      r.suspects[1].module_filename = L"Helper.dll";
      r.suspects[1].inferred_mod_name = L"EngineFixes";
      r.main_thread_wait.path_modules[0] = L"Helper.dll";
    }
    BuildFreezeReport(r, i18n::Language::kEnglish);
    Require(!r.actionable_candidates.empty(), "the colliding stem still produces candidates");
    const auto& lead = r.actionable_candidates.front();
    Require(lead.status_id == "main_thread_waiter" && lead.module_filename == L"EngineFixes.dll" &&
            lead.display_name == lead.module_filename && lead.primary_identifier == lead.module_filename &&
            lead.mod_name == L"EngineFixes" && lead.secondary_label == lead.mod_name &&
            lead.confidence_level == i18n::ConfidenceLevel::kMedium, "the waiter retains its full DLL identity");
    const auto peer = std::ranges::find(r.actionable_candidates, esp ? L"EngineFixes.esp" : L"Helper.dll",
                                        &ActionableCandidate::display_name);
    Require(peer != r.actionable_candidates.end() && peer->status_id == "reference_clue",
      "the same-stem ESP or outer caller remains a separate clue");
    if (scenario == Peer::EspWithHistory) {
      Require(std::ranges::find(lead.supporting_families, "history_repeat") != lead.supporting_families.end() &&
              std::ranges::find(peer->supporting_families, "history_repeat") == peer->supporting_families.end(),
        "only the wait DLL receives the previous dump's repeat for its stem");
    }
    Require(r.quick_answer.suspect_file == lead.module_filename && r.quick_answer.likelihood == "medium" &&
            Contains(r.summary_sentence, L"call made from EngineFixes (EngineFixes.dll)") &&
            !r.freeze_analysis.related_candidates.empty() && r.freeze_analysis.related_candidates.front().display_name == lead.module_filename,
      "the freeze outputs retain the wait DLL across both passes");
    RequireHistory(r, dir, "EngineFixes.dll", i18n::ConfidenceLevel::kMedium);
  }
}

void RequireOuterClue(const AnalysisResult& r)
{
  Require(!r.actionable_candidates.empty() && r.actionable_candidates.front().module_filename == L"SmoothCam.dll" &&
          r.actionable_candidates.front().status_id == "reference_clue", "outer stack clue keeps its original position");
  Require(!r.freeze_analysis.related_candidates.empty() && r.freeze_analysis.related_candidates.front().display_name == L"SmoothCam.dll" &&
          r.freeze_analysis.related_candidates.front().confidence_level == i18n::ConfidenceLevel::kLow,
    "the first pass supplied the same weak outer clue to freeze consensus");
}

void TestExcludedWaits(const AnalysisResult& capture, const std::filesystem::path& dir)
{
  const auto lang = i18n::Language::kEnglish;
  using i18n::ConfidenceLevel;

  for (const auto* file : { L"OrdinaryPlugin.dll", L"skse64_1_6_1170.dll", L"CrashLogger.dll", L"usvfs_x64.dll" }) {
    auto other = capture;
    other.main_thread_wait.waiting_module = file;
    other.main_thread_wait.waiting_mod_name.clear();
    other.suspects.front().module_filename = file;
    const bool ordinary = other.main_thread_wait.waiting_module == L"OrdinaryPlugin.dll";
    BuildFreezeReport(other, lang);
    Require(other.quick_answer.suspect_file == (ordinary ? file : L"SmoothCam.dll") &&
            other.quick_answer.likelihood == "low" && other.actionable_candidates.front().status_id == "reference_clue",
      "ordinary and passive wait callers retain the previous stack ranking");
  }
  auto scan = capture;
  scan.suspects_from_stackwalk = false;
  BuildFreezeReport(scan, lang);
  Require(scan.quick_answer.suspect_file == capture.main_thread_wait.waiting_module && scan.quick_answer.likelihood == "low" &&
          scan.actionable_candidates.front().status_id == "reference_clue", "a pointer scan stays a weak clue");
  auto owner = capture;
  owner.main_thread_lock_owner.tid = 42;
  owner.main_thread_lock_owner.top_module = L"LockHolder.dll";
  owner.main_thread_lock_owner.confirmed = true;
  BuildFreezeReport(owner, lang);
  Require(owner.quick_answer.case_id == "lock_owner" && owner.quick_answer.suspect_file == L"LockHolder.dll" &&
          owner.quick_answer.likelihood == "medium" && Contains(owner.summary_sentence, L"LockHolder.dll") &&
          owner.freeze_analysis.state_id == "lock_owner_wait" && owner.freeze_analysis.related_candidates.empty() &&
          owner.actionable_candidates.empty(), "confirmed lock owner leads the final report");
  RequireHistory(owner, dir, "LockHolder.dll", ConfidenceLevel::kMedium);

  auto loading = capture;
  loading.has_wct = true;
  loading.wct_json_utf8 = R"({"capture":{"isLoading":true}})";
  BuildFreezeReport(loading, lang);
  Require(loading.freeze_analysis.state_id == "loader_stall_likely" && loading.quick_answer.kind == "loading" &&
          loading.quick_answer.case_id == "hook_framework" && loading.quick_answer.likelihood == "low" &&
          loading.quick_answer.suspect_file == L"CommunityShaders.dll" && Contains(loading.summary_sentence, L"loader stall") &&
          Contains(loading.summary_sentence, L"Stack candidate: CommunityShaders.dll (Low)"), "capture-only loading signal wins");
  RequireOuterClue(loading);
  RequireHistory(loading, dir, "CommunityShaders.dll", ConfidenceLevel::kLow);

  auto mixed = capture;
  mixed.exc_code = 0xC0000005u;
  mixed.fault_instruction.verdict = "bad_jump";
  mixed.fault_instruction.target_state = "freed";
  BuildFreezeReport(mixed, lang);
  Require(mixed.is_crash_like && mixed.is_hang_like && mixed.quick_answer.suspect_file == L"SmoothCam.dll" &&
          mixed.quick_answer.case_id == "suspect" && mixed.quick_answer.likelihood == "low" &&
          Contains(mixed.summary_sentence, L"actionable candidate: SmoothCam.dll") &&
          mixed.actionable_candidates.empty() && mixed.freeze_analysis.related_candidates.empty(),
    "mixed captures retain the old freeze lead and freed-code candidate treatment");
  RequireHistory(mixed, dir, "SmoothCam.dll", ConfidenceLevel::kLow);

  auto sleep = capture;
  sleep.main_thread_wait.wait_class = "sleep";
  sleep.main_thread_wait.wait_api = L"KERNELBASE.dll!Sleep";
  sleep.main_thread_wait.waiting_module = L"SSEDisplayTweaks.dll";
  sleep.main_thread_wait.waiting_mod_name = L"SSE Display Tweaks";
  sleep.suspects.front().module_filename = sleep.main_thread_wait.waiting_module;
  BuildFreezeReport(sleep, lang);
  Require(sleep.quick_answer.suspect_file == L"SmoothCam.dll" && sleep.quick_answer.case_id == "suspect" &&
          sleep.quick_answer.likelihood == "low" && Contains(sleep.summary_sentence, L"actionable candidate: SmoothCam.dll"),
    "a frame limiter sleeping on the main thread keeps the former freeze answer");
  RequireOuterClue(sleep);
  RequireHistory(sleep, dir, "SmoothCam.dll", ConfidenceLevel::kLow);
  auto bystander = capture;
  bystander.main_thread_wait.kind = "engine_wait";
  bystander.main_thread_wait.waiting_module = L"SkyrimSE.exe";
  BuildFreezeReport(bystander, lang);
  Require(bystander.quick_answer.case_id == "none" && bystander.actionable_candidates.empty(),
    "the engine wait keeps stack modules out of the candidates");
}

}  // namespace

int main()
{
  try {
    namespace fs = std::filesystem;
    minidump::LoadHookFrameworksFromJson(fs::path(__FILE__).parent_path().parent_path() /
                                        "dump_tool" / "data" / "hook_frameworks.json");
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto dir = fs::temp_directory_path() / ("skydiag_waiter_" + std::to_string(GetCurrentProcessId()) +
                                                  "_" + std::to_string(stamp));
    Require(fs::create_directory(dir), "create an isolated history directory");
    AnalysisResult capture{};
    MakeCapture(capture, dir);
    TestMainThreadHookWaiter(capture, dir);
    TestPathlessWaiterMergesSameNamedStackCopies(capture);
    TestOrdinaryPluginWaitReason(capture);
    TestSameStem(capture, dir);
    TestExcludedWaits(capture, dir);
    fs::remove_all(dir);
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
  return 0;
}
