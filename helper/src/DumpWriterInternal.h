#pragma once

#include <optional>

#include "SkyrimDiagHelper/DumpWriter.h"

namespace skydiag::helper::internal {

// Where MiniDumpWriteDump was when it failed. CI runs intermittently fail with
// 0x800706F8 (ERROR_INVALID_USER_BUFFER) on self-dump tests and never
// locally, so the failure message carries the last callback the writer made,
// any memory reads it reported as failed and, when I/O tracing is on, the
// file write that failed.
struct DumpProgress
{
  ULONG lastCallbackType = 0;
  ULONG64 lastCallbackSubject = 0;  // thread id or module base, when the callback has one
  ULONG readFailureCount = 0;
  ULONG64 firstFailedReadOffset = 0;
  ULONG firstFailedReadBytes = 0;
  HRESULT firstFailedReadStatus = S_OK;

  bool ioTraced = false;
  ULONG ioWriteCount = 0;
  ULONG64 ioBytesWritten = 0;
  ULONG64 failedWriteOffset = 0;
  ULONG failedWriteBytes = 0;
  HRESULT failedWriteStatus = S_OK;     // the single WriteFile dbghelp would have made
  HRESULT chunkedRetryStatus = S_OK;    // the same bytes written again in 1 MiB pieces

  void Reset() noexcept { *this = DumpProgress{}; }
};

struct DumpWriteFailure
{
  DWORD error = ERROR_SUCCESS;
  DumpProgress progress{};
};

std::wstring FormatDumpRetryFailure(const std::optional<DumpWriteFailure>& firstFailure);

// Returns the executable base found before writing, even if the write fails.
bool WriteDumpWithStreams(
  HANDLE process,
  std::uint32_t pid,
  const std::wstring& dumpPath,
  const skydiag::SharedLayout* shmSnapshot,
  std::size_t shmSnapshotBytes,
  const std::string& wctJsonUtf8,
  const std::string& pluginScanJson,
  bool isCrash,
  const DumpProfile& dumpProfile,
  bool isProcessSnapshot,
  std::wstring* err,
  DumpObjectMemoryStats* objectMemory,
  SecondFaultDumpInput* secondFault,
  std::uint64_t* gameImageBase,
  DWORD* writeError = nullptr);

}  // namespace skydiag::helper::internal
