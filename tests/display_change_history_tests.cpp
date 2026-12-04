#include <cassert>

#include "DisplayChangeHistory.h"

using skydiag::helper::internal::DisplayChangeHistory;
using skydiag::helper::internal::DisplayMode;
using skydiag::helper::internal::DisplayModes;

namespace {

constexpr DisplayMode kPrimary{ 3840, 2160, 120, true };
constexpr DisplayMode kSecondary{ 2560, 1440, 60, false };

void TestWhatCountsAsAChange()
{
  DisplayChangeHistory history;
  history.Observe(0.0, 0.0, {});
  history.Observe(1.0, 1.0, { kPrimary, kSecondary, kSecondary });
  history.Observe(2.0, 2.0, { kSecondary, kSecondary, kPrimary });       // another order
  history.Observe(3.0, 3.0, { kPrimary, { 0, 1440, 60, false } });       // failed reads
  history.Observe(3.5, 3.5, { kPrimary, { 2560, 1440, 0, false } });
  history.Observe(4.0, 4.0, { kPrimary, { 2560, 1440, 1, false } });
  assert(history.total == 0 && history.sampledSinceSec == 1.0 && history.lastSampleSec == 2.0);

  history.Observe(5.0, 5.1, { kSecondary, kPrimary });  // one of two equal displays is gone
  assert(history.total == 1 && history.changes.front().before.size() == 3 && history.changes.front().after.size() == 2);
  assert(history.changes.front().afterSec == 2.0 && history.changes.front().bySec == 5.1);

  // A rate that could not be read in between hides no change of rate.
  DisplayChangeHistory rate;
  rate.Observe(1.0, 1.0, { kSecondary });
  rate.Observe(2.0, 2.0, { { 2560, 1440, 0, false } });
  rate.Observe(3.0, 3.0, { { 2560, 1440, 144, false } });
  assert(rate.total == 1 && rate.changes.front().afterSec == 1.0 && rate.changes.front().bySec == 3.0);

  DisplayChangeHistory primarySwap;
  primarySwap.Observe(1.0, 1.0, { kPrimary, kSecondary });
  primarySwap.Observe(2.0, 2.0, { { 3840, 2160, 120, false }, { 2560, 1440, 60, true } });
  assert(primarySwap.total == 1);
}

// The GPU hangs while the displays are read: the old settings were read at its
// start, so the change can have come right after that.
void TestASlowReadDoesNotMoveAChange()
{
  DisplayChangeHistory history;
  history.Observe(1.0, 1.0, { kPrimary });
  history.Observe(2.0, 13.0, { kPrimary });
  history.Observe(14.0, 14.1, { kSecondary });
  assert(history.total == 1 && history.changes.front().afterSec == 2.0 && history.changes.front().bySec == 14.1);
}

void TestAGapStartsTheCoverageAnew()
{
  DisplayChangeHistory history;
  history.Observe(1.0, 1.0, { kPrimary });
  history.Observe(5.0, 5.0, { kPrimary });
  assert(history.sampledSinceSec == 1.0);
  history.Observe(40.0, 40.0, { kPrimary });
  assert(history.sampledSinceSec == 40.0 && history.total == 0);
}

void TestTheNewestChangesAreKept()
{
  DisplayChangeHistory history;
  for (int i = 0; i <= 40; ++i) {
    history.Observe(i, i, i % 2 == 0 ? DisplayModes{ kPrimary } : DisplayModes{ kPrimary, kSecondary });
  }
  assert(history.total == 40 && history.changes.size() == 32);
  assert(history.changes.front().afterSec == 8.0 && history.changes.back().bySec == 40.0);
}

}  // namespace

int main()
{
  TestWhatCountsAsAChange();
  TestASlowReadDoesNotMoveAChange();
  TestAGapStartsTheCoverageAnew();
  TestTheNewestChangesAreKept();
}
