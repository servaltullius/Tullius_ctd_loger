#include "AnalyzerPipeline.h"

#include "AnalyzerInternals.h"
#include "CandidateConsensus.h"
#include "CrashHistory.h"
#include "CrashLoggerParseCore.h"
#include "EvidenceBuilderPrivate.h"
#include "I18nCore.h"
#include "JsonValue.h"
#include "LoadedSaves.h"
#include "MainThreadWait.h"
#include "OutputWriterInternals.h"
#include "ScopedHistoryFileLock.h"
#include "SkyrimDiagLongPath.h"
#include "SkyrimDiagSaveLoad.h"
#include "Utf.h"

#include <algorithm>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <nlohmann/json.hpp>

namespace skydiag::dump_tool {

using skydiag::dump_tool::internal::output_writer::DefaultOutDirForDump;
using skydiag::dump_tool::internal::output_writer::SelectIncidentForDump;

std::filesystem::path ResolveCrashHistoryPath(
  const std::wstring& dumpPath,
  const std::wstring& outDir,
  const AnalyzeOptions& opt)
{
  std::filesystem::path historyDir;
  if (!opt.output_dir.empty()) {
    historyDir = opt.output_dir;
  } else if (!outDir.empty()) {
    historyDir = outDir;
  } else {
    historyDir = std::filesystem::path(dumpPath).parent_path();
  }

  if (historyDir.empty()) {
    return {};
  }

  return historyDir / "crash_history.json";
}

void LoadIncidentCaptureProfile(
  const std::wstring& dumpPath,
  const std::wstring& outDir,
  AnalysisResult& out)
{
  const auto dumpFs = std::filesystem::path(dumpPath);
  const auto outBase = !outDir.empty()
    ? std::filesystem::path(outDir)
    : DefaultOutDirForDump(dumpFs);
  out.incident_snapshot = SelectIncidentForDump(dumpFs, outBase, out.pid);
  if (out.incident_snapshot->path.empty()) return;
  const auto incidentManifest = nlohmann::json::parse(out.incident_snapshot->bytes, nullptr, false);
  if (!incidentManifest.is_object()) return;

  out.incident_capture_kind = JsonValueOr(incidentManifest, "capture_kind", std::string{});
  if (const auto diagnostics = incidentManifest.find("dump_diagnostics");
      diagnostics != incidentManifest.end() && diagnostics->is_object()) {
    const auto artifacts = incidentManifest.find("artifacts");
    const auto manifestDump = artifacts == incidentManifest.end() ? std::wstring{} :
      Utf8ToWide(JsonValueOr(*artifacts, "dump", std::string{}));
    const auto dumpName = dumpFs.filename().wstring();
    if (!manifestDump.empty() && manifestDump.size() == dumpName.size() &&
        CompareStringOrdinal(manifestDump.data(), static_cast<int>(manifestDump.size()),
          dumpName.data(), static_cast<int>(dumpName.size()), TRUE) == CSTR_EQUAL) {
      if (const auto exited = diagnostics->find("process_exited_during_dump");
          exited != diagnostics->end() && exited->is_boolean()) {
        out.incident_process_exited_during_dump = exited->get<bool>();
      }
    }
  }
  if (const auto context = incidentManifest.find("context");
      context != incidentManifest.end() && context->is_object()) {
    out.incident_unhandled_exception_signal = JsonValueOr(*context, "unhandled_exception_signal", false);
    out.incident_stopped_in_handler = JsonValueOr(*context, "stopped_in_handler", false);
    if (const auto fault = context->find("second_fault"); fault != context->end() && fault->is_object()) {
      IncidentSecondFault second{};
      second.code = JsonValueOr(*fault, "exception_code", 0u);
      second.address = JsonValueOr(*fault, "exception_addr", std::uint64_t{});
      second.tid = JsonValueOr(*fault, "faulting_tid", 0u);
      second.dump_filename = JsonValueOr(*fault, "dump_filename", std::string{});
      second.reason = JsonValueOr(*fault, "reason", std::string{});
      second.resumed = JsonValueOr(*fault, "resumed", false);
      if (second.code != 0u && second.tid != 0u && (!second.dump_filename.empty() || !second.reason.empty())) {
        out.incident_second_fault = std::move(second);
      }
    }
  }
  if (incidentManifest.contains("capture_profile") && incidentManifest["capture_profile"].is_object()) {
    const auto& capture_profile = incidentManifest["capture_profile"];
    out.incident_capture_profile_present = true;
    if (out.incident_capture_kind.empty()) {
      out.incident_capture_kind = JsonValueOr(capture_profile, "capture_kind", std::string{});
    }
    out.incident_capture_profile_base_mode = JsonValueOr(capture_profile, "base_mode", std::string{});
    out.incident_capture_profile_code_segments = JsonValueOr(capture_profile, "include_code_segments", false);
    out.incident_capture_profile_process_thread_data = JsonValueOr(capture_profile, "include_process_thread_data", false);
    out.incident_capture_profile_full_memory_info = JsonValueOr(capture_profile, "include_full_memory_info", false);
    out.incident_capture_profile_module_headers = JsonValueOr(capture_profile, "include_module_headers", false);
    out.incident_capture_profile_indirect_memory = JsonValueOr(capture_profile, "include_indirect_memory", false);
    out.incident_capture_profile_ignore_inaccessible_memory =
      JsonValueOr(capture_profile, "ignore_inaccessible_memory", false);
    out.incident_capture_profile_full_memory = JsonValueOr(capture_profile, "include_full_memory", false);
  }
  if (incidentManifest.contains("recapture_evaluation") && incidentManifest["recapture_evaluation"].is_object()) {
    const auto recapture_evaluation =
      internal::output_writer::NormalizeRecaptureEvaluation(incidentManifest["recapture_evaluation"]);
    out.incident_recapture_evaluation_present = true;
    out.incident_recapture_triggered = JsonValueOr(recapture_evaluation, "triggered", false);
    out.incident_recapture_kind = JsonValueOr(recapture_evaluation, "kind", std::string{});
    out.incident_recapture_target_profile = JsonValueOr(recapture_evaluation, "target_profile", std::string{});
    out.incident_recapture_escalation_level = JsonValueOr(recapture_evaluation, "escalation_level", 0u);
    out.incident_recapture_reasons.clear();
    if (recapture_evaluation.contains("reasons") && recapture_evaluation["reasons"].is_array()) {
      for (const auto& reason : recapture_evaluation["reasons"]) {
        if (reason.is_string()) {
          out.incident_recapture_reasons.push_back(reason.get<std::string>());
        }
      }
    }
  }
}

namespace {

std::string CrashHistoryIdentityKey(const AnalysisResult& out)
{
  if (!out.dump_identity.IsValid()) {
    return {};
  }
  return out.dump_identity.sha256 + "." + out.dump_identity.StorageMetadataKey();
}

void AppendHistoryCandidateKey(
  std::wstring_view rawValue,
  std::unordered_set<std::string>* seen,
  std::vector<std::string>* outKeys)
{
  if (!seen || !outKeys || rawValue.empty()) {
    return;
  }

  const auto canonical = WideToUtf8(CanonicalCandidateKey(rawValue));
  if (!canonical.empty() && seen->insert(canonical).second) {
    outKeys->push_back(canonical);
  }
}

std::string QuickAnswerConfidence(std::string_view likelihood, i18n::Language language)
{
  const auto level = internal::QuickAnswerConfidenceLevel(likelihood);
  if (level == i18n::ConfidenceLevel::kUnknown) {
    return {};
  }
  return WideToUtf8(i18n::ConfidenceText(language, level));
}

}  // namespace

std::vector<std::string> CollectHistoryCandidateKeys(const AnalysisResult& out)
{
  std::vector<std::string> keys;
  std::unordered_set<std::string> seen;

  // A lock-owner freeze is bucketed by the owner thread or the deadlock; the
  // main thread's bystanders would vote for themselves in every repeat.
  // So is an engine loop on a NaN value, by the loop: its stack plugins are
  // the call path. So is a deadlock on the engine's own locks.
  if (IsLockOwnerFreezeState(out.freeze_analysis.state_id) || out.engine_spin.nan_detected ||
      out.engine_lock_deadlock.detected) {
    return keys;
  }

  if (!out.actionable_candidates.empty()) {
    const bool dataSource = out.quick_answer.case_id == "effect_mesh" || out.quick_answer.case_id == "casting_spell";
    const auto limit = std::min<std::size_t>(out.actionable_candidates.size(), dataSource ? 1u : 5u);
    for (std::size_t i = 0; i < limit; ++i) {
      const auto& candidate = out.actionable_candidates[i];
      AppendHistoryCandidateKey(candidate.plugin_name, &seen, &keys);
      AppendHistoryCandidateKey(candidate.mod_name, &seen, &keys);
      AppendHistoryCandidateKey(candidate.module_filename, &seen, &keys);
      AppendHistoryCandidateKey(candidate.display_name, &seen, &keys);
    }
  }

  // A freeze whose main thread waited in a dialog, the engine or the driver, or
  // was not in the deadlock, has bystanders on its stack (ADR-0006, ADR-0009,
  // ADR-0054). Recording them would make every repeat of the same freeze vote
  // for them through the bucket.
  const bool stackIsBystander = out.modal_dialog_wait.detected || SuspectsAreMainThreadCallPath(out);
  if (keys.empty()) {
    // Nor the refs of a log that may be another crash's (FirstCulpritObjectRef).
    for (const auto& ref : out.crash_logger_object_refs) {
      if (out.crash_logger_pairing_ambiguous) {
        break;
      }
      if (crashlogger_core::IsLocationObjectTypeAscii(WideToUtf8(ref.best_object_type))) {
        continue;  // where the player was, not a candidate
      }
      AppendHistoryCandidateKey(ref.esp_name, &seen, &keys);
    }
    if (!internal::IsFreezeWithNonModuleCause(out.quick_answer)) {
      for (const auto& suspect : out.suspects) {
        if (stackIsBystander) {
          // Except the plugin the main thread was waiting on (it leads).
          if (HasBlockedGameThread(out.main_thread_wait)) {
            AppendHistoryCandidateKey(!suspect.inferred_mod_name.empty() ? suspect.inferred_mod_name : suspect.module_filename, &seen, &keys);
          }
          break;
        }
        AppendHistoryCandidateKey(!suspect.inferred_mod_name.empty() ? suspect.inferred_mod_name : suspect.module_filename, &seen, &keys);
      }
    }
  }

  return keys;
}

void LoadCrashHistoryContext(
  const std::filesystem::path& historyPath,
  const std::wstring& dumpPath,
  const std::string& analysisTimestamp,
  AnalysisResult& out)
{
  // Read again when a lock-owner freeze changes the bucket key.
  out.history_stats.clear();
  out.bucket_candidate_repeats.clear();
  out.history_correlation = {};
  out.save_load.earlier_crashes = 0;
  out.save_load.crash_places = 0;
  out.save_load.all_places_known = true;
  out.save_load.other_save_crashes = 0;
  out.save_load.history_fingerprint.clear();
  if (historyPath.empty()) {
    return;
  }

  // ADR-0025 (2026-11-06): another save that loaded, as the helper recorded
  // it. Only loads up to this capture count, so its answer stays as it was
  // first analyzed and needs no history fingerprint; without one this
  // session's blackbox (DetectSaveLoad) is what is left.
  if (out.save_load.in_progress && !out.save_load.key.empty()) {
    const auto loads = ReadLoadedSaves(historyPath.parent_path() / skydiag::kLoadedSavesFileName);
    if (const auto other = NewestOtherLoadedSave(loads, out.save_load.key, out.dump_capture_unix)) {
      out.save_load.other_loaded_name = Utf8OrAnsiToWide(other->name_utf8);
      out.save_load.other_loaded_unix = other->loaded_unix;
      out.save_load.other_loaded_this_session =
        !out.save_load.attempt_key.empty() && !other->attempt_key.empty() &&
        skydiag::SameSaveLoadSession(other->attempt_key, out.save_load.attempt_key);
    }
  }

  ScopedHistoryFileLock historyLock(historyPath);
  if (!historyLock.Acquire(/*timeoutMs=*/2000)) {
    out.diagnostics.push_back(L"[History] failed to acquire lock for crash_history.json");
    return;
  }

  CrashHistory history;
  history.LoadFromFile(historyPath);
  const auto dumpFile = WideToUtf8(std::filesystem::path(dumpPath).filename().wstring());
  const auto dumpIdentityKey = CrashHistoryIdentityKey(out);
  const auto rootId = out.incident_snapshot ? out.incident_snapshot->root_id : std::string{};
  const bool recapture = !rootId.empty() && out.incident_capture_kind == "crash_recapture";
  const auto bucketKey = WideToUtf8(out.crash_bucket_key);

  // ADR-0025: earlier failed loads of the same save (by capture time, so the
  // order the dumps are analyzed in does not matter), and in how many places
  // they and this capture failed. Counted before this dump's own entry is
  // removed, which an entry with no capture time is ordered by.
  if (out.save_load.in_progress && !out.save_load.key.empty()) {
    SaveLoadCrashQuery query{};
    query.save_key = out.save_load.key;
    query.place = internal::SaveLoadFailurePlace(out);
    query.attempt_key = out.save_load.attempt_key;
    query.capture_unix = out.dump_capture_unix;
    query.content_sha256 = out.dump_identity.sha256;
    query.dump_file = dumpFile;
    query.dump_identity_key = dumpIdentityKey;
    query.root_incident_id = rootId;
    query.is_recapture = recapture;
    const auto saveStats = history.GetSaveLoadCrashStats(query);
    out.save_load.earlier_crashes = saveStats.count;
    out.save_load.other_save_crashes = saveStats.other_save_count;
    out.save_load.crash_places = saveStats.places.size();
    out.save_load.all_places_known = saveStats.all_places_known;
    out.save_load.history_fingerprint = history.SaveLoadHistoryFingerprint(out.dump_identity.sha256, rootId, recapture);
  }

  history.RemoveEntriesForDumpFile(dumpFile, dumpIdentityKey, rootId, recapture);
  if (!out.matched_module_builds.empty() || !out.captured_plugin_dlls.empty()) {
    CrashHistoryEntry current{};
    current.dump_identity_key = dumpIdentityKey;
    current.root_incident_id = rootId;
    current.bucket_key = bucketKey;
    current.capture_unix = out.dump_capture_unix;
    current.matched_module_builds = out.matched_module_builds;
    current.captured_plugin_dlls = out.captured_plugin_dlls;
    out.repeated_modules = history.ComparePreviousModules(current);
  }

  out.history_stats = history.GetModuleStats(20);

  for (const auto& stats : history.GetBucketCandidateStats(bucketKey)) {
    if (stats.count == 0 || stats.candidate_key.empty()) {
      continue;
    }
    out.bucket_candidate_repeats.push_back({ stats.candidate_key, stats.count });
  }

  const auto bucketStats = history.GetBucketStats(bucketKey);
  if (bucketStats.count > 0) {
    out.history_correlation.count = bucketStats.count + 1;
    out.history_correlation.first_seen = bucketStats.first_seen.empty() ? analysisTimestamp : bucketStats.first_seen;
    out.history_correlation.last_seen = analysisTimestamp;
  }

}

namespace {

// A history that does not parse is kept as crash_history.json.corrupt.<time>,
// as the helper keeps a damaged bucket stats file, and a new one starts (the
// helper's retention keeps the newest copy for a day). A rename keeps the old
// write time, which retention ages the copy by, so it is set to now.
bool SetDamagedHistoryAside(
  const std::filesystem::path& historyPath,
  const std::string& analysisTimestamp,
  AnalysisResult& out)
{
  std::string stamp;
  for (const char c : analysisTimestamp) {
    if ((c >= '0' && c <= '9') || c == 'T' || c == 'Z') {
      stamp.push_back(c);
    }
  }
  auto aside = historyPath;
  aside += ".corrupt." + (stamp.empty() ? std::string("0") : stamp);
  std::error_code ec;
  std::filesystem::rename(skydiag::PathForIo(historyPath), skydiag::PathForIo(aside), ec);
  if (ec) {
    out.diagnostics.push_back(
      L"[History] crash_history.json does not parse and could not be set aside (error " + std::to_wstring(ec.value()) +
      L"); it is left as is, and this crash is not added");
    return false;
  }
  std::error_code timeEc;
  std::filesystem::last_write_time(skydiag::PathForIo(aside), std::filesystem::file_time_type::clock::now(), timeEc);
  out.diagnostics.push_back(
    L"[History] crash_history.json does not parse; kept as " + aside.filename().wstring() + L", and a new history started");
  return true;
}

}  // namespace

void RemoveReclassifiedCrashHistoryEntry(const std::filesystem::path& historyPath, AnalysisResult& out)
{
  const auto identityKey = CrashHistoryIdentityKey(out);
  if ((!out.process_exit.detected && !out.crash_logger_freeze_dump_exception &&
       !out.crash_logger_freeze_dump_fault) ||
      historyPath.empty() || identityKey.empty()) {
    return;
  }

  ScopedHistoryFileLock historyLock(historyPath);
  if (!historyLock.Acquire(/*timeoutMs=*/2000)) {
    out.diagnostics.push_back(L"[History] failed to acquire lock for crash_history.json");
    return;
  }

  CrashHistory history;
  // A same-name legacy row cannot be tied to this exact dump.
  if (history.Load(historyPath) == CrashHistoryLoad::kLoaded &&
      history.RemoveEntriesForDumpFile({}, identityKey) != 0u &&
      !history.SaveToFile(historyPath)) {
    out.diagnostics.push_back(L"[History] failed to save crash_history.json");
  }
}

namespace {

// A HANG1 bucket is also used for candidate correlation. Keep that contract
// separate from the narrower, chronological episode count shown to players.
void PrepareFreezeGroup(CrashHistoryEntry& entry, AnalysisResult& out)
{
  const auto& answer = out.quick_answer;
  const auto& state = out.freeze_analysis.state_id;
  if (!out.is_hang_like || out.is_manual_capture || out.is_second_fault_capture || out.exc_code ||
      (answer.kind != "freeze" && answer.kind != "loading") || state.empty() ||
      !entry.bucket_key.starts_with("HANG1-") || !entry.capture_unix || entry.dump_identity_key.empty() ||
      internal::KeepsOutOfCrashHistory(out)) {
    return;
  }
  const auto& deadlock = out.engine_lock_deadlock;
  const bool mechanism = deadlock.detected || out.engine_spin.nan_detected ||
    state == "crash_logger_thread_dump_deadlock" || out.modal_dialog_wait.detected;
  const auto& wait = out.main_thread_wait;
  std::string signature = answer.kind + "|" + out.game_version + "|" + state + "|" + entry.bucket_key;
  if (out.modal_dialog_wait.detected) {
    // A generic SKSE opener (or no opener) can report unrelated errors.
    // Include the actual window and its named DLL in the hash only.
    const auto& dialog = out.modal_dialog_wait;
    const auto title = bucket::LowerTrimmed(dialog.dialog_title);
    const auto message = bucket::LowerTrimmed(dialog.dialog_text);
    const auto named = bucket::LowerTrimmed(dialog.named_module_filename);
    if (title.empty() && message.empty() && named.empty()) return;
    for (const auto* field : { &title, &message, &named }) {
      const auto value = WideToUtf8(*field);
      signature += "|" + std::to_string(value.size()) + ":" + value;
    }
  } else if (deadlock.kind == "confirmed_cycle") {
    // Distinguish lock modes even when two cycles use the same call sites.
    // Keep directed adjacency, independent of the starting thread and VA.
    std::vector<std::string> edges;
    for (const auto& link : deadlock.cycle) {
      if (!link.lock_rva && (link.caller.module.empty() || !link.caller.offset)) return;
      const auto site = link.lock_rva ? "static:" + std::to_string(*link.lock_rva)
        : WideToUtf8(bucket::LowerTrimmed(link.caller.module)) + "+" + std::to_string(link.caller.offset);
      edges.push_back(site + "/" + link.wants + "/" + link.held_as);
    }
    if (edges.empty()) return;
    std::vector<std::string> pairs;
    for (std::size_t i = 0; i < edges.size(); ++i) {
      pairs.push_back(edges[i] + ">" + edges[(i + 1) % edges.size()]);
    }
    std::ranges::sort(pairs);
    for (const auto& pair : pairs) signature += "|" + pair;
  } else if (!mechanism) {
    const auto& owner = out.main_thread_lock_owner;
    const bool identifiedOwner = state == "lock_owner_wait" && owner.tid &&
      (!owner.top_module.empty() || !owner.thread_name.empty());
    if (!identifiedOwner) {
      if (!wait.wait_site_rva || wait.waiting_module.empty()) return;
      signature += "|" + std::to_string(wait.wait_site_rva);
    }
  }
  std::ostringstream groupKey;
  groupKey << "FRZ1-" << std::hex << std::setw(16) << std::setfill('0') << bucket::Fnv1a64(signature);
  entry.freeze_group_key = groupKey.str();
  entry.freeze_episode_key = out.freeze_episode_key;
  out.freeze_recurrence.match = mechanism ? "mechanism" : "wait_site";
}

void RecordFreezeRecurrence(const CrashHistory& history, const CrashHistoryEntry& entry, AnalysisResult& out)
{
  const bool mechanism = out.freeze_recurrence.match == "mechanism";
  auto& group = out.freeze_recurrence;
  group = history.GetFreezeRecurrence(entry);
  group.match = mechanism ? "mechanism" : "wait_site";
  if (group.occurrences < 2) return;

  const auto n = std::to_wstring(group.occurrences);
  const bool en = out.language == i18n::Language::kEnglish;
  const auto note = mechanism
    ? (en ? L"This freeze pattern has been recorded " + n + L" times."
          : L"같은 유형의 프리징이 이번까지 " + n + L"회 기록됐습니다.")
    : (en ? L"This wait pattern has appeared " + n + L" times. The causes may differ."
          : L"같은 대기 양상이 이번까지 " + n + L"회 보였습니다. 원인은 서로 다를 수 있습니다.");
  if (!out.quick_answer.context_note.empty()) out.quick_answer.context_note += L" ";
  out.quick_answer.context_note += note;
  out.summary_sentence += L" " + note;
  EvidenceItem evidence{};
  evidence.confidence_level = mechanism ? i18n::ConfidenceLevel::kHigh : i18n::ConfidenceLevel::kMedium;
  evidence.confidence = i18n::ConfidenceText(out.language, evidence.confidence_level);
  evidence.title = en ? L"Repeated freeze" : L"반복 프리징";
  evidence.details = note + L" (" + Utf8OrAnsiToWide(group.key) + L")";
  out.evidence.push_back(std::move(evidence));
}

}  // namespace

void AppendCrashHistoryEntry(
  const std::filesystem::path& historyPath,
  const std::wstring& dumpPath,
  const std::string& analysisTimestamp,
  AnalysisResult& out)
{
  if (historyPath.empty()) {
    return;
  }

  CrashHistoryEntry entry{};
  entry.timestamp_utc = analysisTimestamp;
  entry.dump_file = WideToUtf8(std::filesystem::path(dumpPath).filename().wstring());
  entry.dump_identity_key = CrashHistoryIdentityKey(out);
  if (out.incident_snapshot) {
    entry.root_incident_id = out.incident_snapshot->root_id;
    entry.is_recapture = !entry.root_incident_id.empty() && out.incident_capture_kind == "crash_recapture";
  }
  entry.bucket_key = WideToUtf8(out.crash_bucket_key);

  // A freeze's top is the module its quick answer names, and none when it
  // names no module (IsFreezeWithNonModuleCause); a crash keeps the first suspect.
  const auto& answer = out.quick_answer;
  if (answer.kind == "freeze" || answer.kind == "loading") {
    if (!internal::IsFreezeWithNonModuleCause(answer)) {
      // Keep the spelling the stack list shows when the module is present.
      const auto* suspect = internal::FindStackSuspectForModule(out, answer.suspect_file);
      const std::wstring& file = suspect ? suspect->module_filename : answer.suspect_file;
      entry.top_suspect = WideToUtf8(file);
      const auto* candidate = FindActionableCandidateForModule(out, file);
      if (!candidate) {
        entry.confidence = QuickAnswerConfidence(answer.likelihood, out.language);
      } else if (!candidate->confidence.empty()) {
        entry.confidence = WideToUtf8(candidate->confidence);
      } else if (suspect) {
        entry.confidence = WideToUtf8(suspect->confidence);
      }
    }
  } else if (!out.suspects.empty()) {
    const auto& topSuspect = out.suspects.front();
    entry.top_suspect = WideToUtf8(topSuspect.module_filename);
    // The grade the report and the quick answer's candidate show, not the
    // callstack-only one (FindActionableCandidateForModule).
    const auto* candidate = FindActionableCandidateForModule(out, topSuspect.module_filename);
    entry.confidence = WideToUtf8(candidate && !candidate->confidence.empty() ? candidate->confidence
                                                                               : topSuspect.confidence);
  }
  for (const auto& s : out.suspects) {
    if (!s.module_filename.empty()) {
      entry.all_suspects.push_back(WideToUtf8(s.module_filename));
    }
  }
  if (!entry.top_suspect.empty() &&
      std::find(entry.all_suspects.begin(), entry.all_suspects.end(), entry.top_suspect) == entry.all_suspects.end()) {
    entry.all_suspects.push_back(entry.top_suspect);
  }
  if (out.signature_match) {
    entry.signature_id = out.signature_match->id;
  }
  entry.candidate_keys = CollectHistoryCandidateKeys(out);
  entry.matched_module_builds = out.matched_module_builds;
  entry.captured_plugin_dlls = out.captured_plugin_dlls;
  entry.capture_unix = out.dump_capture_unix;
  if (internal::CountsAsFailedLoad(out)) {
    entry.loading_save_key = out.save_load.key;
    entry.loading_save_name = WideToUtf8(out.save_load.name);
    entry.loading_fault_place = internal::SaveLoadFailurePlace(out);
    entry.loading_attempt_key = out.save_load.attempt_key;
  }

  PrepareFreezeGroup(entry, out);
  // A transient I/O failure is not evidence that this freeze has no history.
  // The viewer can retry an eligible capture on the next open after recovery.
  out.freeze_history_pending = !entry.freeze_group_key.empty();
  ScopedHistoryFileLock historyLock(historyPath);
  if (!historyLock.Acquire(/*timeoutMs=*/2000)) {
    out.diagnostics.push_back(L"[History] failed to acquire lock for crash_history.json");
    return;
  }

  // Saving after a failed load would replace every earlier entry with this one.
  CrashHistory history;
  switch (history.Load(historyPath)) {
    case CrashHistoryLoad::kLoaded:
    case CrashHistoryLoad::kMissing:
      break;
    case CrashHistoryLoad::kDamaged:
      if (!SetDamagedHistoryAside(historyPath, analysisTimestamp, out)) {
        return;
      }
      break;
    case CrashHistoryLoad::kUnreadable:
      out.diagnostics.push_back(L"[History] crash_history.json could not be read; it is left as is, and this crash is not added");
      return;
    case CrashHistoryLoad::kUnsupportedVersion:
      out.freeze_history_pending = false;
      out.diagnostics.push_back(
        L"[History] crash_history.json has a version this analyzer does not know; it is left as is, and this crash is "
        L"not added");
      return;
  }

  const auto save = [&]() {
    if (history.SaveToFile(historyPath)) return true;
    out.diagnostics.push_back(L"[History] failed to save crash_history.json");
    return false;
  };
  if (!out.freeze_history_pending) {
    history.AddEntry(std::move(entry));
    save();
    return;
  }

  // Keep this entry for the count. Only fingerprint rows that survived the
  // size cap and copy merge and were successfully committed to the history.
  history.AddEntry(entry);
  if (save()) {
    RecordFreezeRecurrence(history, entry, out);
    out.freeze_history_pending = false;
  }
}

}  // namespace skydiag::dump_tool
