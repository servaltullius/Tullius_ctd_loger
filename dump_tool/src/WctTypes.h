#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace skydiag::dump_tool::internal {

// A main thread that answered within this many seconds of the capture was not
// frozen, nor stuck in a load, at that moment. The helper's own hang threshold
// (thresholdSec) is longer: a manual capture between the two still shows a
// stall in progress, so it is not called "not a hang".
inline constexpr double kNotHangHeartbeatAgeSec = 5.0;

// Where the game's window was at a capture, from the capture block. Each
// value is absent in captures of helpers that did not write it, and
// "gameWindowResponsive" also when the game had no window to ask.
struct WctGameWindowState
{
  bool inForegroundKnown = false;
  bool inForeground = false;     // "gameInForeground"
  bool responsiveKnown = false;
  bool responsive = false;       // "gameWindowResponsive"
  std::uint32_t tid = 0;
  std::optional<std::uint64_t> cpu100ns;
};

// A manual capture of a game that was stuck: the player pressed the hotkey
// while its main thread had not answered for kNotHangHeartbeatAgeSec, and
// the game's window was in front or did not answer either. The helper's own
// threshold is no test for it (an endless loading screen stays under the
// 600 s loading threshold for ten minutes), and such a capture used to be
// called "a snapshot, not a freeze, nothing to do". A game in the background
// whose window still answers can simply be paused. A window that does not
// answer is a stuck game wherever it is (the player switched away, or
// Windows put its "Not Responding" window in front of it), as the helper's
// hang suppression has it. A capture that says neither (helpers before these
// fields) is not judged this way.
inline bool IsManualCaptureOfStalledGame(
  std::string_view kind,
  double secondsSinceHeartbeat,
  const WctGameWindowState& window) noexcept
{
  const bool inFront = window.inForegroundKnown && window.inForeground;
  const bool windowHung = window.responsiveKnown && !window.responsive;
  return kind == "manual" && (inFront || windowHung) && secondsSinceHeartbeat >= kNotHangHeartbeatAgeSec;
}

// Manual snapshots are independent of the helper's automatic trigger.
// Legacy captures without window evidence retain their snapshot status.
inline bool CaptureSuggestsHang(
  std::string_view kind, double secondsSinceHeartbeat, std::uint32_t thresholdSec,
  const WctGameWindowState& window) noexcept
{
  if (kind == "manual") return IsManualCaptureOfStalledGame(kind, secondsSinceHeartbeat, window);
  return kind == "hang" || (thresholdSec > 0 && secondsSinceHeartbeat >= static_cast<double>(thresholdSec));
}

// Reads WctGameWindowState from the capture block (a nlohmann::json object;
// a template so this header stays free of the JSON library).
template <class Json>
WctGameWindowState ParseWctGameWindowState(const Json& capture)
{
  WctGameWindowState state{};
  if (const auto it = capture.find("gameInForeground"); it != capture.end() && it->is_boolean()) {
    state.inForegroundKnown = true;
    state.inForeground = it->template get<bool>();
  }
  if (const auto it = capture.find("gameWindowResponsive"); it != capture.end() && it->is_boolean()) {
    state.responsiveKnown = true;
    state.responsive = it->template get<bool>();
  }
  return state;
}

struct WctCaptureDecision
{
  bool has = false;
  std::string kind;
  double secondsSinceHeartbeat = 0.0;
  std::uint32_t thresholdSec = 0;
  bool isLoading = false;
  WctGameWindowState gameWindow{};
};

struct WctModalDialog
{
  std::uint32_t tid = 0;
  std::string title;  // UTF-8
  std::string text;   // UTF-8
  bool has_owner = false;
  bool owner_disabled = false;
};

// One thread of a deadlock WCT read, and the object it waits on, which the
// next thread of the deadlock holds.
struct WctCycleThread
{
  std::uint32_t tid = 0;
  std::uint32_t object_type = 0;  // kWctObjectType*; 0 when the capture does not hold it

  bool operator==(const WctCycleThread&) const = default;
};

struct WctFreezeSummary
{
  bool has = false;
  std::uint32_t capture_passes = 0;
  int threads = 0;
  // Threads that could wait on a lock, but whose chain the helper had no time
  // to read (ADR-0052). Not those WCT gave an error for: most had just ended.
  int unread_chains = 0;
  int cycles = 0;
  bool cycle_consensus = false;
  bool transient_cycle = false;
  bool single_sample_cycle = false;
  // WCT marks a thread that only waits behind a deadlock with isCycle too, so
  // these are told apart by their chains (ADR-0054): the deadlocks, the threads
  // in them, and the marked threads that are in none of them.
  std::vector<std::vector<WctCycleThread>> wait_cycles;
  std::vector<std::uint32_t> cycle_thread_ids;
  std::vector<std::uint32_t> behind_cycle_tids;
  // Every marked thread, when the samples agree.
  std::vector<std::uint32_t> repeated_cycle_tids;
  bool consistent_loading_signal = false;
  // The blocked thread with the earliest wait start (a tick count, not a
  // duration); 0 when none or several share it (SkyrimDiagWctWait.h).
  std::uint32_t longest_wait_tid = 0;
  std::uint64_t longest_wait_start_tick = 0;
  bool longest_wait_tid_consensus = false;
  bool has_capture = false;
  std::string capture_kind;
  double secondsSinceHeartbeat = 0.0;
  std::uint32_t thresholdSec = 0;
  bool isLoading = false;
  WctGameWindowState gameWindow{};
  bool heartbeat_age_known = false;
  bool suggestsHang = false;
  bool pss_snapshot_requested = false;
  bool pss_snapshot_used = false;
  std::uint32_t pss_snapshot_capture_ms = 0;
  std::string pss_snapshot_status;
  std::string dump_transport;
  // Visible #32770 dialogs captured by the helper (absent in older captures).
  bool modal_dialogs_captured = false;
  std::vector<WctModalDialog> modal_dialogs;
};

// WCT_OBJECT_TYPE and WCT_OBJECT_STATUS values (wct.h) the lock-owner chain uses.
inline constexpr std::uint32_t kWctObjectTypeCriticalSection = 1u;
inline constexpr std::uint32_t kWctObjectTypeMutex = 3u;
inline constexpr std::uint32_t kWctObjectTypeThread = 8u;
inline constexpr std::uint32_t kWctObjectStatusRunning = 2u;
inline constexpr std::uint32_t kWctObjectStatusOwned = 6u;

// The thread holding the lock a thread waits on, read from that thread's own
// wait chain: its thread node, an owned critical section or mutex, then the
// owner's thread node, followed to the chain's last thread in the same
// process (the owner may itself wait on a lock another thread holds). Only
// chains that are not cycles (those are deadlocks).
struct WctLockOwner
{
  // 0: the lock's owner was not reported, or is in another process
  std::uint32_t owner_tid = 0;
  std::uint32_t object_type = 0;  // kWctObjectTypeCriticalSection / kWctObjectTypeMutex
  // Two usable passes both named this owner; false with one pass, when they
  // disagree or the owner is unknown.
  bool confirmed = false;
  // The owner's own entry, in every pass that has it: blocked, with no wait
  // object after its thread node. A thread suspended from outside looks like
  // this (so does a wait WCT cannot see, such as an SRW lock).
  bool owner_blocked_without_wait_object = false;
  // The owner made no context switch between the first and last pass.
  bool owner_context_switches_stable = false;
};

// nullopt when the waiter's chain holds no owned critical section or mutex.
std::optional<WctLockOwner> FindWctLockOwner(std::string_view wctJsonUtf8, std::uint32_t waiterTid);

std::vector<std::uint32_t> ExtractWctCandidateThreadIds(std::string_view wctJsonUtf8, std::size_t maxN);

std::uint32_t CountWctThreadsWithStableContextSwitches(
  std::string_view wctJsonUtf8,
  const std::vector<std::uint32_t>& targetTids);

// The threads of targetTids (in their order) whose own node is Running in the
// first and the last usable pass: not waiting on anything. contextSwitches
// may change (a spinning thread is still preempted: 41992 in the 2026-10-22
// 12:38 freeze made 60 switches between passes). Empty without two usable
// passes.
std::vector<std::uint32_t> FindWctThreadsRunningInBothPasses(
  std::string_view wctJsonUtf8,
  const std::vector<std::uint32_t>& targetTids);

// Subset of FindWctThreadsRunningInBothPasses whose contextSwitches strictly
// increased between the first and last usable pass (actively making progress,
// not blocked waiting on a sync object).
std::vector<std::uint32_t> FindWctActivelyRunningThreads(
  std::string_view wctJsonUtf8,
  const std::vector<std::uint32_t>& targetTids);

std::optional<WctCaptureDecision> TryParseWctCaptureDecision(std::string_view wctJsonUtf8);
std::optional<WctFreezeSummary> TryParseWctFreezeSummary(std::string_view wctJsonUtf8);

}  // namespace skydiag::dump_tool::internal
