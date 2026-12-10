#include "AnalyzerInternals.h"

#include <algorithm>
#include <cstring>
#include <unordered_map>

#include "MinidumpUtil.h"
#include "SkyrimDiagShared.h"

namespace skydiag::dump_tool::internal {
namespace {

std::uint64_t FirstChanceSignature(const EventRow& event, const std::wstring& moduleName)
{
  std::uint64_t signature = event.a;
  signature ^= (event.b << 1);
  signature ^= std::hash<std::wstring>{}(moduleName);
  return signature;
}

}  // namespace

FirstChanceSummary BuildFirstChanceSummary(
  const std::vector<EventRow>& events,
  bool loadingContext,
  std::optional<double> captureMs)
{
  FirstChanceSummary summary{};
  if (events.empty()) {
    return summary;
  }

  double maxMs = 0.0;
  for (const auto& event : events) {
    maxMs = std::max(maxMs, event.t_ms);
  }
  const double windowMs = loadingContext ? 8000.0 : 5000.0;
  const double cutoffMs = std::max(0.0, captureMs.value_or(maxMs) - windowMs);

  std::unordered_map<std::uint64_t, std::uint32_t> signatureHits;
  std::unordered_map<std::wstring, std::uint32_t> moduleHits;
  for (const auto& event : events) {
    if (event.t_ms < cutoffMs || (captureMs && event.t_ms > *captureMs)) {
      continue;
    }
    if (event.type != static_cast<std::uint16_t>(skydiag::EventType::kFirstChanceException)) {
      continue;
    }

    ++summary.recent_count;
    if (loadingContext) {
      ++summary.loading_window_count;
    }

    const auto moduleName = DecodePackedShortText(event.b, event.c, event.d, /*isUtf8=*/true);
    ++signatureHits[FirstChanceSignature(event, moduleName)];
    if (IsActionableModuleName(moduleName)) {
      ++moduleHits[moduleName];
    }
  }

  summary.unique_signature_count = static_cast<std::uint32_t>(signatureHits.size());
  for (const auto& [_, count] : signatureHits) {
    if (count > 1u) {
      ++summary.repeated_signature_count;
    }
  }

  std::vector<std::pair<std::wstring, std::uint32_t>> rankedModules(moduleHits.begin(), moduleHits.end());
  std::sort(rankedModules.begin(), rankedModules.end(), [](const auto& lhs, const auto& rhs) {
    if (lhs.second != rhs.second) {
      return lhs.second > rhs.second;
    }
    return lhs.first < rhs.first;
  });
  for (const auto& [moduleName, _] : rankedModules) {
    summary.recent_non_system_modules.push_back(moduleName);
    if (summary.recent_non_system_modules.size() >= 4u) {
      break;
    }
  }

  summary.has_context = summary.recent_count > 0u;
  return summary;
}

}  // namespace skydiag::dump_tool::internal
