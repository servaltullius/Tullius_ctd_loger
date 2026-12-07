#pragma once

#include <Windows.h>

#include <filesystem>
#include <vector>

namespace skydiag::helper::internal {

inline std::filesystem::path HelperExePath()
{
  std::vector<wchar_t> buf(32768, L'\0');
  const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
  if (n == 0 || n >= buf.size()) {
    return {};
  }
  return std::filesystem::path(buf.data(), buf.data() + n);
}

inline std::filesystem::path HelperExeDir()
{
  return HelperExePath().parent_path();
}

}  // namespace skydiag::helper::internal
