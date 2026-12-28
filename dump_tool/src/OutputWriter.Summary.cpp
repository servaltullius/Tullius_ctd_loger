#include "OutputWriterPipeline.h"
#include "TextFormat.h"
#include "ProcessExit.h"

#include "AnalyzerBuild.h"
#include "DumpObjects.h"
#include "GameLockWait.h"
#include "JsonValue.h"
#include "MainThreadWait.h"
#include "GpuDriverLog.h"
#include "DisplayChanges.h"
#include "MemorySnapshot.h"
#include "NextAction.h"
#include "OutputWriterInternals.h"
#include "RecommendationClass.h"
#include "SkyrimDiagCloseRequest.h"
#include "SkyrimDiagShared.h"
#include "Utf.h"
#include "WctTypes.h"

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace skydiag::dump_tool {

using skydiag::dump_tool::internal::output_writer::DumpIdentityJson;
using skydiag::dump_tool::internal::output_writer::SelectIncidentForDump;
using skydiag::dump_tool::internal::output_writer::IsUnknownModuleField;
using skydiag::dump_tool::internal::output_writer::LoadExistingSummaryTriage;
using skydiag::dump_tool::internal::output_writer::MaybeRedactPath;
using skydiag::dump_tool::internal::output_writer::RedactAbsolutePathStrings;
using skydiag::dump_tool::internal::output_writer::RedactSymbolSearchPath;
using skydiag::dump_tool::internal::output_writer::TruncateUtf8;

namespace {

nlohmann::json ArchiveProvidersJson(const std::vector<BsaProvider>& providers)
{
  auto result = nlohmann::json::array();
  for (const auto& p : providers) {
    result.push_back({ { "mod", WideToUtf8(p.mod) }, { "archive", WideToUtf8(p.archive) } });
    if (!p.mod_folder.empty() && p.mod_folder != p.mod) result.back()["mod_folder"] = WideToUtf8(p.mod_folder);
  }
  return result;
}

// ADR-0010: one object read from the dump, as dump_objects[] and
// freeze_analysis.thread_objects[].objects[] carry it.
nlohmann::json DumpObjectJson(const DumpObject& object)
{
  nlohmann::json files = nlohmann::json::array();
  for (const auto& file : object.source_files) {
    files.push_back(WideToUtf8(file));
  }
  const auto address = internal::HexUpper(object.address);
  nlohmann::json entry = {
    { "location", WideToUtf8(object.location) },
    { "address", address },
    { "type", WideToUtf8(object.type_name) },
    { "module", WideToUtf8(object.module) },
    { "is_form", object.is_form },
    { "form_id", object.form_id },
    { "form_type", object.form_type },
    { "source_files", std::move(files) },
    { "name", WideToUtf8(object.name) },
    { "relevance", object.relevance },
  };
  if (object.has_base_object) {
    nlohmann::json baseFiles = nlohmann::json::array();
    for (const auto& file : object.base_source_files) {
      baseFiles.push_back(WideToUtf8(file));
    }
    entry["base_object"] = {
      { "type", WideToUtf8(object.base_type_name) },
      { "form_id", object.base_form_id },
      { "source_files", std::move(baseFiles) },
    };
    if (object.has_leveled_original) {
      // shared/SkyrimDiagExtraData.h: the NPC a leveled actor was rolled from.
      nlohmann::json originalFiles = nlohmann::json::array();
      for (const auto& file : object.leveled_original_files) {
        originalFiles.push_back(WideToUtf8(file));
      }
      entry["base_object"]["leveled_from"] = {
        { "type", WideToUtf8(object.leveled_original_type_name) },
        { "form_id", object.leveled_original_form_id },
        { "source_files", std::move(originalFiles) },
      };
    }
  }
  if (object.is_package) {
    // shared/SkyrimDiagPackage.h: what the package was made from and of.
    nlohmann::json package = { { "type", object.package_type } };
    if (object.package_has_template) {
      nlohmann::json templateFiles = nlohmann::json::array();
      for (const auto& file : object.package_template_files) {
        templateFiles.push_back(WideToUtf8(file));
      }
      package["template"] = { { "form_id", object.package_template_form_id }, { "source_files", std::move(templateFiles) } };
    }
    if (object.package_has_data) {
      nlohmann::json types = nlohmann::json::array();
      for (const auto& type : object.package_data_types) {
        types.push_back(WideToUtf8(type));
      }
      package["data_count"] = object.package_data_count;
      package["data_types"] = std::move(types);
    }
    entry["package"] = std::move(package);
  }
  return entry;
}

}  // namespace

#ifndef SKYDIAG_ANALYZER_VERSION
#define SKYDIAG_ANALYZER_VERSION ""
#endif
constexpr const char* kAnalyzerVersion = SKYDIAG_ANALYZER_VERSION;

namespace {

// The heartbeat event's tid identifies the thread running the SKSE task,
// which can differ from the main thread on AE. Keep the two observations
// separate. CPU deltas are diagnostics only, never a freeze classifier.
void AddHeartbeatDiagnostics(nlohmann::json& summary, const AnalysisResult& r,
  const std::optional<internal::WctFreezeSummary>& wct)
{
  const EventRow* latest = nullptr;
  const EventRow* previous = nullptr;
  for (auto it = r.events.rbegin(); it != r.events.rend(); ++it) {
    if (it->type != static_cast<std::uint16_t>(skydiag::EventType::kHeartbeat) || !it->b) continue;
    if (!latest) {
      latest = &*it;
    } else if (it->b == latest->b) {
      previous = &*it;
      break;
    }
  }
  // A short session or overwritten ring may leave only the counter.
  // A missing interface flag by itself says nothing about task execution.
  if (r.has_blackbox && (r.blackbox_heartbeat_not_started || r.blackbox_last_heartbeat_ms >= 0.0 || latest)) {
    summary["heartbeat"]["task_observed"] = latest != nullptr || r.blackbox_last_heartbeat_ms >= 0.0;
  }
  if (!latest) return;
  const auto mainTid = static_cast<std::uint32_t>(latest->b);
  auto& samples = summary["heartbeat"];
  samples["main_thread_id"] = mainTid;
  samples["task_thread_id"] = latest->tid;
  if (latest->tid) samples["task_on_main_thread"] = mainTid == latest->tid;
  if (latest->d == skydiag::kHeartbeatCpuSample) {
    samples["main_thread_cpu_ms"] = latest->c / 10'000.0;
    if (previous && previous->d == skydiag::kHeartbeatCpuSample && previous->c <= latest->c &&
        previous->t_ms < latest->t_ms) {
      samples["sample_interval_ms"] = latest->t_ms - previous->t_ms;
      samples["main_thread_cpu_delta_ms"] = (latest->c - previous->c) / 10'000.0;
    }
  }
  if (!wct || !wct->has_capture) return;
  if (wct->heartbeat_age_known) samples["task_age_sec"] = wct->secondsSinceHeartbeat;
  if (wct->gameWindow.inForegroundKnown) samples["in_foreground"] = wct->gameWindow.inForeground;
  if (wct->gameWindow.responsiveKnown) samples["window_responsive"] = wct->gameWindow.responsive;
  if (wct->gameWindow.tid) {
    samples["window_thread_id"] = wct->gameWindow.tid;
    if (mainTid == wct->gameWindow.tid && wct->gameWindow.cpu100ns &&
        latest->d == skydiag::kHeartbeatCpuSample && *wct->gameWindow.cpu100ns >= latest->c) {
      samples["main_thread_cpu_since_sample_ms"] = (*wct->gameWindow.cpu100ns - latest->c) / 10'000.0;
    }
  }
  if (wct->capture_passes >= 2) {
    samples["main_thread_repeated_wait_cycle"] =
      std::find(wct->repeated_cycle_tids.begin(), wct->repeated_cycle_tids.end(), mainTid) !=
      wct->repeated_cycle_tids.end();
  }
}

void AddSummaryHeader(nlohmann::json& summary, const AnalysisResult& r, bool redactPaths,
  const IncidentSnapshot& incident)
{
  constexpr std::uint32_t kSummarySchemaVersion = 2;
  summary["schema"] = {
    { "name", "SkyrimDiagSummary" },
    { "version", kSummarySchemaVersion },
  };
  // Additive: the product version of the analyzer that wrote this summary.
  // The viewer analyzes a dump again when its saved summary is older than
  // itself, so fields added since then show without pressing Analyze.
  summary["analyzer_version"] = kAnalyzerVersion;
  // Additive: tells builds of one version apart (two RCs), ADR-0020.
  summary["analyzer_build"] = AnalyzerBuild();
  summary["dump_path"] = WideToUtf8(MaybeRedactPath(r.dump_path, redactPaths));
  summary["dump_identity"] = DumpIdentityJson(r.dump_identity);
  const auto inputFiles = [](const std::vector<AnalysisInputFile>& inputs) {
    nlohmann::json files = nlohmann::json::array();
    for (const auto& file : inputs) {
      files.push_back({{ "filename", WideToUtf8(file.filename) }, { "sha256", file.sha256 },
                       { "same_directory", file.same_directory }});
    }
    return files;
  };
  summary["analysis_inputs"] = {
    { "language", r.language == i18n::Language::kEnglish ? "en" : "ko" },
    { "allow_online_symbols", r.online_symbol_source_allowed },
    { "use_crash_logger", r.use_crash_logger },
    { "crash_logger_searched", r.crash_logger_searched },
    { "crash_logger_candidates", inputFiles(r.crash_logger_candidates) },
    { "crash_logger_inventory_sha256", r.crash_logger_inventory_sha256 },
    { "incident_candidates", inputFiles(incident.candidates) },
  };
  summary["pid"] = r.pid;
  summary["state_flags"] = r.state_flags;
  summary["summary_sentence"] = WideToUtf8(r.summary_sentence);
  // Additive (schema v2 consumers ignore it): the summary in everyday words.
  if (!r.quick_answer.headline.empty()) {
    const auto& qa = r.quick_answer;
    summary["quick_answer"] = {
      { "kind", qa.kind },
      { "case", qa.case_id },
      { "suspect_mod", WideToUtf8(qa.suspect_mod) },
      { "suspect_file", WideToUtf8(qa.suspect_file) },
      { "likelihood", qa.likelihood },
      { "likelihood_text", WideToUtf8(qa.likelihood_text) },
      { "headline", WideToUtf8(qa.headline) },
      { "action", WideToUtf8(qa.action) },
      { "why_not_certain", WideToUtf8(qa.why_not_certain) },
      { "how_it_crashed", WideToUtf8(qa.how_it_crashed) },
    };
    if (!qa.context_note.empty()) {
      summary["quick_answer"]["context_note"] = WideToUtf8(qa.context_note);
    }
  }
  summary["crash_bucket_key"] = WideToUtf8(r.crash_bucket_key);
  summary["crash_bucket_version"] = r.crash_bucket_version;
  summary["analysis"] = {
    { "target_status", r.target_status },
    { "target_image", WideToUtf8(r.target_image) },
    { "is_crash_like", r.is_crash_like },
    { "is_hang_like", r.is_hang_like },
    { "is_snapshot_like", r.is_snapshot_like },
    { "is_manual_capture", r.is_manual_capture },
    { "is_filtered_clean_exit", r.is_filtered_clean_exit },
    { "is_forced_close", r.forced_close.detected },
    { "is_process_exit_crash", r.process_exit.detected },
    { "is_slow_shutdown", r.quit_before_freeze.detected },
    { "crash_logger_later_crash", r.crash_logger_later_crash },
  };
  if (r.dump_missing_exception_thread) {
    summary["analysis"]["dump_missing_exception_thread"] = true;
    summary["analysis"]["dump_thread_count"] = r.dump_thread_count;
  }
  if (r.is_second_fault_capture) {
    summary["analysis"]["is_second_fault_capture"] = true;
  }
  if (r.second_fault_lead) {
    summary["analysis"]["second_fault_lead"] = true;
  }
  if (r.is_freeze_in_handler) {
    summary["analysis"]["is_freeze_in_handler"] = true;
  }
  if (r.is_filtered_clean_exit) {
    summary["clean_exit_evidence"] = {
      { "validated", true },
      { "dump_state", r.clean_exit_dump_state },
      { "filter_context", r.clean_exit_filter_context },
      { "unhandled_signal_left_set", r.clean_exit_unhandled_signal_left_set },
      { "sidecar_filename", WideToUtf8(r.clean_exit_evidence_filename) },
    };
  }
  // Additive (ADR-0022): the close request this crash followed.
  // window_seconds only for the kinds that have a window: the quit flag's
  // (game_quit, forced_quit) cover any later crash (ADR-0022, 2026-11-17).
  if (r.forced_close.detected) {
    summary["forced_close"] = {
      { "kind", r.forced_close.kind },
      { "seconds_before_crash", std::round(r.forced_close.seconds_before_crash * 1000.0) / 1000.0 },
    };
    if (!r.forced_close.from_quit_flag && skydiag::CloseRequestKindIdHasWindow(r.forced_close.kind)) {
      summary["forced_close"]["window_seconds"] = static_cast<double>(skydiag::kForcedCloseCrashWindowMs) / 1000.0;
    }
  }
  if (r.process_exit.detected) {
    summary["process_exit"] = {
      { "initiator", internal::ProcessExitInitiatorId(r.process_exit.initiator) },
      { "initiator_module", WideToUtf8(r.process_exit.initiator_module) },
      { "initiator_mod", WideToUtf8(r.process_exit.initiator_mod) },
      { "during_startup", r.process_exit.during_startup },
      { "fault_module", WideToUtf8(r.fault_module_filename) },
    };
  }
  if (const auto& close = r.freeze_close; !close.relation.empty()) {
    auto& context = summary["freeze_close"];
    context = { { "relation", close.relation }, { "kind", close.kind }, { "quit_flag", close.quit_flag } };
    if (close.seconds_after_heartbeat) {
      context["seconds_after_heartbeat"] = *close.seconds_after_heartbeat;
      context["threshold_seconds"] = close.threshold_sec;
    }
  }
  // Additive (ADR-0035): the quit this freeze followed.
  if (r.quit_before_freeze.detected) {
    summary["quit_before_freeze"] = { { "kind", r.quit_before_freeze.kind } };
  }
  // Additive (ADR-0025): the save the newest load started with.
  if (r.save_load.seen) {
    const auto& save = r.save_load;
    summary["save_load"] = {
      { "name", WideToUtf8(save.name) },
      { "key", save.key },
      { "in_progress", save.in_progress },
      { "seconds_loading", std::round(save.seconds_loading * 10.0) / 10.0 },
      { "timed_to_crash", save.timed_to_crash },
      { "earlier_failed_loads", save.earlier_crashes },
      { "failed_load_places", save.crash_places },
      { "other_save_failed_loads", save.other_save_crashes },
      { "damaged_save_suspected", r.quick_answer.case_id == "damaged_save" },
    };
    if (!save.other_loaded_name.empty()) {
      // ADR-0025 (2026-11-06): loaded_unix is 0 when only this session's
      // blackbox showed it.
      summary["save_load"]["other_save_loaded"] = {
        { "name", WideToUtf8(save.other_loaded_name) },
        { "loaded_unix", save.other_loaded_unix },
        { "this_session", save.other_loaded_this_session },
      };
    }
    if (!save.history_fingerprint.empty()) {
      // The viewer analyzes the dump again when crash_history.json no longer
      // gives this (SaveLoadHistoryFingerprint.cs).
      summary["save_load"]["history_fingerprint"] = save.history_fingerprint;
    }
  }
  summary["privacy"] = {
    { "path_redaction_applied", redactPaths },
    { "online_symbol_source_allowed", r.online_symbol_source_allowed },
    { "online_symbol_source_used", r.online_symbol_source_used },
  };
}

void AddIncidentJson(
  nlohmann::json& summary, const AnalysisResult& r, const IncidentSnapshot& snapshot, bool redactPaths)
{
  const auto incidentManifest = nlohmann::json::parse(snapshot.bytes, nullptr, false);
  if (!snapshot.path.empty() && incidentManifest.is_object()) {
    nlohmann::json artifacts = nlohmann::json::object();
    if (incidentManifest.contains("artifacts") && incidentManifest["artifacts"].is_object()) {
      artifacts = incidentManifest["artifacts"];
    }
    if (!artifacts.contains("etw")) {
      artifacts["etw"] = "";
    }

    nlohmann::json privacy = nlohmann::json::object();
    if (incidentManifest.contains("privacy") && incidentManifest["privacy"].is_object()) {
      privacy = incidentManifest["privacy"];
    }
    nlohmann::json captureProfile = nlohmann::json::object();
    if (incidentManifest.contains("capture_profile") && incidentManifest["capture_profile"].is_object()) {
      captureProfile = incidentManifest["capture_profile"];
    }
    if (!captureProfile.contains("capture_kind")) {
      captureProfile["capture_kind"] = "";
    }
    if (!captureProfile.contains("base_mode")) {
      captureProfile["base_mode"] = "";
    }
    if (!captureProfile.contains("include_code_segments")) {
      captureProfile["include_code_segments"] = false;
    }
    if (!captureProfile.contains("code_segments_scope")) {
      // Manifests before ADR-0023: code segments meant every module's code.
      captureProfile["code_segments_scope"] =
        captureProfile["include_code_segments"].is_boolean() && captureProfile["include_code_segments"].get<bool>()
          ? "all"
          : "none";
    }
    if (!captureProfile.contains("include_process_thread_data")) {
      captureProfile["include_process_thread_data"] = false;
    }
    if (!captureProfile.contains("include_full_memory_info")) {
      captureProfile["include_full_memory_info"] = false;
    }
    if (!captureProfile.contains("include_module_headers")) {
      captureProfile["include_module_headers"] = false;
    }
    if (!captureProfile.contains("include_indirect_memory")) {
      captureProfile["include_indirect_memory"] = false;
    }
    if (!captureProfile.contains("ignore_inaccessible_memory")) {
      captureProfile["ignore_inaccessible_memory"] = false;
    }
    if (!captureProfile.contains("include_full_memory")) {
      captureProfile["include_full_memory"] = false;
    }

    nlohmann::json recaptureEvaluation = nlohmann::json::object();
    if (incidentManifest.contains("recapture_evaluation") && incidentManifest["recapture_evaluation"].is_object()) {
      recaptureEvaluation =
        internal::output_writer::NormalizeRecaptureEvaluation(incidentManifest["recapture_evaluation"]);
    }
    if (!recaptureEvaluation.contains("triggered")) {
      recaptureEvaluation["triggered"] = false;
    }
    if (!recaptureEvaluation.contains("target_profile")) {
      recaptureEvaluation["target_profile"] = "none";
    }
    if (!recaptureEvaluation.contains("reasons")) {
      recaptureEvaluation["reasons"] = nlohmann::json::array();
    }
    if (!recaptureEvaluation.contains("escalation_level")) {
      recaptureEvaluation["escalation_level"] = 0;
    }

    summary["incident"] = {
      { "manifest_sha256", ContentSha256(snapshot.bytes) },
      { "root_incident_id", snapshot.root_id },
      { "incident_id", JsonValueOr(incidentManifest, "incident_id", std::string{}) },
      { "capture_kind", JsonValueOr(incidentManifest, "capture_kind", std::string{}) },
      { "artifacts", std::move(artifacts) },
      { "capture_profile", std::move(captureProfile) },
      { "recapture_evaluation", std::move(recaptureEvaluation) },
      { "manifest_path", WideToUtf8(MaybeRedactPath(snapshot.path, redactPaths)) },
      { "privacy", std::move(privacy) },
    };
    // A publication collision can move the richer dump to a later
    // millisecond. Expose only the helper link verified against this PID.
    if (!snapshot.root_id.empty() && summary["incident"]["capture_kind"] == "crash_recapture") {
      summary["incident"]["source_incident_id"] = snapshot.root_id;
    }
  }
  if (const auto& second = r.incident_second_fault; second) {
    auto& fault = summary["incident"]["second_fault"];
    fault = {
      { "exception_code", second->code },
      { "exception_addr", second->address },
      { "faulting_tid", second->tid },
      { "resumed", second->resumed },
    };
    if (!second->dump_filename.empty()) {
      fault["dump_filename"] = second->dump_filename;
    } else {
      fault["reason"] = second->reason;
    }
  }
}

void AddExceptionAndCrashLoggerJson(nlohmann::json& summary, const AnalysisResult& r, bool redactPaths)
{
  summary["exception"] = nlohmann::json::object();
  summary["exception"]["code"] = r.exc_code;
  summary["exception"]["thread_id"] = r.exc_tid;
  summary["exception"]["address"] = r.exc_addr;
  summary["exception"]["fault_module_offset"] = r.fault_module_offset;
  summary["exception"]["module_plus_offset"] = WideToUtf8(r.fault_module_plus_offset);
  summary["exception"]["fault_module_unknown"] = IsUnknownModuleField(r.fault_module_plus_offset);
  summary["exception"]["module_path"] = WideToUtf8(MaybeRedactPath(r.fault_module_path, redactPaths));
  summary["exception"]["inferred_mod_name"] = WideToUtf8(r.inferred_mod_name);
  summary["exception"]["external_software"] = WideToUtf8(r.fault_module_external_software);
  if (const auto& earlier = r.earlier_exception; earlier.detected && !r.is_filtered_clean_exit) {
    // ADR-0039: the exception the thread was handling when this one happened.
    std::vector<std::string> handlerOnly;
    for (const auto& module : earlier.handler_only_modules) {
      handlerOnly.push_back(WideToUtf8(module));
    }
    std::vector<std::string> frames;
    for (const auto& frame : earlier.frames) {
      frames.push_back(WideToUtf8(frame));
    }
    summary["exception"]["earlier_exception"] = {
      { "code", earlier.code },
      { "flags", earlier.flags },
      { "address", earlier.address },
      { "info", earlier.info },
      { "module_plus_offset", WideToUtf8(earlier.module_plus_offset) },
      { "module_offset", earlier.module_offset },
      { "module_path", WideToUtf8(MaybeRedactPath(earlier.module_path, redactPaths)) },
      { "inferred_mod_name", WideToUtf8(earlier.inferred_mod_name) },
      { "module_is_mod", earlier.module_is_mod },
      { "handler_module", WideToUtf8(earlier.handler_module_filename) },
      { "handler_inferred_mod_name", WideToUtf8(earlier.handler_inferred_mod_name) },
      { "handler_only_modules", handlerOnly },
      { "frames", frames },
      { "dispatcher_depth", earlier.dispatcher_depth },
      { "context_address", earlier.context_address },
      { "record_address", earlier.record_address },
      { "text",
        WideToUtf8(earlier_exception::DescribeTechnical(earlier, r.exc_code, r.language == i18n::Language::kEnglish)) },
    };
    // Additive: the crash stack is cut above this exception, and the frames
    // between are missing from dispatcher_depth too.
    if (earlier.below_cut) {
      summary["exception"]["earlier_exception"]["below_cut"] = true;
    }
  }
  summary["game_version"] = r.game_version;

  summary["crash_logger"] = nlohmann::json::object();
  summary["crash_logger"]["log_path"] = WideToUtf8(MaybeRedactPath(r.crash_logger_log_path, redactPaths));
  summary["crash_logger"]["log_sha256"] = r.crash_logger_log_sha256;
  if (r.crash_logger_report_isolated) {
    summary["crash_logger"]["report_sha256"] = r.crash_logger_report_sha256;
  }
  summary["crash_logger"]["version"] = WideToUtf8(r.crash_logger_version);
  if (r.crash_logger_process_id != 0) {
    summary["crash_logger"]["process_id"] = r.crash_logger_process_id;
  }
  if (r.crash_logger_exception_tid != 0) {
    summary["crash_logger"]["exception_tid"] = r.crash_logger_exception_tid;
  }
  summary["crash_logger"]["pairing"] = {
    { "time_delta_ms", r.crash_logger_pairing_time_delta_ms },
    { "runner_up_time_delta_ms", r.crash_logger_pairing_runner_up_time_delta_ms },
    { "eligible_candidate_count", r.crash_logger_pairing_eligible_candidate_count },
    { "nearby_competitor_count", r.crash_logger_pairing_nearby_competitor_count },
    { "selected_kind", r.crash_logger_pairing_selected_kind },
    { "same_directory", r.crash_logger_pairing_same_directory },
    { "ambiguous", r.crash_logger_pairing_ambiguous },
    { "location_mismatch", r.crash_logger_location_mismatch },
    { "process_mismatch", r.crash_logger_process_mismatch },
    { "conflicting_reports", r.crash_logger_conflicting_reports },
    { "report_isolated", r.crash_logger_report_isolated },
    { "evidence_excluded", r.crash_logger_process_mismatch || r.crash_logger_conflicting_reports },
    { "confidence", r.crash_logger_pairing_confidence },
  };
  summary["crash_logger"]["top_modules"] = nlohmann::json::array();
  for (const auto& m : r.crash_logger_top_modules) {
    summary["crash_logger"]["top_modules"].push_back(WideToUtf8(m));
  }
  summary["crash_logger"]["direct_fault_module"] = WideToUtf8(r.crash_logger_direct_fault_module);
  summary["crash_logger"]["first_actionable_probable_module"] = WideToUtf8(r.crash_logger_first_actionable_probable_module);
  summary["crash_logger"]["probable_streak_module"] = WideToUtf8(r.crash_logger_probable_streak_module);
  summary["crash_logger"]["probable_streak_length"] = r.crash_logger_probable_streak_length;
  summary["crash_logger"]["direct_fault_eligible"] = r.crash_logger_direct_fault_eligible;
  summary["crash_logger"]["first_actionable_probable_eligible"] = r.crash_logger_first_actionable_probable_eligible;
  summary["crash_logger"]["probable_streak_eligible"] = r.crash_logger_probable_streak_eligible;
  summary["crash_logger"]["frame_signal_strength"] = r.crash_logger_frame_signal_strength;
  if (r.matched_frame_functions.empty() && r.crash_logger_process_id) {
    summary["crash_logger"]["dump_match_status"] = r.early_frame_conflict ? "frame_conflict" :
      !r.exc_addr ? "no_fault_address" : r.stackwalk_primary_pcs.size() < 2 ? "short_stack" : "unverified";
  }
  if (!r.matched_frame_functions.empty()) {
    auto& linked = summary["crash_logger"]["dump_match"];
    linked["source"] = r.crash_logger_recorded ? "recorded" : "live";
    if (r.crash_logger_recorded) linked["recorded_log_sha256"] = r.recorded_log_sha256;
    linked["frames"] = r.matched_frame_functions.size();
    linked["named_frames"] = std::count_if(r.matched_frame_functions.begin(), r.matched_frame_functions.end(),
      [](const auto& name) { return !name.empty(); });
    linked["verified_null_base"] = r.matched_null_base;
    for (const auto& row : r.register_resources) {
      auto providers = nlohmann::json::array();
      for (const auto& mod : row.providers) providers.push_back(WideToUtf8(mod));
      linked["register_files"].push_back({
        { "register", row.location }, { "path", WideToUtf8(row.path) },
        { "providers_source", r.mo2_providers_source }, { "providers", providers },
        { "archive_providers", ArchiveProvidersJson(row.archive_providers) }
      });
    }
    for (const auto& mod : r.repeated_modules) {
      auto& entry = linked["previous_same_bucket"].emplace_back();
      entry["module"] = mod.filename;
      if (mod.presence == ModuleComparison::Presence::kBoth) {
        entry["build_changed"] = mod.changed;
      } else {
        entry["loaded_as_skse_plugin"] = mod.presence == ModuleComparison::Presence::kAdded ? "current_only" : "previous_only";
      }
    }
  }
  if (!r.crash_logger_cpp_exception_type.empty() ||
      !r.crash_logger_cpp_exception_info.empty() ||
      !r.crash_logger_cpp_exception_throw_location.empty() ||
      !r.crash_logger_cpp_exception_module.empty()) {
    summary["crash_logger"]["cpp_exception"] = nlohmann::json::object();
    summary["crash_logger"]["cpp_exception"]["type"] = WideToUtf8(r.crash_logger_cpp_exception_type);
    summary["crash_logger"]["cpp_exception"]["info"] = WideToUtf8(r.crash_logger_cpp_exception_info);
    summary["crash_logger"]["cpp_exception"]["throw_location"] = WideToUtf8(r.crash_logger_cpp_exception_throw_location);
    summary["crash_logger"]["cpp_exception"]["module"] = WideToUtf8(r.crash_logger_cpp_exception_module);
  }

  if (!r.crash_logger_object_refs.empty()) {
    summary["crash_logger"]["object_refs"] = nlohmann::json::array();
    for (const auto& ref : r.crash_logger_object_refs) {
      summary["crash_logger"]["object_refs"].push_back({
        { "esp_name", WideToUtf8(ref.esp_name) },
        { "best_object_type", WideToUtf8(ref.best_object_type) },
        { "best_location", WideToUtf8(ref.best_location) },
        { "object_name", WideToUtf8(ref.object_name) },
        { "form_id", WideToUtf8(ref.form_id) },
        { "ref_count", ref.ref_count },
        { "relevance_score", ref.relevance_score },
      });
    }
  }
  if (!r.crash_logger_exception_type.empty()) {
    summary["crash_logger"]["exception"] = {
      { "type", WideToUtf8(r.crash_logger_exception_type) },
      { "location", WideToUtf8(r.crash_logger_exception_location) },
      { "instruction", WideToUtf8(r.crash_logger_exception_instruction) },
    };
  }
  if (!r.crash_logger_unattributed_objects.empty()) {
    summary["crash_logger"]["objects_without_plugin"] = nlohmann::json::array();
    for (const auto& object : r.crash_logger_unattributed_objects) {
      summary["crash_logger"]["objects_without_plugin"].push_back({
        { "location", WideToUtf8(object.best_location) },
        { "object_type", WideToUtf8(object.best_object_type) },
        { "object_name", WideToUtf8(object.object_name) },
        { "form_id", WideToUtf8(object.form_id) },
      });
    }
  }

  if (!r.dump_objects.empty()) {
    // ADR-0010: objects read from the dump itself.
    summary["dump_objects"] = nlohmann::json::array();
    for (const auto& object : r.dump_objects) {
      summary["dump_objects"].push_back(DumpObjectJson(object));
    }
  }
}

void AddEnvironmentJson(nlohmann::json& summary, const AnalysisResult& r)
{
  if (r.memory.has_system || r.memory.has_process || r.memory.has_gpu) {
    const MemoryPressure pressure = AssessMemoryPressure(r.memory);
    nlohmann::json memory = nlohmann::json::object();
    if (r.memory.has_system) {
      memory["system"] = {
        { "ram_total_bytes", r.memory.ram_total_bytes },
        { "ram_available_bytes", r.memory.ram_available_bytes },
        { "commit_used_bytes", r.memory.commit_used_bytes },
        { "commit_limit_bytes", r.memory.commit_limit_bytes },
        { "commit_percent", pressure.commit_percent },
        { "commit_includes_snapshot_clone", r.memory.commit_includes_snapshot_clone },
      };
    }
    if (r.memory.has_process) {
      memory["process"] = {
        { "private_bytes", r.memory.process_private_bytes },
        { "working_set_bytes", r.memory.process_working_set_bytes },
        { "peak_working_set_bytes", r.memory.process_peak_working_set_bytes },
      };
    }
    if (r.memory.has_gpu) {
      memory["gpu"] = {
        { "name", WideToUtf8(r.memory.gpu_name) },
        { "vram_usage_bytes", r.memory.vram_usage_bytes },
        { "vram_budget_bytes", r.memory.vram_budget_bytes },
        { "vram_dedicated_bytes", r.memory.vram_dedicated_bytes },
        { "shared_usage_bytes", r.memory.gpu_shared_usage_bytes },
        { "vram_percent", pressure.vram_percent },
      };
    }
    memory["commit_high"] = pressure.commit_high;
    memory["vram_high"] = pressure.vram_high;
    summary["memory"] = std::move(memory);
  }
  if (const auto& log = r.gpu_driver_log; log.recorded) {
    // ADR-0026: the display drivers' events from the game's start to the capture.
    nlohmann::json events = nlohmann::json::array();
    for (const auto& event : log.events) {
      events.push_back({
        { "provider", WideToUtf8(event.provider) },
        { "id", event.id },
        { "level", event.level },
        { "unix", event.unix },
        { "message", WideToUtf8(event.message) },
      });
    }
    summary["gpu_driver_events"] = {
      { "since_unix", log.since_unix },
      { "until_unix", log.until_unix },
      { "total", log.total },
      { "complete", log.complete },
      { "problems", GpuDriverProblemCount(log) },
      { "events", std::move(events) },
    };
  }
  if (const auto& log = r.display_changes) {
    auto& record = summary["display_changes"];
    record = {
      { "sampled_since_sec", log->sampledSinceSec },
      { "last_sample_sec", log->lastSampleSec },
      { "total", log->total },
      { "covers_last_heartbeat", log->CoversLastHeartbeat() },
    };
    if (const auto* change = ReportedDisplayChange(*log)) {
      const auto modesJson = [](const std::vector<DisplayModeRow>& modes) {
        auto rows = nlohmann::json::array();
        for (const auto& mode : modes) {
          rows.push_back({ { "width", mode.width }, { "height", mode.height }, { "hz", mode.hz }, { "primary", mode.primary } });
        }
        return rows;
      };
      record["reported_change"] = {
        { "after_sec", change->afterSec },
        { "by_sec", change->bySec },
        { "before", modesJson(change->before) },
        { "after", modesJson(change->after) },
      };
    }
  }

  if (!r.problematic_modules.empty()) {
    summary["problematic_modules"] = nlohmann::json::array();
    for (const auto& module : r.problematic_modules) {
      summary["problematic_modules"].push_back({
        { "module", WideToUtf8(module.filename) },
        { "name", WideToUtf8(module.name) },
        { "mod_name", WideToUtf8(module.mod_name) },
      });
    }
  }

  if (r.signature_match.has_value()) {
    summary["signature_match"] = {
      { "id", r.signature_match->id },
      { "scope", r.signature_match->scope },
      { "mechanism", r.signature_match->scope == "mechanism" ? WideToUtf8(r.signature_match->cause) : "" },
      { "cause", WideToUtf8(r.signature_match->cause) },
      { "match_confidence", WideToUtf8(r.signature_match->confidence) },
      { "confidence", WideToUtf8(r.signature_match->confidence) },
    };
  } else {
    summary["signature_match"] = nullptr;
  }

  summary["graphics_environment"] = {
    { "enb_detected", r.graphics_env.enb_detected },
    { "reshade_detected", r.graphics_env.reshade_detected },
    { "dxvk_detected", r.graphics_env.dxvk_detected },
  };
  summary["graphics_environment"]["injection_modules"] = nlohmann::json::array();
  for (const auto& mod : r.graphics_env.injection_modules) {
    summary["graphics_environment"]["injection_modules"].push_back(WideToUtf8(mod));
  }
  if (r.graphics_diag.has_value()) {
    summary["graphics_diagnosis"] = {
      { "rule_id", r.graphics_diag->rule_id },
      { "cause", WideToUtf8(r.graphics_diag->cause) },
      { "confidence", WideToUtf8(r.graphics_diag->confidence) },
    };
  } else {
    summary["graphics_diagnosis"] = nullptr;
  }
}

void AddPluginScanJson(nlohmann::json& summary, const AnalysisResult& r, bool redactPaths)
{
  if (r.has_plugin_scan) {
    auto parsedPluginScan = nlohmann::json::parse(r.plugin_scan_json_utf8, nullptr, false);
    if (parsedPluginScan.is_discarded()) {
      summary["plugin_scan"] = nullptr;
      // Enough to see what went wrong; the full scan stays in the dump. The
      // text cannot be parsed, so its paths (the MO2 folders come first)
      // cannot be redacted one by one: a redacted summary leaves it out.
      if (!redactPaths) {
        constexpr std::size_t kRawPreviewBytes = 4096;
        summary["plugin_scan_raw"] = TruncateUtf8(r.plugin_scan_json_utf8, kRawPreviewBytes);
      }
    } else {
      // The per-plugin list (about 1 MB for a 4,000-plugin load order) is
      // input to the analysis, which reads it from the dump's own stream; the
      // summary keeps counts. Missing masters and plugin rules are reported
      // separately below.
      if (parsedPluginScan.is_object() && parsedPluginScan.contains("plugins") && parsedPluginScan["plugins"].is_array()) {
        std::size_t active = 0;
        std::size_t light = 0;
        for (const auto& plugin : parsedPluginScan["plugins"]) {
          active += JsonValueOr(plugin, "is_active", false) ? 1u : 0u;
          light += JsonValueOr(plugin, "is_esl", false) ? 1u : 0u;
        }
        parsedPluginScan["plugin_count"] = parsedPluginScan["plugins"].size();
        parsedPluginScan["active_plugin_count"] = active;
        parsedPluginScan["light_plugin_count"] = light;
        parsedPluginScan.erase("plugins");
      }
      summary["plugin_scan"] = std::move(parsedPluginScan);
    }

    if (!r.missing_masters.empty()) {
      auto mm = nlohmann::json::array();
      for (const auto& m : r.missing_masters) {
        mm.push_back(WideToUtf8(m));
      }
      summary["missing_masters"] = std::move(mm);
    } else {
      summary["missing_masters"] = nlohmann::json::array();
    }
    summary["needs_bees"] = r.needs_bees && r.is_crash_like;

    if (!r.plugin_diagnostics.empty()) {
      auto diags = nlohmann::json::array();
      for (const auto& d : r.plugin_diagnostics) {
        diags.push_back({
          { "rule_id", d.rule_id },
          { "cause", WideToUtf8(d.cause) },
          { "confidence", WideToUtf8(d.confidence) },
        });
      }
      summary["plugin_diagnostics"] = std::move(diags);
    }
  }
}

void AddFaultDetailsJson(nlohmann::json& summary, const AnalysisResult& r)
{
  if (!r.stackwalk_truncation.empty()) {
    const auto addr = internal::HexUpper(r.stackwalk_truncation_address);
    summary["stackwalk_truncation"] = {
      { "reason", r.stackwalk_truncation },
      { "depth", r.stackwalk_truncation_depth },
      { "address", addr },
      { "module", WideToUtf8(r.stackwalk_truncation_module) },
      { "unloaded_module", WideToUtf8(r.stackwalk_truncation_unloaded_module) },
    };
    // Additive (ADR-0027): the cut address is in hook code the helper
    // recorded, with the next jump recorded there (may be empty).
    if (r.stackwalk_truncation_hook_page != 0u) {
      const auto page = internal::HexUpper(r.stackwalk_truncation_hook_page);
      summary["stackwalk_truncation"]["hook_page"] = page;
      summary["stackwalk_truncation"]["hook_next_jump"] = WideToUtf8(r.stackwalk_truncation_hook_next_jump);
      summary["stackwalk_truncation"]["hook_next_jump_distance"] = r.stackwalk_truncation_hook_next_jump_distance;
    }
  }
  // Additive (ADR-0050): the console command the game was carrying out. The name
  // is empty for a mod's command; module is that mod.
  if (r.console_command_frame) {
    nlohmann::json passedThrough = nlohmann::json::array();
    for (const auto& module : r.console_command_passers) {
      passedThrough.push_back(WideToUtf8(module));
    }
    summary["console_command"] = {
      { "name", r.console_command.name },
      { "alias", r.console_command.alias },
      { "module", WideToUtf8(r.console_command_module) },
      { "passed_through", std::move(passedThrough) },
    };
  }
  if (!r.fault_unloaded_module.empty()) {
    summary["fault_unloaded_module"] = WideToUtf8(r.fault_unloaded_module);
  }
  // Additive (ADR-0019): what the faulting instruction of an access violation
  // did. Only the instruction's own bytes and register values; no memory.
  if (!r.fault_instruction.verdict.empty()) {
    const auto& fi = r.fault_instruction;
    const auto hex = internal::HexUpper;
    nlohmann::json j = {
      { "verdict", fi.verdict },
      { "access", fi.access },
      { "address", hex(fi.address) },
      { "mnemonic", fi.mnemonic },
      { "operand", fi.operand },
      { "bytes", fi.bytes },
      { "access_size", fi.access_size },
      { "address_matches", fi.address_matches },
      { "text", WideToUtf8(DescribeFaultInstruction(fi, r.fault_module_plus_offset, r.language == i18n::Language::kEnglish)) },
    };
    if (fi.address_matches) {
      j["effective_address"] = hex(fi.effective_address);
      // A register the operand does not use is left out, not written empty.
      if (!fi.base_register.empty()) {
        j["base_register"] = fi.base_register;
        j["base_value"] = hex(fi.base_value);
      }
      if (!fi.index_register.empty()) {
        j["index_register"] = fi.index_register;
        j["index_value"] = hex(fi.index_value);
        j["scale"] = fi.scale;
      }
    }
    if (!fi.call_site.empty()) {
      j["call_site"] = WideToUtf8(fi.call_site);
      j["call_instruction"] = fi.call_instruction;
    }
    if (!fi.object_table_register.empty()) {
      j["object_table_register"] = fi.object_table_register;
      j["object_table_address"] = hex(fi.object_table_address);
    }
    if (!fi.target_state.empty()) {
      j["target_state"] = fi.target_state;
    }
    if (!fi.base_value_form.empty()) {
      j["base_value_form"] = WideToUtf8(fi.base_value_form);
    }
    if (!fi.overwritten_text.empty()) {
      j["overwritten_text_register"] = fi.overwritten_text_register;
      j["overwritten_text"] = fi.overwritten_text;
    }
    summary["fault_instruction"] = std::move(j);
  }
  if (r.hook_stub_race.detected) {
    const auto& race = r.hook_stub_race;
    const auto stub = internal::HexUpper(race.stub_address);
    const auto target = internal::HexUpper(race.target_offset);
    summary["hook_stub_race"] = {
      { "stub_address", stub },
      { "target_module", WideToUtf8(race.target_module) },
      { "target_offset", target },
      { "target_mod_name", WideToUtf8(race.target_mod_name) },
      { "call_site", WideToUtf8(race.call_site) },
    };
  }
  if (r.freed_hook.detected) {
    // ADR-0024: whose hook the freed code was, from the helper's record.
    const auto& freed = r.freed_hook;
    const auto hex = internal::HexUpper;
    nlohmann::json pageModules = nlohmann::json::array();
    for (const auto& [module, stubs] : freed.page_modules) {
      pageModules.push_back({ { "module", WideToUtf8(module) }, { "stubs", stubs } });
    }
    summary["freed_hook"] = {
      { "address", hex(freed.address) },
      { "page_base", hex(freed.page_base) },
      { "exact", freed.exact },
      { "stub_kind", freed.stub_kind },
      { "owner_module", WideToUtf8(freed.owner_module) },
      { "owner_offset", freed.exact ? hex(freed.owner_offset) : std::string{} },
      { "owner_mod_name", WideToUtf8(freed.owner_mod_name) },
      { "last_seen_ms_ago", freed.last_seen_ms_ago },
      { "page_modules", std::move(pageModules) },
    };
  }

  if (!r.thread_entry_hook_modules.empty()) {
    nlohmann::json hooks = nlohmann::json::array();
    for (const auto& module : r.thread_entry_hook_modules) {
      hooks.push_back(WideToUtf8(module));
    }
    summary["thread_entry_hooks"] = std::move(hooks);
  }

  if (!r.resolved_functions.empty()) {
    nlohmann::json funcs = nlohmann::json::object();
    for (const auto& [offset, name] : r.resolved_functions) {
      const auto key = internal::HexUpper(offset);
      funcs[key] = name;
    }
    summary["resolved_functions"] = std::move(funcs);
  }
}

void AddResourcesJson(nlohmann::json& summary, const AnalysisResult& r, bool redactPaths)
{
  // crash_time: providers from the MO2 profile captured with the dump;
  // analysis_time: from the installation found when the dump was analyzed.
  summary["mo2"] = {
    { "providers_source", r.mo2_providers_source },
    { "profile", WideToUtf8(r.mo2_profile_name) },
    { "bsa", { { "source", "analysis_time" }, { "indexed", r.bsa_scan.indexed },
               { "skipped", r.bsa_scan.skipped }, { "limited", r.bsa_scan.limited },
               { "incomplete_folders", r.bsa_scan.incomplete_folders } } },
  };
  const auto resourceJson = [&](const ResourceRow& rr) {
    nlohmann::json providers = nlohmann::json::array();
    for (const auto& p : rr.providers) {
      providers.push_back(WideToUtf8(p));
    }
    return nlohmann::json{
      { "t_ms", rr.t_ms },
      { "tid", rr.tid },
      { "kind", WideToUtf8(rr.kind) },
      { "path", WideToUtf8(MaybeRedactPath(rr.path, redactPaths)) },
      { "providers", std::move(providers) },
      { "archive_providers", ArchiveProvidersJson(rr.archive_providers) },
      { "is_conflict", rr.is_conflict },
    };
  };
  summary["resources"] = nlohmann::json::array();
  for (const auto& rr : r.resources) summary["resources"].push_back(resourceJson(rr));
  summary["recent_scripts"] = nlohmann::json::array();
  for (const auto& rr : r.recent_scripts) summary["recent_scripts"].push_back(resourceJson(rr));
  const auto& script = r.script_evidence;
  if (script.examined || script.skipped || script.limited) {
    summary["script_evidence"] = {
      {"source", "analysis_time"}, {"file", WideToUtf8(script.file)}, {"mod", WideToUtf8(script.provider.mod)},
      {"archive", WideToUtf8(script.provider.archive)}, {"matched_identifiers", script.identifiers},
      {"long_string_match", script.exact}, {"ambiguous", script.ambiguous}, {"examined", script.examined},
      {"skipped", script.skipped}, {"limited", script.limited},
      {"partial", script.skipped || script.limited || r.bsa_scan.skipped || r.bsa_scan.incomplete_folders}
    };
  }
  const auto& callers = r.script_callers;
  if (!callers.function.empty()) {
    auto& node = summary["script_callers"] = {
      {"source", "analysis_time"}, {"function", WideToUtf8(callers.function)}, {"mods", nlohmann::json::array()},
      {"examined", callers.examined}, {"skipped", callers.skipped}, {"limited", callers.limited},
      {"partial", callers.skipped || callers.limited || r.bsa_scan.skipped || r.bsa_scan.incomplete_folders}
    };
    for (const auto& mod : callers.mods) {
      auto& scripts = node["mods"].emplace_back(nlohmann::json{{"mod", WideToUtf8(mod.name)}})["scripts"] = nlohmann::json::array();
      for (const auto& file : mod.scripts) scripts.push_back(WideToUtf8(file));
    }
  }
}

void AddFreezeWaitJson(nlohmann::json& summary, const AnalysisResult& r)
{
  summary["freeze_analysis"] = nlohmann::json::object();
  summary["freeze_analysis"]["state_id"] = r.freeze_analysis.state_id;
  if (r.freeze_history_pending) summary["freeze_analysis"]["history_pending"] = true;
  if (const auto& group = r.freeze_recurrence; !group.key.empty()) {
    auto& recurrence = summary["freeze_analysis"]["recurrence"];
    recurrence = {
      { "key", group.key }, { "match", group.match }, { "occurrences", group.occurrences },
      { "capture_unix", group.capture_unix }, { "history_fingerprint", group.history_fingerprint },
      { "first_capture_unix", group.first_capture_unix },
    };
    if (group.previous_capture_unix) recurrence["previous_capture_unix"] = group.previous_capture_unix;
  } else if (r.is_hang_like) {
    // A missing field in an older report still allows legacy bucket counts.
    summary["freeze_analysis"]["recurrence"] = nullptr;
  }
  summary["freeze_analysis"]["confidence"] = WideToUtf8(r.freeze_analysis.confidence);
  summary["freeze_analysis"]["support_quality"] = r.freeze_analysis.support_quality;
  summary["freeze_analysis"]["thread_module_consensus"] = {
    { "has_consensus", r.freeze_analysis.thread_module_consensus.has_consensus },
    { "main_thread_id", r.freeze_analysis.thread_module_consensus.main_thread_id },
    { "module_filename", WideToUtf8(r.freeze_analysis.thread_module_consensus.module_filename) },
    { "matching_thread_count", r.freeze_analysis.thread_module_consensus.matching_thread_count },
    { "stable_thread_count", r.freeze_analysis.thread_module_consensus.stable_thread_count },
    { "os_lock_cycle_proven", r.freeze_analysis.thread_module_consensus.os_lock_cycle_proven },
  };
  summary["freeze_analysis"]["modal_dialog_wait"] = {
    { "detected", r.modal_dialog_wait.detected },
    { "window_evidence", r.modal_dialog_wait.window_evidence },
    { "stack_evidence", r.modal_dialog_wait.stack_evidence },
    { "main_thread_id", r.modal_dialog_wait.main_thread_id },
    { "wait_api", WideToUtf8(r.modal_dialog_wait.wait_api) },
    { "dialog_title", WideToUtf8(r.modal_dialog_wait.dialog_title) },
    { "dialog_text", WideToUtf8(r.modal_dialog_wait.dialog_text) },
    { "caller_module_filename", WideToUtf8(r.modal_dialog_wait.caller_module_filename) },
    { "caller_inferred_mod_name", WideToUtf8(r.modal_dialog_wait.caller_inferred_mod_name) },
    { "caller_kind", r.modal_dialog_wait.caller_kind },
    { "address_library_issue", r.modal_dialog_wait.address_library_issue },
    { "other_thread_dialog_count", r.modal_dialog_wait.other_thread_dialog_count },
  };
  {
    // File and mod names only (never paths), read from the already masked
    // dialog title and text.
    const auto& modal = r.modal_dialog_wait;
    auto& out = summary["freeze_analysis"]["modal_dialog_wait"];
    out["dialog_named_module"] = WideToUtf8(modal.named_module_filename);
    out["dialog_named_mod_name"] = WideToUtf8(modal.named_mod_name);
    out["dialog_named_module_source"] = modal.named_module_source;
    out["dialog_named_module_likelihood"] = modal.named_module_filename.empty() ? ""
      : (modal.named_module_level == i18n::ConfidenceLevel::kHigh ? "high" : "medium");
    auto loaded = nlohmann::json::array();
    for (const auto& name : modal.named_loaded_modules) {
      loaded.push_back(WideToUtf8(name));
    }
    out["dialog_named_loaded_modules"] = std::move(loaded);
    auto unloaded = nlohmann::json::array();
    for (const auto& name : modal.named_unloaded_modules) {
      unloaded.push_back(WideToUtf8(name));
    }
    out["dialog_named_unloaded_modules"] = std::move(unloaded);
  }
  {
    auto path = nlohmann::json::array();
    for (const auto& module : r.main_thread_wait.path_modules) {
      path.push_back(WideToUtf8(module));
    }
    summary["freeze_analysis"]["main_thread_wait"] = {
      { "kind", r.main_thread_wait.kind },
      { "wait_class", r.main_thread_wait.wait_class },
      { "engine_wait_detail", r.main_thread_wait.engine_wait_detail },
      { "wait_api", WideToUtf8(r.main_thread_wait.wait_api) },
      { "waiting_module", WideToUtf8(r.main_thread_wait.waiting_module) },
      { "waiting_mod_name", WideToUtf8(r.main_thread_wait.waiting_mod_name) },
      { "path_modules", std::move(path) },
    };
    if (r.main_thread_wait.wait_site_rva) {
      summary["freeze_analysis"]["main_thread_wait"]["wait_site_rva"] = r.main_thread_wait.wait_site_rva;
    }
    if (r.main_thread_wait.blocked_thread_tid != 0u) {
      summary["freeze_analysis"]["main_thread_wait"]["blocked_thread"] = {
        { "tid", r.main_thread_wait.blocked_thread_tid },
        { "module", WideToUtf8(r.main_thread_wait.blocked_module) },
        { "mod_name", WideToUtf8(r.main_thread_wait.blocked_mod_name) },
        { "state", r.main_thread_wait.blocked_state },
        { "top", WideToUtf8(r.main_thread_wait.blocked_top) },
        { "thread_count", r.main_thread_wait.blocked_thread_count },
      };
      if (!r.main_thread_wait.blocked_path_modules.empty()) {
        auto below = nlohmann::json::array();
        for (const auto& module : r.main_thread_wait.blocked_path_modules) {
          below.push_back(WideToUtf8(module));
        }
        summary["freeze_analysis"]["main_thread_wait"]["blocked_thread"]["path_modules"] = std::move(below);
      }
    }
  }
  if (r.engine_spin.loop_found) {
    const auto& spin = r.engine_spin;
    auto callPath = nlohmann::json::array();
    for (const auto& module : spin.call_path_modules) {
      callPath.push_back(WideToUtf8(module));
    }
    const auto bits = internal::HexLower(spin.nan_bits);
    summary["freeze_analysis"]["engine_spin"] = {
      { "state", spin.nan_detected ? "engine_spin_nan" : "float_compare_loop" },
      { "nan_detected", spin.nan_detected },
      { "tid", spin.tid },
      { "is_main_thread", spin.is_main_thread },
      { "rip", WideToUtf8(EngineSpinLocation(spin)) },
      { "rip_module", WideToUtf8(spin.rip_module) },
      { "rip_offset", spin.rip_offset },
      { "compare", spin.compare },
      { "nan_register", spin.nan_register },
      { "nan_bits", spin.nan_detected ? std::string(bits) : std::string{} },
      { "mxcsr", spin.mxcsr },
      { "call_path_modules", std::move(callPath) },
    };
  }
}

void AddFreezeLockAndObjectJson(nlohmann::json& summary, const AnalysisResult& r)
{
  {
    // ADR-0021: game threads waiting in a delay under game code, with the
    // held engine locks they point at (only when the dump holds that memory).
    const auto hex = internal::HexLower;
    const auto& deadlock = r.engine_lock_deadlock;
    const bool confirmedCycle = deadlock.kind == "confirmed_cycle";
    const auto holderFrameJson = [&](const GameLockHolderFrame& frame) {
      nlohmann::json result{
        { "frame", WideToUtf8(GameFrameText(frame.frame)) },
        { "id_offset", hex(frame.id_offset) },
      };
      if (frame.id) {
        result["id"] = *frame.id;
      }
      return result;
    };
    constexpr std::size_t kSummaryLockFrames = 16;
    auto waits = nlohmann::json::array();
    for (const auto& wait : r.game_lock_waits) {
      if (!IsReportedGameLockWait(wait, r.engine_lock_deadlock)) {
        continue;
      }
      auto frames = nlohmann::json::array();
      for (std::size_t i = 0; i < wait.frames.size() && i < kSummaryLockFrames; ++i) {
        frames.push_back(WideToUtf8(GameFrameText(wait.frames[i])));
      }
      auto candidates = nlohmann::json::array();
      const auto addCandidate = [&](const GameLockCandidate& candidate) {
        nlohmann::json entry{
          { "location", WideToUtf8(candidate.location) },
          { "kind", candidate.kind },
          { "owner_tid", candidate.owner_tid },
          { "count", candidate.count },
          { "owner_waiting", candidate.owner_waiting },
        };
        if (candidate.rva) {
          entry["rva"] = hex(*candidate.rva);
        }
        if (confirmedCycle || wait.wait_lock.known) {
          entry["address"] = hex(candidate.address);
          entry["evidence"] = candidate.evidence;
        }
        if (candidate.holder_frame) {
          entry["holder_frame"] = holderFrameJson(*candidate.holder_frame);
        }
        candidates.push_back(std::move(entry));
      };
      for (const auto& candidate : wait.candidates) {
        addCandidate(candidate);
      }
      for (const auto& candidate : wait.confirmed_candidates) {
        addCandidate(candidate);
      }
      nlohmann::json entry{
        { "tid", wait.tid },
        { "is_main_thread", wait.is_main_thread },
        { "wait_site", WideToUtf8(GameFrameText(GameFrameRef{ wait.wait_module, wait.wait_offset })) },
        { "wait_module", WideToUtf8(wait.wait_module) },
        { "wait_offset", wait.wait_offset },
        { "frames", std::move(frames) },
        { "candidate_locks", std::move(candidates) },
      };
      if (const auto& target = wait.wait_lock; target.known) {
        entry["wait_lock"] = {
          { "function", target.function },
          { "register", target.register_name },
          { "address", hex(target.address) },
          { "state", target.state },
          { "writer_tid", target.writer_tid },
          { "count", target.count },
          { "caller", WideToUtf8(GameFrameText(target.caller)) },
        };
        if (target.rva) {
          entry["wait_lock"]["rva"] = hex(*target.rva);
        }
      }
      waits.push_back(std::move(entry));
    }
    if (!waits.empty()) {
      summary["freeze_analysis"]["game_lock_waits"] = std::move(waits);
    }
    if (deadlock.detected) {
      auto cycle = nlohmann::json::array();
      for (const auto& link : deadlock.cycle) {
        nlohmann::json entry{
          { "tid", link.tid },
          { "lock", WideToUtf8(GameLockAddressText(deadlock.module, link.lock_address, link.lock_rva)) },
          { "kind", link.kind },
          { "owner_tid", link.owner_tid },
        };
        if (link.lock_rva) {
          entry["lock_rva"] = hex(*link.lock_rva);
        }
        if (confirmedCycle) {
          entry["lock_address"] = hex(link.lock_address);
          entry["held_as"] = link.held_as;
          entry["evidence"] = link.evidence;
          entry["owner_inferred"] = link.evidence == "read_scope";
          if (!link.wants.empty()) entry["wants"] = link.wants;
          if (!link.caller.module.empty()) entry["caller"] = WideToUtf8(GameFrameText(link.caller));
          const auto object = FindNearbyLockObject(link, r.freeze_thread_objects);
          if (object.ambiguous) {
            entry["nearby_object_ambiguous"] = true;
          } else if (!object.type.empty()) {
            entry["nearby_object"] = {
              { "basis", "address_proximity" }, { "type", WideToUtf8(object.type) },
              { "offset", hex(object.offset) }, { "seen_by_waiter", object.seen_by_waiter },
              { "seen_by_owner", object.seen_by_owner },
            };
          }
          if (link.holder_frame) {
            entry["holder_frame"] = holderFrameJson(*link.holder_frame);
          }
        }
        cycle.push_back(std::move(entry));
      }
      auto& result = summary["freeze_analysis"]["engine_lock_deadlock"];
      result = {
        { "kind", confirmedCycle ? "confirmed_cycle" : (deadlock.cycle.empty() ? "known_pattern" : "cycle") },
        { "threads", EngineLockDeadlockThreads(deadlock) },
        { "cycle", std::move(cycle) },
        { "known_pattern", deadlock.known_pattern },
      };
      if (confirmedCycle) {
        auto bystanders = nlohmann::json::array();
        for (const auto& bystander : deadlock.bystanders) {
          nlohmann::json entry{
            { "tid", bystander.tid },
            { "lock_address", hex(bystander.lock_address) },
            { "wants", bystander.wants },
          };
          if (bystander.lock_rva) {
            entry["lock_rva"] = hex(*bystander.lock_rva);
          }
          bystanders.push_back(std::move(entry));
        }
        result["bystanders"] = std::move(bystanders);
      }
    }
  }
  if (!r.wait_cycle.cycles.empty()) {
    auto cycles = nlohmann::json::array();
    for (const auto& cycle : r.wait_cycle.cycles) {
      auto threads = nlohmann::json::array();
      for (const auto& thread : cycle) {
        threads.push_back({
          { "tid", thread.tid },
          { "waits_on", thread.lock_type },
          { "thread_name", WideToUtf8(thread.thread_name) },
          { "module", WideToUtf8(thread.module_filename) },
          { "mod_name", WideToUtf8(thread.mod_name) },
          { "call_path_only", thread.call_path_only },
        });
      }
      cycles.push_back(std::move(threads));
    }
    summary["freeze_analysis"]["wait_cycle"] = {
      { "main_thread", WaitCycleMainThreadId(r.wait_cycle.main_thread) },
      { "cycles", std::move(cycles) },
    };
  }
  if (r.main_thread_lock_owner.tid != 0u) {
    const auto& owner = r.main_thread_lock_owner;
    auto frames = nlohmann::json::array();
    for (const auto& frame : owner.top_frames) {
      frames.push_back(WideToUtf8(frame));
    }
    summary["freeze_analysis"]["lock_owner"] = {
      { "tid", owner.tid },
      { "thread_name", WideToUtf8(owner.thread_name) },
      { "lock_type", owner.lock_type },
      { "confirmed", owner.confirmed },
      { "top_module", WideToUtf8(owner.top_module) },
      { "top_mod_name", WideToUtf8(owner.top_mod_name) },
      { "top_frames", std::move(frames) },
      { "blocked_without_wait_object", owner.blocked_without_wait_object },
      { "context_switches_stable", owner.context_switches_stable },
      { "ip_state", owner.ip_state },
    };
    const auto& deadlock = r.crash_logger_thread_dump_deadlock;
    summary["freeze_analysis"]["crash_logger_thread_dump_deadlock"] = {
      { "detected", deadlock.detected },
      { "crash_logger_tid", deadlock.crash_logger_tid },
      { "crash_logger_module", WideToUtf8(deadlock.crash_logger_module) },
      { "thread_dump_truncated", deadlock.thread_dump_truncated },
      { "thread_dump_records", deadlock.thread_dump_records },
      { "thread_dump_total_threads", deadlock.thread_dump_total_threads },
      { "thread_dump_before_capture", deadlock.thread_dump_before_capture },
      { "freeze_started_after_thread_dump", deadlock.freeze_started_after_thread_dump },
      { "thread_dump_stopped_before_capture", deadlock.thread_dump_stopped_before_capture },
    };
  }
  if (!r.freeze_thread_objects.empty()) {
    // ADR-0010 addendum: what the threads that matter were handling.
    auto threads = nlohmann::json::array();
    for (const auto& thread : r.freeze_thread_objects) {
      auto objects = nlohmann::json::array();
      for (const auto& object : thread.objects) {
        objects.push_back(DumpObjectJson(object));
      }
      threads.push_back({ { "tid", thread.tid }, { "roles", thread.roles }, { "objects", std::move(objects) } });
    }
    summary["freeze_analysis"]["thread_objects"] = std::move(threads);
    if (const auto* form = FreezeVerdictForm(r)) {
      // The form the quick answer's clue names, for the thread the verdict is about.
      auto entry = DumpObjectJson(*form);
      entry["tid"] = FreezeVerdictThreadId(r);
      entry["text"] = WideToUtf8(DescribeDumpObjectTarget(*form));
      summary["freeze_analysis"]["verdict_thread_object"] = std::move(entry);
    }
  }
}

void AddFreezeReasonsAndContextJson(nlohmann::json& summary, const AnalysisResult& r)
{
  summary["freeze_analysis"]["primary_reasons"] = nlohmann::json::array();
  for (const auto& reason : r.freeze_analysis.primary_reasons) {
    summary["freeze_analysis"]["primary_reasons"].push_back(WideToUtf8(reason));
  }
  summary["freeze_analysis"]["related_candidates"] = nlohmann::json::array();
  for (const auto& candidate : r.freeze_analysis.related_candidates) {
    summary["freeze_analysis"]["related_candidates"].push_back({
      { "confidence", WideToUtf8(candidate.confidence) },
      { "display_name", WideToUtf8(candidate.display_name) },
    });
  }
  summary["freeze_analysis"]["blackbox_context"] = {
    { "loading_window", r.freeze_analysis.blackbox_context.loading_window },
    { "recent_module_loads", r.freeze_analysis.blackbox_context.recent_module_loads },
    { "recent_module_unloads", r.freeze_analysis.blackbox_context.recent_module_unloads },
    { "recent_thread_creates", r.freeze_analysis.blackbox_context.recent_thread_creates },
    { "recent_thread_exits", r.freeze_analysis.blackbox_context.recent_thread_exits },
    { "module_churn_score", r.freeze_analysis.blackbox_context.module_churn_score },
    { "thread_churn_score", r.freeze_analysis.blackbox_context.thread_churn_score },
    { "recent_non_system_modules", nlohmann::json::array() },
  };
  for (const auto& moduleName : r.freeze_analysis.blackbox_context.recent_non_system_modules) {
    summary["freeze_analysis"]["blackbox_context"]["recent_non_system_modules"].push_back(WideToUtf8(moduleName));
  }
  {
    // Game state at the capture (ADR-0009), from the full blackbox summary.
    const auto& state = r.blackbox_freeze_summary;
    auto menus = nlohmann::json::array();
    for (const auto& menu : state.open_menus) {
      menus.push_back(WideToUtf8(menu));
    }
    summary["freeze_analysis"]["game_state"] = {
      { "open_menus", std::move(menus) },
      { "seconds_since_load_end", state.seconds_since_load_end },
      { "pause_gap_seconds", state.pause_gap_seconds },
      { "pause_gap_ended_seconds_before", state.pause_gap_ended_seconds_before },
    };
  }
  summary["freeze_analysis"]["first_chance_context"] = {
    { "has_context", r.freeze_analysis.first_chance_context.has_context },
    { "recent_count", r.freeze_analysis.first_chance_context.recent_count },
    { "unique_signature_count", r.freeze_analysis.first_chance_context.unique_signature_count },
    { "loading_window_count", r.freeze_analysis.first_chance_context.loading_window_count },
    { "repeated_signature_count", r.freeze_analysis.first_chance_context.repeated_signature_count },
    { "recent_non_system_modules", nlohmann::json::array() },
  };
  for (const auto& moduleName : r.freeze_analysis.first_chance_context.recent_non_system_modules) {
    summary["freeze_analysis"]["first_chance_context"]["recent_non_system_modules"].push_back(WideToUtf8(moduleName));
  }
}

void AddEvidenceAndRecommendationsJson(nlohmann::json& summary, const AnalysisResult& r)
{
  summary["first_chance_context"] = {
    { "has_context", r.first_chance_summary.has_context },
    { "recent_count", r.first_chance_summary.recent_count },
    { "unique_signature_count", r.first_chance_summary.unique_signature_count },
    { "loading_window_count", r.first_chance_summary.loading_window_count },
    { "repeated_signature_count", r.first_chance_summary.repeated_signature_count },
    { "recent_non_system_modules", nlohmann::json::array() },
  };
  for (const auto& moduleName : r.first_chance_summary.recent_non_system_modules) {
    summary["first_chance_context"]["recent_non_system_modules"].push_back(WideToUtf8(moduleName));
  }

  summary["evidence"] = nlohmann::json::array();
  for (const auto& e : r.evidence) {
    summary["evidence"].push_back({
      { "confidence", WideToUtf8(e.confidence) },
      { "title", WideToUtf8(e.title) },
      { "details", WideToUtf8(e.details) },
    });
  }
  summary["recommendations"] = nlohmann::json::array();
  // recommendation_classes[i] is the viewer section and tag id of
  // recommendations[i] (ADR-0018).
  summary["recommendation_classes"] = nlohmann::json::array();
  for (const auto& s : r.recommendations) {
    summary["recommendations"].push_back(WideToUtf8(s));
    const auto cls = ClassifyRecommendation(s);
    summary["recommendation_classes"].push_back({
      { "group", std::string(cls.group) },
      { "kind", std::string(cls.kind) },
    });
  }
}

void AddHistoryAndDiagnosticsJson(nlohmann::json& summary, const AnalysisResult& r)
{
  if (!r.history_stats.empty()) {
    auto stats = nlohmann::json::array();
    for (const auto& ms : r.history_stats) {
      stats.push_back({
        { "module", ms.module_name },
        { "total_appearances", ms.total_appearances },
        { "as_top_suspect", ms.as_top_suspect },
        { "total_crashes", ms.total_crashes },
      });
    }
    summary["crash_history_stats"] = std::move(stats);
  }

  if (r.history_correlation.count > 1) {
    summary["history_correlation"] = {
      { "bucket_key", WideToUtf8(r.crash_bucket_key) },
      { "count", r.history_correlation.count },
      { "first_seen", r.history_correlation.first_seen },
      { "last_seen", r.history_correlation.last_seen },
    };
  }

  if (!r.troubleshooting_steps.empty()) {
    auto steps = nlohmann::json::array();
    for (const auto& step : r.troubleshooting_steps) {
      steps.push_back(WideToUtf8(step));
    }
    summary["troubleshooting_steps"] = {
      { "title", WideToUtf8(r.troubleshooting_title) },
      { "steps", std::move(steps) },
    };
  }

  if (!r.diagnostics.empty()) {
    auto diags = nlohmann::json::array();
    for (const auto& d : r.diagnostics) {
      diags.push_back(WideToUtf8(d));
    }
    summary["diagnostics"] = std::move(diags);
  }
}

}  // namespace

nlohmann::json BuildSummaryJson(
  const AnalysisResult& r,
  const std::filesystem::path& outBase,
  const std::wstring& stem,
  bool redactPaths)
{
  nlohmann::json summary = nlohmann::json::object();
  IncidentSnapshot fallback;
  if (!r.is_second_fault_capture && !r.incident_snapshot) {
    const auto dump = std::filesystem::path(r.dump_path);
    fallback = SelectIncidentForDump(dump.has_parent_path() ? dump : outBase / (stem + L".dmp"), outBase, r.pid);
  }
  const auto& incident = !r.is_second_fault_capture && r.incident_snapshot ? *r.incident_snapshot : fallback;
  AddSummaryHeader(summary, r, redactPaths, incident);
  AddIncidentJson(summary, r, incident, redactPaths);
  const auto summaryPath = outBase / (stem + L"_SkyrimDiagSummary.json");
  nlohmann::json triage;
  LoadExistingSummaryTriage(summaryPath, outBase, r.dump_identity, &triage);
  summary["triage"] = std::move(triage);
  summary["triage"]["signature_matched"] = r.signature_match.has_value();
  if (!summary["triage"].contains("reviewed")) {
    summary["triage"]["reviewed"] = false;
  }
  if (!summary["triage"].contains("verdict")) {
    summary["triage"]["verdict"] = "";
  }
  if (!summary["triage"].contains("actual_cause")) {
    summary["triage"]["actual_cause"] = "";
  }

  AddExceptionAndCrashLoggerJson(summary, r, redactPaths);

  AddEnvironmentJson(summary, r);

  AddPluginScanJson(summary, r, redactPaths);

  AddFaultDetailsJson(summary, r);

  AddCandidateDataJson(summary, r, redactPaths);
  const std::wstring redactedSymbolCachePath = MaybeRedactPath(r.symbol_cache_path, redactPaths);
  const std::wstring redactedSymbolSearchPath = RedactSymbolSearchPath(r.symbol_search_path, redactPaths);
  const std::wstring redactedDbghelpPath = MaybeRedactPath(r.dbghelp_path, redactPaths);
  const std::wstring redactedMsdiaPath = MaybeRedactPath(r.msdia_path, redactPaths);
  summary["symbolization"] = {
    { "search_path", WideToUtf8(redactedSymbolSearchPath) },
    { "cache_path", WideToUtf8(redactedSymbolCachePath) },
    { "dbghelp_path", WideToUtf8(redactedDbghelpPath) },
    { "dbghelp_version", WideToUtf8(r.dbghelp_version) },
    { "msdia_path", WideToUtf8(redactedMsdiaPath) },
    { "msdia_available", r.msdia_available },
    { "cache_ready", r.symbol_cache_ready },
    { "runtime_degraded", r.symbol_runtime_degraded },
    { "total_frames", r.stackwalk_total_frames },
    { "symbolized_frames", r.stackwalk_symbolized_frames },
    { "source_line_frames", r.stackwalk_source_line_frames },
    { "address_library_ids", r.address_library_ids },
    { "online_symbol_source_allowed", r.online_symbol_source_allowed },
    { "online_symbol_source_used", r.online_symbol_source_used },
  };

  AddResourcesJson(summary, r, redactPaths);

  AddFreezeWaitJson(summary, r);
  AddFreezeLockAndObjectJson(summary, r);
  AddFreezeReasonsAndContextJson(summary, r);
  const auto freezeWct = internal::TryParseWctFreezeSummary(r.wct_json_utf8);
  AddHeartbeatDiagnostics(summary, r, freezeWct);
  summary["freeze_analysis"]["wct_consensus"] = {
    { "capture_passes", freezeWct ? freezeWct->capture_passes : 0u },
    { "unread_chain_count", freezeWct ? freezeWct->unread_chains : 0 },
    { "cycle_consensus", freezeWct ? freezeWct->cycle_consensus : false },
    { "transient_cycle", freezeWct && freezeWct->transient_cycle },
    { "single_sample_cycle", freezeWct && freezeWct->single_sample_cycle },
    { "repeated_cycle_thread_count", freezeWct ? freezeWct->repeated_cycle_tids.size() : 0u },
    { "consistent_loading_signal", freezeWct ? freezeWct->consistent_loading_signal : false },
    { "longest_wait_tid_consensus", freezeWct ? freezeWct->longest_wait_tid_consensus : false },
  };

  AddEvidenceAndRecommendationsJson(summary, r);
  // Index into "recommendations" of the report's NextAction; -1 when there is none.
  const auto nextAction = SelectNextActionIndex(r.recommendations, r.second_fault_note_last);
  summary["next_action_index"] = nextAction == std::wstring::npos ? -1 : static_cast<int>(nextAction);

  AddHistoryAndDiagnosticsJson(summary, r);

  if (redactPaths) {
    // Besides the path fields above: the plugin scan's MO2 folders
    // (mo2.ini_path, base_dir, ...), and paths quoted in text from the dump
    // and its logs (a C++ exception's message, an error dialog) and in the
    // evidence and advice that repeat it. The triage notes are the
    // reviewer's own words and stay as written.
    for (auto it = summary.begin(); it != summary.end(); ++it) {
      if (it.key() != "triage") {
        RedactAbsolutePathStrings(&it.value());
      }
    }
  }

  return summary;
}

}  // namespace skydiag::dump_tool
