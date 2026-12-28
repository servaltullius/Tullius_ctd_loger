#include "RecordedCrashLogger.h"

#include "Analyzer.h"
#include "AnalyzerScoringPolicy.h"
#include "CrashLogger.h"
#include "CrashLoggerParseCore.h"
#include "OutputWriterInternals.h"
#include "SkyrimDiagLongPath.h"
#include "SkyrimDiagStringUtil.h"
#include "Utf.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <stdexcept>

namespace skydiag::dump_tool {
namespace {
namespace fs = std::filesystem;
namespace writer = internal::output_writer;
using Json = nlohmann::json;
using Ref = AnalysisResult::CrashLoggerModReference;
constexpr auto kFile = L"CrashLoggerEvidence.json";
constexpr std::size_t kBytes = 128u << 10;

bool ValidHash(std::string_view hash)
{
  return hash.size() == 64 && hash.find_first_not_of("0123456789abcdef") == hash.npos;
}

// Bind to the dump and its recovered prefix without retaining any raw
// addresses. A different walk, even of the same bytes, requires a fresh log.
std::string Binding(const AnalysisResult& r, std::size_t count)
{
  if (!r.dump_identity.IsValid() || !r.pid || !r.exc_tid || !r.exc_addr ||
      count < 2 || count > 128 || count > r.stackwalk_primary_pcs.size() ||
      count > r.stackwalk_primary_modules.size() || r.stackwalk_primary_tid != r.exc_tid ||
      r.stackwalk_primary_pcs.front() != r.exc_addr || r.earlier_exception.detected ||
      r.is_second_fault_capture || r.second_fault_lead) return {};
  std::string key = r.dump_identity.sha256 + "/" + std::to_string(r.pid) + "/" +
    std::to_string(r.exc_tid) + "/" + std::to_string(r.exc_code);
  for (std::size_t i = 0; i < count; ++i) {
    key += "/" + std::to_string(r.stackwalk_primary_pcs[i]) + "/" + WideToUtf8(WideLower(r.stackwalk_primary_modules[i]));
  }
  return ContentSha256(key);
}

bool Safe(std::string_view value)
{
  return value.size() <= 512 && value.find_first_of("\\/\"") == value.npos &&
    !std::ranges::any_of(value, [](unsigned char c) { return c < 32; });
}

Json References(const std::vector<Ref>& rows, bool& ambiguous)
{
  Json result = Json::array();
  const auto field = [&](std::wstring_view text) {
    auto utf8 = WideToUtf8(text);
    if (Safe(utf8)) return utf8;
    // Preserve the remaining evidence, but never turn a missing field
    // into an unambiguous spell argument.
    ambiguous = true;
    return std::string{};
  };
  for (const auto& ref : rows) {
    result.push_back({WideToUtf8(ref.esp_name), field(ref.best_object_type), field(ref.best_location),
                      field(ref.form_id), ref.ref_count, ref.relevance_score});
  }
  return result;
}

std::vector<Ref> ReadReferences(const Json& rows, bool plugins)
{
  if (!rows.is_array() || rows.size() > 128) throw std::invalid_argument("references");
  std::vector<Ref> result;
  for (const auto& row : rows) {
    if (!row.is_array() || row.size() != 6) throw std::invalid_argument("reference");
    for (int i = 0; i < 4; ++i) {
      if (!Safe(row.at(i).get_ref<const std::string&>())) throw std::invalid_argument("field");
    }
    auto& ref = result.emplace_back();
    ref.esp_name = Utf8ToWide(row.at(0).get<std::string>());
    const auto name = WideLower(ref.esp_name);
    if (plugins ? (!name.ends_with(L".esp") && !name.ends_with(L".esm") && !name.ends_with(L".esl")) ||
                    name.find(L':') != name.npos : !name.empty()) throw std::invalid_argument("plugin");
    ref.best_object_type = Utf8ToWide(row.at(1).get<std::string>());
    ref.best_location = Utf8ToWide(row.at(2).get<std::string>());
    ref.form_id = Utf8ToWide(row.at(3).get<std::string>());
    if (!row.at(4).is_number_unsigned() || !row.at(5).is_number_unsigned() ||
        row.at(4) > 100000 || row.at(5) > 1000) throw std::invalid_argument("counts");
    ref.ref_count = row.at(4).get<std::uint32_t>();
    ref.relevance_score = row.at(5).get<std::uint32_t>();
  }
  return result;
}

bool Restore(const fs::path& path, AnalysisResult& r)
{
  auto bytes = ReadWholeFileUtf8(skydiag::PathForIo(path), nullptr, kBytes);
  if (!bytes) return false;
  const auto root = Json::parse(*bytes, [](int depth, Json::parse_event_t, Json&) {
    if (depth > 8) throw std::invalid_argument("record depth");
    return true;
  });
  const auto& payload = root.at("record");
  const auto& functions = payload.at("functions");
  const auto binding = Binding(r, functions.size());
  if (binding.empty() || !functions.is_array() || payload.at("schema") != 1 ||
      payload.at("binding") != binding || root.at("checksum") != ContentSha256(payload.dump())) return false;
  auto hash = payload.at("log_sha256").get<std::string>();
  if (!ValidHash(hash)) return false;
  std::vector<std::wstring> names;
  for (const auto& function : functions) {
    const auto& value = function.get_ref<const std::string&>();
    if (!Safe(value)) return false;
    names.push_back(Utf8ToWide(value));
  }
  auto base = payload.at("null_base").get<std::string>();
  if (!base.empty() && base != "rax" && base != "rcx") return false;
  auto refs = ReadReferences(payload.at("refs"), true);
  auto objects = ReadReferences(payload.at("objects"), false);
  const bool ambiguous = payload.at("ambiguous_spell").get<bool>();
  std::vector<AnalysisResult::RegisterResource> files;
  const auto& assets = payload.at("assets");
  if (!assets.is_array() || assets.size() > 12) return false;
  for (const auto& asset : assets) {
    const auto reg = asset.at(0).get<std::string>();
    const auto file = asset.at(1).get<std::string>();
    const auto parsed = crashlogger_core::ParseRegisterAssetsAscii("REGISTERS:\n" + reg + " 0x0 \"" + file + "\"\n");
    if (parsed.size() != 1 || parsed[0].location != reg || parsed[0].path != file) return false;
    files.push_back({reg, Utf8ToWide(file), {}, {}});
  }
  // Save role indices, never free-form module names or precomputed scores.
  // Restore only modules re-observed at those depths in the bound prefix.
  const auto& roles = payload.at("roles");
  if (!roles.is_array() || roles.size() != 4 ||
      !std::ranges::all_of(roles, [](const Json& field) { return field.is_number_unsigned() && field <= 128; })) return false;
  auto depth = roles.at(1).get<std::size_t>();
  const auto start = roles.at(2).get<std::size_t>();
  const auto length = roles.at(3).get<std::uint32_t>();
  const auto module = [&](std::size_t slot) -> std::wstring {
    if (slot >= names.size()) return {};
    const auto& name = r.stackwalk_primary_modules[slot];
    if (!WideLower(name).ends_with(L".dll") || name.find_first_of(L"\\/:") != name.npos) return {};
    return name;
  };
  auto direct = roles.at(0) == 0 ? module(0) : std::wstring{};
  auto first = module(depth);
  auto streak = module(start);
  if (!length || start + length > names.size()) streak.clear();
  for (std::size_t i = 0; !streak.empty() && i < length; ++i) {
    if (module(start + i) != streak) return false;
  }
  // An older version recorded the mods that handed a console command on, and
  // left out a hook framework that had the command (ADR-0050).
  const auto handedOn = [&](const std::wstring& name) {
    return std::ranges::any_of(r.console_command_passers, [&](const auto& passer) { return WideLower(passer) == WideLower(name); });
  };
  if (handedOn(streak)) streak.clear();
  if (handedOn(first)) first.clear();
  for (std::size_t i = 0; first.empty() && i <= internal::policy::kMaxActionableFrameDepth; ++i) {
    if (const auto name = module(i); !name.empty() && WideLower(name) == WideLower(r.console_command_module)) {
      first = name;
      depth = i;
      if (i == 0) direct = name;
    }
  }
  // Commit as a unit. Do not synthesize a live log, path, time or pairing
  // confidence. No raw log text, source names, stacks or object names.
  r.recorded_log_sha256 = std::move(hash);
  r.matched_frame_functions = std::move(names);
  r.matched_null_base = std::move(base);
  r.crash_logger_object_refs = std::move(refs);
  r.crash_logger_unattributed_objects = std::move(objects);
  r.register_resources = std::move(files);
  r.ambiguous_spell_argument = ambiguous;
  r.crash_logger_direct_fault_eligible = !direct.empty();
  r.crash_logger_direct_fault_module = std::move(direct);
  r.crash_logger_first_actionable_probable_eligible = !first.empty();
  r.crash_logger_first_actionable_probable_depth = first.empty() ? 0 : depth;
  r.crash_logger_first_actionable_probable_module = std::move(first);
  r.crash_logger_probable_streak_eligible = !streak.empty();
  r.crash_logger_probable_streak_start_depth = streak.empty() ? 0 : start;
  r.crash_logger_probable_streak_length = streak.empty() ? 0 : length;
  r.crash_logger_probable_streak_module = std::move(streak);
  r.crash_logger_recorded = true;
  return true;
}
}  // namespace

void SaveCrashLoggerEvidence(const fs::path& identityDir, const AnalysisResult& r)
{
  if (!r.use_crash_logger || r.crash_logger_recorded || r.crash_logger_log_path.empty() ||
      r.crash_logger_pairing_confidence != "high" || r.crash_logger_pairing_ambiguous ||
      r.crash_logger_conflicting_reports || r.crash_logger_later_crash || r.crash_logger_is_thread_dump ||
      r.pid != r.crash_logger_process_id || r.exc_tid != r.crash_logger_exception_tid ||
      r.exc_addr != r.crash_logger_exception_address || !ValidHash(r.crash_logger_log_sha256)) return;
  const auto binding = Binding(r, r.matched_frame_functions.size());
  if (binding.empty()) return;
  Json names = Json::array(), assets = Json::array();
  for (const auto& function : r.matched_frame_functions) {
    const auto value = WideToUtf8(function);
    names.push_back(Safe(value) ? value : "");
  }
  for (const auto& file : r.register_resources) assets.push_back({file.location, WideToUtf8(file.path)});
  const auto slot = [&](bool eligible, const std::wstring& module, std::size_t depth) {
    return eligible && depth < names.size() && WideLower(module) == WideLower(r.stackwalk_primary_modules[depth])
      ? depth : std::size_t{128};
  };
  const auto start = slot(r.crash_logger_probable_streak_eligible, r.crash_logger_probable_streak_module,
                          r.crash_logger_probable_streak_start_depth);
  const Json roles = Json::array({
    slot(r.crash_logger_direct_fault_eligible, r.crash_logger_direct_fault_module, 0),
    slot(r.crash_logger_first_actionable_probable_eligible, r.crash_logger_first_actionable_probable_module,
         r.crash_logger_first_actionable_probable_depth),
    start, start < names.size() ? (std::min)(names.size() - start, std::size_t{r.crash_logger_probable_streak_length}) : 0u
  });
  bool ambiguous = r.ambiguous_spell_argument;
  auto refs = References(r.crash_logger_object_refs, ambiguous);
  auto objects = References(r.crash_logger_unattributed_objects, ambiguous);
  // Reject invalid owner names and counts before they can replace a usable record.
  (void)ReadReferences(refs, true);
  (void)ReadReferences(objects, false);
  const Json payload = {
    {"roles", roles},
    {"schema", 1}, {"binding", binding}, {"log_sha256", r.crash_logger_log_sha256},
    {"functions", names}, {"null_base", r.matched_null_base}, {"assets", assets},
    {"refs", std::move(refs)}, {"objects", std::move(objects)}, {"ambiguous_spell", ambiguous}
  };
  const Json doc = {{"record", payload}, {"checksum", ContentSha256(payload.dump())}};
  const auto bytes = doc.dump();
  if (bytes.size() <= kBytes) writer::WriteTextUtf8(identityDir / kFile, bytes, nullptr);
}

bool RestoreCrashLoggerEvidence(AnalysisResult& r)
{
  if (!r.use_crash_logger || !r.crash_logger_searched || !r.dump_identity.IsValid() ||
      !r.crash_logger_log_path.empty() || !r.crash_logger_candidates.empty() ||
      !r.crash_logger_inventory_sha256.empty() || r.crash_logger_pairing_ambiguous ||
      r.crash_logger_conflicting_reports || r.crash_logger_process_mismatch ||
      r.crash_logger_location_mismatch || r.crash_logger_later_crash || r.crash_logger_is_thread_dump ||
      !r.matched_frame_functions.empty()) return false;
  const auto home = writer::DefaultOutDirForDump(r.dump_path);
  const auto current = r.out_dir.empty() ? home : fs::path(r.out_dir);
  const auto file = writer::IdentityArtifactDirectory(current, r.dump_identity) / kFile;
  std::error_code ec;
  if (skydiag::ExistsForIo(file, ec)) return Restore(file, r);
  return !ec && current != home && Restore(writer::IdentityArtifactDirectory(home, r.dump_identity) / kFile, r);
}

}  // namespace skydiag::dump_tool
