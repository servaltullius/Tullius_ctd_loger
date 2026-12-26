#include "PendingCrashAnalysisInternal.h"
#include "SkyrimDiagLongPath.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "CaptureCommon.h"
#include "CrashCapture.h"
#include "DumpToolLaunch.h"
#include "FreezeCapture.h"
#include "HelperLog.h"
#include "IncidentManifest.h"
#include "SkyrimDiagHelper/Config.h"
#include "SkyrimDiagHelper/DumpProfile.h"
#include "SkyrimDiagHelper/DumpWriter.h"
#include "SkyrimDiagHelper/ProcessAttach.h"

namespace skydiag::helper::internal {
namespace {

bool IsProcessStillAlive(HANDLE process, std::wstring* err)
{
  if (!process) {
    if (err) {
      *err = L"missing process handle";
    }
    return false;
  }
  const DWORD w = WaitForSingleObject(process, 0);
  if (w == WAIT_TIMEOUT) {
    if (err) {
      err->clear();
    }
    return true;
  }
  if (w == WAIT_OBJECT_0) {
    if (err) {
      *err = L"process already exited";
    }
    return false;
  }
  const DWORD le = GetLastError();
  if (err) {
    *err = L"WaitForSingleObject failed: " + std::to_wstring(le);
  }
  return false;
}

DumpMode DumpModeForRecaptureTarget(
  skydiag::helper::RecaptureTargetProfile targetProfile,
  DumpMode fallbackMode)
{
  switch (targetProfile) {
    case skydiag::helper::RecaptureTargetProfile::kCrashRicher:
      return DumpMode::kDefault;
    case skydiag::helper::RecaptureTargetProfile::kCrashFull:
      return DumpMode::kFull;
    case skydiag::helper::RecaptureTargetProfile::kNone:
    case skydiag::helper::RecaptureTargetProfile::kFreezeSnapshotRicher:
      return fallbackMode;
  }
  return fallbackMode;
}

std::wstring RecaptureSuffixForTarget(skydiag::helper::RecaptureTargetProfile targetProfile)
{
  switch (targetProfile) {
    case skydiag::helper::RecaptureTargetProfile::kCrashRicher:
      return L"_Richer";
    case skydiag::helper::RecaptureTargetProfile::kCrashFull:
      return L"_Full";
    case skydiag::helper::RecaptureTargetProfile::kNone:
    case skydiag::helper::RecaptureTargetProfile::kFreezeSnapshotRicher:
      return L"_Recapture";
  }
  return L"_Recapture";
}

std::filesystem::path CrashRecaptureManifestPathForTimestamp(
  std::wstring_view timestamp,
  const std::filesystem::path& outBase)
{
  return outBase / (L"SkyrimDiag_Incident_CrashRecapture_" + std::wstring(timestamp) + L".json");
}

}  // namespace

CrashRecaptureArtifacts ApplyCrashRecaptureDecision(
  const skydiag::helper::HelperConfig& cfg,
  const skydiag::helper::AttachedProcess& proc,
  const std::filesystem::path& outBase,
  const PendingCrashAnalysis& task,
  const PendingCrashRecaptureContext& context)
{
  CrashRecaptureArtifacts written{};
  auto record = [&](RecaptureOutcome outcome) {
    outcome.bucketSeenCount = context.bucketSeenCount;
    RecordIncidentRecaptureOutcome(outBase, task.manifestPath, &context.recaptureDecision, outcome);
  };

  bool recaptureDumpWritten = false;
  if (context.recaptureDecision.shouldRecapture) {
    if (CrashSignalPending(proc)) {
      record({ "skipped", "new_crash" });
      return written;
    }
    std::wstring aliveErr;
    if (IsProcessStillAlive(proc.process, &aliveErr)) {
      // The crash's own timestamp, so retention keeps the recapture with it.
      const auto crashTs = skydiag::helper::CrashRecaptureTimestamp(task.dumpPath);
      const auto tsFull = AvailableCaptureTimestamp(
        outBase, kCrashDumpPrefix, crashTs.empty() ? Timestamp() : std::wstring(crashTs.begin(), crashTs.end()),
        RecaptureSuffixForTarget(context.recaptureDecision.targetProfile));
      const auto recaptureDumpFs =
        outBase / (kCrashDumpPrefix.data() + tsFull +
                   RecaptureSuffixForTarget(context.recaptureDecision.targetProfile) +
                   L".dmp");
      const auto recaptureDumpPath = recaptureDumpFs.wstring();
      const auto recaptureDumpMode =
        DumpModeForRecaptureTarget(context.recaptureDecision.targetProfile, cfg.dumpMode);
      const auto dumpProfile = skydiag::helper::ResolveDumpProfile(
        recaptureDumpMode,
        skydiag::helper::CaptureKind::CrashRecapture,
        cfg.dumpAllModuleCode);

      const std::string pluginScanJson = CollectPluginScanJson(
        proc,
        outBase,
        L"PluginScanner skipped for full recapture: failed to resolve game exe directory.");

      StableSharedSnapshot stableShm;
      const bool hasStableShm = CaptureStableSharedSnapshot(proc.shm, proc.shmSize, &stableShm);
      const skydiag::SharedLayout* dumpShm = hasStableShm ? stableShm.layout() : proc.shm;
      const std::size_t dumpShmSize = hasStableShm ? stableShm.size() : proc.shmSize;
      const std::uint32_t recaptureStateFlags = dumpShm ? dumpShm->header.state_flags : 0u;

      if (CrashSignalPending(proc) || !IsProcessStillAlive(proc.process, &aliveErr)) {
        record({ "skipped", CrashSignalPending(proc) ? "new_crash" : "process_exited" });
        return written;
      }
      record({ "writing", "requested" });
      std::wstring fullDumpErr;
      DWORD writeError = ERROR_SUCCESS;
      if (!skydiag::helper::WriteDumpWithStreams(
            proc.process,
            proc.pid,
            recaptureDumpPath,
            dumpShm,
            dumpShmSize,
            /*wctJsonUtf8=*/{},
            pluginScanJson,
            /*isCrash=*/true,
            dumpProfile,
            /*isProcessSnapshot=*/false,
            &fullDumpErr,
            nullptr,
            nullptr,
            &writeError)) {
        record({ "failed", "dump_write_failed", {}, writeError });
        AppendLogLine(outBase, L"Crash recapture failed: " + fullDumpErr);
      } else {
        recaptureDumpWritten = true;
        written.dump = recaptureDumpFs;
        record({ "written", "dump_published", written.dump });
        const std::string targetProfileAscii =
          skydiag::helper::RecaptureTargetProfileToString(context.recaptureDecision.targetProfile);
        const std::wstring targetProfileW(targetProfileAscii.begin(), targetProfileAscii.end());
        AppendLogLine(
          outBase,
          L"Crash recapture written: " + recaptureDumpPath +
            L" (targetProfile=" + targetProfileW + L")");
        if (cfg.enableIncidentManifest) {
          auto ctx = ReadIncidentExceptionContext(task.manifestPath);
          ctx["reason"] = "auto_recapture";
          ctx["source_dump"] = WideToUtf8(std::filesystem::path(task.dumpPath).filename().wstring());
          if (!crashTs.empty()) {
            ctx["source_incident_id"] = "crash_" + crashTs + "_pid" + std::to_string(proc.pid);
          }
          ctx["source_bucket_key"] = context.summaryInfo.bucketKey;
          ctx["source_summary_schema"] = context.summaryInfo.schemaVersion;
          const auto recaptureManifestPath =
            CrashRecaptureManifestPathForTimestamp(tsFull, outBase);
          const auto manifest = MakeIncidentManifestV1(
            "crash_recapture",
            tsFull,
            proc.pid,
            recaptureDumpFs,
            std::nullopt,
            std::nullopt,
            /*etwStatus=*/"disabled",
            recaptureStateFlags,
            ctx,
            &dumpProfile,
            &context.recaptureDecision,
            cfg,
            cfg.incidentManifestIncludeConfigSnapshot);
          if (WriteIncidentManifest(outBase, recaptureManifestPath, manifest, L"Crash recapture incident manifest")) {
            written.manifest = recaptureManifestPath;
          }
        }
        StartDumpToolHeadlessIfConfigured(cfg, recaptureDumpPath, outBase, L"crash_recapture");
      }
    } else {
      record({ "skipped", !proc.process ? "missing_process" :
        WaitForSingleObject(proc.process, 0) == WAIT_OBJECT_0 ? "process_exited" : "process_wait_failed" });
      AppendLogLine(outBase, L"Crash recapture skipped: " + aliveErr);
    }
  } else {
    record({ "skipped", !cfg.enableAutoRecaptureOnUnknownCrash ? "disabled" :
      !cfg.autoAnalyzeDump ? "analysis_disabled" :
      cfg.dumpMode == DumpMode::kFull ? "already_full" :
      context.recaptureDecision.reasons.empty() ? "no_weak_signal" : "below_threshold" });
  }

  if (recaptureDumpWritten) {
    ApplyRetentionFromConfig(cfg, outBase);
  }
  return written;
}

}  // namespace skydiag::helper::internal
