// ADR-0049: a crash dump is still written when the PC has no commit left,
// from the memory the helper set aside when it attached. A job object caps
// this process's commit; the PC's own limit is left alone.
#include <Windows.h>
#include <Psapi.h>

#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <new>
#include <string>

#include "CaptureMemoryReserve.h"
#include "CrashCapture.h"
#include "CrashEtwCapture.h"
#include "HelperRuntimeTestUtils.h"
#include "PendingCrashAnalysis.h"
#include "RetentionWorker.h"
#include "SkyrimDiagHandle.h"

using namespace skydiag::helper::internal;
using namespace skydiag::tests::runtime;

namespace {

constexpr std::size_t kMb = 1024u * 1024u;

PROCESS_MEMORY_COUNTERS_EX MemoryOfThisProcess()
{
  PROCESS_MEMORY_COUNTERS_EX counters{};
  counters.cb = sizeof(counters);
  Require(
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters)) != FALSE,
    "GetProcessMemoryInfo failed");
  return counters;
}

// Leaves this process `headroom` bytes of commit beyond what it holds now,
// until the guard ends.
class CommitCap
{
public:
  explicit CommitCap(std::size_t headroom)
  {
    static const HANDLE job = [] {
      const HANDLE created = CreateJobObjectW(nullptr, nullptr);
      Require(created && AssignProcessToJobObject(created, GetCurrentProcess()), "Put this process in a job");
      return created;
    }();
    job_ = job;
    Set(MemoryOfThisProcess().PrivateUsage + headroom);
  }
  ~CommitCap() { Set(0); }
  CommitCap(const CommitCap&) = delete;
  CommitCap& operator=(const CommitCap&) = delete;

private:
  void Set(std::size_t bytes) const
  {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK;  // the stand-in game is not capped
    if (bytes != 0) {
      limits.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
      limits.ProcessMemoryLimit = bytes;
    }
    Require(SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) != FALSE, "Set the commit cap");
  }
  HANDLE job_ = nullptr;
};

void TestReserveTakesCommitNotRam()
{
  CaptureMemoryReserve reserve;
  const auto before = MemoryOfThisProcess();
  Require(reserve.Hold() && reserve.Hold() && reserve.Held(), "Holding twice keeps one block");
  const auto held = MemoryOfThisProcess();
  Require(held.PrivateUsage - before.PrivateUsage >= CaptureMemoryReserve::kBytes &&
      held.PrivateUsage - before.PrivateUsage < CaptureMemoryReserve::kBytes + 8u * kMb,
    "The reserve is one block of commit");
  Require(held.WorkingSetSize < before.WorkingSetSize + 8u * kMb, "It takes no RAM");

  reserve.Release(1000u);
  Require(!reserve.Held() && MemoryOfThisProcess().PrivateUsage < before.PrivateUsage + 8u * kMb, "A capture gets it all back");
  reserve.Retake(1000u + CaptureMemoryReserve::kRetakeDelayMs - 1u);
  Require(!reserve.Held(), "The capture and its analyzer keep it for a while");
  {
    const CommitCap cap(4u * kMb);
    reserve.Retake(1000u + CaptureMemoryReserve::kRetakeDelayMs);
    Require(!reserve.Held(), "Nothing to take on a full PC");
  }
  reserve.Retake(1000u + CaptureMemoryReserve::kRetakeDelayMs + 1u);
  Require(!reserve.Held(), "A full PC is not asked again at once");
  reserve.Retake(1000u + 2u * CaptureMemoryReserve::kRetakeDelayMs);
  Require(reserve.Held(), "It is taken again for the next capture");
}

// The dump's path, or empty when the capture failed.
std::wstring CrashDumpWithoutCommitLeft(const std::filesystem::path& outBase)
{
  auto shared = MakeSharedLayout();
  shared->header.crash_seq = 2;
  const ParkedGame game;
  const RemoteParkedThread faulting{game.ids.faultA};
  const CONTEXT context = faulting.Context();
  auto& crash = shared->header.crash;
  crash.exception_code = 0xC0000005u;
  crash.faulting_tid = faulting.tid();
  crash.exception_addr = context.Rip;
  crash.exception_record.ExceptionCode = 0xC0000005u;
  crash.exception_record.ExceptionAddress = reinterpret_cast<PVOID>(context.Rip);
  crash.context = context;
  auto proc = game.Attach(shared.get());
  proc.crashEvent = CreateEventW(nullptr, TRUE, TRUE, nullptr);
  Require(proc.crashEvent != nullptr, "CreateEventW failed");
  auto cfg = MakeTestConfig();
  cfg.autoOpenViewerOnCrash = false;
  cfg.autoAnalyzeDump = false;

  CrashCaptureState state{};
  PendingCrashEtwCapture etw{};
  PendingCrashAnalysis analysis{};
  std::wstring dumpPath;
  std::wstring hangViewerPath;
  std::wstring crashViewerPath;
  try {
    const CommitCap cap(1u * kMb);
    HandleCrashEventTick(cfg, proc, outBase, 0, &state, &etw, &analysis, &dumpPath, &hangViewerPath, &crashViewerPath);
  } catch (const std::bad_alloc&) {
    dumpPath.clear();
  }
  ShutdownRetentionWorker();
  CloseHandle(proc.crashEvent);
  proc.crashEvent = nullptr;
  CloseAttachedProcess(&proc);
  return dumpPath;
}

void TestCrashDumpFromTheReserve()
{
  const auto dir = MakeTempDir(L"skydiag_low_memory");
  // Without the reserve the cap is really in the way of a dump.
  Require(CrashDumpWithoutCommitLeft(dir).empty(), "No memory and no reserve: no dump");
  Require(CaptureMemory().Hold(), "Set the memory aside as the helper does when it attaches");
  const auto dump = CrashDumpWithoutCommitLeft(dir);
  Require(!dump.empty() && std::filesystem::file_size(dump) > 0u, "The reserve is enough for the dump");
  Require(!CaptureMemory().Held(), "The capture used the reserve");
  std::filesystem::remove_all(dir);
}

}  // namespace

int wmain(int argc, wchar_t** argv)
{
  try {
    if (const auto result = TryRunParkedGame(argc, argv)) {
      return *result;
    }
    TestReserveTakesCommitNotRam();
    TestCrashDumpFromTheReserve();
    return 0;
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "%s\n", ex.what());
    return 1;
  }
}
