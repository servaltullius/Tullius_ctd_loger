#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>

#include "SkyrimDiagLongPath.h"

#ifdef _WIN32
#include "SkyrimDiagHandle.h"
#else
#include <sys/stat.h>
#endif

namespace skydiag::helper {

// File copies can preserve both size and modification time. Include the file
// ID so retention and session logging recognize a replacement at the same path.
struct RegularFileStamp
{
  std::uint64_t volume;
  std::uint64_t index;
  std::uintmax_t size;
  std::filesystem::file_time_type lastWrite;
  bool operator==(const RegularFileStamp&) const = default;
};

#ifdef _WIN32
inline std::optional<RegularFileStamp> RegularFileInfo(const BY_HANDLE_FILE_INFORMATION& info)
{
  if (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) {
    return std::nullopt;
  }
  using long_path_detail::JoinU64;
  const auto ticks = JoinU64(info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime);
  return RegularFileStamp{
    info.dwVolumeSerialNumber, JoinU64(info.nFileIndexHigh, info.nFileIndexLow),
    JoinU64(info.nFileSizeHigh, info.nFileSizeLow), long_path_detail::FileTimeFromTicks(static_cast<LONGLONG>(ticks))};
}
#endif

inline std::optional<RegularFileStamp> ReadRegularFileStamp(const std::filesystem::path& path)
{
#ifdef _WIN32
  BY_HANDLE_FILE_INFORMATION info{};
  if (!long_path_detail::QueryByHandle(PathForIo(path), &info, FILE_FLAG_OPEN_REPARSE_POINT)) {
    return std::nullopt;
  }
  return RegularFileInfo(info);
#else
  struct stat info{};
  if (::lstat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) {
    return std::nullopt;
  }
  std::error_code ec;
  const auto written = LastWriteTimeForIo(path, ec);
  if (ec) return std::nullopt;
  return RegularFileStamp{static_cast<std::uint64_t>(info.st_dev), static_cast<std::uint64_t>(info.st_ino),
    static_cast<std::uintmax_t>(info.st_size), written};
#endif
}

inline bool RemoveRegularFile(const std::filesystem::path& path, const RegularFileStamp* expected)
{
#ifdef _WIN32
  // Keep the checked handle through deletion. Opening the name again could
  // remove an unrelated replacement made between the check and the removal.
  UniqueHandle file(CreateFileW(PathForIo(path).c_str(), FILE_READ_ATTRIBUTES | DELETE,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  BY_HANDLE_FILE_INFORMATION info{};
  if (!file || file.get() == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(file.get(), &info)) {
    return false;
  }
  const auto stamp = RegularFileInfo(info);
  if (!stamp || (expected && *stamp != *expected)) return false;
  FILE_DISPOSITION_INFO disposition{TRUE};
  return SetFileInformationByHandle(file.get(), FileDispositionInfo, &disposition, sizeof(disposition)) != FALSE;
#else
  const auto stamp = ReadRegularFileStamp(path);
  if (!stamp || (expected && *stamp != *expected)) return false;
  std::error_code ec;
  return std::filesystem::remove(path, ec);
#endif
}

}  // namespace skydiag::helper
