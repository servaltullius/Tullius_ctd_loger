#include "PluginScannerInternal.h"

#include <ShlObj.h>
#include <TlHelp32.h>

#include <chrono>
#include <fstream>
#include <unordered_set>

#include "ModuleSnapshot.h"
#include "SkyrimDiagStringUtil.h"

namespace skydiag::helper {
namespace {

using skydiag::WideLower;
using internal::AnsiToUtf8IfNeeded;

}  // namespace

std::optional<FileVersionNumbers> QueryFileVersion(const std::filesystem::path& filePath)
{
  if (filePath.empty()) {
    return std::nullopt;
  }
  DWORD handle = 0;
  const DWORD size = GetFileVersionInfoSizeW(filePath.c_str(), &handle);
  if (size == 0) {
    return std::nullopt;
  }

  std::vector<std::uint8_t> buffer(size);
  if (!GetFileVersionInfoW(filePath.c_str(), handle, size, buffer.data())) {
    return std::nullopt;
  }

  VS_FIXEDFILEINFO* ffi = nullptr;
  UINT ffiSize = 0;
  if (!VerQueryValueW(buffer.data(), L"\\", reinterpret_cast<LPVOID*>(&ffi), &ffiSize) ||
      !ffi ||
      ffiSize < sizeof(VS_FIXEDFILEINFO)) {
    return std::nullopt;
  }

  FileVersionNumbers version{};
  version.major = HIWORD(ffi->dwFileVersionMS);
  version.minor = LOWORD(ffi->dwFileVersionMS);
  version.build = HIWORD(ffi->dwFileVersionLS);
  version.revision = LOWORD(ffi->dwFileVersionLS);
  return version;
}

std::string QueryFileVersionString(const std::filesystem::path& filePath)
{
  const auto version = QueryFileVersion(filePath);
  if (!version) {
    return {};
  }
  return std::to_string(version->major) + "."
       + std::to_string(version->minor) + "."
       + std::to_string(version->build) + "."
       + std::to_string(version->revision);
}

bool TryResolveProcessImagePath(HANDLE processHandle, std::filesystem::path& outPath)
{
  if (!processHandle) {
    return false;
  }

  DWORD size = 32768;
  std::wstring buf(size, L'\0');
  if (!QueryFullProcessImageNameW(processHandle, 0, buf.data(), &size) || size == 0) {
    return false;
  }
  buf.resize(size);
  outPath = std::filesystem::path(buf);
  return true;
}

bool TryResolveGameExeDir(HANDLE processHandle, std::filesystem::path& outDir)
{
  std::filesystem::path exePath;
  if (!TryResolveProcessImagePath(processHandle, exePath) || !exePath.has_parent_path()) {
    return false;
  }

  outDir = exePath.parent_path();
  return true;
}

ProcessModuleSnapshot CollectProcessModulesSnapshotBestEffort(std::uint32_t pid)
{
  ProcessModuleSnapshot out{};
  if (pid == 0) {
    return out;
  }

  HANDLE snap = internal::SnapModulesWithRetry(pid);
  if (snap == INVALID_HANDLE_VALUE) {
    return out;
  }

  MODULEENTRY32W me{};
  me.dwSize = sizeof(me);
  std::unordered_set<std::wstring> seenNames;
  std::unordered_set<std::wstring> seenPaths;
  bool first = true;
  for (BOOL ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me)) {
    if (first) {
      // The first module of a snapshot is the process executable.
      out.main_module_base = reinterpret_cast<std::uint64_t>(me.modBaseAddr);
      first = false;
    }
    if (me.szModule[0] != L'\0') {
      std::wstring name = me.szModule;
      const std::wstring lower = WideLower(name);
      if (seenNames.insert(lower).second) {
        out.filenames.push_back(std::move(name));
      }
    }
    if (me.szExePath[0] != L'\0') {
      std::wstring path = me.szExePath;
      const std::wstring lower = WideLower(path);
      if (seenPaths.insert(lower).second) {
        out.paths.push_back(std::move(path));
      }
    }
  }

  CloseHandle(snap);
  return out;
}

std::optional<std::filesystem::file_time_type> QueryProcessStartTimeBestEffort(HANDLE process)
{
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!process || !GetProcessTimes(process, &created, &exited, &kernel, &user)) {
    return std::nullopt;
  }
  // MSVC's file_clock counts 100 ns ticks from 1601-01-01, as FILETIME does.
  const auto ticks = (static_cast<std::int64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
  if (ticks == 0) {
    return std::nullopt;
  }
  return std::filesystem::file_time_type(std::filesystem::file_time_type::duration(ticks));
}

SkseLogScan CollectSkseLogBestEffort(
  std::uint64_t gameImageBase,
  std::optional<std::filesystem::file_time_type> processStart)
{
  // SKSE writes to Documents\My Games\<game folder>\SKSE\skse64.log. The game
  // folder name differs by store ("Skyrim Special Edition", "... GOG", ...).
  std::vector<std::filesystem::path> logPaths;
  std::filesystem::path myGames;
  if (gameImageBase != 0) {
    wchar_t* documents = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &documents)) && documents) {
      myGames = std::filesystem::path(documents) / L"My Games";
    }
    CoTaskMemFree(documents);  // required even when the call fails
  }
  if (!myGames.empty()) {
    // increment(ec), not a range-for: its operator++ throws on an iteration
    // error, which would throw away the finished plugin scan with it.
    std::error_code iterEc;
    for (std::filesystem::directory_iterator it(myGames, iterEc), end; !iterEc && it != end; it.increment(iterEc)) {
      const auto& entry = *it;
      std::error_code ec;
      if (!entry.is_directory(ec)) {
        continue;
      }
      if (WideLower(entry.path().filename().wstring()).rfind(L"skyrim special edition", 0) != 0) {
        continue;
      }
      auto logPath = entry.path() / L"SKSE" / L"skse64.log";
      if (std::filesystem::is_regular_file(logPath, ec)) {
        logPaths.push_back(std::move(logPath));
      }
    }
  }
  return MatchSkseLogFiles(logPaths, gameImageBase, processStart);
}

SkseLogScan MatchSkseLogFiles(
  const std::vector<std::filesystem::path>& logPaths,
  std::uint64_t gameImageBase,
  std::optional<std::filesystem::file_time_type> processStart)
{
  SkseLogScan scan{};
  if (gameImageBase == 0) {
    scan.status = "no_image_base";
    return scan;
  }
  if (logPaths.empty()) {
    scan.status = "not_found";
    return scan;
  }

  constexpr std::uintmax_t kMaxLogBytes = 32ull * 1024ull * 1024ull;
  // An executable can map at the same address again within one boot, so when
  // logs of several store folders match, the most recently written one wins.
  std::filesystem::file_time_type newestMatch{};
  for (const auto& logPath : logPaths) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(logPath, ec);
    if (ec || size == 0 || size > kMaxLogBytes) {
      continue;
    }
    const auto writeTime = std::filesystem::last_write_time(logPath, ec);
    if (ec || (scan.status == "matched" && writeTime <= newestMatch)) {
      continue;
    }
    // SKSE writes this log from inside the game process, so a log last written
    // before the process started belongs to an earlier launch whatever its
    // image base. The margin covers file time granularity.
    constexpr auto kStartMargin = std::chrono::seconds(2);
    if (processStart && writeTime + kStartMargin < *processStart) {
      continue;
    }
    std::ifstream in(logPath, std::ios::binary);
    if (!in.is_open()) {
      continue;
    }
    std::string text(static_cast<std::size_t>(size), '\0');
    in.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<std::size_t>(in.gcount()));
    auto summary = ParseSkseLog(AnsiToUtf8IfNeeded(text));
    if (summary.recognized && summary.image_base == gameImageBase) {
      scan.status = "matched";
      scan.summary = std::move(summary);
      scan.time_checked = processStart.has_value();
      newestMatch = writeTime;
    }
  }
  if (scan.status.empty()) {
    scan.status = "no_matching_log";
  }
  return scan;
}

}  // namespace skydiag::helper
