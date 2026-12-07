#pragma once

#include <cstdint>

#include "SkyrimDiagSecondFault.h"

namespace skydiag::helper {

struct RetentionLimits {
  // 0 = unlimited (no cleanup).
  std::uint32_t maxCrashDumps = 20;
  // Of the crash dumps, those written for an error while the game was being
  // closed (ADR-0022; IsForcedCloseCrashManifest). They are no CTDs and one
  // can come with every quit, so they have a small limit of their own
  // instead of the places of real crashes: 18 of them in one night left no
  // dump of that day's nine crashes (2026-11-10). maxCrashDumps counts the
  // other crash dumps.
  std::uint32_t maxForcedCloseCrashDumps = 3;
  std::uint32_t maxHangDumps = 20;
  std::uint32_t maxManualDumps = 20;
  std::uint32_t maxSecondFaultDumps = second_fault::kDefaultMaxDumps;
  std::uint32_t maxEtwTraces = 5;
  // All managed dumps together, in GiB.
  std::uint32_t maxTotalDumpGB = 5;
};

}  // namespace skydiag::helper
