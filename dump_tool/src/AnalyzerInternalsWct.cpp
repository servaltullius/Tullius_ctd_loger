#include "WctTypes.h"
#include "JsonValue.h"

#include <algorithm>
#include <iterator>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#include <nlohmann/json.hpp>

#include "SkyrimDiagWctWait.h"
#include "SkyrimDiagWctCycles.h"

namespace skydiag::dump_tool::internal {
namespace {

struct ThreadWaitState
{
  std::uint32_t object_status = 0;
  std::uint64_t wait_start_tick = 0;
};

// The queried thread's own node: WCT lists it first, before the objects it
// waits on and their owner threads.
ThreadWaitState ReadOwnWaitState(const nlohmann::json& thread, std::uint32_t tid)
{
  const auto nodesIt = thread.find("nodes");
  if (nodesIt == thread.end() || !nodesIt->is_array() || nodesIt->empty() || !nodesIt->front().is_object()) {
    return {};
  }
  const auto& node = nodesIt->front();
  const auto thIt = node.find("thread");
  if (thIt == node.end() || !thIt->is_object()) {
    return {};
  }
  const auto idIt = thIt->find("threadId");
  if (idIt != thIt->end() && idIt->is_number_unsigned() && idIt->get<std::uint32_t>() != tid) {
    return {};
  }
  ThreadWaitState state{};
  state.object_status = JsonValueOr(node, "objectStatus", 0u);
  state.wait_start_tick = JsonValueOr(*thIt, "waitTime", 0ull);
  return state;
}

WctLongestWaiter FindLongestWaiter(const nlohmann::json& threads)
{
  WctLongestWaiter waiter;
  if (!threads.is_array()) {
    return waiter;
  }
  for (const auto& t : threads) {
    if (!t.is_object()) {
      continue;
    }
    const auto tid = JsonValueOr(t, "tid", 0u);
    const auto state = ReadOwnWaitState(t, tid);
    waiter.Observe(tid, state.object_status, state.wait_start_tick);
  }
  return waiter;
}

// The same longest waiter in both passes. Helpers before this rule picked the
// thread with the latest wait start, so the flag they wrote is recomputed from
// the passes they recorded; nullopt when the capture has no two passes.
std::optional<bool> LongestWaiterConsensusFromPasses(const nlohmann::json& j)
{
  const auto passesIt = j.find("passes");
  if (passesIt == j.end() || !passesIt->is_array() || passesIt->size() < 2u) {
    return std::nullopt;
  }
  WctLongestWaiter waiters[2];
  for (std::size_t i = 0; i < 2u; ++i) {
    const auto& pass = (*passesIt)[i];
    if (!pass.is_object() || !JsonValueOr(pass, "capture_usable", false)) {
      return false;
    }
    const auto threadsIt = pass.find("threads");
    if (threadsIt == pass.end()) {
      return false;
    }
    waiters[i] = FindLongestWaiter(*threadsIt);
  }
  return waiters[0].tid() != 0u && waiters[0].tid() == waiters[1].tid();
}

const nlohmann::json* FindThreadEntry(const nlohmann::json& threads, std::uint32_t tid)
{
  if (!threads.is_array()) {
    return nullptr;
  }
  for (const auto& t : threads) {
    if (t.is_object() && JsonValueOr(t, "tid", 0u) == tid) {
      return &t;
    }
  }
  return nullptr;
}

std::uint32_t NodeThreadId(const nlohmann::json& node)
{
  if (!node.is_object()) {
    return 0u;
  }
  const auto thIt = node.find("thread");
  if (thIt == node.end() || !thIt->is_object()) {
    return 0u;
  }
  const auto idIt = thIt->find("threadId");
  return (idIt != thIt->end() && idIt->is_number_unsigned()) ? idIt->get<std::uint32_t>() : 0u;
}

// The node's thread.processId; nullopt when WCT left it out.
std::optional<std::uint32_t> NodeProcessId(const nlohmann::json& node)
{
  const auto thIt = node.find("thread");
  if (thIt == node.end() || !thIt->is_object()) {
    return std::nullopt;
  }
  const auto pidIt = thIt->find("processId");
  if (pidIt == thIt->end() || !pidIt->is_number_unsigned()) {
    return std::nullopt;
  }
  return pidIt->get<std::uint32_t>();
}

struct ChainLock
{
  bool found = false;
  std::uint32_t object_type = 0;
  std::uint32_t owner_tid = 0;
};

// The waiter's own chain: [waiter thread] -> [owned critical section or
// mutex] -> [owner A] -> [what A waits on] -> [thread B] -> ... The owner is
// the last thread node of the chain, where the wait ends (B when A waits on a
// lock B holds). A thread in another process (a named mutex an overlay or
// launcher holds) ends the walk: the owner is the last thread before it, and
// no one when the lock's direct owner is already outside the game.
ChainLock ReadChainLock(const nlohmann::json& threads, std::uint32_t waiterTid)
{
  const auto* entry = FindThreadEntry(threads, waiterTid);
  if (!entry || JsonValueOr(*entry, "isCycle", false)) {
    return {};
  }
  const auto nodesIt = entry->find("nodes");
  if (nodesIt == entry->end() || !nodesIt->is_array() || nodesIt->size() < 2u ||
      NodeThreadId((*nodesIt)[0]) != waiterTid) {
    return {};
  }
  const auto& object = (*nodesIt)[1];
  if (!object.is_object()) {
    return {};
  }
  const auto type = JsonValueOr(object, "objectType", 0u);
  if ((type != kWctObjectTypeCriticalSection && type != kWctObjectTypeMutex) ||
      JsonValueOr(object, "objectStatus", 0u) != kWctObjectStatusOwned) {
    return {};
  }
  ChainLock lock{};
  lock.found = true;
  lock.object_type = type;
  const auto waiterPid = NodeProcessId((*nodesIt)[0]);
  for (std::size_t i = 2; i < nodesIt->size(); ++i) {
    const auto& node = (*nodesIt)[i];
    if (!node.is_object() || JsonValueOr(node, "objectType", 0u) != kWctObjectTypeThread) {
      continue;
    }
    const auto pid = NodeProcessId(node);
    if (waiterPid && pid && *pid != *waiterPid) {
      break;
    }
    const auto tid = NodeThreadId(node);
    if (tid != 0u) {
      lock.owner_tid = tid;
    }
  }
  return lock;
}

// The thread's entry has only its own node and that node is blocked: WCT
// found nothing it waits on. An entry whose chain the helper had no time to
// read (ADR-0052) does not say that.
bool IsBlockedWithoutWaitObject(const nlohmann::json& threads, std::uint32_t tid)
{
  const auto* entry = FindThreadEntry(threads, tid);
  if (!entry || !JsonValueOr(*entry, "chainRead", true)) {
    return false;
  }
  const auto nodesIt = entry->find("nodes");
  return nodesIt != entry->end() && nodesIt->is_array() && nodesIt->size() == 1u &&
         NodeThreadId(nodesIt->front()) == tid &&
         JsonValueOr(nodesIt->front(), "objectStatus", 0u) == kWctObjectStatusBlocked;
}

// The deadlock that a chain marked isCycle runs into. The chain ends where it
// meets a thread for the second time: [T0, lock, T1, lock, T0] from a thread in
// the deadlock, [T3, lock, T1, lock, T2, lock, T1] from one that waits behind
// it. Starts at the lowest thread id, so every chain gives the same list. Empty
// when the chain does not come back to a thread.
std::vector<WctCycleThread> ReadChainCycle(const nlohmann::json& entry)
{
  const auto nodesIt = entry.find("nodes");
  if (nodesIt == entry.end() || !nodesIt->is_array()) {
    return {};
  }
  std::vector<WctCycleThread> path;
  for (const auto& node : *nodesIt) {
    const auto tid = NodeThreadId(node);
    if (tid == 0u) {
      if (!path.empty() && node.is_object()) {
        path.back().object_type = JsonValueOr(node, "objectType", 0u);
      }
      continue;
    }
    const auto first = std::ranges::find(path, tid, &WctCycleThread::tid);
    if (first == path.end()) {
      path.push_back({ tid, 0u });
      continue;
    }
    path.erase(path.begin(), first);
    std::ranges::rotate(path, std::ranges::min_element(path, {}, &WctCycleThread::tid));
    return path;
  }
  return {};
}

// Fills wait_cycles, cycle_thread_ids and behind_cycle_tids from the chains of
// the threads marked isCycle (markedTids). They are marked in every sample, and
// the helper repeats one of the samples at the top level.
void ReadWaitCycles(const nlohmann::json& wct, const std::vector<std::uint32_t>& markedTids, WctFreezeSummary& summary)
{
  const auto threadsIt = wct.find("threads");
  for (const auto tid : markedTids) {
    const auto* entry = threadsIt != wct.end() ? FindThreadEntry(*threadsIt, tid) : nullptr;
    auto cycle = entry ? ReadChainCycle(*entry) : std::vector<WctCycleThread>{};
    if (!cycle.empty() && std::ranges::find(summary.wait_cycles, cycle) == summary.wait_cycles.end()) {
      summary.wait_cycles.push_back(std::move(cycle));
    }
  }
  if (summary.wait_cycles.empty()) {
    // A capture without the chains (or with chains longer than WCT returns)
    // does not say who is in the deadlock, so every marked thread counts.
    for (const auto tid : markedTids) {
      summary.wait_cycles.push_back({ WctCycleThread{ tid, 0u } });
    }
  }
  for (const auto& cycle : summary.wait_cycles) {
    for (const auto& thread : cycle) {
      if (std::ranges::find(summary.cycle_thread_ids, thread.tid) == summary.cycle_thread_ids.end()) {
        summary.cycle_thread_ids.push_back(thread.tid);
      }
    }
  }
  std::ranges::copy_if(markedTids, std::back_inserter(summary.behind_cycle_tids), [&](std::uint32_t tid) {
    return std::ranges::find(summary.cycle_thread_ids, tid) == summary.cycle_thread_ids.end();
  });
}

struct CachedWctEntry
{
  std::string raw;
  bool valid_object = false;
  nlohmann::json doc;
  bool summary_computed = false;
  std::optional<WctFreezeSummary> summary;
};

constexpr std::size_t kMaxCachedWctBytes = std::size_t{ 4 } * 1024u * 1024u;

CachedWctEntry* GetOrParseCachedWct(std::string_view wctJsonUtf8, CachedWctEntry& uncachedOut)
{
  if (wctJsonUtf8.empty()) {
    return nullptr;
  }
  const auto populate = [](CachedWctEntry& entry, std::string_view text, bool storeRaw) {
    entry.raw.clear();
    if (storeRaw) {
      entry.raw.assign(text.data(), text.size());
    }
    entry.valid_object = false;
    entry.summary_computed = false;
    entry.summary.reset();
    entry.doc = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (!entry.doc.is_discarded() && entry.doc.is_object()) {
      entry.valid_object = true;
    } else {
      entry.doc = nlohmann::json{};
    }
  };
  if (wctJsonUtf8.size() > kMaxCachedWctBytes) {
    populate(uncachedOut, wctJsonUtf8, /*storeRaw=*/false);
    return uncachedOut.valid_object ? &uncachedOut : nullptr;
  }
  thread_local CachedWctEntry tlsCache;
  if (tlsCache.raw != wctJsonUtf8) {
    populate(tlsCache, wctJsonUtf8, /*storeRaw=*/true);
  }
  return tlsCache.valid_object ? &tlsCache : nullptr;
}

WctFreezeSummary BuildWctFreezeSummaryFromObject(const nlohmann::json& j)
{
  WctFreezeSummary summary{};
  summary.has = true;
  summary.capture_passes = JsonValueOr(j, "capture_passes", 0u);
  const auto cycles = AssessWctCycles(j);
  summary.cycles = cycles.cycles;
  summary.cycle_consensus = cycles.consensus;
  ReadWaitCycles(j, cycles.tids, summary);
  summary.transient_cycle = cycles.transient;
  summary.single_sample_cycle = cycles.single_sample;
  if (cycles.consensus) summary.repeated_cycle_tids = cycles.tids;
  summary.consistent_loading_signal = JsonValueOr(j, "consistent_loading_signal", false);
  summary.longest_wait_tid_consensus =
    LongestWaiterConsensusFromPasses(j).value_or(JsonValueOr(j, "longest_wait_tid_consensus", false));

  const auto threadsIt = j.find("threads");
  if (threadsIt != j.end() && threadsIt->is_array()) {
    summary.threads = static_cast<int>(threadsIt->size());
    summary.unread_chains = static_cast<int>(std::count_if(threadsIt->begin(), threadsIt->end(), [](const auto& t) {
      return t.is_object() && !JsonValueOr(t, "chainRead", true) && !t.contains("error");
    }));
    const auto waiter = FindLongestWaiter(*threadsIt);
    summary.longest_wait_tid = waiter.tid();
    summary.longest_wait_start_tick = waiter.wait_start_tick();
  }

  const auto dialogsIt = j.find("modal_dialogs");
  if (dialogsIt != j.end() && dialogsIt->is_array()) {
    summary.modal_dialogs_captured = true;
    for (const auto& d : *dialogsIt) {
      if (!d.is_object()) {
        continue;
      }
      const auto tidIt = d.find("tid");
      if (tidIt == d.end() || !tidIt->is_number_unsigned()) {
        continue;
      }
      WctModalDialog dialog{};
      dialog.tid = tidIt->get<std::uint32_t>();
      if (dialog.tid == 0u) {
        continue;
      }
      if (const auto it = d.find("title"); it != d.end() && it->is_string()) {
        dialog.title = it->get<std::string>();
      }
      if (const auto it = d.find("text"); it != d.end() && it->is_string()) {
        dialog.text = it->get<std::string>();
      }
      if (const auto it = d.find("has_owner"); it != d.end() && it->is_boolean()) {
        dialog.has_owner = it->get<bool>();
      }
      if (const auto it = d.find("owner_disabled"); it != d.end() && it->is_boolean()) {
        dialog.owner_disabled = it->get<bool>();
      }
      summary.modal_dialogs.push_back(std::move(dialog));
    }
  }

  const auto capIt = j.find("capture");
  if (capIt != j.end() && capIt->is_object()) {
    summary.has_capture = true;
    summary.capture_kind = JsonValueOr(*capIt, "kind", std::string{});
    summary.secondsSinceHeartbeat = JsonValueOr(*capIt, "secondsSinceHeartbeat", 0.0);
    summary.thresholdSec = JsonValueOr(*capIt, "thresholdSec", 0u);
    summary.isLoading = JsonValueOr(*capIt, "isLoading", false);
    summary.gameWindow = ParseWctGameWindowState(*capIt);
    summary.gameWindow.tid = JsonValueOr(*capIt, "windowThreadId", 0u);
    summary.gameWindow.cpu100ns = JsonUnsigned(*capIt, "windowThreadCpu100ns");
    const auto age = capIt->find("secondsSinceHeartbeat");
    summary.heartbeat_age_known = age != capIt->end() && age->is_number() && summary.secondsSinceHeartbeat >= 0.;
    summary.pss_snapshot_requested = JsonValueOr(*capIt, "pss_snapshot_requested", false);
    summary.pss_snapshot_used = JsonValueOr(*capIt, "pss_snapshot_used", false);
    summary.pss_snapshot_capture_ms = JsonValueOr(*capIt, "pss_snapshot_capture_ms", 0u);
    summary.pss_snapshot_status = JsonValueOr(*capIt, "pss_snapshot_status", std::string{});
    summary.dump_transport = JsonValueOr(*capIt, "dump_transport", std::string{});
    summary.suggestsHang = CaptureSuggestsHang(
      summary.capture_kind, summary.secondsSinceHeartbeat, summary.thresholdSec, summary.gameWindow);
  }

  return summary;
}

std::uint32_t CountStableContextSwitchesFromJson(
  const nlohmann::json& json,
  const std::vector<std::uint32_t>& targetTids)
{
  const auto passesIt = json.find("passes");
  if (passesIt == json.end() || !passesIt->is_array() || passesIt->size() < 2u) {
    return 0u;
  }

  const std::unordered_set<std::uint32_t> targets(targetTids.begin(), targetTids.end());
  const auto readPass = [&](const nlohmann::json& pass) {
    std::unordered_map<std::uint32_t, std::uint64_t> switchesByTid;
    if (!pass.is_object() || !JsonValueOr(pass, "capture_usable", false)) {
      return switchesByTid;
    }
    const auto threadsIt = pass.find("threads");
    if (threadsIt == pass.end() || !threadsIt->is_array()) {
      return switchesByTid;
    }
    for (const auto& thread : *threadsIt) {
      if (!thread.is_object()) {
        continue;
      }
      const std::uint32_t tid = JsonValueOr(thread, "tid", 0u);
      if (tid == 0u || !targets.contains(tid)) {
        continue;
      }
      const auto nodesIt = thread.find("nodes");
      if (nodesIt == thread.end() || !nodesIt->is_array()) {
        continue;
      }
      for (const auto& node : *nodesIt) {
        if (!node.is_object()) {
          continue;
        }
        const auto threadIt = node.find("thread");
        if (threadIt == node.end() || !threadIt->is_object()) {
          continue;
        }
        const auto threadIdIt = threadIt->find("threadId");
        const auto switchesIt = threadIt->find("contextSwitches");
        if (threadIdIt == threadIt->end() || !threadIdIt->is_number_unsigned() ||
            switchesIt == threadIt->end() || !switchesIt->is_number_unsigned() ||
            threadIdIt->get<std::uint32_t>() != tid) {
          continue;
        }
        switchesByTid[tid] = switchesIt->get<std::uint64_t>();
        break;
      }
    }
    return switchesByTid;
  };

  const auto first = readPass(passesIt->front());
  const auto last = readPass(passesIt->back());
  std::uint32_t stable = 0u;
  for (const auto tid : targets) {
    const auto firstIt = first.find(tid);
    const auto lastIt = last.find(tid);
    if (firstIt != first.end() && lastIt != last.end() && firstIt->second == lastIt->second) {
      ++stable;
    }
  }
  return stable;
}

}  // namespace

std::optional<WctLockOwner> FindWctLockOwner(std::string_view wctJsonUtf8, std::uint32_t waiterTid)
{
  if (wctJsonUtf8.empty() || waiterTid == 0u) {
    return std::nullopt;
  }
  try {
    CachedWctEntry uncached;
    const auto* entry = GetOrParseCachedWct(wctJsonUtf8, uncached);
    if (!entry) {
      return std::nullopt;
    }
    const auto& j = entry->doc;
    const auto threadsIt = j.find("threads");
    if (threadsIt == j.end()) {
      return std::nullopt;
    }
    const auto lock = ReadChainLock(*threadsIt, waiterTid);
    if (!lock.found) {
      return std::nullopt;
    }
    WctLockOwner owner{};
    owner.object_type = lock.object_type;
    owner.owner_tid = lock.owner_tid == waiterTid ? 0u : lock.owner_tid;
    if (owner.owner_tid == 0u) {
      return owner;
    }

    owner.owner_blocked_without_wait_object = IsBlockedWithoutWaitObject(*threadsIt, owner.owner_tid);
    const auto passesIt = j.find("passes");
    if (passesIt != j.end() && passesIt->is_array() && passesIt->size() >= 2u) {
      bool agree = true;
      for (std::size_t i = 0; i < 2u; ++i) {
        const auto& pass = (*passesIt)[i];
        if (!pass.is_object() || !JsonValueOr(pass, "capture_usable", false)) {
          agree = false;
          continue;
        }
        const auto passThreadsIt = pass.find("threads");
        if (passThreadsIt == pass.end()) {
          agree = false;
          continue;
        }
        if (ReadChainLock(*passThreadsIt, waiterTid).owner_tid != owner.owner_tid) {
          agree = false;
        }
        if (FindThreadEntry(*passThreadsIt, owner.owner_tid) &&
            !IsBlockedWithoutWaitObject(*passThreadsIt, owner.owner_tid)) {
          owner.owner_blocked_without_wait_object = false;
        }
      }
      owner.confirmed = agree;
    }
    owner.owner_context_switches_stable =
      CountStableContextSwitchesFromJson(j, { owner.owner_tid }) == 1u;
    return owner;
  } catch (...) {
    return std::nullopt;
  }
}

std::optional<WctFreezeSummary> TryParseWctFreezeSummary(std::string_view wctJsonUtf8)
{
  if (wctJsonUtf8.empty()) {
    return std::nullopt;
  }

  try {
    CachedWctEntry uncached;
    auto* entry = GetOrParseCachedWct(wctJsonUtf8, uncached);
    if (!entry) {
      return std::nullopt;
    }
    if (entry != &uncached) {
      if (!entry->summary_computed) {
        entry->summary = BuildWctFreezeSummaryFromObject(entry->doc);
        entry->summary_computed = true;
      }
      return entry->summary;
    }
    return BuildWctFreezeSummaryFromObject(entry->doc);
  } catch (...) {
    return std::nullopt;
  }
}

std::vector<std::uint32_t> ExtractWctCandidateThreadIds(std::string_view wctJsonUtf8, std::size_t maxN)
{
  std::vector<std::uint32_t> tids;
  if (wctJsonUtf8.empty()) {
    return tids;
  }

  try {
    const auto freeze = TryParseWctFreezeSummary(wctJsonUtf8);
    if (!freeze || !freeze->has) {
      return tids;
    }
    if (!freeze->cycle_thread_ids.empty()) {
      return freeze->cycle_thread_ids;
    }

    CachedWctEntry uncached;
    const auto* entry = GetOrParseCachedWct(wctJsonUtf8, uncached);
    if (!entry) {
      return tids;
    }
    const auto& j = entry->doc;
    const auto it = j.find("threads");
    if (it == j.end() || !it->is_array()) {
      return tids;
    }
    struct Row
    {
      std::uint32_t tid = 0;
      std::uint64_t waitTime = 0;
    };
    std::vector<Row> nonCycle;

    for (const auto& t : *it) {
      if (!t.is_object()) {
        continue;
      }
      const auto tid = JsonValueOr(t, "tid", 0u);
      if (tid == 0u) {
        continue;
      }

      std::uint64_t waitTime = 0;
      const auto nodesIt = t.find("nodes");
      if (nodesIt != t.end() && nodesIt->is_array()) {
        for (const auto& node : *nodesIt) {
          if (!node.is_object()) {
            continue;
          }
          const auto thIt = node.find("thread");
          if (thIt == node.end() || !thIt->is_object()) {
            continue;
          }
          waitTime = std::max<std::uint64_t>(waitTime, JsonValueOr(*thIt, "waitTime", 0ull));
        }
      }
      nonCycle.push_back(Row{ tid, waitTime });
    }

    // Otherwise a best-effort order, kept from before: the newest wait start
    // first. The earliest ticks are not the stall either (idle pools, or the
    // threads a process-wide suspend restarted at one tick; SkyrimDiagWctWait.h).
    if (maxN == 0) {
      return tids;
    }
    std::sort(nonCycle.begin(), nonCycle.end(), [](const Row& a, const Row& b) {
      if (a.waitTime != b.waitTime) {
        return a.waitTime > b.waitTime;
      }
      return a.tid < b.tid;
    });
    for (const auto& r : nonCycle) {
      if (r.tid == 0u) {
        continue;
      }
      tids.push_back(r.tid);
      if (tids.size() >= maxN) {
        break;
      }
    }
  } catch (...) {
    return tids;
  }
  return tids;
}

std::uint32_t CountWctThreadsWithStableContextSwitches(
  std::string_view wctJsonUtf8,
  const std::vector<std::uint32_t>& targetTids)
{
  if (wctJsonUtf8.empty() || targetTids.empty()) {
    return 0u;
  }

  try {
    CachedWctEntry uncached;
    const auto* entry = GetOrParseCachedWct(wctJsonUtf8, uncached);
    if (!entry) {
      return 0u;
    }
    return CountStableContextSwitchesFromJson(entry->doc, targetTids);
  } catch (...) {
    return 0u;
  }
}

std::vector<std::uint32_t> FindWctThreadsRunningInBothPasses(
  std::string_view wctJsonUtf8,
  const std::vector<std::uint32_t>& targetTids)
{
  std::vector<std::uint32_t> running;
  if (wctJsonUtf8.empty() || targetTids.empty()) {
    return running;
  }
  try {
    CachedWctEntry uncached;
    const auto* entry = GetOrParseCachedWct(wctJsonUtf8, uncached);
    if (!entry) {
      return running;
    }
    const auto& json = entry->doc;
    const auto passesIt = json.find("passes");
    if (passesIt == json.end() || !passesIt->is_array() || passesIt->size() < 2u) {
      return running;
    }
    // The thread's own node (listed first) is Running in this usable pass.
    const auto runningIn = [](const nlohmann::json& pass, std::uint32_t tid) {
      if (!pass.is_object() || !JsonValueOr(pass, "capture_usable", false)) {
        return false;
      }
      const auto threadsIt = pass.find("threads");
      if (threadsIt == pass.end()) {
        return false;
      }
      const auto* entry = FindThreadEntry(*threadsIt, tid);
      if (!entry) {
        return false;
      }
      const auto nodesIt = entry->find("nodes");
      if (nodesIt == entry->end() || !nodesIt->is_array() || nodesIt->empty()) {
        return false;
      }
      const auto& node = nodesIt->front();
      return NodeThreadId(node) == tid && JsonValueOr(node, "objectStatus", 0u) == kWctObjectStatusRunning;
    };
    for (const auto tid : targetTids) {
      if (tid == 0u || std::find(running.begin(), running.end(), tid) != running.end()) {
        continue;
      }
      if (runningIn(passesIt->front(), tid) && runningIn(passesIt->back(), tid)) {
        running.push_back(tid);
      }
    }
  } catch (...) {
    running.clear();
  }
  return running;
}

std::vector<std::uint32_t> FindWctActivelyRunningThreads(
  std::string_view wctJsonUtf8,
  const std::vector<std::uint32_t>& targetTids)
{
  std::vector<std::uint32_t> active;
  if (wctJsonUtf8.empty() || targetTids.empty()) {
    return active;
  }
  try {
    CachedWctEntry uncached;
    const auto* entry = GetOrParseCachedWct(wctJsonUtf8, uncached);
    if (!entry) {
      return active;
    }
    const auto& json = entry->doc;
    const auto passesIt = json.find("passes");
    if (passesIt == json.end() || !passesIt->is_array() || passesIt->size() < 2u) {
      return active;
    }
    const auto readRunningSwitches = [](const nlohmann::json& pass, std::uint32_t tid) -> std::optional<std::uint64_t> {
      if (!pass.is_object() || !JsonValueOr(pass, "capture_usable", false)) {
        return std::nullopt;
      }
      const auto threadsIt = pass.find("threads");
      if (threadsIt == pass.end()) {
        return std::nullopt;
      }
      const auto* entry = FindThreadEntry(*threadsIt, tid);
      if (!entry) {
        return std::nullopt;
      }
      const auto nodesIt = entry->find("nodes");
      if (nodesIt == entry->end() || !nodesIt->is_array() || nodesIt->empty()) {
        return std::nullopt;
      }
      const auto& node = nodesIt->front();
      if (NodeThreadId(node) != tid || JsonValueOr(node, "objectStatus", 0u) != kWctObjectStatusRunning) {
        return std::nullopt;
      }
      const auto thIt = node.find("thread");
      if (thIt == node.end() || !thIt->is_object()) {
        return std::nullopt;
      }
      const auto swIt = thIt->find("contextSwitches");
      if (swIt == thIt->end() || !swIt->is_number_unsigned()) {
        return std::nullopt;
      }
      return swIt->get<std::uint64_t>();
    };
    for (const auto tid : targetTids) {
      if (tid == 0u || std::find(active.begin(), active.end(), tid) != active.end()) {
        continue;
      }
      const auto first = readRunningSwitches(passesIt->front(), tid);
      const auto last = readRunningSwitches(passesIt->back(), tid);
      if (first && last && *last > *first) {
        active.push_back(tid);
      }
    }
  } catch (...) {
    active.clear();
  }
  return active;
}

std::optional<WctCaptureDecision> TryParseWctCaptureDecision(std::string_view wctJsonUtf8)
{
  const auto freeze = TryParseWctFreezeSummary(wctJsonUtf8);
  if (!freeze || !freeze->has_capture) {
    return std::nullopt;
  }

  WctCaptureDecision d{};
  d.has = true;
  d.kind = freeze->capture_kind;
  d.secondsSinceHeartbeat = freeze->secondsSinceHeartbeat;
  d.thresholdSec = freeze->thresholdSec;
  d.isLoading = freeze->isLoading;
  d.gameWindow = freeze->gameWindow;
  return d;
}

}  // namespace skydiag::dump_tool::internal
