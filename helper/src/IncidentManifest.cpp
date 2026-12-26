#include "IncidentManifest.h"

#include <Windows.h>

#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "CrashDumpDiagnostics.h"
#include "HelperCommon.h"
#include "HelperLog.h"
#include "SkyrimDiagHelper/Config.h"
#include "SkyrimDiagHelper/DumpProfile.h"

namespace skydiag::helper::internal {
namespace {

std::string DumpModeToString(skydiag::helper::DumpMode mode)
{
  switch (mode) {
    case skydiag::helper::DumpMode::kMini:
      return "mini";
    case skydiag::helper::DumpMode::kDefault:
      return "default";
    case skydiag::helper::DumpMode::kFull:
      return "full";
  }
  return "default";
}

nlohmann::json MakeIncidentConfigSnapshotSafe(const skydiag::helper::HelperConfig& cfg)
{
  // Keep this snapshot privacy-safe: avoid absolute paths (OutputDir, DumpToolExe, EtwWprExe).
  nlohmann::json j = nlohmann::json::object();
  j["dump_mode"] = DumpModeToString(cfg.dumpMode);
  j["dump_all_module_code"] = cfg.dumpAllModuleCode;

  j["hang_threshold_in_game_sec"] = cfg.hangThresholdInGameSec;
  j["hang_threshold_in_menu_sec"] = cfg.hangThresholdInMenuSec;
  j["hang_threshold_loading_sec"] = cfg.hangThresholdLoadingSec;
  j["suppress_hang_when_not_foreground"] = cfg.suppressHangWhenNotForeground;
  j["foreground_grace_sec"] = cfg.foregroundGraceSec;

  j["enable_manual_capture_hotkey"] = cfg.enableManualCaptureHotkey;
  j["manual_capture_hotkey"] = WideToUtf8(skydiag::helper::FormatManualCaptureHotkey(cfg.manualCaptureHotkey));
  j["enable_compatibility_preflight"] = cfg.enableCompatibilityPreflight;
  j["auto_analyze_dump"] = cfg.autoAnalyzeDump;
  j["allow_online_symbols"] = cfg.allowOnlineSymbols;
  j["enable_wer_dump_fallback_hint"] = cfg.enableWerDumpFallbackHint;
  j["check_recovery_before_crash_dump"] = cfg.checkRecoveryBeforeCrashDump;

  j["auto_open_viewer_on_crash"] = cfg.autoOpenViewerOnCrash;
  j["auto_open_crash_only_if_process_exited"] = cfg.autoOpenCrashOnlyIfProcessExited;
  j["auto_open_crash_wait_for_exit_ms"] = cfg.autoOpenCrashWaitForExitMs;
  j["enable_auto_recapture_on_unknown_crash"] = cfg.enableAutoRecaptureOnUnknownCrash;
  j["auto_recapture_unknown_bucket_threshold"] = cfg.autoRecaptureUnknownBucketThreshold;
  j["auto_recapture_analysis_timeout_sec"] = cfg.autoRecaptureAnalysisTimeoutSec;

  j["auto_open_viewer_on_hang"] = cfg.autoOpenViewerOnHang;
  j["auto_open_viewer_on_manual_capture"] = cfg.autoOpenViewerOnManualCapture;
  j["auto_open_viewer_under_wine"] = cfg.autoOpenViewerUnderWine;
  j["auto_open_hang_after_process_exit"] = cfg.autoOpenHangAfterProcessExit;
  j["keep_slow_shutdown_hang_dumps"] = cfg.keepSlowShutdownHangDumps;
  j["auto_open_hang_delay_ms"] = cfg.autoOpenHangDelayMs;
  j["auto_open_viewer_beginner_mode"] = cfg.autoOpenViewerBeginnerMode;
  j["enable_pss_snapshot_for_freeze"] = cfg.enablePssSnapshotForFreeze;

  j["enable_adaptive_loading_threshold"] = cfg.enableAdaptiveLoadingThreshold;
  j["adaptive_loading_min_sec"] = cfg.adaptiveLoadingMinSec;
  j["adaptive_loading_min_extra_sec"] = cfg.adaptiveLoadingMinExtraSec;
  j["adaptive_loading_max_sec"] = cfg.adaptiveLoadingMaxSec;

  j["enable_etw_capture_on_hang"] = cfg.enableEtwCaptureOnHang;
  j["etw_hang_profile"] = WideToUtf8(cfg.etwHangProfile);
  j["etw_hang_fallback_profile"] = WideToUtf8(cfg.etwHangFallbackProfile);
  j["etw_max_duration_sec"] = cfg.etwMaxDurationSec;

  j["enable_etw_capture_on_crash"] = cfg.enableEtwCaptureOnCrash;
  j["etw_crash_profile"] = WideToUtf8(cfg.etwCrashProfile);
  j["etw_crash_capture_seconds"] = cfg.etwCrashCaptureSeconds;

  j["enable_incident_manifest"] = cfg.enableIncidentManifest;
  j["incident_manifest_include_config_snapshot"] = cfg.incidentManifestIncludeConfigSnapshot;

  j["retention"] = {
    { "max_crash_dumps", cfg.maxCrashDumps },
    { "max_forced_close_crash_dumps", cfg.maxForcedCloseCrashDumps },
    { "max_hang_dumps", cfg.maxHangDumps },
    { "max_manual_dumps", cfg.maxManualDumps },
    { "max_etw_traces", cfg.maxEtwTraces },
    { "max_total_dump_gb", cfg.maxTotalDumpGB },
  };

  return j;
}

std::string MakeIncidentId(std::string_view captureKind, std::wstring_view ts, DWORD pid)
{
  return std::string(captureKind) + "_" + WideToUtf8(ts) + "_pid" + std::to_string(static_cast<std::uint32_t>(pid));
}

nlohmann::json MakeCaptureProfileJson(const skydiag::helper::DumpProfile& dumpProfile)
{
  return nlohmann::json{
    { "capture_kind", skydiag::helper::CaptureKindToString(dumpProfile.captureKind) },
    { "base_mode", DumpModeToString(dumpProfile.baseMode) },
    { "include_thread_info", dumpProfile.includeThreadInfo },
    { "include_handle_data", dumpProfile.includeHandleData },
    { "include_unloaded_modules", dumpProfile.includeUnloadedModules },
    { "include_code_segments", dumpProfile.includeCodeSegments },
    { "code_segments_scope", skydiag::helper::CodeSegmentsScopeToString(dumpProfile) },
    { "include_full_memory", dumpProfile.includeFullMemory },
    { "include_process_thread_data", dumpProfile.includeProcessThreadData },
    { "include_full_memory_info", dumpProfile.includeFullMemoryInfo },
    { "include_module_headers", dumpProfile.includeModuleHeaders },
    { "include_indirect_memory", dumpProfile.includeIndirectMemory },
    { "ignore_inaccessible_memory", dumpProfile.ignoreInaccessibleMemory },
    { "prefer_main_thread", dumpProfile.preferMainThread },
    { "prefer_wct_threads", dumpProfile.preferWctThreads },
    { "prefer_crash_context", dumpProfile.preferCrashContext },
  };
}

nlohmann::json MakeRecaptureEvaluationJson(
  const skydiag::helper::RecaptureDecision& decision,
  const RecaptureOutcome& outcome,
  bool evaluated)
{
  nlohmann::json reasons = nlohmann::json::array();
  for (const auto reason : decision.reasons) {
    reasons.push_back(skydiag::helper::RecaptureReasonToString(reason));
  }
  const bool supported = decision.kind == skydiag::helper::RecaptureKind::kCrash;
  const bool written = outcome.status == "written" && !outcome.dump.empty();
  nlohmann::json result{
    { "kind", skydiag::helper::RecaptureKindToString(decision.kind) },
    // Existing readers treat triggered as evidence of an actual recapture.
    { "triggered", written },
    { "supported", supported },
    { "policy_evaluated", evaluated },
    { "policy_matched", decision.shouldRecapture },
    { "bucket_threshold", decision.normalizedUnknownThreshold },
    { "requested", supported && decision.shouldRecapture },
    { "attempted", written || outcome.status == "writing" || outcome.status == "failed" },
    { "written", written },
    { "status", outcome.status },
    { "status_reason", outcome.reason },
    { "dump", written ? WideToUtf8(outcome.dump.filename().wstring()) : "" },
    { "reasons", reasons },
    { "target_profile", skydiag::helper::RecaptureTargetProfileToString(decision.targetProfile) },
    { "escalation_level", decision.escalationLevel },
  };
  if (outcome.bucketSeenCount != 0) {
    result["bucket_seen_count"] = outcome.bucketSeenCount;
  }
  if (outcome.writeError != ERROR_SUCCESS) {
    result["win32_error"] = outcome.writeError;
  }
  return result;
}

}  // namespace

nlohmann::json MakeIncidentManifestV1(
  std::string_view captureKind,
  std::wstring_view ts,
  DWORD pid,
  const std::filesystem::path& dumpPath,
  const std::optional<std::filesystem::path>& wctPath,
  const std::optional<std::filesystem::path>& etwPath,
  std::string_view etwStatus,
  std::uint32_t stateFlags,
  const nlohmann::json& context,
  const skydiag::helper::DumpProfile* dumpProfile,
  const skydiag::helper::RecaptureDecision* recaptureDecision,
  const skydiag::helper::HelperConfig& cfg,
  bool includeConfigSnapshot,
  const CrashDumpCompleteness* dumpCompleteness)
{
  nlohmann::json j = nlohmann::json::object();
  j["schema"] = {
    { "name", "SkyrimDiagIncident" },
    { "version", 1 },
  };
  j["incident_id"] = MakeIncidentId(captureKind, ts, pid);
  j["capture_kind"] = std::string(captureKind);
  j["timestamp_local"] = WideToUtf8(ts);
  j["pid"] = static_cast<std::uint32_t>(pid);
  j["state_flags"] = stateFlags;
  j["artifacts"] = nlohmann::json::object();
  j["artifacts"]["dump"] = WideToUtf8(dumpPath.filename().wstring());
  j["artifacts"]["wct"] = wctPath ? WideToUtf8(wctPath->filename().wstring()) : "";
  j["artifacts"]["etw"] = etwPath ? WideToUtf8(etwPath->filename().wstring()) : "";
  j["artifacts"]["etw_status"] = std::string(etwStatus);
  j["artifacts"]["helper_log"] = "SkyrimDiagHelper.log";
  if (dumpCompleteness) {
    auto& diagnostics = j["dump_diagnostics"];
    diagnostics = nlohmann::json::object();
    if (dumpCompleteness->process.exited.has_value()) {
      diagnostics["process_exited_during_dump"] = *dumpCompleteness->process.exited;
    }
    if (dumpCompleteness->process.exitCode) {
      diagnostics["exit_code_after_dump"] = *dumpCompleteness->process.exitCode;
    }
    if (dumpCompleteness->threads) {
      diagnostics["dump_thread_count"] = dumpCompleteness->threads->count;
      diagnostics["checked_thread_id"] = dumpCompleteness->threads->checkedThreadId;
      diagnostics["dump_has_crash_thread"] = dumpCompleteness->threads->hasCrashThread;
    }
  }
  j["privacy"] = {
    { "paths", "filenames_only" },
    { "contains_user_paths", false },
    { "contains_config_paths", false },
  };
  if (context.is_object() && !context.empty()) {
    j["context"] = context;
  }
  if (dumpProfile) {
    j["capture_profile"] = MakeCaptureProfileJson(*dumpProfile);
  }
  if (recaptureDecision || captureKind == "crash") {
    skydiag::helper::RecaptureDecision initial{};
    initial.normalizedUnknownThreshold = (std::max)(1u, cfg.autoRecaptureUnknownBucketThreshold);
    const auto& decision = recaptureDecision ? *recaptureDecision : initial;
    RecaptureOutcome outcome{};
    if (captureKind == "crash_recapture") {
      outcome = { "written", "dump_published", dumpPath };
    } else if (!cfg.enableAutoRecaptureOnUnknownCrash) {
      outcome.reason = "disabled";
    } else if (!cfg.autoAnalyzeDump) {
      outcome.reason = "analysis_disabled";
    } else if (decision.kind == skydiag::helper::RecaptureKind::kFreeze) {
      // Hang and manual captures evaluate a single observation. Neither has
      // a repeat counter or runs a second (heavier) capture.
      outcome.reason = decision.normalizedUnknownThreshold > 1u
        ? "single_observation_below_threshold" : "freeze_recapture_unsupported";
      outcome.bucketSeenCount = 1u;
    } else if (context.contains("reason") && context["reason"] == "released_exception_reported_at_exit") {
      outcome.reason = "process_exited";
    } else {
      outcome = { "pending", "awaiting_analysis" };
    }
    j["recapture_evaluation"] = MakeRecaptureEvaluationJson(decision, outcome, recaptureDecision != nullptr);
  }
  if (includeConfigSnapshot) {
    j["config_snapshot"] = MakeIncidentConfigSnapshotSafe(cfg);
  }
  return j;
}

bool WriteIncidentManifest(
  const std::filesystem::path& outBase,
  const std::filesystem::path& manifestPath,
  const nlohmann::json& manifest,
  std::wstring_view label)
{
  const bool written = WriteTextFileUtf8(manifestPath, DumpJsonForFile(manifest));
  AppendLogLine(outBase, std::wstring(label) + (written ? L" written: " : L" write failed: ") + manifestPath.wstring());
  return written;
}

bool TryUpdateIncidentManifestEtw(
  const std::filesystem::path& manifestPath,
  const std::filesystem::path& etwPath,
  std::string_view etwStatus,
  std::wstring* err)
{
  std::string txt;
  if (!ReadTextFileUtf8(manifestPath, &txt)) {
    if (err) {
      *err = L"manifest read failed";
    }
    return false;
  }
  auto j = nlohmann::json::parse(txt, nullptr, false);
  if (j.is_discarded() || !j.is_object()) {
    if (err) {
      *err = L"manifest parse failed";
    }
    return false;
  }
  if (!j.contains("artifacts") || !j["artifacts"].is_object()) {
    j["artifacts"] = nlohmann::json::object();
  }
  j["artifacts"]["etw"] = WideToUtf8(etwPath.filename().wstring());
  j["artifacts"]["etw_status"] = std::string(etwStatus);
  if (!WriteTextFileUtf8(manifestPath, DumpJsonForFile(j))) {
    if (err) {
      *err = L"manifest atomic write failed";
    }
    return false;
  }
  if (err) {
    err->clear();
  }
  return true;
}

nlohmann::json ReadIncidentExceptionContext(const std::filesystem::path& manifestPath)
{
  auto seen = nlohmann::json::object();
  std::string txt;
  if (manifestPath.empty() || !ReadTextFileUtf8(manifestPath, &txt)) {
    return seen;
  }
  const auto manifest = nlohmann::json::parse(txt, nullptr, false);
  if (!manifest.is_object()) {
    return seen;
  }
  const auto context = manifest.find("context");
  if (context == manifest.end() || !context->is_object()) {
    return seen;
  }
  for (const char* key : {"unhandled_exception_signal", "stopped_in_handler", "second_fault"}) {
    if (const auto value = context->find(key); value != context->end()) {
      seen[key] = *value;
    }
  }
  return seen;
}

void RecordIncidentRecaptureOutcome(
  const std::filesystem::path& outBase,
  const std::filesystem::path& manifestPath,
  const skydiag::helper::RecaptureDecision* decision,
  const RecaptureOutcome& outcome)
{
  if (manifestPath.empty()) {
    return;
  }
  const auto failed = [&](std::wstring_view why) {
    AppendLogLine(outBase, L"Incident manifest recapture evaluation update failed: " +
      std::wstring(why) + L": " + manifestPath.wstring());
  };
  std::string txt;
  if (!ReadTextFileUtf8(manifestPath, &txt)) {
    return failed(L"manifest read failed");
  }
  auto j = nlohmann::json::parse(txt, nullptr, false);
  if (j.is_discarded() || !j.is_object()) {
    return failed(L"manifest parse failed");
  }
  auto& evaluation = j["recapture_evaluation"];
  if (decision) {
    evaluation = MakeRecaptureEvaluationJson(*decision, outcome, true);
  } else {
    // Only settle a pending analysis, never overwrite a terminal status
    // (disabled, target gone, etc.) during shutdown or a later cleanup.
    if (!evaluation.contains("status") || evaluation["status"] != "pending") {
      return;
    }
    evaluation["status"] = outcome.status;
    evaluation["status_reason"] = outcome.reason;
  }
  if (!WriteTextFileUtf8(manifestPath, DumpJsonForFile(j))) {
    failed(L"manifest atomic write failed");
  }
}

}  // namespace skydiag::helper::internal
