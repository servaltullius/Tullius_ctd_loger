#include <algorithm>
#include <cassert>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "DisplayChanges.h"
#include "EvidenceBuilder.h"
#include "OutputWriterPipeline.h"
#include "WctTypes.h"

namespace {

using namespace skydiag::dump_tool;
using nlohmann::json;
using Level = i18n::ConfidenceLevel;

json Change(double afterSec, double bySec)
{
  return {
    { "afterSec", afterSec }, { "bySec", bySec },
    { "before", json::array({ { { "width", 3840 }, { "height", 2160 }, { "hz", 120 }, { "primary", true } } }) },
    { "after", json::array({ { { "width", 2560 }, { "height", 1440 }, { "hz", 60 }, { "primary", true } } }) },
  };
}

json History(json changes, double lastSampleSec = 15.0)
{
  const auto total = changes.size();
  return {
    { "sampledSinceSec", -80.0 }, { "lastSampleSec", lastSampleSec },
    { "total", total }, { "changes", std::move(changes) },
  };
}

AnalysisResult AnalyzeFixture(AnalysisResult result, const json& wct, i18n::Language language)
{
  result.language = language;
  result.has_wct = true;
  result.wct_json_utf8 = wct.dump();
  result.display_changes = TryParseDisplayChanges(result.wct_json_utf8);
  BuildEvidenceAndSummary(result, language);
  return result;
}

json CheckReport(
  AnalysisResult fixture,
  json wct,
  const json& history,
  i18n::Language language,
  std::string_view expected,
  std::optional<Level> level,
  bool hasHistory = true)
{
  const bool en = language == i18n::Language::kEnglish;
  const auto baseline = AnalyzeFixture(fixture, wct, language);
  const auto baselineSummary = BuildSummaryJson(baseline, {}, L"test", true);
  if (!history.is_null()) {
    wct["capture"]["displayChanges"] = history;
  }
  const auto result = AnalyzeFixture(std::move(fixture), wct, language);
  const auto summary = BuildSummaryJson(result, {}, L"test", true);
  for (const auto* key : { "quick_answer", "next_action_index", "recommendations", "recommendation_classes" }) {
    assert(summary.at(key) == baselineSummary.at(key));
  }
  assert(result.is_hang_like == baseline.is_hang_like && result.is_manual_capture == baseline.is_manual_capture &&
         result.is_snapshot_like == baseline.is_snapshot_like && result.is_crash_like == baseline.is_crash_like);
  const auto report = BuildReportText(result, summary, true);
  const auto prefix = en ? "Display settings changes: " : "화면 설정 변경: ";
  const auto line = report.find(prefix);
  assert(summary.contains("display_changes") == hasHistory);
  assert((line != std::string::npos) == hasHistory);
  if (hasHistory) {
    assert(summary.at("display_changes").at("total") == history.at("total"));
    const auto displayLine = std::string_view(report).substr(line, report.find('\n', line) - line);
    assert(displayLine.find(expected) != std::string_view::npos);
    if (history.at("total") > 0) {
      assert(displayLine.find("3840x2160 120 Hz") != std::string_view::npos &&
             displayLine.find("2560x1440 60 Hz") != std::string_view::npos);
    }
  }

  const auto evidence = std::find_if(result.evidence.begin(), result.evidence.end(), [en](const auto& item) {
    return item.title == (en ? L"Display settings changed about when the game froze" : L"게임이 멈출 무렵 화면 설정이 바뀜");
  });
  assert((evidence != result.evidence.end()) == level.has_value());
  if (level) {
    assert(evidence->confidence_level == *level);
    for (const auto* text : en ? std::vector{ L"remote connection", L"monitor", L"fullscreen", L"does not make it the cause", L"before you start" }
                               : std::vector{ L"원격 접속", L"모니터 연결", L"전체 화면 전환", L"단정할 수 없습니다", L"게임을 켜기 전에" }) {
      assert(evidence->details.find(text) != std::wstring::npos);
    }
  }
  return summary;
}

void TestReport(i18n::Language language)
{
  const bool en = language == i18n::Language::kEnglish;
  AnalysisResult hang;
  hang.dump_path = L"SkyrimDiag_Hang_Display.dmp";
  hang.main_thread_wait.kind = "engine_wait";
  hang.main_thread_wait.engine_wait_detail = "gpu_query_poll";
  const json hangWct = {
    { "threads", json::array() },
    { "capture", { { "kind", "hang" }, { "secondsSinceHeartbeat", 15.0 }, { "thresholdSec", 10 } } },
  };
  const auto nearby = History(json::array({ Change(-9.6, -8.6) }));
  const auto nearbyText = en ? "1 while the game ran: 3840x2160 120 Hz → 2560x1440 60 Hz, about 9 s before the game's last response"
                             : "게임 중 1번: 3840x2160 120 Hz → 2560x1440 60 Hz, 게임의 마지막 응답 약 9초 전";
  const auto summary = CheckReport(hang, hangWct, nearby, language, nearbyText, Level::kMedium);
  const auto& nearest = summary.at("display_changes").at("reported_change");
  assert(nearest.at("after_sec") == -9.6 && nearest.at("by_sec") == -8.6 &&
         nearest.at("before").at(0).at("hz") == 120 && nearest.at("after").at(0).at("hz") == 60);

  hang.main_thread_wait.kind = "graphics_driver_wait";
  CheckReport(hang, hangWct, nearby, language, nearbyText, Level::kMedium);
  hang.main_thread_wait.kind = "graphics_driver_running";  // no wait for the GPU
  CheckReport(hang, hangWct, nearby, language, nearbyText, Level::kLow);
  hang.main_thread_wait = {};
  CheckReport(hang, hangWct, nearby, language, nearbyText, Level::kLow);
  CheckReport(hang, hangWct, History(json::array({ Change(-1.0, 0.5) })), language,
    en ? "around the game's last response (before or after it)" : "게임의 마지막 응답 무렵(앞뒤는 알 수 없음)", Level::kLow);
  CheckReport(hang, hangWct, History(json::array({ Change(0.5, 1.5) })), language,
    en ? "about 1 s after the game's last response" : "게임의 마지막 응답 약 1초 뒤", std::nullopt);
  CheckReport(hang, hangWct, History(json::array({ Change(-32.0, -31.0) })), language,
    en ? "about 32 s before" : "약 32초 전", std::nullopt);
  CheckReport(hang, hangWct, History(json::array({ Change(-31.0, -30.0) })), language,
    en ? "about 31 s before" : "약 31초 전", Level::kLow);
  CheckReport(hang, hangWct, History(json::array({ Change(-9.6, -8.6), Change(0.5, 1.5) })), language,
    en ? "2 while the game ran, the last before the game's last response: 3840x2160 120 Hz → 2560x1440 60 Hz, about 9 s before"
       : "게임 중 2번, 마지막 응답 전의 마지막 변경: 3840x2160 120 Hz → 2560x1440 60 Hz, 게임의 마지막 응답 약 9초 전",
    Level::kLow);
  // The last one before the freeze, not the first of the session.
  CheckReport(hang, hangWct, History(json::array({ Change(-70.0, -69.0), Change(-9.6, -8.6) })), language,
    en ? "about 9 s before" : "약 9초 전", Level::kLow);
  CheckReport(hang, hangWct, History(json::array({ Change(0.5, 1.5), Change(4.5, 5.5) })), language,
    en ? "2 while the game ran, the first: " : "게임 중 2번, 첫 변경: ", std::nullopt);
  // A read that took long: the change lies somewhere in between.
  CheckReport(hang, hangWct, History(json::array({ Change(-20.4, -5.6) })), language,
    en ? "5-21 s before the game's last response" : "게임의 마지막 응답 5~21초 전", Level::kLow);

  const auto quiet = CheckReport(hang, hangWct, History(json::array(), 0.0), language,
    en ? "none while the game ran" : "게임 중 없음", std::nullopt);
  assert(quiet.at("display_changes").at("covers_last_heartbeat") == true);
  // A game that runs normally: its last heartbeat is newer than the last sample.
  CheckReport(hang, hangWct, History(json::array(), -0.9), language,
    en ? "none while the game ran" : "게임 중 없음", std::nullopt);
  const auto interrupted = CheckReport(hang, hangWct, History(json::array(), -2.5), language,
    en ? "unknown (the record does not reach" : "확인하지 못함(화면 기록이", std::nullopt);
  assert(interrupted.at("display_changes").at("covers_last_heartbeat") == false);
  CheckReport(hang, hangWct, nullptr, language, {}, std::nullopt, /*hasHistory=*/false);

  auto failedWct = hangWct;
  failedWct.erase("threads");
  failedWct["error"] = "capture_failed";
  CheckReport(hang, failedWct, nearby, language, nearbyText, Level::kLow);

  auto slow = hang;
  slow.quit_before_freeze.detected = true;
  CheckReport(slow, hangWct, nearby, language, nearbyText, std::nullopt);

  auto manual = hang;
  manual.dump_path = L"SkyrimDiag_Manual_Display.dmp";
  auto manualWct = hangWct;
  auto& capture = manualWct.at("capture");
  capture["kind"] = "manual";
  capture["thresholdSec"] = 30;
  capture["gameInForeground"] = false;
  capture["gameWindowResponsive"] = true;
  CheckReport(manual, manualWct, nearby, language, nearbyText, std::nullopt);
  capture["thresholdSec"] = 10;
  // A responsive background game is still a snapshot above the automatic
  // threshold. Only a supported freeze links the display event to a stall.
  const auto responsive = CheckReport(manual, manualWct, nearby, language, nearbyText, std::nullopt);
  assert(responsive.at("display_changes").contains("reported_change"));
  capture["gameInForeground"] = true;
  CheckReport(manual, manualWct, nearby, language, nearbyText, Level::kLow);
  capture["gameInForeground"] = false;
  capture["thresholdSec"] = 30;
  capture["gameWindowResponsive"] = false;
  CheckReport(manual, manualWct, nearby, language, nearbyText, Level::kLow);

  for (const auto& [path, value] : std::vector<std::pair<std::string, json>>{
         { "/changes", std::vector<json>(33, Change(-9.6, -8.6)) },
         { "/total", -1 }, { "/total", 2 }, { "/total", 1.0 },
         { "/sampledSinceSec", "-80" }, { "/sampledSinceSec", -1e100 }, { "/lastSampleSec", -100 },
         { "/changes/0/bySec", -10.0 },
         { "/changes/0/before", std::vector<json>(65, nearby["changes"][0]["before"][0]) },
         { "/changes/0/before", json::array() }, { "/changes/0/before/0/width", 0 },
         { "/changes/0/before/0/height", 4'294'967'296ull }, { "/changes/0/before/0/hz", -1 },
         { "/changes/0/before/0/primary", 1 },
       }) {
    auto invalid = nearby;
    invalid[json::json_pointer(path)] = value;
    const auto ignored = CheckReport(hang, hangWct, invalid, language, {}, std::nullopt, /*hasHistory=*/false);
    auto wct = hangWct;
    wct["capture"]["displayChanges"] = invalid;
    const auto freeze = internal::TryParseWctFreezeSummary(wct.dump());
    assert(freeze && freeze->capture_kind == "hang" && freeze->has_capture && freeze->suggestsHang &&
           freeze->secondsSinceHeartbeat == 15.0);
    assert(!ignored.contains("display_changes"));
  }
}

}  // namespace

int main()
{
  TestReport(i18n::Language::kEnglish);
  TestReport(i18n::Language::kKorean);
}
