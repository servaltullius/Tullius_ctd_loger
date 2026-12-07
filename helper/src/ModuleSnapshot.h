#pragma once

#include <Windows.h>
#include <TlHelp32.h>

#include <cstdint>

namespace skydiag::helper::internal {

// CreateToolhelp32Snapshot fails with ERROR_BAD_LENGTH while the target is
// loading or unloading modules (review L6), e.g. when the helper attaches
// while SKSE plugins load; retry briefly instead of reporting no modules.
inline HANDLE SnapModulesWithRetry(std::uint32_t pid) noexcept
{
  for (int attempt = 0;; ++attempt) {
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap != INVALID_HANDLE_VALUE || GetLastError() != ERROR_BAD_LENGTH || attempt >= 4) {
      return snap;
    }
    Sleep(20);
  }
}

}  // namespace skydiag::helper::internal
