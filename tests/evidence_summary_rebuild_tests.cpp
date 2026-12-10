#include <cassert>
#include <cstdio>
#include <exception>
#include <string>
#include <string_view>

#include "Analyzer.h"
#include "EvidenceBuilder.h"

namespace {

using skydiag::dump_tool::AnalysisResult;
using skydiag::dump_tool::BuildEvidenceAndSummary;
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
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    return 1;
  }
  return 0;
}
