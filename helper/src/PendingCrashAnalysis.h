#pragma once

#include <Windows.h>

#include <filesystem>
#include <string>
#include <string_view>

namespace skydiag::helper {
struct AttachedProcess;
struct HelperConfig;
}

namespace skydiag::helper::internal {

// A full recapture of a crash dump (EnableAutoRecaptureOnUnknownCrash) and its
// incident manifest. If that crash is later filtered (zero exit, late
// recovery) they are cleaned up with the original dump.
struct CrashRecaptureArtifacts
{
  std::filesystem::path dump;
  std::filesystem::path manifest;
};

struct PendingCrashAnalysis
{
  bool active = false;
  std::wstring dumpPath;
  // Empty when disabled or not written. A file already at the expected
  // name after a failed replacement belongs to a different capture.
  std::filesystem::path manifestPath;
  HANDLE process = nullptr;
  ULONGLONG startedAtTick64 = 0;
  DWORD timeoutMs = 0;
  // It ran past its recapture window: left to finish the report, but its
  // result no longer decides a recapture.
  bool recaptureExpired = false;
  bool recapturePending = false;
};

void SkipPendingRecapture(
  const std::filesystem::path& outBase,
  PendingCrashAnalysis* task,
  std::string_view reason);

void ClearPendingCrashAnalysis(PendingCrashAnalysis* task);
// Stops tracking the analyzer without stopping it: it finishes and writes
// its report on its own (outputs are written atomically).
void DetachPendingCrashAnalysis(PendingCrashAnalysis* task);

bool StartPendingCrashAnalysisTask(
  const skydiag::helper::HelperConfig& cfg,
  const std::wstring& dumpPath,
  const std::filesystem::path& outBase,
  const std::filesystem::path& writtenManifestPath,
  PendingCrashAnalysis* task,
  std::wstring* err);

void FinalizePendingCrashAnalysisIfReady(
  const skydiag::helper::HelperConfig& cfg,
  const skydiag::helper::AttachedProcess& proc,
  const std::filesystem::path& outBase,
  PendingCrashAnalysis* task,
  CrashRecaptureArtifacts* recaptureOut = nullptr);

}  // namespace skydiag::helper::internal

