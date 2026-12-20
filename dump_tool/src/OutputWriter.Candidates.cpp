#include "OutputWriterPipeline.h"

#include "CandidateRows.h"
#include "EvidenceBuilderPrivate.h"
#include "OutputWriterInternals.h"
#include "Utf.h"

#include <nlohmann/json.hpp>

namespace skydiag::dump_tool {

using internal::output_writer::MaybeRedactPath;

// Publish indices only after the unfiltered arrays have their final order.
// The header, quick answer and Crash Logger pairing are already in summary.
void AddCandidateDataJson(nlohmann::json& summary, const AnalysisResult& r, bool redactPaths)
{
  summary["suspects"] = nlohmann::json::array();
  for (const auto& s : r.suspects) {
    summary["suspects"].push_back({
      { "confidence", WideToUtf8(s.confidence) },
      { "module_filename", WideToUtf8(s.module_filename) },
      { "module_path", WideToUtf8(MaybeRedactPath(s.module_path, redactPaths)) },
      { "inferred_mod_name", WideToUtf8(s.inferred_mod_name) },
      { "score", s.score },
      { "reason", WideToUtf8(s.reason) },
    });
  }

  summary["callstack"] = nlohmann::json::object();
  summary["callstack"]["thread_id"] = r.stackwalk_primary_tid;
  summary["callstack"]["frames"] = nlohmann::json::array();
  // What the viewer shows: a crash stack from frame 0 (stackwalk_display_frames).
  for (const auto& f : r.ShownCallstackFrames()) {
    summary["callstack"]["frames"].push_back(WideToUtf8(f));
  }

  summary["actionable_candidates"] = nlohmann::json::array();
  for (const auto& c : r.actionable_candidates) {
    summary["actionable_candidates"].push_back({
      { "status_id", c.status_id },
      { "confidence", WideToUtf8(c.confidence) },
      { "display_name", WideToUtf8(c.display_name) },
      { "primary_identifier", WideToUtf8(c.primary_identifier) },
      { "secondary_label", WideToUtf8(c.secondary_label) },
      { "plugin_name", WideToUtf8(c.plugin_name) },
      { "mod_name", WideToUtf8(c.mod_name) },
      { "module_filename", WideToUtf8(c.module_filename) },
      { "explanation", WideToUtf8(c.explanation) },
      { "family_count", c.family_count },
      { "score", c.score },
      { "cross_validated", c.cross_validated },
      { "has_conflict", c.has_conflict },
      { "standalone_callstack", c.standalone_callstack },
      { "supporting_families", c.supporting_families },
      { "conflicting_families", c.conflicting_families },
    });
  }
  // The candidate that the summary sentence weighs against the first one. The
  // viewer cannot repeat the choice, which depends on stack weights.
  if (!r.actionable_candidates.empty() && r.actionable_candidates.front().status_id == "conflicting") {
    if (const auto* peer = internal::FindConflictPeer(r.actionable_candidates)) {
      summary["conflict_peer_index"] = peer - r.actionable_candidates.data();
    }
  }
  summary["candidate_rows"] = BuildCandidateRows(summary);
}

}  // namespace skydiag::dump_tool
