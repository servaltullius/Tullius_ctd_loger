#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace skydiag::dump_tool::launcher {

// A viewer that dies later was already on screen, and WinUI apps can also end
// with an error code while the user closes them.
inline constexpr std::uint64_t kViewerStartupWindowMs = 30'000;

// Whether the viewer app crashed before the user could read anything in it,
// for example because the system had no memory left. Crash codes are NTSTATUS
// errors, .NET exceptions (0xE0434352) or HRESULT failures (0x8007000E), and
// now and then the Win32 code for a fail-fast exception.
constexpr bool IsViewerStartupCrash(std::uint32_t exitCode, std::uint64_t elapsedMs) noexcept
{
  constexpr std::uint32_t kKilledWithMinusOne = 0xFFFFFFFFu;  // .NET Process.Kill, Stop-Process
  constexpr std::uint32_t kClosedAsNotResponding = 0xCFFFFFFFu;
  constexpr std::uint32_t kControlCExit = 0xC000013Au;  // also a sign-out during startup
  constexpr std::uint32_t kFailFastException = 1653u;  // ERROR_FAIL_FAST_EXCEPTION
  return elapsedMs < kViewerStartupWindowMs && ((exitCode & 0x80000000u) != 0u || exitCode == kFailFastException) &&
         exitCode != kKilledWithMinusOne && exitCode != kClosedAsNotResponding && exitCode != kControlCExit;
}

// The value of --wait-analysis-pid: the analyzer the helper has already
// started for this dump. No value for anything but a positive number.
constexpr std::optional<std::uint32_t> ParseAnalysisPid(std::wstring_view text) noexcept
{
  std::uint64_t value = 0;
  for (const wchar_t ch : text) {
    if (ch < L'0' || ch > L'9') {
      return std::nullopt;
    }
    value = value * 10u + static_cast<std::uint64_t>(ch - L'0');
    if (value > 0xFFFFFFFFu) {
      return std::nullopt;
    }
  }
  if (value == 0) {
    return std::nullopt;
  }
  return static_cast<std::uint32_t>(value);
}

}  // namespace skydiag::dump_tool::launcher
