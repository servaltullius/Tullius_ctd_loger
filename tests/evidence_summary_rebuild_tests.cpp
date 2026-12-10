#include <algorithm>
#include <cassert>
#include <cstdio>
#include <exception>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "Analyzer.h"
#include "EvidenceBuilder.h"
#include "OutputWriterPipeline.h"

namespace {

using skydiag::dump_tool::AnalysisResult;
using skydiag::dump_tool::BuildEvidenceAndSummary;
using skydiag::dump_tool::BuildReportText;
using skydiag::dump_tool::BuildSummaryJson;
using skydiag::dump_tool::QuickAnswerReportLines;
using skydiag::dump_tool::i18n::ConfidenceLevel;
using skydiag::dump_tool::i18n::Language;

void SetUpCrash(AnalysisResult& result)
{
  result.dump_path = L"SkyrimDiag_Crash_20261210_100000_000.dmp";
  result.exc_code = 0xC0000005u;
  auto& suspect = result.suspects.emplace_back();
  suspect.module_filename = L"Example.dll";
  suspect.confidence_level = ConfidenceLevel::kHigh;
  suspect.reason = L"Initial clue";
}

void CheckReasonSurvivesRebuild(AnalysisResult& result, Language lang, std::wstring_view expectedTail)
{
  BuildEvidenceAndSummary(result, lang);
  assert(result.suspects.size() == 1u);
  const std::wstring firstReason = result.suspects.front().reason;
  assert(firstReason.starts_with(L"Initial clue") && firstReason.ends_with(expectedTail));
  assert(result.suspects.front().confidence_level == ConfidenceLevel::kLow);

  BuildEvidenceAndSummary(result, lang);
  assert(result.suspects.size() == 1u);
  assert(result.suspects.front().reason == firstReason);
  assert(result.suspects.front().confidence_level == ConfidenceLevel::kLow);
}

void SetUpCrashLoggerLog(AnalysisResult& result, bool ambiguous)
{
  result.crash_logger_log_path = L"crash-2026-12-10-10-00-00.log";
  result.crash_logger_pairing_ambiguous = ambiguous;
}

void AddCrashLoggerObjectRef(AnalysisResult& result)
{
  auto& ref = result.crash_logger_object_refs.emplace_back();
  ref.esp_name = L"NpcMod.esp";
  ref.best_object_type = L"TESNPC*";
  ref.best_location = L"RCX";
  ref.ref_count = 1;
  ref.relevance_score = 4;
}

void CheckCrashLoggerFrameAttribution(Language lang, bool hookFault, bool ambiguous)
{
  const bool en = lang == Language::kEnglish;
  const std::wstring_view frame = en ? L"Crash Logger frame" : L"Crash Logger 프레임";
  AnalysisResult result{};
  SetUpCrash(result);
  SetUpCrashLoggerLog(result, ambiguous);
  AddCrashLoggerObjectRef(result);
  result.fault_module_filename = hookFault ? L"EngineFixes.dll" : L"Example.dll";
  result.suspects.front().confidence_level = ConfidenceLevel::kLow;
  if (!hookFault) {
    result.crash_logger_direct_fault_module = L"Example.dll";
    result.crash_logger_direct_fault_eligible = true;
  }
  result.crash_logger_first_actionable_probable_module = L"Example.dll";
  result.crash_logger_first_actionable_probable_eligible = true;
  result.crash_logger_first_actionable_probable_depth = 1;

  BuildEvidenceAndSummary(result, lang);
  assert((result.summary_sentence.find(frame) == std::wstring::npos) == ambiguous);
  if (!ambiguous || hookFault) {
    // The hook-framework branch falls back to the dump's own stack suspect.
    assert(result.quick_answer.case_id == (ambiguous ? "suspect" : "candidate"));
    assert(result.quick_answer.suspect_file == L"Example.dll");
  }
  if (ambiguous) {
    const auto citesLog = [frame](std::wstring_view line) {
      return line.find(frame) != std::wstring_view::npos || line.find(L"NpcMod.esp") != std::wstring_view::npos;
    };
    assert(!citesLog(result.summary_sentence));
    assert(std::ranges::none_of(QuickAnswerReportLines(result.quick_answer, en), citesLog));
    assert(std::ranges::none_of(result.recommendations, citesLog));
  }

  const auto summary = BuildSummaryJson(result, {}, L"stem", false);
  const auto& log = summary.at("crash_logger");
  assert(log.at("first_actionable_probable_eligible").get<bool>() && log.at("object_refs").size() == 1u);
  const auto report = BuildReportText(result, summary, false);
  const std::string summaryLabel = en ? "Summary: " : "결론: ";
  assert(report.find(summaryLabel + summary.at("summary_sentence").get<std::string>()) != std::string::npos);
  const auto readingPath = report.find("CrashLoggerReadingPath: ");
  assert((readingPath == std::string::npos) == ambiguous);
  if (!ambiguous) {
    assert(report.find("Example.dll", readingPath) < report.find('\n', readingPath));
  }
}

void CheckCrashLoggerObjectReadingPath(Language lang, bool ambiguous)
{
  AnalysisResult result{};
  SetUpCrash(result);
  SetUpCrashLoggerLog(result, ambiguous);
  AddCrashLoggerObjectRef(result);
  result.fault_module_filename = L"SkyrimSE.exe";
  BuildEvidenceAndSummary(result, lang);
  const auto report = BuildReportText(result, {}, false);
  if (ambiguous) {
    assert(report.find("CrashLoggerReadingPath: ") == std::string::npos);
  } else {
    const std::string_view readingPath = lang == Language::kEnglish
      ? "CrashLoggerReadingPath: Crash Logger object ref: NpcMod.esp"
      : "CrashLoggerReadingPath: Crash Logger 오브젝트 참조: NpcMod.esp";
    assert(report.find(readingPath) != std::string::npos);
  }
}

void CheckNearbyCrashLoggerDllAdvice(Language lang, bool ambiguous)
{
  AnalysisResult result{};
  SetUpCrash(result);
  SetUpCrashLoggerLog(result, ambiguous);
  result.fault_module_filename = L"d3d11.dll";
  result.fault_module_path = L"C:\\Skyrim\\d3d11.dll";
  result.suspects.front().module_filename = L"d3d11.dll";
  result.crash_logger_top_modules = { L"d3d11.dll", L"NearbyMod.dll" };
  BuildEvidenceAndSummary(result, lang);
  const bool recommendsNearby = std::ranges::any_of(result.recommendations, [](std::wstring_view line) {
    return line.find(L"NearbyMod.dll") != std::wstring_view::npos;
  });
  assert(recommendsNearby != ambiguous);
}

}  // namespace

int main()
{
  try {
    for (const auto lang : { Language::kEnglish, Language::kKorean }) {
      const bool en = lang == Language::kEnglish;
      AnalysisResult locationOnly{};
      SetUpCrash(locationOnly);
      // The exception identifies a game-folder graphics proxy. A stack clue
      // that only has the runtime's basename cannot identify the proxy.
      locationOnly.fault_module_filename = L"d3d11.dll";
      locationOnly.fault_module_path = L"C:\\Skyrim\\d3d11.dll";
      locationOnly.suspects.front().module_filename = L"d3d11.dll";
      CheckReasonSurvivesRebuild(locationOnly, lang,
        en ? L" (fault-location clue only; may be victim location)"
           : L" (fault-location 단서만 있음; 피해 위치일 수 있음)");

      AnalysisResult freedCode{};
      SetUpCrash(freedCode);
      freedCode.suspects_from_stackwalk = true;
      freedCode.fault_instruction.verdict = "bad_jump";
      freedCode.fault_instruction.target_state = "freed";
      freedCode.fault_instruction.call_site = L"Example.dll+0x100";
      CheckReasonSurvivesRebuild(freedCode, lang,
        en ? L" (called code that had been freed; may be a victim of another plugin's removed hook)"
           : L" (해제된 코드를 호출했을 뿐; 다른 플러그인이 제거한 훅의 피해자일 수 있음)");

      for (const bool ambiguous : { false, true }) {
        CheckCrashLoggerFrameAttribution(lang, false, ambiguous);
        CheckCrashLoggerFrameAttribution(lang, true, ambiguous);
        CheckCrashLoggerObjectReadingPath(lang, ambiguous);
        CheckNearbyCrashLoggerDllAdvice(lang, ambiguous);
      }
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    return 1;
  }
  return 0;
}
