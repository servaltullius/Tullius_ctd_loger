#include "DisplayChangeHistory.h"

#include <algorithm>
#include <utility>

namespace skydiag::helper::internal {

void DisplayChangeHistory::Observe(double startSec, double endSec, DisplayModes modes)
{
  if (modes.empty() || modes.size() > kMaxDisplaysPerSample || std::any_of(modes.begin(), modes.end(), [](const DisplayMode& mode) {
        return mode.width == 0 || mode.height == 0 || mode.hz <= 1;
      })) {
    return;
  }
  // Windows may list the same displays in another order.
  std::sort(modes.begin(), modes.end());

  if (lastModes.empty() || startSec - lastSampleSec > kMaxDisplaySampleGapSec) {
    sampledSinceSec = startSec;
  }
  if (!lastModes.empty() && modes != lastModes) {
    changes.push_back({ lastSampleSec, endSec, lastModes, modes });
    ++total;
    if (changes.size() > kDisplayChangesKept) {
      changes.pop_front();
    }
  }
  // The start: a display read early in a slow read can change before its end.
  lastSampleSec = startSec;
  lastModes = std::move(modes);
}

}  // namespace skydiag::helper::internal
