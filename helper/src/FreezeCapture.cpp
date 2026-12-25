#include "FreezeCapture.h"

#include <Windows.h>

#include <filesystem>
#include <iostream>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "CaptureCommon.h"
#include "CaptureMemoryReserve.h"
#include "CrashCapture.h"
#include "DisplayChangeWatcher.h"
#include "HelperCommon.h"
#include "HelperLog.h"
#include "PssSnapshot.h"
#include "SkyrimDiagHelper/Config.h"
#include "SkyrimDiagHelper/DumpWriter.h"
#include "SkyrimDiagHelper/HangDetect.h"
#include "SkyrimDiagHelper/ModalDialogProbe.h"
#include "SkyrimDiagHelper/ProcessAttach.h"
#include "SkyrimDiagHelper/WctCapture.h"
#include "WindowHeuristics.h"
#include "SkyrimDiagThreadActivity.h"

namespace skydiag::helper::internal {
namespace {

std::wstring LowerAscii(std::wstring_view s)
{
  std::wstring out(s);
  for (auto& c : out) {
    if (c >= L'A' && c <= L'Z') {
      c = static_cast<wchar_t>(c - L'A' + L'a');
    }
  }
  return out;
}

}  // namespace

bool CrashSignalPending(const skydiag::helper::AttachedProcess& proc) noexcept
{
  return proc.crashEvent && WaitForSingleObject(proc.crashEvent, 0) == WAIT_OBJECT_0;
}

FreezeCaptureResult CaptureFreezeDumpAndWct(
  const skydiag::helper::HelperConfig& cfg,
  const skydiag::helper::AttachedProcess& proc,
  const std::filesystem::path& outBase,
  const skydiag::helper::HangDecision& decision,
  std::uint32_t stateFlags,
  const FreezeCaptureRequest& request)
{
  CaptureMemory().Release(GetTickCount64());
  nlohmann::json displayChanges;
  if (decision.evaluatedAtQpcSec) {
    displayChanges = DisplayChanges().TryCaptureJson(*decision.evaluatedAtQpcSec - decision.secondsSinceHeartbeat);
  }
  FreezeCaptureResult result{};
  const std::wstring lowerName = LowerAscii(request.logName);
  auto yieldToCrash = [&] {
    if (!CrashSignalPending(proc)) {
      return false;
    }
    result.interruptedByCrash = true;
    AppendLogLine(outBase, std::wstring(request.logName) + L" capture interrupted by a crash event.");
    return true;
  };
  if (yieldToCrash()) {
    return result;
  }

  // What held the dump back, for the log (ADR-0052).
  ULONGLONG stepStart = GetTickCount64();
  const auto stepMs = [&stepStart] {
    const ULONGLONG from = std::exchange(stepStart, GetTickCount64());
    return std::to_wstring(stepStart - from);
  };

  nlohmann::json wctJson;
  std::wstring wctErr;
  const auto mainTid = skydiag::helper::InferMainThreadIdFromSnapshot(proc.shm, proc.shmSize);
  if (!skydiag::helper::CaptureWct(
        proc.pid, mainTid.value_or(0u), &proc.shm->header.state_flags, wctJson, &wctErr, proc.crashEvent)) {
    if (yieldToCrash()) {
      return result;
    }
    std::wcerr << L"[SkyrimDiagHelper] WCT capture failed: " << wctErr << L"\n";
    AppendLogLine(outBase, L"WCT capture failed: " + wctErr);
    wctJson = nlohmann::json::object();
    wctJson["pid"] = proc.pid;
    wctJson["error"] = "capture_failed";
  }
  // A normal (non-admin) user never holds SeDebugPrivilege, so the request
  // ends in ERROR_NOT_ALL_ASSIGNED on every capture. The helper runs as the
  // same user as the game, so the game's own wait chains are still read; only
  // other errors are worth a warning.
  if (wctJson.contains("debugPrivilegeEnabled") && wctJson["debugPrivilegeEnabled"].is_boolean() &&
      !wctJson["debugPrivilegeEnabled"].get<bool>() &&
      wctJson.value("debugPrivilegeError", 0u) != ERROR_NOT_ALL_ASSIGNED) {
    AppendLogLine(
      outBase,
      L"Warning: EnableDebugPrivilege failed (error " + std::to_wstring(wctJson.value("debugPrivilegeError", 0u)) +
        L"); WCT capture may be incomplete.");
  }

  if (yieldToCrash()) {
    return result;
  }
  std::wstring steps = L"wait_chains_ms=" + stepMs();
  if (const auto passes = wctJson.find("passes"); passes != wctJson.end()) {
    const auto& first = passes->front();
    steps += L" (threads=" + std::to_wstring(first.at("threads").size()) + L" read=" +
      std::to_wstring(first.value("chains_read", 0u)) + L" critical_sections=" +
      std::to_wstring(first.value("critical_section_waits", 0u)) + L" not_read=" +
      std::to_wstring(first.value("chains_not_read", 0u)) + L")";
  }
  if (request.captureModalDialogs) {
    // A main thread parked in a modal loop (e.g. a plugin's error MessageBox)
    // stops the heartbeat while its stack only shows bystander modules. The
    // visible dialog itself is the symbol-independent evidence for that state.
    const auto modalDialogs = skydiag::helper::CaptureModalDialogs(proc.pid);
    if (!modalDialogs.empty()) {
      result.modalDialogHeartbeatQpc = proc.shm->header.last_heartbeat_qpc;
    }
    wctJson["modal_dialogs"] = skydiag::helper::ModalDialogsToJson(modalDialogs);
    if (result.modalDialogHeartbeatQpc) {
      AppendLogLine(
        outBase,
        L"Visible dialog windows at " + lowerName + L" capture: " + std::to_wstring(modalDialogs.size()));
    }
  }

  wctJson["capture"] = nlohmann::json::object();
  wctJson["capture"]["kind"] = request.kind;
  wctJson["capture"]["secondsSinceHeartbeat"] = decision.secondsSinceHeartbeat;
  wctJson["capture"]["thresholdSec"] = decision.thresholdSec;
  wctJson["capture"]["isLoading"] = decision.isLoading;
  wctJson["capture"]["stateFlags"] = stateFlags;
  if (!displayChanges.is_null()) {
    try {
      wctJson["capture"].emplace("displayChanges", std::move(displayChanges));
    } catch (...) {
      OutputDebugStringW(L"[SkyrimDiagHelper] Could not add display changes to the freeze capture.\n");
    }
  }
  // A game in the background can be paused, not stuck: the analyzer takes a
  // manual capture for a stuck game when its window was in front, or when
  // its window no longer answered. A frozen game is not always the
  // foreground window: the player switched away from it, or Windows shows
  // its own "Not Responding" window in its place. Hang suppression makes the
  // same exception (EvaluateHangSuppression). Not written when the game has
  // no window to ask.
  wctJson["capture"]["gameInForeground"] = IsPidInForeground(proc.pid);
  if (const HWND gameWindow = FindMainWindowForPid(proc.pid)) {
    wctJson["capture"]["gameWindowResponsive"] = IsWindowResponsive(gameWindow, 250);
    DWORD ownerPid = 0;
    const auto windowTid = GetWindowThreadProcessId(gameWindow, &ownerPid);
    if (windowTid && ownerPid == proc.pid) {
      wctJson["capture"]["windowThreadId"] = windowTid;
      if (const auto cpu = ThreadCpu100ns(proc.pid, windowTid)) {
        wctJson["capture"]["windowThreadCpu100ns"] = *cpu;
      }
    }
  }

  if (yieldToCrash()) {
    return result;
  }
  steps += L" windows_ms=" + stepMs();
  const std::string pluginScanJson = CollectPluginScanJson(proc, outBase);
  if (yieldToCrash()) {
    return result;
  }
  steps += L" plugin_scan_ms=" + stepMs();
  result.dumpProfile = skydiag::helper::ResolveDumpProfile(cfg.dumpMode, request.profileKind, cfg.dumpAllModuleCode);
  auto pssSnapshot = TryCapturePssSnapshotForFreeze(cfg.enablePssSnapshotForFreeze, proc.process);
  if (yieldToCrash()) {
    ReleasePssSnapshotForFreeze(proc.process, pssSnapshot.snapshotHandle);
    return result;
  }
  if (pssSnapshot.requested) {
    if (pssSnapshot.used) {
      AppendLogLine(
        outBase,
        L"PSS snapshot captured for " + lowerName + L" dump (durationMs="
          + std::to_wstring(pssSnapshot.captureDurationMs)
          + L").");
    } else {
      AppendLogLine(
        outBase,
        L"PSS snapshot unavailable for " + lowerName + L" dump; falling back to live-process dump (status="
          + pssSnapshot.status
          + L").");
    }
  }
  result.pssRequested = pssSnapshot.requested;
  result.pssUsed = pssSnapshot.used;
  result.pssCaptureMs = pssSnapshot.captureDurationMs;
  result.pssStatus = pssSnapshot.status;

  wctJson["capture"]["pss_snapshot_requested"] = pssSnapshot.requested;
  wctJson["capture"]["pss_snapshot_used"] = pssSnapshot.used;
  wctJson["capture"]["pss_snapshot_capture_ms"] = pssSnapshot.captureDurationMs;
  wctJson["capture"]["pss_snapshot_status"] = WideToUtf8(pssSnapshot.status);
  wctJson["capture"]["dump_transport"] = pssSnapshot.used ? "pss_snapshot" : "live_process";

  const bool strongDeadlock = skydiag::helper::WctHasCycle(wctJson);
  const bool snapshotBackedLoaderStall = decision.isLoading && pssSnapshot.used;
  const bool freezeAmbiguous = !strongDeadlock && !snapshotBackedLoaderStall;
  const bool freezeSnapshotFallback = pssSnapshot.requested && !pssSnapshot.used;
  const bool freezeCandidateWeak = decision.isLoading && !pssSnapshot.used;
  result.recapture = skydiag::helper::DecideFreezeRecapture(
    cfg.enableAutoRecaptureOnUnknownCrash,
    cfg.autoAnalyzeDump,
    freezeAmbiguous,
    freezeSnapshotFallback,
    freezeCandidateWeak,
    strongDeadlock,
    snapshotBackedLoaderStall,
    /*bucketSeenCount=*/1u,
    cfg.autoRecaptureUnknownBucketThreshold);

  const std::string wctUtf8 = DumpJsonForFile(wctJson);

  StableSharedSnapshot stableShm;
  const bool hasStableShm = CaptureStableSharedSnapshot(proc.shm, proc.shmSize, &stableShm);
  const skydiag::SharedLayout* dumpShm = hasStableShm ? stableShm.layout() : proc.shm;
  const std::size_t dumpShmSize = hasStableShm ? stableShm.size() : proc.shmSize;

  std::wstring dumpErr;
  const HANDLE dumpSource = pssSnapshot.used ? pssSnapshot.snapshotHandle : proc.process;
  if (yieldToCrash()) {
    ReleasePssSnapshotForFreeze(proc.process, pssSnapshot.snapshotHandle);
    return result;
  }
  result.dumpWritten = skydiag::helper::WriteDumpWithStreams(
    dumpSource,
    proc.pid,
    request.dumpPath,
    dumpShm,
    dumpShmSize,
    wctUtf8,
    pluginScanJson,
    /*isCrash=*/false,
    result.dumpProfile,
    /*isProcessSnapshot=*/pssSnapshot.used,
    &dumpErr,
    &result.objectMemory,
    nullptr,
    &result.writeError);
  ReleasePssSnapshotForFreeze(proc.process, pssSnapshot.snapshotHandle);
  steps += L" dump_ms=" + stepMs();
  AppendLogLine(outBase, std::wstring(request.logName) + L" capture steps: " + steps);
  if (!result.dumpWritten) {
    // Only aggregate wait data belongs in a durable failure record. The
    // captured wait chains may include private window or object names.
    result.wctFailureSummary = wctJson.contains("error") ? L"wct=capture_failed" :
      L"wct_threads=" + std::to_wstring(wctJson.at("threads").size()) +
      L", wct_cycle=" + std::to_wstring(strongDeadlock) +
      L", wct_cycle_consensus=" + std::to_wstring(wctJson.value("cycle_consensus", false));
    std::wcerr << L"[SkyrimDiagHelper] " << request.logName << L" dump failed: " << dumpErr << L"\n";
    AppendLogLine(outBase, std::wstring(request.logName) + L" dump failed: " + dumpErr);
    return result;
  }
  if (yieldToCrash()) {
    return result;
  }
  // Retention removes the WCT sidecar only with its dump. Write it last so
  // a failed dump neither leaves an orphan nor removes someone else's file.
  if (WriteTextFileUtf8(request.wctPath, wctUtf8)) {
    result.writtenWctPath = request.wctPath;
  } else {
    const auto warning = L"WCT write failed: " + request.wctPath.wstring();
    std::wcerr << L"[SkyrimDiagHelper] " << warning << L"\n";
    AppendLogLine(outBase, warning);
  }
  return result;
}

nlohmann::json FreezeManifestContext(
  const skydiag::helper::HangDecision& decision,
  bool inMenu,
  const FreezeCaptureResult& capture)
{
  nlohmann::json ctx = nlohmann::json::object();
  ctx["seconds_since_heartbeat"] = decision.secondsSinceHeartbeat;
  ctx["threshold_sec"] = decision.thresholdSec;
  ctx["is_loading"] = decision.isLoading;
  ctx["in_menu"] = inMenu;
  ctx["pss_snapshot_requested"] = capture.pssRequested;
  ctx["pss_snapshot_used"] = capture.pssUsed;
  ctx["pss_snapshot_capture_ms"] = capture.pssCaptureMs;
  ctx["pss_snapshot_status"] = WideToUtf8(capture.pssStatus);
  ctx["dump_transport"] = capture.pssUsed ? "pss_snapshot" : "live_process";
  return ctx;
}

void LogFreezeCapturePaths(
  const std::filesystem::path& outBase,
  const wchar_t* dumpLabel,
  const std::wstring& dumpPath,
  const FreezeCaptureResult& capture)
{
  std::wcout << L"[SkyrimDiagHelper] " << dumpLabel << dumpPath << L"\n";
  AppendLogLine(outBase, dumpLabel + dumpPath);
  LogDumpObjectMemory(outBase, capture.objectMemory);
  if (capture.writtenWctPath) {
    const auto line = L"WCT written: " + capture.writtenWctPath->wstring();
    std::wcout << L"[SkyrimDiagHelper] " << line << L"\n";
    AppendLogLine(outBase, line);
  }
}

}  // namespace skydiag::helper::internal
