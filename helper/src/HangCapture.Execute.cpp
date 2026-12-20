#include "HangCaptureInternal.h"

#include <Windows.h>

#include <filesystem>
#include <iostream>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "CaptureCommon.h"
#include "DumpToolLaunch.h"
#include "EtwCapture.h"
#include "FreezeCapture.h"
#include "HelperCommon.h"
#include "HelperLog.h"
#include "IncidentManifest.h"
#include "SkyrimDiagHelper/HeadlessAnalysisPolicy.h"

namespace skydiag::helper::internal {
namespace {

bool RetryableHangDumpError(DWORD error) noexcept
{
  // A temporary file or directory collision often reports ACCESS_DENIED.
  // Don't retry unsupported dump formats, invalid handles or unknown errors.
  switch (error) {
  case ERROR_ACCESS_DENIED:
  case ERROR_FILE_EXISTS:
  case ERROR_ALREADY_EXISTS:
  case ERROR_SHARING_VIOLATION:
  case ERROR_LOCK_VIOLATION:
  case ERROR_BUSY:
  case ERROR_DISK_FULL:
  case ERROR_HANDLE_DISK_FULL:
  case ERROR_PATH_NOT_FOUND:
  case ERROR_WRITE_FAULT:
  case ERROR_PARTIAL_COPY:
  case ERROR_RETRY:
    return true;
  default:
    return false;
  }
}

}  // namespace

HangTickResult ExecuteConfirmedHangCapture(
  const skydiag::helper::HelperConfig& cfg,
  const skydiag::helper::AttachedProcess& proc,
  const std::filesystem::path& outBase,
  const skydiag::helper::HangDecision& decision,
  std::uint32_t stateFlags,
  std::wstring* pendingHangViewerDumpPath,
  HangCaptureState* state,
  const std::wstring& proposedTs)
{
  const auto ts = AvailableCaptureTimestamp(outBase, L"SkyrimDiag_Hang_", proposedTs);
  const auto wctPath = outBase / (L"SkyrimDiag_WCT_" + ts + L".json");
  const auto dumpPath = (outBase / (L"SkyrimDiag_Hang_" + ts + L".dmp")).wstring();
  const auto etwPath = outBase / (L"SkyrimDiag_Hang_" + ts + L".etl");
  const auto manifestPath = outBase / (L"SkyrimDiag_Incident_Hang_" + ts + L".json");
  bool manifestWritten = false;

  FreezeCaptureRequest request{};
  request.kind = "hang";
  request.logName = L"Hang";
  request.profileKind = skydiag::helper::CaptureKind::Hang;
  request.wctPath = wctPath;
  request.dumpPath = dumpPath;
  request.captureModalDialogs = true;
  const auto heartbeat = proc.shm ? proc.shm->header.last_heartbeat_qpc : 0u;
  const bool lateClose = state && state->quitRequests.CloseAfterStall(proc.shm, heartbeat, decision.thresholdSec);
  const bool quitRequested = state && state->quitRequests.Seen() && !lateClose;
  const auto capture = CaptureFreezeDumpAndWct(cfg, proc, outBase, decision, stateFlags, request);
  const bool dumpWritten = capture.dumpWritten;
  if (capture.interruptedByCrash && !dumpWritten) {
    if (state) {
      state->nextHangRetryTick64 = 0;
    }
    return HangTickResult::kContinue;
  }
  if (state) {
    ++state->hangDumpAttempts;
    state->nextHangRetryTick64 = 0;
    state->hangCapturedThisEpisode = dumpWritten;
    state->hangCaptureFailedThisEpisode = !dumpWritten;
    state->captureMayBeSlowShutdownThisEpisode =
      !lateClose && MayBeSlowShutdown(stateFlags, decision.isLoading, quitRequested);
    state->captureThresholdSecThisEpisode = decision.thresholdSec;
    state->episodeHeartbeatQpc = heartbeat;
    if (capture.modalDialogHeartbeatQpc) {
      NoteHangModalDialog(*state, *capture.modalDialogHeartbeatQpc);
    }
  }

  // A failed dump of a game that is gone or going. Gone: it exited while the
  // dump was written, which a frozen game ended from Task Manager does too,
  // so it is not told as closing; the exit tick classifies it by its exit
  // code. Going: the check before the capture can come while ExitProcess is
  // still ending the other threads, and a dump that then fails met that exit.
  // No ETW trace for either.
  const bool exitedDuringCapture =
    !dumpWritten && proc.process && WaitForSingleObject(proc.process, 0) == WAIT_OBJECT_0;
  if (exitedDuringCapture) {
    AppendLogLine(outBase, L"The game exited during the hang capture, so its hang dump could not be written.");
  } else if (!dumpWritten && state && skydiag::helper::IsGameProcessClosing(CountProcessThreads(proc.pid))) {
    state->hangSkippedAsClosingThisEpisode = true;
    AppendLogLine(
      outBase,
      L"The game was closing by the end of the hang capture (1 thread left); the failed hang dump most likely "
      L"met its exit, not a freeze.");
  }

  if (!dumpWritten) {
    const auto attempts = state ? state->hangDumpAttempts : 1u;
    const bool retry = state && attempts < kMaxHangDumpAttempts &&
      !state->hangSkippedAsClosingThisEpisode && !quitRequested &&
      RetryableHangDumpError(capture.writeError) && proc.process &&
      WaitForSingleObject(proc.process, 0) == WAIT_TIMEOUT && !CrashSignalPending(proc) &&
      heartbeat && proc.shm->header.last_heartbeat_qpc == heartbeat;
    if (retry) {
      state->nextHangRetryTick64 = GetTickCount64() + (attempts == 1u ? 2000u : 5000u);
    }
    AppendLogLine(outBase, L"Hang dump attempt failed (dump=" + std::filesystem::path(dumpPath).filename().wstring() +
      L", attempt=" + std::to_wstring(attempts) + L", win32_error=" + std::to_wstring(capture.writeError) +
      L", retry=" + (retry ? L"scheduled" : L"none") + L", " + capture.wctFailureSummary + L").");
    return HangTickResult::kContinue;
  }
  if (capture.interruptedByCrash || CrashSignalPending(proc)) {
    LogFreezeCapturePaths(outBase, L"Hang dump written: ", dumpPath, capture);
    return HangTickResult::kContinue;
  }

  // The trace starts after the dump, so wpr -start (up to the ETW timeout)
  // does not delay it, and is stopped from the helper loop once it has
  // recorded for a while (MaybeFinalizePendingHangEtwCapture) rather than here.
  bool etwStarted = false;
  std::uint64_t etwStartedAtTick64 = 0;
  if (cfg.enableEtwCaptureOnHang && state && state->pendingEtw.active) {
    AppendLogLine(outBase, L"ETW hang capture not started: the previous hang's trace is still being stopped.");
  } else if (cfg.enableEtwCaptureOnHang && !exitedDuringCapture) {
    std::wstring etwUsedProfile;
    std::wstring etwErr;
    if (StartEtwCaptureForHang(cfg, outBase, &etwUsedProfile, &etwErr)) {
      etwStarted = true;
      etwStartedAtTick64 = GetTickCount64();
      AppendLogLine(outBase, L"ETW hang capture started (profile=" + etwUsedProfile + L").");
    } else {
      AppendLogLine(outBase, L"ETW hang capture start failed: " + etwErr);
    }
  }
  const std::string etwStatus = cfg.enableEtwCaptureOnHang ? (etwStarted ? "recording" : "start_failed") : "disabled";

  if (dumpWritten) {
    LogFreezeCapturePaths(outBase, L"Hang dump written: ", dumpPath, capture);
    std::wcout << L"[SkyrimDiagHelper] Hang decision: secondsSinceHeartbeat=" << decision.secondsSinceHeartbeat
               << L" threshold=" << decision.thresholdSec << L" loading=" << (decision.isLoading ? L"1" : L"0") << L"\n";
    AppendLogLine(outBase, L"Hang decision: secondsSinceHeartbeat=" + std::to_wstring(decision.secondsSinceHeartbeat) +
      L" threshold=" + std::to_wstring(decision.thresholdSec) + L" loading=" + std::to_wstring(decision.isLoading ? 1 : 0));
    if (cfg.enableIncidentManifest) {
      const bool inMenu = (stateFlags & skydiag::kState_InMenu) != 0u;
      const nlohmann::json ctx = FreezeManifestContext(decision, inMenu, capture);

      const auto writtenProfile = WrittenDumpProfile(capture.dumpProfile, capture.objectMemory);
      const auto manifest = MakeIncidentManifestV1(
        "hang",
        ts,
        proc.pid,
        std::filesystem::path(dumpPath),
        capture.writtenWctPath,
        etwStarted ? std::optional<std::filesystem::path>(etwPath) : std::nullopt,
        etwStatus,
        stateFlags,
        ctx,
        &writtenProfile,
        &capture.recapture,
        cfg,
        cfg.incidentManifestIncludeConfigSnapshot);
      manifestWritten = WriteIncidentManifest(outBase, manifestPath, manifest);
    }

    const bool viewerNow = cfg.autoOpenViewerOnHang && !cfg.autoOpenHangAfterProcessExit;
    if (cfg.autoOpenViewerOnHang && cfg.autoOpenHangAfterProcessExit && pendingHangViewerDumpPath) {
      *pendingHangViewerDumpPath = dumpPath;
      AppendLogLine(outBase, L"Queued hang dump for viewer auto-open on process exit.");
    }
    if (!viewerNow && state && state->captureMayBeSlowShutdownThisEpisode) {
      // Nothing analyzes it until the hang settles (HeldHangDump).
      ReleaseHeldHangDump(cfg, outBase, L"another hang was captured", state);
      state->heldDump = HeldHangDump{ dumpPath, cfg.autoAnalyzeDump };
      AppendLogLine(
        outBase,
        std::wstring(cfg.autoAnalyzeDump ? L"Hang dump analysis waits" : L"Hang dump held")
          + L" until the game recovers or exits: "
          + (quitRequested ? L"the quit flag was already set at detection, so a freeze that lasts until a normal "
                             L"exit is a slow shutdown"
                           : L"a freeze in a menu that lasts until a normal exit is a slow shutdown")
          + (cfg.keepSlowShutdownHangDumps ? L" (kept, KeepSlowShutdownHangDumps=1)." : L", and its dump is removed."));
    } else if (!CrashSignalPending(proc)) {
      StartDumpToolHeadlessIfConfigured(cfg, dumpPath, outBase, L"hang");
      if (viewerNow && !CrashSignalPending(proc)) {
        StartDumpToolViewer(cfg, dumpPath, outBase, L"hang");
      }
    }
  }

  if (etwStarted) {
    PendingHangEtwCapture pending{};
    pending.active = true;
    pending.etwPath = etwPath;
    pending.manifestPath = manifestWritten ? manifestPath : std::filesystem::path{};
    pending.startedAtTick64 = etwStartedAtTick64;
    pending.captureSeconds = HangEtwCaptureSeconds(cfg.etwMaxDurationSec);
    if (state) {
      state->pendingEtw = pending;
    } else {
      MaybeFinalizePendingHangEtwCapture(cfg, outBase, /*force=*/true, &pending);
    }
  }

  if (dumpWritten) {
    ApplyRetentionFromConfig(cfg, outBase);
  }

  return HangTickResult::kContinue;
}

void ReleaseHeldHangDump(
  const skydiag::helper::HelperConfig& cfg,
  const std::filesystem::path& outBase,
  std::wstring_view why,
  HangCaptureState* state)
{
  if (!state || state->heldDump.dumpPath.empty()) {
    return;
  }
  const HeldHangDump held = state->heldDump;
  state->heldDump = HeldHangDump{};
  if (!held.analyze) {
    return;
  }
  AppendLogLine(
    outBase,
    L"Analyzing the held hang dump (" + std::wstring(why) + L"): " +
      std::filesystem::path(held.dumpPath).filename().wstring());
  StartDumpToolHeadlessIfConfigured(cfg, held.dumpPath, outBase, L"held_hang");
}

void MaybeFinalizePendingHangEtwCapture(
  const skydiag::helper::HelperConfig& cfg,
  const std::filesystem::path& outBase,
  bool force,
  PendingHangEtwCapture* pending)
{
  constexpr std::uint32_t kMaxHangEtwStopAttempts = 3u;
  if (!pending || !pending->active) {
    return;
  }
  // Until the first stop, the trace is left to record for its window; a
  // stop right after the start would cover almost nothing.
  if (!force && pending->stopAttempts == 0u) {
    const std::uint64_t nowTick64 = GetTickCount64();
    const std::uint64_t windowMs = static_cast<std::uint64_t>(pending->captureSeconds) * 1000u;
    if (nowTick64 >= pending->startedAtTick64 && nowTick64 - pending->startedAtTick64 < windowMs) {
      return;
    }
  }

  std::string etwStatus;
  while (pending->stopAttempts < kMaxHangEtwStopAttempts) {
    std::wstring stopErr;
    if (StopEtwCaptureToPath(cfg, outBase, pending->etwPath, &stopErr)) {
      AppendLogLine(outBase, L"ETW hang capture written: " + pending->etwPath.wstring());
      etwStatus = "written";
      break;
    }
    ++pending->stopAttempts;
    AppendLogLine(
      outBase,
      L"ETW hang capture stop failed (attempt " + std::to_wstring(pending->stopAttempts) + L" of "
        + std::to_wstring(kMaxHangEtwStopAttempts) + L"): " + stopErr);
    if (!force && pending->stopAttempts < kMaxHangEtwStopAttempts) {
      return;  // the next tick tries again
    }
  }
  if (etwStatus.empty()) {
    std::wstring cancelErr;
    if (CancelEtwCapture(cfg, outBase, &cancelErr)) {
      AppendLogLine(outBase, L"ETW hang capture stop failed repeatedly; WPR cancellation was confirmed.");
      etwStatus = "cancelled_after_stop_failure";
    } else {
      AppendLogLine(
        outBase,
        L"ETW hang capture cleanup remains unconfirmed after stop retries and wpr -cancel: " + cancelErr);
      etwStatus = "cleanup_unconfirmed";
    }
  }

  if (!pending->manifestPath.empty()) {
    std::wstring updErr;
    if (!TryUpdateIncidentManifestEtw(pending->manifestPath, pending->etwPath, etwStatus, &updErr)) {
      AppendLogLine(outBase, L"Incident manifest ETW update failed: " + updErr + L": " + pending->manifestPath.wstring());
    }
  }
  *pending = PendingHangEtwCapture{};
}

}  // namespace skydiag::helper::internal
