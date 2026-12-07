#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

#include "SkyrimDiagLongPath.h"

namespace skydiag::helper {

inline void RotateLogFileIfNeeded(const std::filesystem::path& path, std::uint64_t maxBytes, std::uint32_t maxFiles)
{
  if (maxBytes == 0 || maxFiles == 0) {
    return;
  }

  // Reserve space for ".rotating" / ".<n>" suffixes so extended-length paths
  // stay consistent across exists, size, remove and rename.
  const auto ioPath = PathForIo(path, 16);
  std::error_code ec;
  if (!ExistsForIo(ioPath, ec) || ec) {
    return;
  }

  const auto sz = FileSizeForIo(ioPath, ec);
  if (ec || sz <= maxBytes) {
    return;
  }

  // Take the current log out of the way first. That is the step that fails
  // while another program holds the log open, and failing after the archives
  // had moved lost one generation of them at every log line.
  auto pending = ioPath;
  pending += ".rotating";
  std::filesystem::remove(pending, ec);
  std::filesystem::rename(ioPath, pending, ec);
  if (ec) {
    return;  // the log goes on growing; the next line tries again
  }

  // Delete oldest archive.
  {
    auto oldest = ioPath;
    oldest += "." + std::to_string(maxFiles);
    std::filesystem::remove(oldest, ec);
  }

  // Shift: .(n-1) -> .n
  for (std::uint32_t i = maxFiles; i > 1; i--) {
    auto src = ioPath;
    src += "." + std::to_string(i - 1);
    auto dst = ioPath;
    dst += "." + std::to_string(i);
    if (ExistsForIo(src, ec) && !ec) {
      std::filesystem::remove(dst, ec);
      std::filesystem::rename(src, dst, ec);
    }
  }

  // Current -> .1
  auto dst = ioPath;
  dst += ".1";
  std::filesystem::remove(dst, ec);
  std::filesystem::rename(pending, dst, ec);
}

}  // namespace skydiag::helper
