// Stand-in for a mod whose code waits for a lock, in the deadlock hang test.
// The test loads copies of this DLL under several file names.

#include "deadlock_mod.h"

namespace {
volatile bool g_returned = false;
}

extern "C" __declspec(dllexport) __declspec(noinline) void SkydiagFakeModRun(
  const skydiag::tests::deadlock::LockPlan* plan)
{
  if (plan->callback) {
    plan->callback(plan->inner ? plan->inner : plan);
  } else {
    skydiag::tests::deadlock::HoldOneWaitForOther(plan);
  }
  g_returned = true;  // work after the call, so that it stays on the stack
}
