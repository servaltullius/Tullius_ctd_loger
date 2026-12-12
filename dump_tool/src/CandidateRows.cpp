#include "CandidateRows.h"

#include "CrashLoggerParseCore.h"
#include "JsonValue.h"
#ifdef _WIN32
#include "SkyrimDiagUtf.h"
#endif

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace skydiag::dump_tool {
namespace {

using Json = nlohmann::json;
using crashlogger_core::TrimAscii;

const Json& Field(const Json& object, const char* key)
{
  static const Json missing;
  const auto it = object.find(key);
  return it == object.end() ? missing : *it;
}

std::string_view Text(const Json& object, const char* key)
{
  const auto* value = Field(object, key).get_ptr<const Json::string_t*>();
  return value ? TrimAscii(*value) : std::string_view{};
}

bool Flag(const Json& object, const char* key)
{
  // The viewer also accepts legacy integer flags.
  const auto& value = Field(object, key);
  return value == true || (value.is_number_integer() && value != 0);
}

std::string_view SuspectFile(const Json& suspect)
{
  if (const auto name = Text(suspect, "module_filename"); !name.empty()) {
    return name;
  }
  const auto path = Text(suspect, "module_path");
  const auto slash = path.find_last_of("\\/");
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

bool SameFile(std::string_view a, std::string_view b)
{
#ifdef _WIN32
  // Follow the viewer's OrdinalIgnoreCase comparison for non-ASCII names too.
  const auto left = skydiag::utf::Utf8ToWide(a);
  const auto right = skydiag::utf::Utf8ToWide(b);
  return !left.empty() && !right.empty() &&
         CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
                              right.data(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
#else
  return crashlogger_core::EqualsCaseInsensitiveAscii(a, b);
#endif
}

void AddReferences(const Json& summary, Json& rows)
{
  const auto& logger = Field(summary, "crash_logger");
  const auto pid = JsonUnsigned(summary, "pid", true).value_or(0);
  const auto logPid = JsonUnsigned(logger, "process_id", true).value_or(0);
  const auto& pairing = Field(logger, "pairing");
  if (Flag(pairing, "process_mismatch") || Flag(pairing, "conflicting_reports") || Flag(pairing, "evidence_excluded") ||
      (pid != 0 && logPid != 0 && pid != logPid)) {
    return;
  }
  const auto& refs = Field(logger, "object_refs");
  std::size_t added = 0;
  for (std::size_t i = 0; refs.is_array() && i < refs.size() && added < 3; ++i) {
    if (!Text(refs[i], "esp_name").empty() &&
        !crashlogger_core::IsLocationObjectTypeAscii(Text(refs[i], "best_object_type"))) {
      rows.push_back({{"kind", "object_ref"}, {"index", i}});
      ++added;
    }
  }
}

}  // namespace

nlohmann::json BuildCandidateRows(const nlohmann::json& summary)
{
  Json rows = Json::array();
  const auto& analysis = Field(summary, "analysis");
  if (Flag(analysis, "is_process_exit_crash") ||
      (Flag(analysis, "is_filtered_clean_exit") && Flag(Field(summary, "clean_exit_evidence"), "validated"))) {
    return rows;
  }

  const auto& candidates = Field(summary, "actionable_candidates");
  for (std::size_t i = 0; candidates.is_array() && i < candidates.size() && rows.size() < 5; ++i) {
    const auto& item = candidates[i];
    if (!Text(item, "primary_identifier").empty() || !Text(item, "display_name").empty() ||
        !Text(item, "plugin_name").empty() || !Text(item, "mod_name").empty() ||
        !Text(item, "module_filename").empty()) {
      rows.push_back({{"kind", "actionable"}, {"index", i}});
    }
  }
  if (!rows.empty()) {
    return rows;
  }

  const auto& suspects = Field(summary, "suspects");
  const auto& answer = Field(summary, "quick_answer");
  const auto kind = Text(answer, "kind");
  const auto reason = Text(answer, "case");
  const auto file = Text(answer, "suspect_file");
  const bool freeze = !Text(answer, "headline").empty() && (kind == "freeze" || kind == "loading");
  const bool namedModule = freeze && reason != "gpu_driver" && !file.empty();
  const auto matches = [&](const Json& suspect) {
    return namedModule && SameFile(SuspectFile(suspect), file);
  };
  bool onStack = false;
  if (namedModule) {
    // A freeze may name the lock owner on a different thread. The stack
    // leading into that wait is useful context, never another prediction.
    std::ptrdiff_t index = -1;
    for (std::size_t i = 0; suspects.is_array() && i < suspects.size(); ++i) {
      if (matches(suspects[i])) {
        index = static_cast<std::ptrdiff_t>(i);
        onStack = true;
        break;
      }
    }
    rows.push_back({{"kind", "freeze_module"}, {"index", index}});
  }

  AddReferences(summary, rows);
  if (freeze && !namedModule && (reason != "none" || Text(answer, "suspect_mod").empty())) {
    return rows;
  }
  for (std::size_t i = 0; suspects.is_array() && i < suspects.size() && rows.size() < 7; ++i) {
    const auto& s = suspects[i];
    if (matches(s) || (SuspectFile(s).empty() && Text(s, "inferred_mod_name").empty())) {
      continue;
    }
    rows.push_back({{"kind", namedModule && !onStack ? "stack_context" : "suspect"}, {"index", i}});
  }
  return rows;
}

}  // namespace skydiag::dump_tool
