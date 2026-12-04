#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace skydiag::helper::internal {

inline constexpr std::size_t kDisplayChangesKept = 32;
inline constexpr std::size_t kMaxDisplaysPerSample = 64;
// The helper looks once a second. Over a longer gap (reads that failed, or one
// that blocked while the GPU hung) a change could have come and gone.
inline constexpr double kMaxDisplaySampleGapSec = 5.0;

// Nothing that names a device: a virtual display can carry the name of the
// device that connected to it.
struct DisplayMode
{
  std::uint32_t width;
  std::uint32_t height;
  std::uint32_t hz;
  bool primary;

  friend auto operator<=>(const DisplayMode&, const DisplayMode&) = default;
};

using DisplayModes = std::vector<DisplayMode>;

// The change came after `afterSec`, when the old settings may still have been
// read, and by `bySec`, when the new ones had been.
struct DisplayChange
{
  double afterSec;
  double bySec;
  DisplayModes before;
  DisplayModes after;
};

struct DisplayChangeHistory
{
  // One read of all displays, from `startSec` to `endSec` (a read can block).
  // A read without displays, or with a size or rate missing (0, or the rate 1
  // that means "default"), is a failed one and left out.
  void Observe(double startSec, double endSec, DisplayModes modes);

  // The samples up to lastSampleSec have no gap since sampledSinceSec.
  double sampledSinceSec = 0.0;
  double lastSampleSec = 0.0;
  std::uint64_t total = 0;
  std::deque<DisplayChange> changes;
  DisplayModes lastModes;
};

}  // namespace skydiag::helper::internal
