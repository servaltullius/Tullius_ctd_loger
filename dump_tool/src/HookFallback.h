#pragma once

#include "AnalyzerScoringPolicy.h"
#include "MinidumpUtil.h"

#include <algorithm>
#include <vector>

namespace skydiag::dump_tool::internal {

template <class Row>
bool PromoteHookFallback(
  std::vector<Row>& rows, const std::vector<minidump::ModuleInfo>& modules,
  const policy::HookFallbackThresholds& thresholds)
{
  if (rows.size() <= 1 || !modules[rows.front().modIndex].is_known_hook_framework) {
    return false;
  }
  const auto fallback = std::find_if(rows.begin() + 1, rows.end(), [&](const Row& row) {
    return !modules[row.modIndex].is_known_hook_framework;
  });
  if (fallback == rows.end()) {
    return false;
  }
  const bool topIsPassiveHook = minidump::IsPassiveHookModule(modules[rows.front().modIndex].filename);
  const auto minimumScore = topIsPassiveHook ? thresholds.passiveMinScore : thresholds.otherMinScore;
  if (!policy::ShouldPromoteHookFallback(rows.front().score, fallback->score, minimumScore, thresholds.nearTie)) {
    return false;
  }
  std::iter_swap(rows.begin(), fallback);
  return true;
}

}  // namespace skydiag::dump_tool::internal
