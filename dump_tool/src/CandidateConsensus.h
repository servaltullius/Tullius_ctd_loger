#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "Analyzer.h"

namespace skydiag::dump_tool {

namespace internal {

inline bool CandidateHasFamily(const ActionableCandidate& candidate, std::string_view familyId)
{
  return std::find(candidate.supporting_families.begin(), candidate.supporting_families.end(), familyId) !=
         candidate.supporting_families.end();
}

inline std::wstring PickCandidateName(const ActionableCandidate& candidate)
{
  if (!candidate.display_name.empty()) {
    return candidate.display_name;
  }
  if (!candidate.plugin_name.empty()) {
    return candidate.plugin_name;
  }
  if (!candidate.mod_name.empty()) {
    return candidate.mod_name;
  }
  return candidate.module_filename;
}

}  // namespace internal

struct CandidateSignal
{
  std::string family_id;
  std::wstring candidate_key;
  std::wstring display_name;
  std::wstring plugin_name;
  std::wstring mod_name;
  std::wstring module_filename;
  std::wstring detail;
  std::uint32_t weight = 0;
};

std::wstring CanonicalCandidateKey(std::wstring_view value);
void SortActionableCandidates(std::vector<ActionableCandidate>& candidates);
std::vector<ActionableCandidate> BuildCandidateConsensus(const std::vector<CandidateSignal>& signals, i18n::Language language);

// The actionable candidate for a suspect's DLL (case-insensitive file name),
// or nullptr. Its grade is the one the quick answer and the candidate list
// use: it adds the other signals and the caps applied after callstack scoring
// (crash in the game EXE, earlier exception, ...), so a report line or history
// entry that shows a suspect's grade takes it from here when there is one.
const ActionableCandidate* FindActionableCandidateForModule(const AnalysisResult& r, std::wstring_view moduleFilename);

}  // namespace skydiag::dump_tool
