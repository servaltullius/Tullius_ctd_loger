// Stand-in for CrashLogger.dll in plugin crash handler runtime tests. The real
// CrashLogger probes memory while writing its report and catches the access
// violations that causes; this probe does the same from inside a module whose
// file name is CrashLogger.dll.

#include <Windows.h>

namespace {

int ReadThroughBadPointer(volatile int* pointer)
{
  __try {
    return *pointer;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return -1;
  }
}

}  // namespace

extern "C" __declspec(dllexport) int SkydiagFakeCrashLoggerProbe()
{
  return ReadThroughBadPointer(reinterpret_cast<volatile int*>(static_cast<ULONG_PTR>(0x10)));
}

extern "C" __declspec(dllexport) __declspec(noinline) void SkydiagFakeCrashLoggerRaise(DWORD code)
{
  __try {
    RaiseException(code, 0, 0, nullptr);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

extern "C" __declspec(dllexport) __declspec(noinline) void SkydiagFakeCrashLoggerRaiseCppWithImage(ULONG_PTR image)
{
  const ULONG_PTR parameters[] = { 0, 0, 0, image };
  __try {
    RaiseException(0xE06D7363u, 0, ARRAYSIZE(parameters), parameters);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

extern "C" __declspec(dllexport) __declspec(noinline) DWORD SkydiagFakeCrashLoggerRaiseUncaught(DWORD code)
{
  RaiseException(code, 0, 0, nullptr);
  return code;
}

extern "C" __declspec(dllexport) __declspec(noinline) int SkydiagFakeCrashLoggerHardwareFault()
{
  return *reinterpret_cast<const volatile int*>(static_cast<ULONG_PTR>(0x10));
}

namespace {

DWORD WINAPI RunOnOwnThreadProc(LPVOID parameter)
{
  // Not a tail call: this module's return address stays in the thread's
  // outermost frames while `body` runs, as on Crash Logger's own threads.
  volatile DWORD done = 0;
  reinterpret_cast<void (*)()>(parameter)();
  done = 1;
  return done;
}

}  // namespace

// ADR-0045: runs `body` on a thread this module starts, like Crash Logger's
// freeze dump thread or its workers, and waits for it.
extern "C" __declspec(dllexport) __declspec(noinline) BOOL SkydiagFakeCrashLoggerRunOnOwnThread(void (*body)())
{
  const HANDLE thread = CreateThread(nullptr, 0, RunOnOwnThreadProc, reinterpret_cast<LPVOID>(body), 0, nullptr);
  if (!thread) {
    return FALSE;
  }
  WaitForSingleObject(thread, INFINITE);
  CloseHandle(thread);
  return TRUE;
}

// CrashLogger also calls game code while writing its report (a form's name,
// for example), and that code can fault outside CrashLogger's image. The call
// is not a tail call, so this module's return address stays on the stack
// while `callee` runs, as CrashLogger's frames do.
extern "C" __declspec(dllexport) __declspec(noinline) int SkydiagFakeCrashLoggerCallGameCode(int (*callee)())
{
  volatile int result = callee();
  return result + 1;
}
