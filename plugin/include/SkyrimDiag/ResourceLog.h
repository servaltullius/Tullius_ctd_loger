#pragma once

#include <cstdint>
#include <string_view>

#include "SkyrimDiagAscii.h"

namespace skydiag::plugin {

inline bool IsInterestingResourcePath(std::string_view path) noexcept
{
  // Only track the most CTD-relevant asset types by default.
  if (path.size() < 4u || path[path.size() - 4u] != '.') {
    return false;
  }
  const char c1 = ToLowerAscii(path[path.size() - 3u]);
  const char c2 = ToLowerAscii(path[path.size() - 2u]);
  const char c3 = ToLowerAscii(path.back());
  return (c1 == 'n' && c2 == 'i' && c3 == 'f') ||
         (c1 == 'h' && c2 == 'k' && c3 == 'x') ||
         (c1 == 't' && c2 == 'r' && c3 == 'i') ||
         (c1 == 'p' && c2 == 'e' && c3 == 'x');
}

// Best-effort: record an interesting resource path (e.g. meshes/*.nif) into shared memory.
// The input must be UTF-8.
void NoteResourceOpen(std::string_view pathUtf8) noexcept;

// Install lightweight resource hooks (best-effort).
bool InstallResourceHooks() noexcept;

// Adaptive sampling to reduce overhead on heavy loose-file bursts.
void ConfigureResourceLogThrottle(
  bool enableAdaptive,
  std::uint32_t highWatermarkPerSec,
  std::uint32_t maxSampleDivisor) noexcept;

}  // namespace skydiag::plugin
