#include "EvidenceBuilderPrivate.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <iterator>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "AnalyzerScoringPolicy.h"
#include "CandidateConsensus.h"
#include "CrashLoggerParseCore.h"
#include "MinidumpUtil.h"
#include "SkyrimDiagShared.h"
#include "SkyrimDiagStringUtil.h"
#include "Utf.h"
#include "WctTypes.h"

namespace skydiag::dump_tool::internal {

using skydiag::WideLower;

std::wstring JoinList(const std::vector<std::wstring>& items, std::size_t maxN, std::wstring_view sep)
{
  if (items.empty() || maxN == 0) {
    return {};
  }
  const std::size_t n = std::min<std::size_t>(items.size(), maxN);
  std::wstring out;
  for (std::size_t i = 0; i < n; i++) {
    if (i > 0) {
      out += sep;
    }
    out += items[i];
  }
  if (items.size() > n) {
    out += sep;
    out += L"...";
  }
  return out;
}

std::wstring ToWideAscii(std::string_view s)
{
  std::wstring out;
  out.reserve(s.size());
  for (const unsigned char c : s) {
    out.push_back(static_cast<wchar_t>(c));
  }
  return out;
}

std::wstring FormatDecimal(double value, int decimals)
{
  const int length = std::snprintf(nullptr, 0, "%.*f", decimals, value);
  if (length <= 0) {
    return {};
  }
  std::string text(static_cast<std::size_t>(length) + 1u, '\0');
  std::snprintf(text.data(), text.size(), "%.*f", decimals, value);
  text.resize(static_cast<std::size_t>(length));
  return ToWideAscii(text);
}

std::wstring ForcedCloseLead(const ForcedCloseInfo& forcedClose, bool en)
{
  // The player's own action, never the game closing on its own.
  std::wstring what;
  if (forcedClose.kind == "alt_f4") {
    what = en ? L"This error happened while you force-quit the game (Alt+F4)."
              : L"Alt+F4로 게임을 강제 종료하는 과정에서 난 오류입니다.";
  } else if (forcedClose.kind == "game_quit") {
    what = en ? L"This error happened while the game was closing after you chose to quit."
              : L"게임 종료를 고른 뒤 게임이 닫히는 과정에서 난 오류입니다.";
  } else if (forcedClose.kind == "forced_quit") {
    what = en ? L"This error happened while the game was being force-quit (Alt+F4 or similar)."
              : L"게임을 강제로 끄는 과정(Alt+F4 등)에서 난 오류입니다.";
  } else {
    what = en ? L"This error happened while you closed the game window."
              : L"게임 창을 닫아 게임을 종료하는 과정에서 난 오류입니다.";
  }
  return what + (en ? L" It is not a crash during play." : L" 플레이 중에 튕긴 CTD가 아닙니다.");
}

std::wstring SlowShutdownLead(const QuitBeforeFreezeInfo& quit, bool en)
{
  std::wstring what;
  if (quit.kind == "alt_f4") {
    what = en ? L"The game took long to close after you force-quit it (Alt+F4)."
              : L"Alt+F4로 게임을 강제 종료한 뒤 게임이 꺼지는 데 오래 걸린 것입니다.";
  } else if (quit.kind == "forced_quit") {
    what = en ? L"The game took long to close after it was force-quit (Alt+F4 or similar)."
              : L"게임을 강제로 끈(Alt+F4 등) 뒤 게임이 꺼지는 데 오래 걸린 것입니다.";
  } else {
    what = en ? L"The game took long to close after you chose to quit (Quit in a menu, or qqq in the console)."
              : L"게임 종료(메뉴의 종료나 콘솔 qqq)를 고른 뒤 게임이 꺼지는 데 오래 걸린 것입니다.";
  }
  return what + (en ? L" It is not a freeze during play." : L" 플레이 중 멈춘 프리징이 아닙니다.");
}

bool SaveLoadSuggestsDamagedSave(const SaveLoadInfo& saveLoad)
{
  return saveLoad.in_progress && saveLoad.earlier_crashes > 0 && saveLoad.crash_places >= 2 &&
         saveLoad.other_save_crashes == 0;
}

std::wstring DamagedSaveLead(const SaveLoadInfo& saveLoad, bool en)
{
  const std::wstring times = std::to_wstring(saveLoad.earlier_crashes + 1);
  const std::wstring places = std::to_wstring(saveLoad.crash_places);
  const std::wstring save = saveLoad.name.empty() ? std::wstring{} : (L" (" + saveLoad.name + L")");
  return en
    ? (L"Loading the same save" + save + L" has crashed or frozen " + times + L" times so far, in " + places +
        L" different places. The save's data may be damaged; one mod is less likely.")
    : (L"같은 세이브" + (saveLoad.name.empty() ? std::wstring{} : (L"(" + saveLoad.name + L")")) +
        L"를 불러오다 이번까지 " + times + L"번 튕기거나 멈췄고, 난 곳이 " + places +
        L"곳으로 서로 달랐습니다. 모드 하나의 문제보다 이 세이브의 데이터가 깨졌을 가능성이 있습니다.");
}

std::wstring DamagedSaveAction(bool en)
{
  // An earlier save that loads does not prove this one damaged: a mod may fail
  // only on this save's data.
  return en
    ? L"Load a save made before this one. If it loads, check whether the problem comes back only with the save that "
      L"failed; if it fails too, the mod setup is more likely than the save."
    : L"이 세이브보다 먼저 만든 세이브를 불러와 보세요. 그 세이브가 열리면, 문제가 난 세이브에서만 반복되는지 확인해 "
      L"보세요. 그 세이브도 안 되면 세이브보다 모드 구성 쪽일 가능성이 큽니다.";
}

std::wstring OtherSaveLoadedSentence(const SaveLoadInfo& saveLoad, bool en)
{
  const std::wstring& other = saveLoad.other_loaded_name;
  if (other.empty()) {
    return {};
  }
  if (saveLoad.other_loaded_this_session) {
    return en ? (L"Another save (" + other + L") loaded fine earlier in this game session.")
              : (L"이번 게임에서 먼저 불러온 다른 세이브(" + other + L")는 정상적으로 열렸습니다.");
  }
  wchar_t when[32]{};
  const auto seconds = static_cast<std::time_t>(saveLoad.other_loaded_unix);
  std::tm local{};
  if (seconds == 0 || localtime_s(&local, &seconds) != 0 ||
      std::wcsftime(when, std::size(when), L"%m/%d %H:%M", &local) == 0u) {
    return en ? (L"Another save (" + other + L") loaded fine before this.")
              : (L"다른 세이브(" + other + L")는 그 전에 정상적으로 열렸습니다.");
  }
  return en ? (L"Another save (" + other + L") loaded fine at " + when + L".")
            : (L"다른 세이브(" + other + L")는 " + when + L"에 정상적으로 열렸습니다.");
}

bool HasNearbyProbableDll(const AnalysisResult& r)
{
  const std::wstring faultLower = minidump::WideLower(r.fault_module_filename);
  for (const auto& module : r.crash_logger_top_modules) {
    if (minidump::WideLower(module) != faultLower && !minidump::IsSkseModule(module)) {
      return true;
    }
  }
  return false;
}

std::wstring DescribeDuration(double seconds, bool en)
{
  wchar_t buf[64]{};
  if (seconds >= 120.0) {
    swprintf_s(buf, en ? L"%.0f minutes" : L"%.0f분", seconds / 60.0);
  } else {
    swprintf_s(buf, en ? L"%.0f seconds" : L"%.0f초", seconds);
  }
  return buf;
}

std::wstring DescribeGameStateAtCapture(const BlackboxFreezeSummary& blackbox, bool en)
{
  std::wstring out;
  if (!blackbox.open_menus.empty()) {
    const auto menus = JoinList(blackbox.open_menus, blackbox.open_menus.size(), L", ");
    out += en ? (L"Open at the time: " + menus + L".") : (L"당시 열려 있던 메뉴: " + menus + L".");
  }
  if (blackbox.pause_gap_seconds > 0.0) {
    if (!out.empty()) {
      out += L" ";
    }
    out += en
      ? (L"A pause of " + DescribeDuration(blackbox.pause_gap_seconds, en) +
          L" (PC asleep or the game minimized, most likely) ended " +
          DescribeDuration(blackbox.pause_gap_ended_seconds_before, en) + L" before this.")
      : (DescribeDuration(blackbox.pause_gap_seconds, en) +
          L" 동안의 정지(PC 절전이나 게임 최소화로 추정)가 이보다 " +
          DescribeDuration(blackbox.pause_gap_ended_seconds_before, en) + L" 전에 끝났습니다.");
  }
  return out;
}

std::wstring Hex64(std::uint64_t v)
{
  wchar_t buf[32]{};
  swprintf_s(buf, L"0x%llX", static_cast<unsigned long long>(v));
  return buf;
}

std::optional<std::wstring> TryExplainExceptionInfo(const AnalysisResult& r, bool en)
{
  if (r.exc_info.empty()) {
    return std::nullopt;
  }

  auto accessKind = [&](std::uint64_t k) -> std::wstring {
    switch (k) {
      case 0:
        return en ? L"read" : L"읽기";
      case 1:
        return en ? L"write" : L"쓰기";
      case 8:
        return en ? L"execute" : L"실행";
      default:
        return en ? L"unknown" : L"알 수 없음";
    }
  };

  // https://learn.microsoft.com/en-us/windows/win32/debug/structured-exception-handling
  // EXCEPTION_ACCESS_VIOLATION (0xC0000005):
  //   [0] = 0 read, 1 write, 8 execute
  //   [1] = address being accessed
  if (r.exc_code == 0xC0000005u && r.exc_info.size() >= 2) {
    const auto kind = accessKind(r.exc_info[0]);
    const auto addr = Hex64(r.exc_info[1]);
    return en
      ? (L"EXCEPTION_ACCESS_VIOLATION: " + kind + L" at " + addr)
      : (L"접근 위반: " + kind + L" 주소=" + addr);
  }

  // EXCEPTION_IN_PAGE_ERROR (0xC0000006):
  //   [0] = 0 read, 1 write, 8 execute
  //   [1] = address being accessed
  //   [2] = NTSTATUS
  if (r.exc_code == 0xC0000006u && r.exc_info.size() >= 3) {
    const auto kind = accessKind(r.exc_info[0]);
    const auto addr = Hex64(r.exc_info[1]);
    const auto status = Hex64(r.exc_info[2]);
    return en
      ? (L"EXCEPTION_IN_PAGE_ERROR: " + kind + L" at " + addr + L" (NTSTATUS " + status + L")")
      : (L"페이지 오류: " + kind + L" 주소=" + addr + L" (NTSTATUS " + status + L")");
  }

  return std::nullopt;
}


std::optional<WctInfo> TrySummarizeWct(std::string_view utf8)
{
  if (utf8.empty()) {
    return std::nullopt;
  }

  WctInfo info{};
  try {
    const auto j = nlohmann::json::parse(utf8, nullptr, /*allow_exceptions=*/true);
    if (!j.is_object()) {
      return std::nullopt;
    }
    const auto it = j.find("threads");
    if (it == j.end() || !it->is_array()) {
      return std::nullopt;
    }
    info.threads = static_cast<int>(it->size());
    for (const auto& t : *it) {
      if (t.is_object() && t.contains("isCycle") && t["isCycle"].is_boolean() && t["isCycle"].get<bool>()) {
        info.cycles++;
      }
    }

    const auto capIt = j.find("capture");
    if (capIt != j.end() && capIt->is_object()) {
      info.has_capture = true;
      info.capture_kind = capIt->value("kind", std::string{});
      info.secondsSinceHeartbeat = capIt->value("secondsSinceHeartbeat", 0.0);
      info.thresholdSec = capIt->value("thresholdSec", 0u);
      info.isLoading = capIt->value("isLoading", false);
      info.gameWindow = ParseWctGameWindowState(*capIt);
      if ((info.thresholdSec > 0u && info.secondsSinceHeartbeat >= static_cast<double>(info.thresholdSec)) ||
          IsManualCaptureOfStalledGame(info.capture_kind, info.secondsSinceHeartbeat, info.gameWindow)) {
        info.suggestsHang = true;
      }
    }

    return info;
  } catch (...) {
    return std::nullopt;
  }
}

HitchSummary ComputeHitchSummary(const std::vector<EventRow>& events)
{
  HitchSummary out{};
  std::vector<std::uint64_t> ms;
  for (const auto& e : events) {
    if (e.type != static_cast<std::uint16_t>(skydiag::EventType::kPerfHitch)) {
      continue;
    }
    if (e.a == 0) {
      continue;
    }
    ms.push_back(e.a);
    out.count++;
    out.maxMs = std::max<std::uint64_t>(out.maxMs, e.a);
  }

  if (ms.empty()) {
    return out;
  }

  std::sort(ms.begin(), ms.end());
  const std::size_t idx = (ms.size() - 1) * 95 / 100;
  out.p95Ms = ms[std::min<std::size_t>(idx, ms.size() - 1)];
  return out;
}

HitchSummary ComputeHitchSummaryInRange(const std::vector<EventRow>& events, double fromMs, double toMs)
{
  HitchSummary out{};
  std::vector<std::uint64_t> ms;
  for (const auto& e : events) {
    if (e.type != static_cast<std::uint16_t>(skydiag::EventType::kPerfHitch)) {
      continue;
    }
    if (e.a == 0) {
      continue;
    }
    if (e.t_ms < fromMs || e.t_ms > toMs) {
      continue;
    }
    ms.push_back(e.a);
    out.count++;
    out.maxMs = std::max<std::uint64_t>(out.maxMs, e.a);
  }

  if (ms.empty()) {
    return out;
  }

  std::sort(ms.begin(), ms.end());
  const std::size_t idx = (ms.size() - 1) * 95 / 100;
  out.p95Ms = ms[std::min<std::size_t>(idx, ms.size() - 1)];
  return out;
}

bool IsKeyResourceKind(std::wstring_view kind)
{
  // Focus on the most common "crash-prone" asset types in Skyrim modpacks.
  return kind == L"nif" || kind == L"hkx" || kind == L"tri";
}

std::optional<double> FindLastEventTimeMsByType(const std::vector<EventRow>& events, std::uint16_t type)
{
  for (auto it = events.rbegin(); it != events.rend(); ++it) {
    if (it->type == type) {
      return it->t_ms;
    }
  }
  return std::nullopt;
}

std::wstring BuildPreFreezeContextLine(const std::vector<EventRow>& events, bool en)
{
  if (events.empty()) return {};

  // Find the last PerfHitch with a >= 2000ms (big hitch = potential freeze)
  const EventRow* lastBigHitch = nullptr;
  for (auto it = events.rbegin(); it != events.rend(); ++it) {
    if (it->type == static_cast<std::uint16_t>(skydiag::EventType::kPerfHitch) && it->a >= 2000) {
      lastBigHitch = &(*it);
      break;
    }
  }

  if (!lastBigHitch) return {};

  // Collect interesting events in the 10 seconds before the big hitch
  const double hitchTime = lastBigHitch->t_ms;
  const double windowMs = 10000.0;

  std::vector<std::wstring> context;
  for (const auto& e : events) {
    if (e.t_ms > hitchTime) break;
    if (e.t_ms < hitchTime - windowMs) continue;
    if (&e == lastBigHitch) break;

    switch (static_cast<skydiag::EventType>(e.type)) {
      case skydiag::EventType::kMenuOpen:
      case skydiag::EventType::kMenuClose:
      case skydiag::EventType::kLoadStart:
      case skydiag::EventType::kLoadEnd:
      case skydiag::EventType::kSaveLoadStart:
      case skydiag::EventType::kSaveLoadEnd:
      case skydiag::EventType::kCellChange:
      case skydiag::EventType::kPerfHitch: {
        std::wstring line = e.type_name;
        if (!e.detail.empty()) {
          line += L"(" + e.detail + L")";
        }
        context.push_back(std::move(line));
        break;
      }
      default:
        break;
    }
    if (context.size() >= 5) break;
  }

  if (context.empty()) return {};

  std::wstring result;
  for (std::size_t i = 0; i < context.size(); i++) {
    if (i > 0) result += L" \u2192 ";
    result += context[i];
  }
  result += L" \u2192 PerfHitch(" + lastBigHitch->detail + L")";

  return result;
}

std::optional<double> InferCaptureAnchorMs(const AnalysisResult& r)
{
  if (r.second_fault_time_ms) {
    return r.second_fault_time_ms;
  }
  // Prefer explicit crash/hang marks when available, otherwise fall back to the last recorded timestamp.
  if (auto t = FindLastEventTimeMsByType(r.events, static_cast<std::uint16_t>(skydiag::EventType::kCrash))) {
    return t;
  }
  if (auto t = FindLastEventTimeMsByType(r.events, static_cast<std::uint16_t>(skydiag::EventType::kHangMark))) {
    return t;
  }
  if (!r.events.empty()) {
    return r.events.back().t_ms;
  }
  if (!r.resources.empty()) {
    return r.resources.back().t_ms;
  }
  return std::nullopt;
}

std::optional<double> InferHeartbeatAgeFromResultSec(const AnalysisResult& r)
{
  const auto anchor = InferCaptureAnchorMs(r);
  if (!anchor) {
    return std::nullopt;
  }
  const auto hb = FindLastEventTimeMsByType(r.events, static_cast<std::uint16_t>(skydiag::EventType::kHeartbeat));
  if (!hb) {
    return std::nullopt;
  }
  const double ageMs = std::max(0.0, *anchor - *hb);
  return ageMs / 1000.0;
}

std::wstring FormatResourceHitLine(const ResourceRow& rr, double anchorMs)
{
  // Prefix with relative time to make correlation explicit in a single-line ListView cell.
  const double relMs = rr.t_ms - anchorMs;
  wchar_t buf[64]{};
  swprintf_s(buf, L"%+.0fms ", relMs);

  std::wstring line = buf;
  if (!rr.kind.empty() && rr.kind != L"(unknown)") {
    line += L"[";
    line += rr.kind;
    line += L"] ";
  }
  line += rr.path;
  if (rr.is_conflict && !rr.providers.empty()) {
    line += L" (providers: " + JoinList(rr.providers, 4, L", ") + L")";
  }
  return line;
}

std::vector<const ResourceRow*> FindResourcesNearAnchor(
  const std::vector<ResourceRow>& resources,
  double anchorMs,
  double windowBeforeMs,
  double windowAfterMs)
{
  std::vector<const ResourceRow*> hits;
  for (const auto& rr : resources) {
    if (!IsKeyResourceKind(rr.kind)) {
      continue;
    }
    if (rr.t_ms < (anchorMs - windowBeforeMs) || rr.t_ms > (anchorMs + windowAfterMs)) {
      continue;
    }
    hits.push_back(&rr);
  }

  std::sort(hits.begin(), hits.end(), [anchorMs](const ResourceRow* a, const ResourceRow* b) {
    double da = a->t_ms - anchorMs;
    if (da < 0) da = -da;
    double db = b->t_ms - anchorMs;
    if (db < 0) db = -db;
    return da < db;
  });

  constexpr std::size_t kMaxHits = 8;
  if (hits.size() > kMaxHits) {
    hits.resize(kMaxHits);
  }
  return hits;
}

std::vector<std::wstring> InferProviderScoresFromResources(const std::vector<const ResourceRow*>& hits)
{
  if (hits.empty()) {
    return {};
  }

  std::unordered_map<std::wstring, std::uint32_t> score;
  for (const auto* rr : hits) {
    if (!rr) {
      continue;
    }
    for (const auto& p : rr->providers) {
      score[p] += 1;
    }
  }

  struct Row
  {
    std::wstring name;
    std::uint32_t score = 0;
  };
  std::vector<Row> rows;
  rows.reserve(score.size());
  for (auto& [k, v] : score) {
    rows.push_back(Row{ std::move(k), v });
  }
  std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.score > b.score; });

  std::vector<std::wstring> out;
  out.reserve(std::min<std::size_t>(rows.size(), 5));
  for (const auto& r : rows) {
    out.push_back(r.name + L" (" + std::to_wstring(r.score) + L")");
    if (out.size() >= 5) {
      break;
    }
  }
  return out;
}

std::wstring Mo2ProvidersCaveat(const AnalysisResult& r, bool en)
{
  if (r.mo2_providers_source != "analysis_time") {
    return {};
  }
  const std::wstring profile = r.mo2_profile_name.empty()
    ? std::wstring{}
    : (en ? L" (profile " : L"(프로필 ") + r.mo2_profile_name + L")";
  return en
    ? L" — providers are candidates found in the MO2 installation at analysis time" + profile +
        L"; the profile or mods at the time of the crash may differ."
    : L" — 제공 모드는 분석 시점의 MO2 설치에서 찾은 후보입니다" + profile +
        L". 크래시 당시의 프로필이나 모드와 다를 수 있습니다.";
}

i18n::ConfidenceLevel CapForMo2ProvidersSource(const AnalysisResult& r, i18n::ConfidenceLevel level)
{
  if (r.mo2_providers_source == "analysis_time" &&
      (level == i18n::ConfidenceLevel::kHigh || level == i18n::ConfidenceLevel::kMedium)) {
    return i18n::ConfidenceLevel::kLow;
  }
  return level;
}

std::vector<std::wstring> InferPerfSuspectsFromResourceCorrelation(const std::vector<EventRow>& events, const std::vector<ResourceRow>& resources)
{
  // Correlate hitch timestamps with nearby resource loads and their providers (MO2).
  // Heuristic only; treat as "possible suspects", not proof.
  if (events.empty() || resources.empty()) {
    return {};
  }

  constexpr double kWindowBeforeMs = 1500.0;
  constexpr double kWindowAfterMs = 150.0;

  std::unordered_map<std::wstring, std::uint32_t> score;
  for (const auto& ev : events) {
    if (ev.type != static_cast<std::uint16_t>(skydiag::EventType::kPerfHitch)) {
      continue;
    }
    const double t = ev.t_ms;
    const double from = t - kWindowBeforeMs;
    const double to = t + kWindowAfterMs;

    for (const auto& rr : resources) {
      if (rr.t_ms < from || rr.t_ms > to) {
        continue;
      }
      for (const auto& p : rr.providers) {
        score[p] += 1;
      }
    }
  }

  struct Row
  {
    std::wstring name;
    std::uint32_t score = 0;
  };
  std::vector<Row> rows;
  rows.reserve(score.size());
  for (auto& [k, v] : score) {
    rows.push_back(Row{ std::move(k), v });
  }
  std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.score > b.score; });

  std::vector<std::wstring> out;
  out.reserve(std::min<std::size_t>(rows.size(), 5));
  for (const auto& r : rows) {
    out.push_back(r.name + L" (" + std::to_wstring(r.score) + L")");
    if (out.size() >= 5) {
      break;
    }
  }
  return out;
}

const AnalysisResult::CrashLoggerModReference* FirstCulpritObjectRef(const AnalysisResult& r)
{
  // A log that may be another crash's (an ambiguous pairing, or one whose
  // exception location differs from the dump's) names no culprit: its refs
  // stay a low clue, as its frames do (AddCrashLoggerSignals).
  if (r.crash_logger_pairing_ambiguous) {
    return nullptr;
  }
  for (const auto& ref : r.crash_logger_object_refs) {
    if (!crashlogger_core::IsLocationObjectTypeAscii(WideToUtf8(ref.best_object_type))) {
      return &ref;
    }
  }
  return nullptr;
}

bool FaultIsJumpToNoCode(const AnalysisResult& r)
{
  return r.fault_instruction.verdict == "null_jump" || r.fault_instruction.verdict == "bad_jump";
}

bool FaultJumpedIntoFreedCode(const AnalysisResult& r)
{
  return r.fault_instruction.verdict == "bad_jump" && r.fault_instruction.target_state == "freed";
}

std::wstring FaultCallSiteModule(const AnalysisResult& r)
{
  const auto& site = r.fault_instruction.call_site;
  const auto plus = site.find(L'+');
  return plus == std::wstring::npos ? std::wstring{} : site.substr(0, plus);
}

bool GameReachedWorld(const AnalysisResult& r)
{
  return std::any_of(r.events.begin(), r.events.end(), [](const EventRow& ev) {
    return ev.type == static_cast<std::uint16_t>(skydiag::EventType::kLoadEnd) ||
           ev.type == static_cast<std::uint16_t>(skydiag::EventType::kCellChange);
  });
}

const PluginRuleDiagnosis* FindMissingMasterDiagnosis(const AnalysisResult& r)
{
  for (const auto& pd : r.plugin_diagnostics) {
    if (pd.rule_id == "MISSING_MASTER") {
      return &pd;
    }
  }
  return nullptr;
}

bool IsActionableSuspect(const SuspectItem& s)
{
  return !minidump::IsKnownHookFramework(s.module_filename) &&
         !minidump::IsSystemishModuleAt(s.module_filename, s.module_path) &&
         !minidump::IsGameExeModule(s.module_filename);
}

const SuspectItem* FindFreezeDisplaySuspect(const AnalysisResult& r, const EvidenceBuildContext& ctx)
{
  if (ctx.mainThreadWaiter) {
    return &*ctx.mainThreadWaiter;
  }
  if (r.suspects.empty()) {
    return nullptr;
  }
  const auto& top = r.suspects.front();
  if (r.suspects_from_stackwalk || !minidump::IsPassiveHookModule(top.module_filename)) {
    return &top;
  }
  const auto actionable = std::find_if(r.suspects.begin(), r.suspects.end(), IsActionableSuspect);
  return actionable == r.suspects.end() ? nullptr : &*actionable;
}

const SuspectItem* FindStackSuspectForModule(const AnalysisResult& r, std::wstring_view filename)
{
  const auto wanted = InvariantLower(filename);
  const auto suspect = std::find_if(r.suspects.begin(), r.suspects.end(), [&](const SuspectItem& s) {
    return InvariantLower(s.module_filename) == wanted;
  });
  return suspect == r.suspects.end() ? nullptr : &*suspect;
}

i18n::ConfidenceLevel QuickAnswerConfidenceLevel(std::string_view likelihood)
{
  using i18n::ConfidenceLevel;
  if (likelihood == "high") {
    return ConfidenceLevel::kHigh;
  }
  if (likelihood == "medium") {
    return ConfidenceLevel::kMedium;
  }
  if (likelihood == "low") {
    return ConfidenceLevel::kLow;
  }
  return ConfidenceLevel::kUnknown;
}

std::wstring DialogNamedModuleDisplay(const ModalDialogWaitInfo& modal)
{
  if (modal.named_mod_name.empty() || modal.named_mod_name == modal.named_module_filename) {
    return modal.named_module_filename;
  }
  return modal.named_mod_name + L" (" + modal.named_module_filename + L")";
}

std::wstring DescribeDialogNamedFiles(const ModalDialogWaitInfo& modal, bool en)
{
  constexpr std::size_t kMaxNames = 5;
  if (!modal.named_module_filename.empty()) {
    return {};
  }
  if (modal.named_loaded_modules.size() >= 2u) {
    const auto names = JoinList(modal.named_loaded_modules, kMaxNames, L", ");
    return en ? (L"The error window names more than one mod file (" + names + L"), so no single mod is picked.")
              : (L"오류 창에 모드 파일이 여럿 적혀 있어(" + names + L") 하나로 정하지 않았습니다.");
  }
  if (!modal.named_unloaded_modules.empty()) {
    const auto names = JoinList(modal.named_unloaded_modules, kMaxNames, L", ");
    return en ? (L"The error window names " + names + L", which the game did not load.")
              : (L"오류 창에 적힌 " + names + L"은(는) 게임에 로드되지 않은 파일입니다.");
  }
  return {};
}

bool DumpModuleIsSystemish(const AnalysisResult& r, std::wstring_view filename)
{
  const std::wstring lower = WideLower(filename);
  std::wstring_view path;
  if (!r.fault_module_path.empty() && WideLower(r.fault_module_filename) == lower) {
    path = r.fault_module_path;
  } else if (!r.main_thread_lock_owner.top_module_path.empty() &&
             WideLower(r.main_thread_lock_owner.top_module) == lower) {
    path = r.main_thread_lock_owner.top_module_path;
  } else if (!r.main_thread_wait.blocked_module_path.empty() &&
             WideLower(r.main_thread_wait.blocked_module) == lower) {
    path = r.main_thread_wait.blocked_module_path;
  } else {
    for (const auto& s : r.suspects) {
      if (!s.module_path.empty() && WideLower(s.module_filename) == lower) {
        path = s.module_path;
        break;
      }
    }
  }
  return minidump::IsSystemishModuleAt(filename, path);
}

bool CandidateHasFamily(const ActionableCandidate& candidate, std::string_view familyId)
{
  return std::find(candidate.supporting_families.begin(), candidate.supporting_families.end(), familyId) !=
         candidate.supporting_families.end();
}

i18n::ConfidenceLevel CrashSuspectLevel(const AnalysisResult& r, const SuspectItem& suspect)
{
  if (const auto* candidate = FindActionableCandidateForModule(r, suspect.module_filename);
      candidate && candidate->confidence_level != i18n::ConfidenceLevel::kUnknown) {
    return candidate->confidence_level;
  }
  return suspect.confidence_level == i18n::ConfidenceLevel::kUnknown ? i18n::ConfidenceLevel::kMedium
                                                                      : suspect.confidence_level;
}

const ActionableCandidate* FindConflictPeer(const std::vector<ActionableCandidate>& candidates)
{
  if (candidates.size() < 2u) {
    return nullptr;
  }
  const auto& top = candidates[0];
  if (top.status_id != "conflicting") {
    return &candidates[1];
  }
  // Prefer a candidate that was itself marked conflicting.
  for (std::size_t i = 1u; i < candidates.size(); ++i) {
    if (candidates[i].has_conflict) {
      return &candidates[i];
    }
  }
  // When only candidates[0] was marked conflicting (e.g. the peer kept
  // "related" via corroborated stack+frame support), find the peer that
  // actually owns the conflicting signal family.
  for (const auto& family : top.conflicting_families) {
    const ActionableCandidate* best = nullptr;
    for (std::size_t i = 1u; i < candidates.size(); ++i) {
      const auto& cand = candidates[i];
      if (!CandidateHasFamily(cand, family)) {
        continue;
      }
      if (!best) {
        best = &cand;
      } else if (family == "actionable_stack" && cand.stack_weight > best->stack_weight) {
        best = &cand;
      }
    }
    if (best) {
      return best;
    }
  }
  return &candidates[1];
}

std::wstring DescribeCandidateFamily(std::string_view familyId, bool en)
{
  if (familyId == "crash_logger_frame") {
    return en ? L"Crash Logger frame" : L"Crash Logger 프레임";
  }
  if (familyId == "crash_logger_object_ref") {
    return en ? L"CrashLogger object ref" : L"CrashLogger 오브젝트 참조";
  }
  if (familyId == "actionable_stack") {
    return en ? L"actionable stack" : L"스택 분석";
  }
  if (familyId == "main_thread_waiter") {
    return en ? L"main-thread wait on the call stack" : L"콜스택에서 확인한 메인 스레드 대기";
  }
  if (familyId == "resource_provider") {
    return en ? L"near resource provider" : L"근처 리소스 제공 모드";
  }
  if (familyId == "history_repeat") {
    return en ? L"history repeat" : L"반복 이력";
  }
  if (familyId == "first_chance_context") {
    return en ? L"repeated first-chance context" : L"반복 선행 예외(first-chance)";
  }
  if (familyId == "hang_thread_group") {
    return en ? L"stable same-module thread group" : L"동일 모듈 정지 스레드 그룹";
  }
  if (familyId == "modal_dialog_owner") {
    return en ? L"modal dialog owner" : L"modal 대화상자 호출 모듈";
  }
  if (familyId == "hook_stub_owner") {
    return en ? L"hook stub owner" : L"후킹 점프 코드 주인";
  }
  if (familyId == "freed_hook_owner") {
    return en ? L"freed hook owner" : L"해제된 후킹 코드 주인";
  }
  return en ? L"other signal" : L"기타 신호";
}

std::wstring JoinCandidateFamilies(const ActionableCandidate& candidate, bool en)
{
  std::vector<std::wstring> labels;
  labels.reserve(candidate.supporting_families.size());
  for (const auto& family : candidate.supporting_families) {
    labels.push_back(DescribeCandidateFamily(family, en));
  }
  return labels.empty() ? (en ? L"limited evidence" : L"제한된 근거") : JoinList(labels, labels.size(), L" + ");
}

bool CandidateHasStandaloneCallstackSupport(const AnalysisResult& r, const ActionableCandidate& candidate)
{
  const auto has = [&](std::string_view family) { return CandidateHasFamily(candidate, family); };
  return r.suspects_from_stackwalk && has("actionable_stack") && !has("hang_thread_group") &&
         !has("crash_logger_frame") && !has("crash_logger_object_ref") && !has("resource_provider") &&
         candidate.stack_weight >= policy::kStackWeightForMedium;
}

bool CandidateMatchesModule(const ActionableCandidate& candidate, std::wstring_view module)
{
  if (candidate.module_filename.empty() || module.empty()) {
    return false;
  }
  return minidump::WideLower(candidate.module_filename) == minidump::WideLower(module);
}

std::wstring DescribeCrashLoggerFrameSupport(const AnalysisResult& r, const ActionableCandidate& candidate, bool en)
{
  if (r.crash_logger_direct_fault_eligible &&
      CandidateMatchesModule(candidate, r.crash_logger_direct_fault_module)) {
    return en ? L"Crash Logger frame first (direct DLL fault)" : L"Crash Logger 프레임(DLL 안에서 바로 난 예외)";
  }
  if (r.crash_logger_first_actionable_probable_eligible &&
      CandidateMatchesModule(candidate, r.crash_logger_first_actionable_probable_module)) {
    return en ? L"Crash Logger frame first (first actionable probable DLL frame)"
              : L"Crash Logger 프레임(첫 번째 유력 DLL 프레임)";
  }
  if (r.crash_logger_probable_streak_eligible &&
      CandidateMatchesModule(candidate, r.crash_logger_probable_streak_module)) {
    return en ? L"Crash Logger frame first (probable frame streak)" : L"Crash Logger 프레임(유력 DLL 프레임 연속)";
  }
  // Korean particles after this label assume it ends in "프레임" (이/과).
  return en ? L"Crash Logger frame first" : L"Crash Logger 프레임";
}

bool IsWeakFaultLocationOnlySuspect(const AnalysisResult& r, const EvidenceBuildContext& ctx)
{
  if (!ctx.isCrashLike || ctx.isHangLike || ctx.isSnapshotLike || !ctx.hasModule || ctx.isSystem || ctx.isGameExe ||
      ctx.isHookFramework) {
    return false;
  }
  if (r.suspects.empty() || !r.actionable_candidates.empty()) {
    return false;
  }

  return WideLower(r.suspects[0].module_filename) == WideLower(r.fault_module_filename);
}

bool IsWeakFaultLocationActionableCandidate(
  const AnalysisResult& r,
  const ActionableCandidate& candidate,
  const EvidenceBuildContext& ctx)
{
  if (!ctx.isCrashLike || ctx.isHangLike || ctx.isSnapshotLike || !ctx.hasModule || ctx.isSystem || ctx.isGameExe ||
      ctx.isHookFramework) {
    return false;
  }
  if (candidate.module_filename.empty() || WideLower(candidate.module_filename) != WideLower(r.fault_module_filename)) {
    return false;
  }
  if (candidate.has_conflict || candidate.status_id == "conflicting") {
    return false;
  }

  if (!CandidateHasFamily(candidate, "crash_logger_frame")) {
    return false;
  }

  const bool hasCrashLoggerObjectRef = CandidateHasFamily(candidate, "crash_logger_object_ref");
  const bool hasActionableStack = CandidateHasFamily(candidate, "actionable_stack");
  const bool hasQualifiedIndependentSupport =
    candidate.cross_validated && hasCrashLoggerObjectRef && hasActionableStack;
  return !hasQualifiedIndependentSupport;
}

std::wstring FaultPlace(const AnalysisResult& r, const EvidenceBuildContext& ctx)
{
  if (ctx.externalSoftware.empty()) {
    return ctx.en ? L"a Windows system DLL" : L"Windows 시스템 DLL";
  }
  return (ctx.en ? L"external software (" : L"외부 프로그램(") + ctx.externalSoftware + L", " +
    r.fault_module_filename + L")";
}

}  // namespace skydiag::dump_tool::internal
