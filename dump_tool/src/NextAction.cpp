#include "NextAction.h"

#include <string_view>

#include "RecommendationClass.h"

namespace skydiag::dump_tool {
namespace {

struct PriorityKind
{
  std::string_view kind;  // a leading-tag kind from RecommendationClass.cpp
  int rank;               // lower acts first
};

// The order of the summary's next_action_index, which the WinUI viewer shows
// as written (its own tag list, IsPriorityActionRecommendation, is only for
// summaries from before that field, so tags added since need not be there).
// - A forced close (ADR-0022) says there is nothing to do, before any module.
// - A known root cause (crash_signatures.json) names the fix itself.
// - One save that keeps failing to load in different places (ADR-0025) says
//   more than the modules this dump shows.
// - What the main thread was doing (modal dialog, engine or driver wait) comes
//   before any module triage, and so does a graphics driver error moments
//   before a crash (ADR-0029): with the graphics device gone, the module the
//   crash is in is where it showed, not why.
// - So does a deadlock (ADR-0054): its line names the mods of the deadlocked
//   threads, or says that they had none.
// - A snapshot of a running game has nothing to fix (its quick answer says so);
//   a file two mods provide among its recent loads is no reason to act.
// - A known crash mechanism whose signature fills the quick answer when no
//   mod is named (ADR-0034) comes after every mod-level line, so it leads
//   only when the quick answer names no mod, and before a file two mods
//   provide (the menu logo of a large load order).
// - A memory shortage has this tag only when the quick answer gives that
//   advice (ADR-0012), so the two do not send the user to different places.
constexpr PriorityKind kPriorityKinds[] = {
  { "forced_close", 0 },
  { "process_exit_crash", 0 },
  { "slow_shutdown", 0 },
  { "crash_logger_later_crash", 0 },
  { "known_cause", 1 },
  { "damaged_save", 2 },
  { "modal_dialog", 3 },
  { "main_thread", 3 },
  { "deadlock", 3 },
  { "driver_error_before_crash", 3 },
  { "actionable_candidate", 4 },
  { "top_suspect", 4 },
  { "synchronization_stall", 4 },
  { "crash_logger_frame", 5 },
  { "object_ref", 6 },
  { "snapshot", 7 },
  { "manual", 7 },
  { "known_mechanism", 7 },
  { "memory_shortage", 8 },
  { "conflict", 9 },
};
constexpr int kNoPriority = 1000;

int PriorityRank(std::string_view kind)
{
  for (const auto& entry : kPriorityKinds) {
    if (!kind.empty() && entry.kind == kind) {
      return entry.rank;
    }
  }
  return kNoPriority;
}

// Explanations and upkeep that never make a first action on their own (the
// classifier gives these tags no kind).
constexpr std::wstring_view kBackground[] = {
  L"[Basics]", L"[기본]", L"[Performance]", L"[성능]", L"[Optimization]", L"[최적화]",
  L"[Troubleshooting]", L"[트러블슈팅]", L"[SKSE]", L"[Symbols]", L"[심볼]",
};

bool IsBackground(const std::wstring& text)
{
  for (const auto tag : kBackground) {
    if (text.rfind(tag, 0) == 0) {
      return true;
    }
  }
  return false;
}

}  // namespace

std::size_t SelectNextActionIndex(const std::vector<std::wstring>& recommendations, bool hasSecondFaultNote)
{
  if (recommendations.empty()) {
    return std::wstring::npos;
  }
  // The second-fault note is appended after A's recommendations.
  const auto count = recommendations.size() - static_cast<std::size_t>(hasSecondFaultNote);
  if (count == 0u) {
    return std::wstring::npos;
  }
  std::size_t best = std::wstring::npos;
  int bestRank = kNoPriority;
  for (std::size_t i = 0; i < count; ++i) {
    const int rank = PriorityRank(ClassifyRecommendation(recommendations[i]).kind);
    if (rank < bestRank) {
      best = i;
      bestRank = rank;
    }
  }
  if (best != std::wstring::npos) {
    return best;
  }
  for (std::size_t i = 0; i < count; ++i) {
    if (!IsBackground(recommendations[i])) {
      return i;
    }
  }
  return 0;
}

}  // namespace skydiag::dump_tool
