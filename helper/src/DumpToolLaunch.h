#pragma once

#include <Windows.h>

#include <filesystem>
#include <string>
#include <string_view>
#include <cstdint>

namespace skydiag::helper {
struct HelperConfig;
}

namespace skydiag::helper::internal {

enum class DumpToolViewerLaunchResult : std::uint8_t {
  // CreateProcessW succeeded. This says nothing about report publication.
  kLaunched = 0,
  kLaunchFailed = 1,
};

void StartDumpToolHeadlessIfConfigured(
  const skydiag::helper::HelperConfig& cfg,
  const std::wstring& dumpPath,
  const std::filesystem::path& outBase,
  std::wstring_view reason = L"capture");

bool StartDumpToolHeadlessAsync(
  const skydiag::helper::HelperConfig& cfg,
  const std::wstring& dumpPath,
  const std::filesystem::path& outBase,
  HANDLE* outProcess,
  std::wstring* err,
  std::wstring_view reason = L"crash");

// Called by the helper loop. Only nonblocking handle probes are performed.
// On shutdown, release running processes to finish on their own.
// Returns true while a process is still being observed.
bool PollDumpToolProcesses(bool shutdown = false);
void ForgetDumpToolAnalysis(HANDLE process);

bool HasPublishedDumpAnalysis(const std::wstring& dumpPath, const std::filesystem::path& outBase);

DumpToolViewerLaunchResult StartDumpToolViewer(
  const skydiag::helper::HelperConfig& cfg,
  const std::wstring& dumpPath,
  const std::filesystem::path& outBase,
  std::wstring_view reason);

}  // namespace skydiag::helper::internal
