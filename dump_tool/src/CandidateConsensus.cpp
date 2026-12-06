#include "CandidateConsensus.h"

#include "AnalyzerScoringPolicy.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

#include <algorithm>
#include <cwctype>
#include <limits>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace skydiag::dump_tool {
namespace {

constexpr const char* kFamilyCrashLoggerFrame = "crash_logger_frame";
constexpr const char* kFamilyCrashLoggerObjectRef = "crash_logger_object_ref";
constexpr const char* kFamilyStack = "actionable_stack";
constexpr const char* kFamilyCaptureQualityStack = "capture_quality_stack";
constexpr const char* kFamilyResource = "resource_provider";
constexpr const char* kFamilyHistory = "history_repeat";
constexpr const char* kFamilyFirstChance = "first_chance_context";
constexpr const char* kFamilyHangThreadGroup = "hang_thread_group";
constexpr const char* kFamilyMainThreadWaiter = "main_thread_waiter";
constexpr const char* kFamilyModalDialogOwner = "modal_dialog_owner";
constexpr const char* kFamilyHookStubOwner = "hook_stub_owner";
constexpr const char* kFamilyFreedHookOwner = "freed_hook_owner";
constexpr std::uint32_t kCrossValidatedScoreThreshold = 10u;
constexpr std::uint32_t kQualifiedStackWeightThreshold = 4u;
constexpr std::uint32_t kFrameConflictWeightThreshold = 6u;
constexpr std::uint32_t kStackConflictWeightThreshold = 4u;
constexpr std::uint32_t kObjectRefConflictWeightThreshold = 5u;

struct CandidateRow
{
  ActionableCandidate candidate;
  std::unordered_map<std::string, std::uint32_t> family_weight;
  // The index of the first signal that named it: equal candidates stay in the
  // order their signals came in.
  std::size_t first_signal = 0;
};

bool RowHasFamily(const CandidateRow& row, std::string_view familyId)
{
  return row.family_weight.find(std::string(familyId)) != row.family_weight.end();
}

std::uint32_t FamilyWeight(const CandidateRow& row, std::string_view familyId)
{
  if (const auto it = row.family_weight.find(std::string(familyId)); it != row.family_weight.end()) {
    return it->second;
  }
  return 0u;
}

bool IsBoostOnlyFamily(std::string_view familyId)
{
  // Resource ownership is timeline context, not execution evidence. It may
  // reinforce a frame/stack/object-ref candidate but must never create a
  // standalone candidate or freeze next action by itself.
  return familyId == kFamilyHistory || familyId == kFamilyResource;
}

std::uint32_t CoreRowScore(const CandidateRow& row)
{
  std::uint32_t score = 0;
  for (const auto& [familyId, weight] : row.family_weight) {
    if (!IsBoostOnlyFamily(familyId)) {
      score += weight;
    }
  }
  return score;
}

std::size_t CountNonBoostFamilies(const CandidateRow& row)
{
  std::size_t count = 0;
  for (const auto& [familyId, _] : row.family_weight) {
    if (!IsBoostOnlyFamily(familyId)) {
      ++count;
    }
  }
  return count;
}

bool HasFamily(const ActionableCandidate& candidate, std::string_view familyId)
{
  return std::find(candidate.supporting_families.begin(), candidate.supporting_families.end(), familyId) !=
         candidate.supporting_families.end();
}

bool HasStrongFamily(const ActionableCandidate& candidate)
{
  return HasFamily(candidate, kFamilyCrashLoggerFrame) ||
         HasFamily(candidate, kFamilyCrashLoggerObjectRef) ||
         HasFamily(candidate, kFamilyStack) ||
         HasFamily(candidate, kFamilyHangThreadGroup) ||
         HasFamily(candidate, kFamilyModalDialogOwner) ||
         HasFamily(candidate, kFamilyHookStubOwner) ||
         HasFamily(candidate, kFamilyFreedHookOwner);
}

bool HasQualifiedCrossValidation(const CandidateRow& row)
{
  // A Crash Logger frame and the same incident's stack corroborate a fault
  // location, but are not independent enough for High confidence. Reserve
  // cross-validation for a semantic object reference plus a formal stack
  // signal; pointer-scan signals have weight 2 and cannot qualify.
  const std::uint32_t objectRefWeight = FamilyWeight(row, kFamilyCrashLoggerObjectRef);
  const std::uint32_t stackWeight = FamilyWeight(row, kFamilyStack);
  return objectRefWeight > 0u &&
         stackWeight >= kQualifiedStackWeightThreshold &&
         static_cast<std::uint64_t>(objectRefWeight) + stackWeight >= kCrossValidatedScoreThreshold;
}

bool HasCorroboratedStackSupport(const CandidateRow& row)
{
  return (RowHasFamily(row, kFamilyCrashLoggerFrame) || RowHasFamily(row, kFamilyCrashLoggerObjectRef)) &&
         RowHasFamily(row, kFamilyStack);
}

bool HasFrameAndStackConsensus(const CandidateRow& row)
{
  return RowHasFamily(row, kFamilyCrashLoggerFrame) &&
         RowHasFamily(row, kFamilyStack) &&
         CountNonBoostFamilies(row) >= 2 &&
         CoreRowScore(row) >= kCrossValidatedScoreThreshold;
}

bool IsObjectRefOnlyClue(const CandidateRow& row)
{
  return RowHasFamily(row, kFamilyCrashLoggerObjectRef) &&
         !RowHasFamily(row, kFamilyCrashLoggerFrame) &&
         !RowHasFamily(row, kFamilyStack);
}

int StatusRank(const ActionableCandidate& candidate)
{
  if (candidate.status_id == "main_thread_waiter") {
    return 5;
  }
  if (candidate.status_id == "cross_validated") {
    return 4;
  }
  if (candidate.status_id == "conflicting") {
    return 3;
  }
  if (candidate.status_id == "related") {
    return 2;
  }
  if (candidate.status_id == "reference_clue") {
    return 1;
  }
  return 0;
}

std::wstring PickDisplayName(const ActionableCandidate& candidate)
{
  if (!candidate.plugin_name.empty()) {
    return candidate.plugin_name;
  }
  if (!candidate.module_filename.empty()) {
    return candidate.module_filename;
  }
  if (!candidate.mod_name.empty()) {
    return candidate.mod_name;
  }
  return candidate.display_name;
}

std::wstring PickSecondaryLabel(const ActionableCandidate& candidate, std::wstring_view primaryIdentifier, std::wstring_view fallbackLabel)
{
  const std::wstring_view candidates[] = {
    fallbackLabel,
    candidate.mod_name,
    candidate.plugin_name,
    candidate.module_filename,
  };

  for (const auto& value : candidates) {
    if (!value.empty() && value != primaryIdentifier) {
      return std::wstring(value);
    }
  }
  return L"";
}

void RefreshCandidateFields(CandidateRow* row, i18n::Language language)
{
  if (!row) {
    return;
  }

  auto& candidate = row->candidate;
  candidate.supporting_families.clear();
  candidate.supporting_families.reserve(row->family_weight.size());
  candidate.score = 0;
  for (const auto& [familyId, weight] : row->family_weight) {
    candidate.supporting_families.push_back(familyId);
    candidate.score += weight;
  }
  std::sort(candidate.supporting_families.begin(), candidate.supporting_families.end());
  candidate.stack_weight = FamilyWeight(*row, kFamilyStack);
  candidate.family_count = static_cast<std::uint32_t>(candidate.supporting_families.size());
  const std::wstring fallbackLabel = candidate.display_name;
  candidate.primary_identifier = PickDisplayName(candidate);
  candidate.secondary_label = PickSecondaryLabel(candidate, candidate.primary_identifier, fallbackLabel);
  candidate.display_name = candidate.primary_identifier;

  const bool hasCrashLoggerFrame = HasFamily(candidate, kFamilyCrashLoggerFrame);
  const bool hasCrashLoggerObjectRef = HasFamily(candidate, kFamilyCrashLoggerObjectRef);
  const bool hasStack = HasFamily(candidate, kFamilyStack);
  const bool hasModalDialogOwner = HasFamily(candidate, kFamilyModalDialogOwner);
  const bool hasHookStubOwner = HasFamily(candidate, kFamilyHookStubOwner);
  const bool hasFreedHookOwner = HasFamily(candidate, kFamilyFreedHookOwner);
  const bool conflict = candidate.has_conflict;
  const std::size_t nonBoostFamilyCount = CountNonBoostFamilies(*row);
  std::uint32_t coreScore = CoreRowScore(*row);
  const bool crossValidated =
    !conflict &&
    HasQualifiedCrossValidation(*row);
  const std::uint32_t frameWeight = FamilyWeight(*row, kFamilyCrashLoggerFrame);
  const std::uint32_t stackWeight = FamilyWeight(*row, kFamilyStack);
  const bool strongFrameAndStack =
    hasCrashLoggerFrame && hasStack &&
    (frameWeight >= 4u || stackWeight >= kQualifiedStackWeightThreshold);
  const bool weakFrameStackOverlap = hasCrashLoggerFrame && hasStack && !strongFrameAndStack;
  // A weak Crash Logger frame (depth 6..10, weight 2) and a Low/pointer-scan
  // stack signal (weight <= 3) read the same deep pass-through hook frame from
  // two views of one stack. Do not double-count them in either the displayed
  // score or coreScore (so the duplicated weight cannot push coreScore >= 7).
  if (weakFrameStackOverlap) {
    const std::uint32_t overlap = std::min(frameWeight, stackWeight);
    candidate.score = candidate.score > overlap ? (candidate.score - overlap) : 0u;
    coreScore = coreScore > overlap ? (coreScore - overlap) : 0u;
  }
  const bool frameAndObjectRef = hasCrashLoggerFrame && hasCrashLoggerObjectRef;
  // A duplicate weak signal should preserve the classification supported by either source.
  const bool frameOnly = hasCrashLoggerFrame && !hasCrashLoggerObjectRef && (!hasStack || weakFrameStackOverlap);
  const auto frameConfidence = frameWeight >= 3u ? i18n::ConfidenceLevel::kMedium : i18n::ConfidenceLevel::kLow;
  const bool strongFrameOnly = frameOnly && frameWeight >= 6u;
  const bool stackOnly = hasStack && !hasCrashLoggerFrame && !hasCrashLoggerObjectRef;
  const bool strongStackOnly = stackOnly && stackWeight >= internal::policy::kStackWeightForMedium;
  const bool objectRefWithHistory =
    hasCrashLoggerObjectRef &&
    HasFamily(candidate, kFamilyHistory) &&
    !hasCrashLoggerFrame &&
    !hasStack;
  const bool stackWithHistory =
    hasStack &&
    HasFamily(candidate, kFamilyHistory) &&
    (!hasCrashLoggerFrame || weakFrameStackOverlap) &&
    !hasCrashLoggerObjectRef;

  if (HasFamily(candidate, kFamilyMainThreadWaiter)) {
    candidate.status_id = "main_thread_waiter";
    candidate.confidence_level = i18n::ConfidenceLevel::kMedium;
    candidate.cross_validated = false;
  } else if (conflict) {
    candidate.status_id = "conflicting";
    candidate.confidence_level = i18n::ConfidenceLevel::kMedium;
    candidate.cross_validated = false;
  } else if (crossValidated) {
    candidate.status_id = "cross_validated";
    candidate.confidence_level = i18n::ConfidenceLevel::kHigh;
    candidate.cross_validated = true;
  } else if (hasHookStubOwner) {
    // ADR-0016: the dump itself shows the crash ran this plugin's hook stub
    // before it was complete. One signal, but not a guess from the stack.
    candidate.status_id = "related";
    candidate.confidence_level = i18n::ConfidenceLevel::kHigh;
    candidate.cross_validated = false;
  } else if (hasFreedHookOwner) {
    // ADR-0024: the helper's record names whose hook the freed code was.
    // Whether that plugin freed it too early or the caller kept the address
    // too long, the record cannot say: Medium for a recorded stub at the
    // address, Low for a page whose stubs mostly went there.
    candidate.status_id = "related";
    candidate.confidence_level = FamilyWeight(*row, kFamilyFreedHookOwner) >= 6u ? i18n::ConfidenceLevel::kMedium
                                                                               : i18n::ConfidenceLevel::kLow;
    candidate.cross_validated = false;
  } else if (strongFrameAndStack) {
    candidate.status_id = "related";
    candidate.confidence_level = i18n::ConfidenceLevel::kMedium;
    candidate.cross_validated = false;
  } else if (frameAndObjectRef) {
    candidate.status_id = "related";
    candidate.confidence_level = i18n::ConfidenceLevel::kMedium;
    candidate.cross_validated = false;
  } else if (strongFrameOnly) {
    candidate.status_id = "related";
    candidate.confidence_level = i18n::ConfidenceLevel::kMedium;
    candidate.cross_validated = false;
  } else if (strongStackOnly) {
    candidate.status_id = "related";
    candidate.confidence_level = i18n::ConfidenceLevel::kMedium;
    candidate.cross_validated = false;
  } else if (hasModalDialogOwner) {
    // The direct caller of a modal dialog API owns the observed wait. That is
    // the module to inspect, but the dialog text, not the stack, names the
    // underlying problem, so it never reaches High on its own.
    candidate.status_id = "related";
    candidate.confidence_level = i18n::ConfidenceLevel::kMedium;
    candidate.cross_validated = false;
  } else if (nonBoostFamilyCount >= 2 && coreScore >= 7 && HasStrongFamily(candidate)) {
    candidate.status_id = "related";
    candidate.confidence_level = i18n::ConfidenceLevel::kMedium;
    candidate.cross_validated = false;
  } else if (objectRefWithHistory || stackWithHistory) {
    candidate.status_id = "related";
    // A weak duplicate frame read of the same stack adds nothing here: the
    // stack + history grade stands (no Medium the stack alone did not earn).
    candidate.confidence_level = i18n::ConfidenceLevel::kLow;
    candidate.cross_validated = false;
  } else if (hasStack && stackWeight >= kQualifiedStackWeightThreshold) {
    // A formal Medium/High secondary stackwalk suspect (weight >= 4) stays
    // related, while uncorroborated Low/deep pass-through hooks and pointer
    // scans (weight <= 3) stay reference_clue so they compete fairly by score
    // against direct crash-register object references.
    candidate.status_id = "related";
    candidate.confidence_level = i18n::ConfidenceLevel::kLow;
    candidate.cross_validated = false;
  } else if (frameOnly) {
    candidate.status_id = "reference_clue";
    candidate.confidence_level = frameConfidence;
    candidate.cross_validated = false;
  } else if (hasCrashLoggerObjectRef) {
    candidate.status_id = "reference_clue";
    candidate.confidence_level = i18n::ConfidenceLevel::kLow;
    candidate.cross_validated = false;
  } else if (hasStack || hasCrashLoggerFrame) {
    // Uncorroborated Low stackwalk callers (e.g. input/main-loop pass-through
    // hook chains at depth >= 6) and raw pointer scans stay Low reference clues
    // rather than outranking direct crash-register object references by tier.
    candidate.status_id = "reference_clue";
    candidate.confidence_level = i18n::ConfidenceLevel::kLow;
    candidate.cross_validated = false;
  } else {
    candidate.status_id.clear();
    candidate.confidence_level = i18n::ConfidenceLevel::kUnknown;
    candidate.cross_validated = false;
  }

  candidate.confidence = i18n::ConfidenceText(language, candidate.confidence_level);
}

bool IsStandaloneCandidateAllowed(const ActionableCandidate& candidate)
{
  // Boost-only families (history, resource provider) only reinforce: two of
  // them together are still no execution evidence.
  const bool hasNonBoostFamily = std::any_of(
    candidate.supporting_families.begin(), candidate.supporting_families.end(),
    [](const std::string& familyId) { return !IsBoostOnlyFamily(familyId); });
  if (!hasNonBoostFamily) {
    return false;
  }
  return !candidate.status_id.empty();
}

constexpr wchar_t PortableInvariantLower(wchar_t ch) noexcept
{
  if (ch >= L'A' && ch <= L'Z') {
    return static_cast<wchar_t>(ch + (L'a' - L'A'));
  }
  if ((ch >= 0x00C0 && ch <= 0x00D6) || (ch >= 0x00D8 && ch <= 0x00DE)) {
    return static_cast<wchar_t>(ch + 0x20);
  }
  if ((ch >= 0x0391 && ch <= 0x03A1) || (ch >= 0x03A3 && ch <= 0x03AB)) {
    return static_cast<wchar_t>(ch + 0x20);
  }
  if (ch >= 0x0410 && ch <= 0x042F) {
    return static_cast<wchar_t>(ch + 0x20);
  }
  if (ch == 0x0401) {
    return static_cast<wchar_t>(0x0451);
  }
  if (ch >= 0xFF21 && ch <= 0xFF3A) {
    return static_cast<wchar_t>(ch + 0x20);
  }
  return ch;
}

std::wstring InvariantLower(std::wstring_view value)
{
#ifdef _WIN32
  if (!value.empty() && value.size() <= static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    const std::wstring nullTerminatedValue(value);
    const int length = static_cast<int>(value.size());
    const int required = LCMapStringEx(
      LOCALE_NAME_INVARIANT,
      LCMAP_LOWERCASE,
      nullTerminatedValue.c_str(),
      length,
      nullptr,
      0,
      nullptr,
      nullptr,
      0);
    if (required > 0) {
      std::wstring lowered(static_cast<std::size_t>(required), L'\0');
      if (LCMapStringEx(
            LOCALE_NAME_INVARIANT,
            LCMAP_LOWERCASE,
            nullTerminatedValue.c_str(),
            length,
            lowered.data(),
            required,
            nullptr,
            nullptr,
            0) == required) {
        return lowered;
      }
    }
  }
#endif

  std::wstring lowered;
  lowered.reserve(value.size());
  for (const wchar_t ch : value) {
    lowered.push_back(PortableInvariantLower(ch));
  }
  return lowered;
}

bool IsUnicodeSeparatorOrPunctuation(wchar_t ch) noexcept
{
  // wchar_t is unsigned 16-bit on Windows but signed 32-bit where the Linux test
  // build runs, so widen through the unsigned equivalent instead of letting a
  // high code unit sign-extend.
  const auto cp = static_cast<std::uint32_t>(static_cast<std::make_unsigned_t<wchar_t>>(ch));
  if (cp < 0x80u) {
    return !((ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
             (ch >= L'0' && ch <= L'9'));
  }
#ifdef _WIN32
  WORD type = 0;
  if (GetStringTypeW(CT_CTYPE1, &ch, 1, &type) != 0 &&
      (type & (C1_SPACE | C1_PUNCT | C1_CNTRL | C1_BLANK)) != 0) {
    return true;
  }
#endif
  const bool unicodeSpace =
    cp == 0x00A0u || cp == 0x1680u || (cp >= 0x2000u && cp <= 0x200Au) ||
    cp == 0x2028u || cp == 0x2029u || cp == 0x202Fu || cp == 0x205Fu || cp == 0x3000u;
  const bool unicodePunctuation =
    (cp >= 0x2000u && cp <= 0x206Fu) ||
    (cp >= 0x3000u && cp <= 0x303Fu) ||
    (cp >= 0xFF01u && cp <= 0xFF0Fu) ||
    (cp >= 0xFF1Au && cp <= 0xFF20u) ||
    (cp >= 0xFF3Bu && cp <= 0xFF40u) ||
    (cp >= 0xFF5Bu && cp <= 0xFF65u);
  return unicodeSpace || unicodePunctuation || iswspace(ch) || iswpunct(ch) || iswcntrl(ch);
}

}  // namespace

const ActionableCandidate* FindActionableCandidateForModule(const AnalysisResult& r, std::wstring_view moduleFilename)
{
  if (moduleFilename.empty()) {
    return nullptr;
  }
  const std::wstring wanted = InvariantLower(moduleFilename);
  for (const auto& candidate : r.actionable_candidates) {
    if (!candidate.module_filename.empty() && InvariantLower(candidate.module_filename) == wanted) {
      return &candidate;
    }
  }
  return nullptr;
}

std::wstring CanonicalCandidateKey(std::wstring_view value)
{
  std::wstring stem(value);
  while (!stem.empty() && iswspace(stem.back())) {
    stem.pop_back();
  }

  // Remove a real file extension before normalizing punctuation. Removing it
  // afterwards made an all-Unicode name such as "한글모드.esp" collapse to
  // the shared key "esp".
  const auto extensionPos = stem.find_last_of(L'.');
  const auto pathSeparatorPos = stem.find_last_of(L"/\\");
  if (extensionPos != std::wstring::npos &&
      (pathSeparatorPos == std::wstring::npos || extensionPos > pathSeparatorPos)) {
    const std::wstring extension = InvariantLower(
      std::wstring_view(stem).substr(extensionPos + 1u));
    if (extension == L"esp" || extension == L"esm" || extension == L"esl" ||
        extension == L"dll" || extension == L"exe") {
      stem.erase(extensionPos);
    }
  }

  std::wstring key;
  key.reserve(stem.size());
  bool separatorPending = false;
  for (const wchar_t lower : InvariantLower(stem)) {
    if ((lower >= L'a' && lower <= L'z') || (lower >= L'0' && lower <= L'9')) {
      if (separatorPending && !key.empty()) {
        key.push_back(L'-');
      }
      key.push_back(lower);
      separatorPending = false;
    } else if (static_cast<unsigned int>(lower) >= 0x80u &&
               !IsUnicodeSeparatorOrPunctuation(lower)) {
      if (separatorPending && !key.empty()) {
        key.push_back(L'-');
      }
      key.push_back(lower);
      separatorPending = false;
    } else if (!key.empty()) {
      separatorPending = true;
    }
  }
  return key;
}

void SortActionableCandidates(std::vector<ActionableCandidate>& candidates)
{
  // Stable: candidates equal in status, score and families keep the order
  // they are in, which BuildCandidateConsensus makes the order of their
  // signals (suspects by score, object references by relevance). Breaking
  // the tie by name put the alphabetically first stack-scan suspect, all of
  // which weigh the same, ahead of the one with the highest score.
  std::stable_sort(candidates.begin(), candidates.end(), [](const ActionableCandidate& a, const ActionableCandidate& b) {
    const int rankA = StatusRank(a);
    const int rankB = StatusRank(b);
    if (rankA != rankB) {
      return rankA > rankB;
    }
    if (a.score != b.score) {
      return a.score > b.score;
    }
    return a.family_count > b.family_count;
  });
}

std::vector<ActionableCandidate> BuildCandidateConsensus(const std::vector<CandidateSignal>& signals, i18n::Language language)
{
  std::unordered_map<std::wstring, CandidateRow> rowsByKey;
  rowsByKey.reserve(signals.size());

  // A wait is attributed to one DLL. Keep other DLLs from the same MO2 mod
  // and same-stem ESP references in the normal candidate rows. The full
  // filename (including its dot) cannot collide with a canonical mod key.
  const auto waiter = std::ranges::find(signals, kFamilyMainThreadWaiter, &CandidateSignal::family_id);
  const auto waiterFile = waiter == signals.end() ? std::wstring{} : InvariantLower(waiter->module_filename);
  const auto waiterStem = CanonicalCandidateKey(waiterFile);
  const auto rowKey = [&](const CandidateSignal& signal) {
    if (!waiterFile.empty() && signal.plugin_name.empty() && InvariantLower(signal.module_filename) == waiterFile) {
      return waiterFile;
    }
    const auto key = CanonicalCandidateKey(signal.candidate_key);
    // History stores the normalized stem without the original DLL filename.
    if (signal.family_id == kFamilyHistory && signal.plugin_name.empty() && !waiterStem.empty() && key == waiterStem) {
      return waiterFile;
    }
    return key;
  };
  std::size_t signalIndex = 0;
  for (const auto& signal : signals) {
    ++signalIndex;
    // Capture richness describes evidence quality, not a second causal signal.
    // Keep it out of score, supporting_families, family_count and confidence.
    if (signal.family_id == kFamilyCaptureQualityStack) {
      continue;
    }
    const auto candidateKey = rowKey(signal);
    if (candidateKey.empty() || signal.family_id.empty() || signal.weight == 0) {
      continue;
    }

    auto& row = rowsByKey[candidateKey];
    const auto& identity = candidateKey == waiterFile ? *waiter : signal;
    if (row.first_signal == 0u) {
      row.first_signal = signalIndex;
    }
    if (row.candidate.display_name.empty()) {
      row.candidate.display_name = identity.display_name;
    }
    if (!identity.plugin_name.empty()) {
      row.candidate.plugin_name = identity.plugin_name;
    }
    if (!identity.mod_name.empty()) {
      row.candidate.mod_name = identity.mod_name;
    }
    if (!identity.module_filename.empty()) {
      row.candidate.module_filename = identity.module_filename;
    }
    if (!identity.detail.empty() && row.candidate.explanation.empty()) {
      row.candidate.explanation = identity.detail;
    }

    auto& familyWeight = row.family_weight[signal.family_id];
    familyWeight = std::max(familyWeight, signal.weight);
  }

  std::wstring topFrameKey;
  std::uint32_t topFrameWeight = 0;
  std::wstring topObjectRefKey;
  std::uint32_t topObjectRefWeight = 0;
  std::wstring topStackKey;
  std::uint32_t topStackWeight = 0;
  for (const auto& signal : signals) {
    const auto candidateKey = rowKey(signal);
    if (candidateKey.empty()) {
      continue;
    }
    if (signal.family_id == kFamilyCrashLoggerFrame && signal.weight > topFrameWeight) {
      topFrameKey = candidateKey;
      topFrameWeight = signal.weight;
    } else if (signal.family_id == kFamilyCrashLoggerObjectRef && signal.weight > topObjectRefWeight) {
      topObjectRefKey = candidateKey;
      topObjectRefWeight = signal.weight;
    } else if (signal.family_id == kFamilyStack && signal.weight > topStackWeight) {
      topStackKey = candidateKey;
      topStackWeight = signal.weight;
    }
  }

  if (!topFrameKey.empty() && !topStackKey.empty() &&
      topFrameKey != topStackKey &&
      topFrameWeight >= kFrameConflictWeightThreshold &&
      topStackWeight >= kStackConflictWeightThreshold) {
    if (auto it = rowsByKey.find(topFrameKey); it != rowsByKey.end() &&
        !HasCorroboratedStackSupport(it->second)) {
      it->second.candidate.has_conflict = true;
      it->second.candidate.conflicting_families = { kFamilyStack };
    }
    if (auto it = rowsByKey.find(topStackKey); it != rowsByKey.end() &&
        !HasCorroboratedStackSupport(it->second)) {
      it->second.candidate.has_conflict = true;
      it->second.candidate.conflicting_families = { kFamilyCrashLoggerFrame };
    }
  }

  if (!topObjectRefKey.empty() && !topStackKey.empty() &&
      topObjectRefKey != topStackKey &&
      topObjectRefWeight >= kObjectRefConflictWeightThreshold &&
      topStackWeight >= kStackConflictWeightThreshold) {
    const auto topStackIt = rowsByKey.find(topStackKey);
    const bool preserveObjectRefAsSecondaryClue =
      topStackIt != rowsByKey.end() &&
      HasFrameAndStackConsensus(topStackIt->second);
    if (auto it = rowsByKey.find(topObjectRefKey); it != rowsByKey.end() &&
        !HasCorroboratedStackSupport(it->second) &&
        !(preserveObjectRefAsSecondaryClue && IsObjectRefOnlyClue(it->second))) {
      it->second.candidate.has_conflict = true;
      it->second.candidate.conflicting_families.push_back(kFamilyStack);
    }
    if (auto it = rowsByKey.find(topStackKey); it != rowsByKey.end() &&
        !HasCorroboratedStackSupport(it->second)) {
      it->second.candidate.has_conflict = true;
      it->second.candidate.conflicting_families.push_back(kFamilyCrashLoggerObjectRef);
    }
  }

  if (!topFrameKey.empty() && !topObjectRefKey.empty() &&
      topFrameKey != topObjectRefKey &&
      topFrameWeight >= kFrameConflictWeightThreshold &&
      topObjectRefWeight >= kObjectRefConflictWeightThreshold) {
    const auto topFrameIt = rowsByKey.find(topFrameKey);
    const bool preserveObjectRefAsSecondaryClue =
      topFrameIt != rowsByKey.end() &&
      HasFrameAndStackConsensus(topFrameIt->second);
    if (auto it = rowsByKey.find(topFrameKey); it != rowsByKey.end() &&
        !HasCorroboratedStackSupport(it->second)) {
      it->second.candidate.has_conflict = true;
      it->second.candidate.conflicting_families.push_back(kFamilyCrashLoggerObjectRef);
    }
    if (auto it = rowsByKey.find(topObjectRefKey); it != rowsByKey.end() &&
        !HasCorroboratedStackSupport(it->second) &&
        !(preserveObjectRefAsSecondaryClue && IsObjectRefOnlyClue(it->second))) {
      it->second.candidate.has_conflict = true;
      it->second.candidate.conflicting_families.push_back(kFamilyCrashLoggerFrame);
    }
  }

  // In signal order, not the map's: the sort below is stable.
  std::vector<CandidateRow*> ordered;
  ordered.reserve(rowsByKey.size());
  for (auto& [key, row] : rowsByKey) {
    (void)key;
    ordered.push_back(&row);
  }
  std::sort(ordered.begin(), ordered.end(), [](const CandidateRow* a, const CandidateRow* b) {
    return a->first_signal < b->first_signal;
  });
  std::vector<ActionableCandidate> candidates;
  candidates.reserve(ordered.size());
  for (auto* row : ordered) {
    RefreshCandidateFields(row, language);
    if (IsStandaloneCandidateAllowed(row->candidate)) {
      candidates.push_back(std::move(row->candidate));
    }
  }

  SortActionableCandidates(candidates);

  return candidates;
}

}  // namespace skydiag::dump_tool
