// Recommendations for the exception shapes seen in the v0.2.59-rc2 field CTD:
// an assert breakpoint raised from a mod, and a fault inside CrashLogger that
// was CrashLogger probing memory while it reported that breakpoint.

#include <algorithm>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>

#include "Analyzer.h"
#include "EvidenceBuilder.h"

namespace {

using skydiag::dump_tool::AnalysisResult;
using skydiag::dump_tool::BuildEvidenceAndSummary;
namespace i18n = skydiag::dump_tool::i18n;

void Require(bool condition, const char* message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

bool AnyRecommendationStartsWith(const AnalysisResult& r, std::wstring_view prefix, std::wstring_view contains)
{
  for (const auto& line : r.recommendations) {
    if (line.rfind(prefix, 0) == 0 && line.find(contains) != std::wstring::npos) {
      return true;
    }
  }
  return false;
}

AnalysisResult MakeCrash(std::uint32_t code, const wchar_t* faultModule)
{
  AnalysisResult r{};
  r.exc_code = code;
  r.exc_addr = 0x7FFE68312B24ull;
  r.fault_module_filename = faultModule;
  r.fault_module_path = std::wstring(L"C:\\Mods\\") + faultModule;
  r.fault_module_plus_offset = std::wstring(faultModule) + L"+0x1000";
  return r;
}

void TestBreakpointGetsItsOwnExplanation()
{
  for (const auto lang : { i18n::Language::kKorean, i18n::Language::kEnglish }) {
    auto r = MakeCrash(0x80000003u, L"DragonWar.dll");
    BuildEvidenceAndSummary(r, lang);
    const bool en = lang == i18n::Language::kEnglish;
    Require(
      AnyRecommendationStartsWith(r, en ? L"[Basics]" : L"[기본]", en ? L"(breakpoint)" : L"(브레이크포인트)"),
      "a breakpoint crash must explain what a breakpoint exception means");
    Require(
      AnyRecommendationStartsWith(r, en ? L"[Basics]" : L"[기본]", L"assert"),
      "with no known cause, a failed internal check is the usual reason");
  }
}

// Field case (v0.2.82-rc3, 2026-12-04 07:32): the report named the hook that
// was run half-written, then said a mod had stopped itself on a failed assert.
void TestBreakpointWithAKnownCauseIsNotCalledAnAssert()
{
  for (const auto lang : { i18n::Language::kKorean, i18n::Language::kEnglish }) {
    const bool en = lang == i18n::Language::kEnglish;

    AnalysisResult race{};
    race.exc_code = 0x80000003u;
    race.exc_addr = 0x7FF6B14F429Full;
    race.hook_stub_race.detected = true;
    race.hook_stub_race.target_module = L"PrismaUI.dll";

    auto signature = MakeCrash(0x80000003u, L"SkyrimSE.exe");
    signature.signature_match.emplace();
    signature.signature_match->id = "HAVOK_SOLVER_BREAKPOINT_1_6_1170";
    signature.signature_match->scope = "root_cause";
    signature.signature_match->recommendations = { en ? L"[Known cause] Install the fix." : L"[알려진 원인] 수정 모드를 설치하세요." };

    for (auto* r : { &race, &signature }) {
      BuildEvidenceAndSummary(*r, lang);
      Require(
        AnyRecommendationStartsWith(*r, en ? L"[Known cause]" : L"[알려진 원인]", L""),
        "the known cause is in the checklist");
      Require(
        AnyRecommendationStartsWith(*r, en ? L"[Basics]" : L"[기본]", en ? L"(breakpoint)" : L"(브레이크포인트)"),
        "the exception code is still named");
      Require(
        !AnyRecommendationStartsWith(*r, L"[", L"assert"),
        "a breakpoint with a known cause is not a mod's failed assert");
    }
  }

  // A signature that only describes how it crashed explains nothing yet.
  auto mechanism = MakeCrash(0x80000003u, L"DragonWar.dll");
  mechanism.signature_match.emplace();
  mechanism.signature_match->scope = "mechanism";
  mechanism.signature_match->recommendations = { L"[Check] Look at the stack." };
  BuildEvidenceAndSummary(mechanism, i18n::Language::kEnglish);
  Require(
    AnyRecommendationStartsWith(mechanism, L"[Basics]", L"assert"),
    "a mechanism-only signature keeps the assert explanation");
}

void TestFaultInsideCrashLoggerIsExplainedAsSecondary()
{
  for (const auto* module : { L"CrashLogger.dll", L"CrashLoggerSSE.dll" }) {
    auto r = MakeCrash(0xC0000005u, module);
    BuildEvidenceAndSummary(r, i18n::Language::kKorean);
    Require(
      AnyRecommendationStartsWith(r, L"[해석]", L"2차 예외"),
      "a fault inside CrashLogger must be explained as a likely secondary fault");
    Require(
      !AnyRecommendationStartsWith(r, L"[훅 프레임워크]", L""),
      "a fault inside CrashLogger must not get the generic hook-framework advice");
  }

  auto other = MakeCrash(0xC0000005u, L"EngineFixes.dll");
  BuildEvidenceAndSummary(other, i18n::Language::kKorean);
  Require(
    !AnyRecommendationStartsWith(other, L"[해석]", L"2차 예외"),
    "only a fault inside CrashLogger is a CrashLogger secondary fault");
}

void TestFaultInsideCrashLoggerRespectsLogPairing()
{
  for (const auto lang : { i18n::Language::kKorean, i18n::Language::kEnglish }) {
    const bool en = lang == i18n::Language::kEnglish;
    for (const bool ambiguous : { false, true }) {
      auto r = MakeCrash(0xC0000005u, L"CrashLoggerSSE.dll");
      r.crash_logger_log_path = L"crash-2026-12-10-10-00-00.log";
      r.crash_logger_pairing_ambiguous = ambiguous;
      r.crash_logger_exception_type = L"EXCEPTION_BREAKPOINT";
      r.crash_logger_exception_location = L"ucrtbase.dll+00C2B24";
      BuildEvidenceAndSummary(r, lang);

      if (ambiguous) {
        const std::wstring_view summary = en
          ? L"Crash is reported in CrashLoggerSSE.dll, most likely a secondary fault from Crash Logger probing memory while it reported another crash. "
            L"The paired Crash Logger log may belong to another crash, so first check that the time in its file name matches this dump "
            L"before judging the crash by its original exception and call stack. (Confidence: Low)"
          : L"크래시 위치가 CrashLoggerSSE.dll로 보고되었지만, Crash Logger가 다른 크래시를 기록하면서 메모리를 조사하다 낸 2차 예외일 가능성이 큽니다. "
            L"짝지어진 Crash Logger 로그는 다른 크래시의 로그일 수 있으니, 로그 파일 이름의 시각이 이 덤프와 맞는지 먼저 확인한 뒤 "
            L"그 로그의 원래 예외와 콜스택을 보세요. (신뢰도: 낮음)";
        const std::wstring_view interpretation = en
          ? L"[Interpretation] The exception is inside CrashLogger. It is most likely a secondary fault from CrashLogger probing memory while it reported another crash. "
            L"The paired CrashLogger log may belong to another crash, so first check that the time in its file name matches this dump, "
            L"then judge the crash by that log's original exception and call stack, not by CrashLogger."
          : L"[해석] 예외 위치가 CrashLogger 내부입니다. CrashLogger가 다른 크래시를 기록하면서 메모리를 조사하다 낸 2차 예외일 가능성이 큽니다. "
            L"짝지어진 CrashLogger 로그는 다른 크래시의 로그일 수 있으니, 로그 파일 이름의 시각이 이 덤프와 맞는지 먼저 확인한 뒤 "
            L"CrashLogger가 아니라 그 로그의 원래 예외와 콜스택을 기준으로 판단하세요.";
        Require(r.summary_sentence == summary, "the conclusion must ask to verify the ambiguous log's file name time");
        Require(std::ranges::find(r.recommendations, interpretation) != r.recommendations.end(),
          "the interpretation must ask to verify the ambiguous log's file name time");
        Require(std::ranges::none_of(r.recommendations, [](std::wstring_view line) {
          return line.find(L"EXCEPTION_BREAKPOINT") != std::wstring_view::npos;
        }), "recommendations must not quote the exception type from an ambiguous log");
      } else {
        const std::wstring_view summary = en
          ? L"Crash is reported in CrashLoggerSSE.dll, most likely a secondary fault from Crash Logger probing memory while it reported another crash. "
            L"Judge the crash by the original exception and call stack in the paired Crash Logger log. (Confidence: Low)"
          : L"크래시 위치가 CrashLoggerSSE.dll로 보고되었지만, Crash Logger가 다른 크래시를 기록하면서 메모리를 조사하다 낸 2차 예외일 가능성이 큽니다. "
            L"짝지어진 Crash Logger 로그의 원래 예외와 콜스택을 기준으로 판단하세요. (신뢰도: 낮음)";
        const std::wstring_view interpretation = en
          ? L"[Interpretation] The exception is inside CrashLogger. It is most likely a secondary fault from CrashLogger probing memory while it reported another crash. "
            L"Judge the crash by the original exception and call stack in the paired CrashLogger log, not by CrashLogger."
          : L"[해석] 예외 위치가 CrashLogger 내부입니다. CrashLogger가 다른 크래시를 기록하면서 메모리를 조사하다 낸 2차 예외일 가능성이 큽니다. "
            L"CrashLogger가 아니라 짝지어진 CrashLogger 로그의 원래 예외와 콜스택을 기준으로 판단하세요.";
        const std::wstring_view originalException = en
          ? L"[Interpretation] The paired CrashLogger log records the original exception: EXCEPTION_BREAKPOINT at ucrtbase.dll+00C2B24. "
            L"A breakpoint like this is usually a mod stopping itself on a failed internal check (assert/abort); look at the mods on that log's call stack."
          : L"[해석] 짝지어진 CrashLogger 로그의 원래 예외는 EXCEPTION_BREAKPOINT(ucrtbase.dll+00C2B24)입니다. "
            L"이런 브레이크포인트는 보통 모드가 내부 검사(assert/abort)에 실패해 스스로 멈춘 것이니, 그 로그의 콜스택에 있는 모드를 보세요.";
        Require(r.summary_sentence == summary, "the conclusion for an unambiguous log must stay the same");
        const auto first = std::ranges::find(r.recommendations, interpretation);
        const auto second = std::ranges::find(r.recommendations, originalException);
        Require(first < second && second != r.recommendations.end(),
          "an unambiguous log must keep the original interpretation followed by the quoted exception");
      }
    }
  }
}

// Field case (v0.2.59-rc3): a low-confidence "ESL slots near the limit" rule
// became the report's NextAction ahead of the crashing DLL.
void TestLowConfidencePluginRuleDoesNotLeadTheChecklist()
{
  auto r = MakeCrash(0xC0000005u, L"SmoothCam.dll");
  skydiag::dump_tool::PluginRuleDiagnosis low{};
  low.rule_id = "ESL_SLOT_NEAR_LIMIT";
  low.confidence_level = i18n::ConfidenceLevel::kLow;
  low.recommendations.push_back(L"[최적화] 불필요한 ESL 플러그인 정리 또는 병합을 고려하세요");
  r.plugin_diagnostics.push_back(low);
  skydiag::dump_tool::PluginRuleDiagnosis high{};
  high.rule_id = "TEST_HIGH";
  high.confidence_level = i18n::ConfidenceLevel::kHigh;
  high.recommendations.push_back(L"[필수] 높은 신뢰도 규칙");
  r.plugin_diagnostics.push_back(high);

  BuildEvidenceAndSummary(r, i18n::Language::kKorean);
  Require(!r.recommendations.empty(), "recommendations must be built");
  Require(r.recommendations.front().rfind(L"[필수]", 0) == 0, "a high-confidence plugin rule keeps its place");
  Require(AnyRecommendationStartsWith(r, L"[최적화]", L"ESL"), "the low-confidence rule must still be listed");
  Require(
    r.recommendations[1].rfind(L"[최적화]", 0) != 0,
    "a low-confidence plugin rule must not come before the crash guidance");
}

// Field case (v0.2.59-rc5): a trap hitting a modded creature crashed inside
// vanilla engine code with no DLL on the stack, and the checklist said a
// version mismatch or hook conflict was "likely".
void TestGameExeFaultDoesNotSingleOutVersionOrHooks()
{
  for (const auto lang : { i18n::Language::kKorean, i18n::Language::kEnglish }) {
    auto r = MakeCrash(0xC0000005u, L"SkyrimSE.exe");
    BuildEvidenceAndSummary(r, lang);
    const bool en = lang == i18n::Language::kEnglish;
    Require(
      AnyRecommendationStartsWith(r, en ? L"[Check]" : L"[점검]", en ? L"plugin data" : L"플러그인 데이터"),
      "a game-executable fault must name plugin data as a possible cause");
    Require(
      !AnyRecommendationStartsWith(r, en ? L"[Check]" : L"[점검]", en ? L"are likely" : L"가능성이 큽니다"),
      "a game-executable fault alone must not call a version mismatch or hook likely");
    Require(
      r.summary_sentence.find(en ? L"(Confidence: Low)" : L"(신뢰도: 낮음)") != std::wstring::npos,
      "a game-executable fault with nothing else to go on is low confidence");
  }
}

void TestCppExceptionConfirmationRespectsLogPairing()
{
  using skydiag::dump_tool::IsCrashLoggerConfirmedCppException;

  for (const auto lang : { i18n::Language::kKorean, i18n::Language::kEnglish }) {
    const bool en = lang == i18n::Language::kEnglish;
    auto noLog = MakeCrash(0xE06D7363u, L"KERNELBASE.dll");
    noLog.fault_module_path = L"C:\\Windows\\System32\\KERNELBASE.dll";
    auto paired = noLog;
    paired.crash_logger_log_path = L"crash-2026-12-10-10-00-00.log";
    paired.crash_logger_exception_type = L"C++ Exception";
    paired.crash_logger_exception_location = paired.fault_module_plus_offset;
    Require(IsCrashLoggerConfirmedCppException(paired), "an unambiguous C++ exception log still confirms the crash");

    auto competing = paired;
    competing.crash_logger_pairing_ambiguous = true;
    competing.crash_logger_pairing_nearby_competitor_count = 1;
    auto mismatched = paired;
    mismatched.crash_logger_pairing_ambiguous = true;
    mismatched.crash_logger_location_mismatch = true;
    mismatched.crash_logger_exception_location = L"Other.dll+0x1000";

    BuildEvidenceAndSummary(noLog, lang);
    BuildEvidenceAndSummary(paired, lang);
    const auto confirmedSummary = en ? L"Crash Logger also logged as unhandled" : L"Crash Logger도 처리되지 않은 예외로 기록한";
    const auto confirmedAdvice = en ? L"Crash Logger logged this C++ exception" : L"Crash Logger도 이 C++ 예외를";
    Require(paired.summary_sentence.find(confirmedSummary) != std::wstring::npos, "the paired summary still cites confirmation");
    Require(AnyRecommendationStartsWith(paired, en ? L"[Interpretation]" : L"[해석]", confirmedAdvice),
      "the paired recommendations still cite confirmation");

    for (auto* ambiguous : { &competing, &mismatched }) {
      Require(!IsCrashLoggerConfirmedCppException(*ambiguous), "an ambiguous C++ exception log must not confirm the crash");
      BuildEvidenceAndSummary(*ambiguous, lang);
      Require(ambiguous->summary_sentence == noLog.summary_sentence, "the ambiguous C++ summary must match the no-log summary");
      Require(ambiguous->recommendations == noLog.recommendations, "the ambiguous C++ advice must match the no-log advice");
    }
  }
}

}  // namespace

int main()
{
  try {
    TestBreakpointGetsItsOwnExplanation();
    TestBreakpointWithAKnownCauseIsNotCalledAnAssert();
    TestFaultInsideCrashLoggerIsExplainedAsSecondary();
    TestFaultInsideCrashLoggerRespectsLogPairing();
    TestLowConfidencePluginRuleDoesNotLeadTheChecklist();
    TestGameExeFaultDoesNotSingleOutVersionOrHooks();
    TestCppExceptionConfirmationRespectsLogPairing();
    std::puts("exception code recommendation tests passed");
    return 0;
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "%s\n", ex.what());
    return 1;
  }
}
