#include "AnalyzerInternals.h"
#include "AnalyzerScoringPolicy.h"
#include "ThreadEntryHooks.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace skydiag::dump_tool::internal::stackwalk {
namespace {

using skydiag::dump_tool::minidump::FindModuleIndexForAddress;
using skydiag::dump_tool::minidump::IsPassiveHookModule;
using skydiag::dump_tool::minidump::IsSkseModule;
using skydiag::dump_tool::minidump::ModuleInfo;
using skydiag::dump_tool::minidump::WideLower;
using skydiag::dump_tool::i18n::ConfidenceText;

// Frame weights and confidence thresholds: AnalyzerScoringPolicy.h.
using policy::CallstackFrameWeight;
using policy::kMedConfMaxDepth;
using policy::kMedConfMinScore;

// Score proximity threshold for hook-framework demotion heuristic.
constexpr std::uint32_t kHookFrameworkNearTieThreshold = 4;
constexpr std::uint32_t kPassiveHookFallbackMinScore = 4;
constexpr std::uint32_t kOtherHookFallbackMinScore = 8;

i18n::ConfidenceLevel ConfidenceForSecondaryCallstackLevel(std::uint32_t score, std::size_t firstDepth)
{
  return policy::SecondaryCallstackCanBeMedium(score, firstDepth, kMedConfMinScore, kMedConfMaxDepth)
    ? i18n::ConfidenceLevel::kMedium
    : i18n::ConfidenceLevel::kLow;
}

// externalSoftwareIsPlugin: software outside the game and its mods (an
// overlay's hook DLL) is systemish for suspects and entry hooks, but code of
// it on the path is still code that is not the game's.
std::vector<StackFrameKind> FrameKinds(
  const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  bool externalSoftwareIsPlugin = false)
{
  std::vector<StackFrameKind> kinds;
  kinds.reserve(pcs.size());
  for (const auto pc : pcs) {
    const auto mi = FindModuleIndexForAddress(modules, pc);
    kinds.push_back(
      !mi                                                                 ? StackFrameKind::kUnknown
      : externalSoftwareIsPlugin && !modules[*mi].external_software.empty() ? StackFrameKind::kPlugin
      : modules[*mi].is_systemish                                         ? StackFrameKind::kSystem
      : modules[*mi].is_game_exe                                          ? StackFrameKind::kGame
                                                                          : StackFrameKind::kPlugin);
  }
  return kinds;
}

}  // namespace

std::vector<bool> MarkThreadEntryHookPcs(
  const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  bool walkReachedThreadStart)
{
  // A walk cut short can end on a system frame (one without unwind data) far
  // above the thread start; the frames below the cut are unknown.
  if (!walkReachedThreadStart) {
    return std::vector<bool>(pcs.size(), false);
  }
  return MarkThreadEntryHookFrames(FrameKinds(modules, pcs));
}

bool CompleteWalkWithoutPluginFrames(
  const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  const std::vector<bool>& threadEntryHookMarks,
  bool walkReachedThreadStart)
{
  // An external program's frame is never marked (it is no plugin to
  // MarkThreadEntryHookPcs), so here it keeps the walk from counting as
  // plugin-free.
  return NoPluginOnCompleteWalk(
    FrameKinds(modules, pcs, /*externalSoftwareIsPlugin=*/true), threadEntryHookMarks, walkReachedThreadStart);
}

std::vector<SuspectItem> ComputeCallstackSuspectsFromAddrs(
  const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  i18n::Language lang,
  bool walkReachedThreadStart)
{
  std::vector<SuspectItem> out;
  if (modules.empty() || pcs.empty()) {
    return out;
  }

  struct Row
  {
    std::size_t modIndex = 0;
    std::uint32_t score = 0;
    std::size_t firstDepth = 0;
  };
  std::unordered_map<std::size_t, Row> byModule;
  const auto threadEntryHook = MarkThreadEntryHookPcs(modules, pcs, walkReachedThreadStart);

  for (std::size_t i = 0; i < pcs.size(); i++) {
    auto mi = FindModuleIndexForAddress(modules, pcs[i]);
    if (!mi) {
      continue;
    }
    const auto& m = modules[*mi];
    if (m.is_systemish || m.is_game_exe) {
      continue;
    }
    // Where a game thread started, not what crashed it (ThreadEntryHooks.h).
    if (threadEntryHook[i]) {
      continue;
    }
    // The SKSE runtime hands plugins their tasks and events, so below a
    // plugin's frames it is only the call path; it counts when it faulted.
    if (i > 0 && IsSkseModule(m.filename)) {
      continue;
    }
    const std::uint32_t w = CallstackFrameWeight(i);
    auto it = byModule.find(*mi);
    if (it == byModule.end()) {
      Row r{};
      r.modIndex = *mi;
      r.score = w;
      r.firstDepth = i;
      byModule.emplace(*mi, r);
    } else {
      it->second.score += w;
      it->second.firstDepth = std::min<std::size_t>(it->second.firstDepth, i);
    }
  }

  if (byModule.empty()) {
    return out;
  }

  std::vector<Row> rows;
  rows.reserve(byModule.size());
  for (const auto& [_, row] : byModule) {
    rows.push_back(row);
  }

  std::sort(rows.begin(), rows.end(), [&](const Row& a, const Row& b) {
    if (a.score != b.score) {
      return a.score > b.score;
    }
    if (a.firstDepth != b.firstDepth) {
      return a.firstDepth < b.firstDepth;
    }
    const auto an = WideLower(modules[a.modIndex].filename);
    const auto bn = WideLower(modules[b.modIndex].filename);
    return an < bn;
  });

  // If the top frame owner is a hook framework (especially CrashLoggerSSE), prefer a
  // non-hook candidate when one is available to reduce common victim-as-culprit false positives.
  bool promotedHookTop = false;
  if (rows.size() > 1 && modules[rows[0].modIndex].is_known_hook_framework) {
    const auto fallbackIt = std::find_if(rows.begin() + 1, rows.end(), [&](const Row& r) {
      return !modules[r.modIndex].is_known_hook_framework;
    });
    if (fallbackIt != rows.end()) {
      // Crash Logger, the SKSE runtime or MO2's VFS (IsPassiveHookModule).
      const bool topIsPassiveHook = IsPassiveHookModule(modules[rows[0].modIndex].filename);
      const std::uint32_t minimumFallbackScore = topIsPassiveHook
        ? kPassiveHookFallbackMinScore
        : kOtherHookFallbackMinScore;
      const bool promotionEligible = policy::ShouldPromoteHookFallback(
        rows[0].score,
        fallbackIt->score,
        minimumFallbackScore,
        kHookFrameworkNearTieThreshold);
      if (promotionEligible) {
        std::iter_swap(rows.begin(), fallbackIt);
        promotedHookTop = true;
      }
    }
  }

  const std::uint32_t topScore = rows[0].score;
  const std::uint32_t secondScore = (rows.size() > 1) ? rows[1].score : 0;
  auto confTop = policy::TopSuspectCallstackConfidence(topScore, secondScore, rows[0].firstDepth);

  // Known hook framework modules are often victims of other mods' memory corruption.
  // Downgrade confidence by one level when the top suspect is a hook framework.
  if (modules[rows[0].modIndex].is_known_hook_framework) {
    if (confTop == i18n::ConfidenceLevel::kHigh) {
      confTop = i18n::ConfidenceLevel::kMedium;
    } else if (confTop == i18n::ConfidenceLevel::kMedium) {
      confTop = i18n::ConfidenceLevel::kLow;
    }
  }

  const bool en = (lang == i18n::Language::kEnglish);

  const std::size_t n = std::min<std::size_t>(rows.size(), 5);
  out.reserve(n);
  for (std::size_t i = 0; i < n; i++) {
    const auto& row = rows[i];
    const auto& m = modules[row.modIndex];

    SuspectItem si{};
    si.confidence_level = (i == 0)
      ? confTop
      : ConfidenceForSecondaryCallstackLevel(row.score, row.firstDepth);
    si.confidence = ConfidenceText(lang, si.confidence_level);
    si.module_filename = m.filename;
    si.module_path = m.path;
    si.inferred_mod_name = m.inferred_mod_name;
    si.score = row.score;
    si.first_depth = row.firstDepth;
    si.reason = en
      ? (L"Callstack weight=" + std::to_wstring(row.score) + L", first depth=" + std::to_wstring(row.firstDepth))
      : (L"콜스택 상위 프레임에서 가중치=" + std::to_wstring(row.score) + L", 최초 깊이=" + std::to_wstring(row.firstDepth));
    if (i == 0 && promotedHookTop) {
      si.reason += en
        ? L" (primary candidate promoted over hook framework frame owner)"
        : L" (훅 프레임워크 프레임 소유자보다 우선 후보로 승격)";
    }
    out.push_back(std::move(si));
  }

  return out;
}

std::vector<SuspectItem> ComputeEarlierExceptionSuspects(
  const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  std::size_t dispatcherIndex,
  std::uint64_t earlierAddress,
  i18n::Language lang,
  bool walkReachedThreadStart)
{
  if (dispatcherIndex >= pcs.size()) {
    return ComputeCallstackSuspectsFromAddrs(modules, pcs, lang, walkReachedThreadStart);
  }
  const bool en = (lang == i18n::Language::kEnglish);
  const auto split = pcs.begin() + static_cast<std::ptrdiff_t>(dispatcherIndex);
  std::vector<std::uint64_t> earlier(split + 1, pcs.end());
  const std::vector<std::uint64_t> handler(pcs.begin(), split);
  // A walk that ended at the dispatcher still has the earlier exception's
  // place, from its saved CONTEXT; nothing below it is known.
  const bool walkEndsAtDispatcher = earlier.empty();
  if (walkEndsAtDispatcher && earlierAddress != 0u) {
    earlier.push_back(earlierAddress);
  }

  auto out = ComputeCallstackSuspectsFromAddrs(
    modules, earlier, lang, walkEndsAtDispatcher ? false : walkReachedThreadStart);
  for (auto& suspect : out) {
    suspect.reason += en ? L" (call stack of the exception being handled)"
                         : L" (처리 중이던 예외의 콜스택 기준)";
  }
  if (!out.empty() && out.front().confidence_level == i18n::ConfidenceLevel::kHigh) {
    out.front().confidence_level = i18n::ConfidenceLevel::kMedium;
    out.front().confidence = ConfidenceText(lang, out.front().confidence_level);
  }

  // Below every suspect of the earlier exception, whatever their order (a
  // hook framework put second keeps its higher score). The handler's frames
  // end at the dispatcher, which is no thread start.
  std::uint32_t lowest = 0u;
  for (const auto& suspect : out) {
    lowest = lowest == 0u ? suspect.score : std::min(lowest, suspect.score);
  }
  const std::uint32_t ceiling = out.empty() ? 0u : (lowest > 1u ? lowest - 1u : 1u);
  for (auto suspect : ComputeCallstackSuspectsFromAddrs(modules, handler, lang, /*walkReachedThreadStart=*/false)) {
    const bool seen = std::any_of(out.begin(), out.end(), [&](const SuspectItem& s) {
      return WideLower(s.module_filename) == WideLower(suspect.module_filename);
    });
    if (seen) {
      continue;
    }
    suspect.confidence_level = i18n::ConfidenceLevel::kLow;
    suspect.confidence = ConfidenceText(lang, suspect.confidence_level);
    if (ceiling != 0u) {
      suspect.score = std::min(suspect.score, ceiling);
    }
    suspect.reason += en ? L" (only on the exception handler's side, where the reported exception happened)"
                         : L" (보고된 예외가 난 예외 처리기 쪽에만 있음)";
    out.push_back(std::move(suspect));
  }
  return out;
}

}  // namespace skydiag::dump_tool::internal::stackwalk
