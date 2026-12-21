#pragma once

#include <Windows.h>

#include <filesystem>
#include <string>
#include <string_view>

#include "SkyrimDiagHandle.h"
#include "SkyrimDiagLongPath.h"
#include "SkyrimDiagUtf.h"

namespace skydiag::dump_tool {

// The helper can exit while a tool it started still runs. Its log may already
// have rotated into the next session. Append only through the very handle
// whose tail contains this launch token, never open a new log or use a
// supplied path.
inline void AppendToMatchingRun(
  const std::filesystem::path& file, const std::string& marker, const std::string& line)
{
  skydiag::UniqueHandle log(CreateFileW(
    skydiag::PathForIo(file).c_str(), GENERIC_READ | FILE_APPEND_DATA,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  LARGE_INTEGER length{};
  if (log.get() == INVALID_HANDLE_VALUE || !GetFileSizeEx(log.get(), &length) || length.QuadPart <= 0) {
    return;
  }
  constexpr LONGLONG kTailLimit = 2LL * 1024 * 1024;
  const auto count = static_cast<DWORD>(length.QuadPart < kTailLimit ? length.QuadPart : kTailLimit);
  LARGE_INTEGER offset{};
  offset.QuadPart = length.QuadPart - count;
  std::string tail(count, '\0');
  DWORD read{};
  if (!SetFilePointerEx(log.get(), offset, nullptr, FILE_BEGIN) ||
      !ReadFile(log.get(), tail.data(), count, &read, nullptr) || read != count ||
      tail.find(marker) == std::string::npos) {
    return;
  }
  DWORD written{};
  WriteFile(log.get(), line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
}

// Adds "<what> (dump=<name>, <fields>, run=<token>)." to the log of the helper
// run that started this tool with --helper-run <token>, and to the copy the
// helper keeps beside the dump. It can throw (no memory left); a caller must
// not let that change its own result.
inline void AppendToHelperRun(
  const std::filesystem::path& dir,
  const std::filesystem::path& dump,
  std::wstring_view token,
  const std::string& what,
  const std::string& fields)
{
  if (token.empty()) {
    return;
  }
  const auto marker = ", run=" + skydiag::utf::WideToUtf8(token) + ").";
  const auto line = what + " (dump=" + skydiag::utf::WideToUtf8(dump.filename().wstring()) + ", " + fields +
    marker + "\r\n";
  AppendToMatchingRun(dir / L"SkyrimDiagHelper.log", marker, line);
  AppendToMatchingRun(dir / (dump.stem().wstring() + L"_HelperLog.txt"), marker, line);
}

}  // namespace skydiag::dump_tool
