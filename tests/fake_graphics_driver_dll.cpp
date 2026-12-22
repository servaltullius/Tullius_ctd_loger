// Stand-in for a graphics driver and for a plugin that calls it, in the graphics
// driver hang test. The test loads copies of this DLL under both file names.

#include <Windows.h>

using DriverRun = void (*)(int frames, volatile LONG* state);

// Fills the top of the stack with this module's frames, then runs without a
// wait until the test sets *state to 2.
extern "C" __declspec(dllexport) __declspec(noinline) void SkydiagFakeDriverRun(int frames, volatile LONG* state)
{
  if (frames > 1) {
    SkydiagFakeDriverRun(frames - 1, state);
  } else {
    InterlockedExchange(state, 1);
    while (*state != 2) {
      YieldProcessor();
    }
  }
  // Work after the call keeps it a call, so every level has its own frame.
  InterlockedIncrement(state);
}

extern "C" __declspec(dllexport) __declspec(noinline) void SkydiagFakePluginDraw(
  DriverRun driver, int frames, volatile LONG* state)
{
  driver(frames, state);
  InterlockedIncrement(state);
}
