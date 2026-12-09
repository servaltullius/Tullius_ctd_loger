#pragma once

#include <cstddef>
#include <cstdint>

#include "SkyrimDiagCrashCodes.h"

namespace skydiag::crashlogger_dump_fault {

// Software-origin flag set by RtlRaiseException. In particular, a CPU
// access violation at a real faulting instruction does not have this flag.
inline constexpr std::uint32_t kSoftwareOrigin = 0x80u;

constexpr bool IsProbeCode(std::uint32_t code, std::uint32_t flags) noexcept
{
  return (flags & kSoftwareOrigin) != 0 &&
         (code == 0xC0000005u || code == kStatusCppException);
}

constexpr bool IsProbe(std::uint32_t code, std::uint32_t flags,
                       bool inRaiseException, bool hasCrashLoggerReturn) noexcept
{
  return IsProbeCode(code, flags) && inRaiseException && hasCrashLoggerReturn;
}

inline constexpr std::size_t kStackBytes = std::size_t{16} * 1024u;
inline constexpr unsigned kMaxFrames = 32;

}  // namespace skydiag::crashlogger_dump_fault
