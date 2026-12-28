// Stand-in for a graphics driver and for a plugin that calls it, in the graphics
// driver hang test, and for the plugins of the console command crash test. The
// tests load copies of this DLL under the file names they need.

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

namespace {

const volatile LONG* volatile g_object = nullptr;
int (*g_seeFailure)(EXCEPTION_POINTERS*) = nullptr;

// The call makes it a function with unwind data, as most are: without any, a call
// stack that has it below an exception handler ends there.
__declspec(noinline) LONG ReadObject(int field)
{
  const auto now = static_cast<LONG>(GetTickCount());
  return g_object[field] + now;
}

}  // namespace

// The function of a console command that this plugin adds; its object is gone.
extern "C" __declspec(dllexport) __declspec(noinline) void SkydiagFakePluginCommand(int field, volatile LONG* state)
{
  InterlockedAdd(state, ReadObject(field));
}

// An exception handler of this plugin that fails while it handles a bad memory
// access. seeFailure is the exception filter for that second exception.
extern "C" __declspec(dllexport) void SkydiagFakePluginSetFailure(int (*seeFailure)(EXCEPTION_POINTERS*))
{
  g_seeFailure = seeFailure;
}

extern "C" __declspec(dllexport) LONG CALLBACK SkydiagFakePluginHandler(EXCEPTION_POINTERS* pointers)
{
  if (g_seeFailure != nullptr && pointers->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
    __try {
      RaiseException(0xE0505050u, 0, 0, nullptr);
    } __except (g_seeFailure(GetExceptionInformation())) {
    }
  }
  return EXCEPTION_CONTINUE_SEARCH;
}
