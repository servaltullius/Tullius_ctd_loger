#include "EvidenceBuilderPrivate.h"

#include <algorithm>
#include <cwchar>
#include <limits>
#include <unordered_map>

#include <nlohmann/json.hpp>

#include "SkyrimDiagShared.h"
#include "WctTypes.h"

namespace skydiag::dump_tool::internal {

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
  const auto infinity = std::numeric_limits<double>::infinity();
  return ComputeHitchSummaryInRange(events, -infinity, infinity);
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

static std::vector<std::wstring> FormatTopProviderScores(const std::unordered_map<std::wstring, std::uint32_t>& score)
{
  struct Row
  {
    std::wstring name;
    std::uint32_t score = 0;
  };
  std::vector<Row> rows;
  rows.reserve(score.size());
  for (const auto& [k, v] : score) {
    rows.push_back(Row{ k, v });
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

  return FormatTopProviderScores(score);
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

  return FormatTopProviderScores(score);
}

}  // namespace skydiag::dump_tool::internal
