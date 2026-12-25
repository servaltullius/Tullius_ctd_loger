#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <set>
#include <vector>

#include <nlohmann/json.hpp>

namespace skydiag {

struct WctCycleEvidence
{
  int cycles = 0;  // usable for classification
  bool consensus = false;
  bool transient = false;      // in one sample and not in the other
  bool single_sample = false;  // its chains were read in one sample only
  std::vector<std::uint32_t> tids;
};

// The top-level threads array is just the first usable pass. A cycle from
// either pass alone is an observation, not evidence of a persistent wait.
inline WctCycleEvidence AssessWctCycles(const nlohmann::json& wct)
{
  WctCycleEvidence result{};
  const auto validTid = [](const nlohmann::json& value) -> std::uint32_t {
    if (!value.is_number_unsigned()) return 0;
    const auto tid = value.get<std::uint64_t>();
    return tid <= (std::numeric_limits<std::uint32_t>::max)() ? static_cast<std::uint32_t>(tid) : 0;
  };
  const auto collect = [&](const nlohmann::json& pass, std::set<std::uint32_t>& tids) {
    const auto threads = pass.find("threads");
    int count = 0;
    if (threads != pass.end() && threads->is_array()) {
      for (const auto& t : *threads) {
        const auto cycle = t.find("isCycle");
        if (cycle == t.end() || !cycle->is_boolean() || !cycle->get<bool>()) continue;
        ++count;
        if (const auto tid = t.find("tid"); tid != t.end() && validTid(*tid)) tids.insert(validTid(*tid));
      }
    }
    return count;
  };

  // Threads whose chain the helper had no time to read (ADR-0052). One with an
  // error had ended.
  const auto collectUnread = [&](const nlohmann::json& pass, std::set<std::uint32_t>& tids) {
    const auto threads = pass.find("threads");
    if (threads == pass.end() || !threads->is_array()) return;
    for (const auto& t : *threads) {
      const auto read = t.find("chainRead");
      if (read == t.end() || !read->is_boolean() || read->get<bool>() || t.contains("error")) continue;
      if (const auto tid = t.find("tid"); tid != t.end() && validTid(*tid)) tids.insert(validTid(*tid));
    }
  };

  const auto passes = wct.find("passes");
  if (passes != wct.end() && passes->is_array() && passes->size() >= 2) {
    std::set<std::uint32_t> seen, repeated, unread;
    bool observed = false;
    for (const auto& pass : *passes) {
      if (const auto usable = pass.find("capture_usable");
          usable != pass.end() && usable->is_boolean() && !usable->get<bool>()) continue;
      std::set<std::uint32_t> sample;
      if (collect(pass, sample)) observed = true;
      collectUnread(pass, unread);
      for (auto tid : sample) {
        if (!seen.insert(tid).second) repeated.insert(tid);
      }
    }
    result.tids.assign(repeated.begin(), repeated.end());
    result.cycles = static_cast<int>(result.tids.size());
    result.consensus = !repeated.empty();
    const bool wentAway = std::any_of(seen.begin(), seen.end(), [&](std::uint32_t tid) {
      return repeated.count(tid) == 0 && unread.count(tid) == 0;
    });
    result.transient = observed && (seen.empty() || wentAway);
    result.single_sample = observed && !result.transient && repeated.empty();
    return result;
  }

  // Older helpers may have only a top-level list, or the aggregate fields
  // without raw samples. Retain their signal and disclose the single sample.
  std::set<std::uint32_t> primary;
  result.cycles = collect(wct, primary);
  const auto consensus = wct.find("cycle_consensus");
  result.consensus = consensus != wct.end() && consensus->is_boolean() && consensus->get<bool>();
  const auto count = wct.find("capture_passes");
  if (count != wct.end() && validTid(*count) >= 2) {
    if (!result.consensus) {
      result.transient = result.cycles != 0;
      result.cycles = 0;
      return result;
    }
    if (const auto ids = wct.find("repeated_cycle_tids"); ids != wct.end() && ids->is_array()) {
      std::set<std::uint32_t> repeated;
      for (const auto& id : *ids) {
        if (const auto tid = validTid(id)) repeated.insert(tid);
      }
      result.transient = primary.size() > repeated.size();
      primary = std::move(repeated);
      result.cycles = static_cast<int>(primary.size());
      result.consensus = !primary.empty();
    }
  } else {
    result.single_sample = result.cycles != 0;
  }
  result.tids.assign(primary.begin(), primary.end());
  return result;
}

}  // namespace skydiag
