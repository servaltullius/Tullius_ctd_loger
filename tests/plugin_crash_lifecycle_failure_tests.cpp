#include <Windows.h>
#include <Psapi.h>

#include <array>
#include <cstdio>

#include "SkyrimDiagProtocol.h"

namespace {

HMODULE unreadableModule = nullptr;
unsigned failedQueries = 0;
unsigned removalsToFail = 0;
unsigned removalCount = 0;
std::array<PVOID, 5> removals{};

BOOL WINAPI QueryTestModuleInformation(HANDLE process, HMODULE module, LPMODULEINFO info, DWORD size)
{
  if (module == unreadableModule) {
    ++failedQueries;
    SetLastError(ERROR_PARTIAL_COPY);
    return FALSE;
  }
  return GetModuleInformation(process, module, info, size);
}

ULONG WINAPI RemoveTestHandler(PVOID handle)
{
  if (removalCount < removals.size()) {
    removals[removalCount] = handle;
  }
  ++removalCount;
  if (removalsToFail) {
    --removalsToFail;
    return 0;
  }
  return RemoveVectoredExceptionHandler(handle);
}

}  // namespace

// Compile the production lifecycle into this isolated test process with two
// fallible Windows calls under test control. Successful calls reach Windows.
#undef GetModuleInformation
#define GetModuleInformation QueryTestModuleInformation
#define RemoveVectoredExceptionHandler RemoveTestHandler
#include "../plugin/src/CrashHandler.cpp"
#undef RemoveVectoredExceptionHandler
#undef GetModuleInformation

namespace skydiag::plugin {
// The lifecycle fixture has no game window or close-request hooks.
void RecordCloseRequestAtCrash() noexcept {}
}

int main(int argc, char** argv)
{
  using namespace skydiag::plugin;
  if (argc != 2 || !(unreadableModule = LoadLibraryA(argv[1]))) {
    std::fputs("Could not load the Crash Logger fixture\n", stderr);
    return 1;
  }
  if (!InitSharedMemory() || !InstallCrashHandler(1)) {
    return 2;
  }
  const auto name = MakeKernelName(skydiag::protocol::kKernelObjectSuffix_UnhandledHold);
  const HANDLE hold = OpenEventW(SYNCHRONIZE, FALSE, name.c_str());
  NoteCrashLoggerModuleRangesFinal();
  if (!MoveReclaimTopLevelFilterToEnd() || !failedQueries || WaitForSingleObject(hold, 0) != WAIT_TIMEOUT) {
    std::fputs("A resident module with an unreadable range must leave the hold off\n", stderr);
    return 3;
  }
  unreadableModule = nullptr;
  NoteCrashLoggerModuleRangesFinal();
  if (!MoveReclaimTopLevelFilterToEnd() || WaitForSingleObject(hold, 0) != WAIT_OBJECT_0) {
    std::fputs("A successful lifecycle retry must publish readiness\n", stderr);
    return 4;
  }

  removalCount = 0;
  removalsToFail = 3;  // retiring the old VEH, rolling back the new VEH, and retrying that rollback
  if (MoveReclaimTopLevelFilterToEnd() || removalCount != 2 || removals[0] == removals[1] ||
      WaitForSingleObject(hold, 0) != WAIT_TIMEOUT) {
    return 5;
  }
  if (MoveReclaimTopLevelFilterToEnd() || removalCount != 3 || removals[2] != removals[1] ||
      WaitForSingleObject(hold, 0) != WAIT_TIMEOUT) {
    return 6;
  }
  if (!MoveReclaimTopLevelFilterToEnd() || removalCount != 5 || removals[3] != removals[1] ||
      removals[4] != removals[0] || WaitForSingleObject(hold, 0) != WAIT_OBJECT_0) {
    std::fputs("The retry must remove the saved duplicate and then retire the original registration\n", stderr);
    return 7;
  }
  ShutdownSharedMemory();
  CloseHandle(hold);
  return 0;
}
