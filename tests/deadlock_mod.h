#pragma once

// Shared by the deadlock hang test and its stand-in mod DLL, so the same wait
// can run in the game's own code (the test program) or in a mod's.

#include <Windows.h>

namespace skydiag::tests::deadlock {

struct LockPlan;
using RunPlan = void (*)(const LockPlan* plan);

struct LockPlan
{
  HANDLE held = nullptr;    // a mutex to take first; null for none
  HANDLE wanted = nullptr;  // the mutex to wait for after that; null to sleep
  HANDLE ready = nullptr;   // a semaphore: released once held is taken
  HANDLE go = nullptr;      // an event: wait for wanted only after it
  RunPlan callback = nullptr;  // code a mod calls to do the waiting; null to wait itself
  const LockPlan* inner = nullptr;  // the plan callback gets; null for this one
};

// Takes one mutex and waits for the other until an APC ends the wait.
inline __declspec(noinline) void HoldOneWaitForOther(const LockPlan* plan)
{
  if (plan->held) {
    WaitForSingleObject(plan->held, INFINITE);
  }
  ReleaseSemaphore(plan->ready, 1, nullptr);
  WaitForSingleObject(plan->go, INFINITE);
  if (plan->wanted) {
    WaitForSingleObjectEx(plan->wanted, INFINITE, /*bAlertable=*/TRUE);
  } else {
    SleepEx(INFINITE, /*bAlertable=*/TRUE);
  }
  if (plan->held) {
    ReleaseMutex(plan->held);
  }
}

}  // namespace skydiag::tests::deadlock
