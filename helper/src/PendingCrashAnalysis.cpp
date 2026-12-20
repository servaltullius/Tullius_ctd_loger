#include "PendingCrashAnalysis.h"

#include <Windows.h>

#include <filesystem>
#include <string>

#include "DumpToolLaunch.h"
#include "HelperCommon.h"
#include "HelperLog.h"
#include "IncidentManifest.h"
#include "PendingCrashAnalysisInternal.h"
#include "SkyrimDiagHelper/Config.h"

namespace skydiag::helper::internal {

void SkipPendingRecapture(
  const std::filesystem::path& outBase, PendingCrashAnalysis* task, std::string_view reason)
{
  if (task && task->recapturePending) {
    task->recapturePending = false;
    RecordIncidentRecaptureOutcome(outBase, task->manifestPath, nullptr, { "skipped", reason });
  }
}

void ClearPendingCrashAnalysis(PendingCrashAnalysis* task)
{
  if (!task) {
    return;
  }
  if (task->process) {
    const DWORD waitState = WaitForSingleObject(task->process, 0);
    if (waitState == WAIT_TIMEOUT) {
      // Ensure no stale headless analyzer process survives across crashes.
      TerminateProcess(task->process, 1);
      WaitForSingleObject(task->process, 1000);
    }
    CloseHandle(task->process);
    task->process = nullptr;
  }
  task->active = false;
  task->dumpPath.clear();
  task->manifestPath.clear();
  task->startedAtTick64 = 0;
  task->timeoutMs = 0;
  task->recaptureExpired = false;
  task->recapturePending = false;
}

void DetachPendingCrashAnalysis(PendingCrashAnalysis* task)
{
  if (!task) {
    return;
  }
  if (task->process) {
    CloseHandle(task->process);
    task->process = nullptr;
  }
  task->active = false;
  task->dumpPath.clear();
  task->manifestPath.clear();
  task->startedAtTick64 = 0;
  task->timeoutMs = 0;
  task->recaptureExpired = false;
  task->recapturePending = false;
}

bool StartPendingCrashAnalysisTask(
  const skydiag::helper::HelperConfig& cfg,
  const std::wstring& dumpPath,
  const std::filesystem::path& outBase,
  const std::filesystem::path& writtenManifestPath,
  PendingCrashAnalysis* task,
  std::wstring* err)
{
  if (!task) {
    if (err) {
      *err = L"missing pending task state";
    }
    return false;
  }
  if (task->active) {
    SkipPendingRecapture(outBase, task, "superseded");
    ForgetDumpToolAnalysis(task->process);
    ClearPendingCrashAnalysis(task);
  }

  HANDLE processHandle = nullptr;
  if (!StartDumpToolHeadlessAsync(cfg, dumpPath, outBase, &processHandle, err)) {
    if (cfg.enableAutoRecaptureOnUnknownCrash) {
      RecordIncidentRecaptureOutcome(outBase, writtenManifestPath, nullptr, { "skipped", "analysis_launch_failed" });
    }
    return false;
  }
  task->active = true;
  task->dumpPath = dumpPath;
  task->manifestPath = writtenManifestPath;
  task->process = processHandle;
  task->startedAtTick64 = GetTickCount64();
  task->timeoutMs = CrashAnalysisTimeoutMs(cfg);
  task->recaptureExpired = false;
  task->recapturePending = cfg.enableAutoRecaptureOnUnknownCrash;
  if (err) {
    err->clear();
  }
  return true;
}

void FinalizePendingCrashAnalysisIfReady(
  const skydiag::helper::HelperConfig& cfg,
  const skydiag::helper::AttachedProcess& proc,
  const std::filesystem::path& outBase,
  PendingCrashAnalysis* task,
  CrashRecaptureArtifacts* recaptureOut)
{
  if (!task || !task->active || !task->process) {
    return;
  }

  if (task->timeoutMs > 0) {
    const ULONGLONG nowTick = GetTickCount64();
    if (nowTick >= task->startedAtTick64 &&
        (nowTick - task->startedAtTick64) > static_cast<ULONGLONG>(task->timeoutMs)) {
      // The timeout bounds the recapture decision, which needs the result
      // while the game is still alive. The analysis also writes the crash
      // report, so a slow one (a large dump) is left to finish; with
      // recapture on, its late result no longer decides a recapture.
      // It stays tracked: if the crash is later filtered (zero exit, late
      // recovery) the cleanup must still be able to stop it, or it would
      // write a CTD report for a dump that was discarded.
      if (cfg.enableAutoRecaptureOnUnknownCrash) {
        task->recaptureExpired = true;
        SkipPendingRecapture(outBase, task, "analysis_timeout");
        AppendLogLine(
          outBase,
          L"Crash headless analysis still running after its recapture window; leaving it to finish the report "
          L"without a recapture decision.");
      } else {
        AppendLogLine(outBase, L"Crash headless analysis still running after its window; leaving it to finish the report.");
      }
      task->timeoutMs = 0;
      return;
    }
  }

  const DWORD w = WaitForSingleObject(task->process, 0);
  if (w == WAIT_TIMEOUT) {
    return;
  }
  if (w == WAIT_FAILED) {
    AppendLogLine(outBase, L"Crash headless analysis wait failed: " + std::to_wstring(GetLastError()));
    SkipPendingRecapture(outBase, task, "analysis_wait_failed");
    ClearPendingCrashAnalysis(task);
    return;
  }

  DWORD exitCode = 0;
  if (!GetExitCodeProcess(task->process, &exitCode)) {
    AppendLogLine(outBase, L"Crash headless analysis exit code read failed: " + std::to_wstring(GetLastError()));
    SkipPendingRecapture(outBase, task, "analysis_status_unavailable");
    ClearPendingCrashAnalysis(task);
    return;
  }
  if (exitCode != 0) {
    AppendLogLine(outBase, L"Crash headless analysis finished with non-zero exit code: " + std::to_wstring(exitCode));
    SkipPendingRecapture(outBase, task, "analysis_failed");
    ClearPendingCrashAnalysis(task);
    return;
  }

  if (!cfg.enableAutoRecaptureOnUnknownCrash || task->recaptureExpired) {
    AppendLogLine(
      outBase,
      task->recaptureExpired
        ? L"Crash headless analysis finished after its recapture window; recapture skipped, tracked process handle released."
        : L"Crash headless analysis finished; tracked process handle released.");
    ClearPendingCrashAnalysis(task);
    return;
  }

  if (!HasPublishedDumpAnalysis(task->dumpPath, outBase)) {
    SkipPendingRecapture(outBase, task, "outputs_unverified");
    AppendLogLine(outBase, L"Crash recapture skipped: no matching summary and report for " +
      std::filesystem::path(task->dumpPath).filename().wstring());
    ClearPendingCrashAnalysis(task);
    return;
  }
  PendingCrashRecaptureContext recaptureContext{};
  std::wstring summaryErr;
  if (!TryEvaluateCrashRecapture(cfg, *task, outBase, &recaptureContext, &summaryErr)) {
    SkipPendingRecapture(outBase, task, recaptureContext.summaryInfo.forcedClose ? "forced_close" : "summary_unavailable");
    AppendLogLine(
      outBase,
      (recaptureContext.summaryInfo.forcedClose ? L"Crash recapture policy: " : L"Crash summary parse failed for recapture policy: ")
        + summaryErr);
    ClearPendingCrashAnalysis(task);
    return;
  }
  const auto& summaryInfo = recaptureContext.summaryInfo;
  const std::wstring bucketW(recaptureContext.summaryInfo.bucketKey.begin(), recaptureContext.summaryInfo.bucketKey.end());
  AppendLogLine(
    outBase,
    L"Crash bucket stats updated: bucket=" + bucketW +
      L", schemaVersion=" + std::to_wstring(summaryInfo.schemaVersion) +
      L", unknownFaultModule=" + std::to_wstring(summaryInfo.unknownFaultModule ? 1 : 0) +
      L", candidateConflict=" + std::to_wstring(summaryInfo.candidateConflict ? 1 : 0) +
      L", referenceClueOnly=" + std::to_wstring(summaryInfo.referenceClueOnly ? 1 : 0) +
      L", stackwalkDegraded=" + std::to_wstring(summaryInfo.stackwalkDegraded ? 1 : 0) +
      L", symbolRuntimeDegraded=" + std::to_wstring(summaryInfo.symbolRuntimeDegraded ? 1 : 0) +
      L", firstChanceCandidateWeak=" + std::to_wstring(summaryInfo.firstChanceCandidateWeak ? 1 : 0) +
      L", bucketSeenCount=" + std::to_wstring(recaptureContext.bucketSeenCount) +
      L", unknownStreak=" + std::to_wstring(recaptureContext.unknownStreak));

  const auto recapture = ApplyCrashRecaptureDecision(cfg, proc, outBase, *task, recaptureContext);
  if (recaptureOut && !recapture.dump.empty()) {
    *recaptureOut = recapture;
  }

  ClearPendingCrashAnalysis(task);
}

}  // namespace skydiag::helper::internal
