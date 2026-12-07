#include <cassert>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "SourceGuardTestUtils.h"

using skydiag::tests::source_guard::ReadAllText;

int main()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const auto src = ReadAllText(repoRoot / "dump_tool_winui" / "AnalysisSummary.cs") +
    ReadAllText(repoRoot / "dump_tool_winui" / "AnalysisSummary.Parsing.cs") +
    ReadAllText(repoRoot / "dump_tool_winui" / "ViewerJson.cs");

  // Verify new helpers exist
  assert(src.find("ParseStringArray") != std::string::npos && "ParseStringArray helper missing");
  assert(src.find("ParseObjectArray") != std::string::npos && "ParseObjectArray helper missing");

  // Verify LoadFromSummaryFile calls both helpers
  assert(src.find("ParseStringArray(root,") != std::string::npos && "ParseStringArray not called from LoadFromSummaryFile");
  assert(src.find("ParseObjectArray(root,") != std::string::npos && "ParseObjectArray not called from LoadFromSummaryFile");
  assert(src.find("\"actionable_candidates\"") != std::string::npos && "Actionable candidate parsing missing");
  assert(src.find("ActionableCandidates") != std::string::npos && "ActionableCandidates model missing");
  assert(src.find("supporting_families") != std::string::npos && "Actionable candidate supporting families missing");
  assert(src.find("conflicting_families") != std::string::npos && "Actionable candidate conflicting families missing");

  // Verify existing helpers are still present
  assert(src.find("ReadString(") != std::string::npos && "ReadString helper missing");
  assert(src.find("ReadBool(") != std::string::npos && "ReadBool helper missing");
  assert(src.find("FirstNonEmpty(") != std::string::npos && "FirstNonEmpty helper missing");
  assert(src.find("ParseTriage(") != std::string::npos && "ParseTriage helper missing");
  assert(src.find("TriageReview") != std::string::npos && "TriageReview model missing");

  // Verify dotted path support is used (callstack.frames)
  assert(src.find("\"callstack.frames\"") != std::string::npos && "Dotted path support for callstack.frames missing");
  assert(src.find("\"review_status\"") != std::string::npos && "Triage review_status parsing missing");
  assert(src.find("\"ground_truth_mod\"") != std::string::npos && "Triage ground_truth_mod parsing missing");

  return 0;
}
