#pragma once

#include <Windows.h>

#include <DbgHelp.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "SkyrimDiagHandle.h"
#include "SkyrimDiagLongPath.h"

namespace skydiag::helper::internal {

struct CrashDumpAttemptTiming {
  SYSTEMTIME startedAt{};
  std::uint64_t afterEventMs = 0;
  std::uint64_t durationMs = 0;
};

enum class CrashDumpSignalState {
  kNotAvailable,
  kNotSet,
  kSet,
};

enum class CrashDumpProcessState {
  kUnknown,
  kRunningMemoryReadable,
  kRunningMemoryNotReadable,
  kRunningMemoryNotChecked,
  kExited,
};

struct CrashDumpFailureState {
  CrashDumpSignalState signal = CrashDumpSignalState::kNotAvailable;
  CrashDumpProcessState process = CrashDumpProcessState::kUnknown;
  std::optional<std::uint32_t> processCode;
  std::optional<std::uint32_t> threadCount;
};

struct CrashDumpProcessExit {
  std::optional<bool> exited;
  std::optional<std::uint32_t> exitCode;
  std::optional<DWORD> error;
};

struct CrashDumpThreads {
  std::uint32_t count = 0;
  bool hasCrashThread = false;
  std::uint32_t checkedThreadId = 0;
};

struct CrashDumpCompleteness {
  int attempt = 0;
  CrashDumpProcessExit process;
  std::optional<CrashDumpThreads> threads;
};

void CheckWrittenCrashDump(
  const std::filesystem::path& outBase,
  const std::wstring& dumpPath,
  std::uint32_t faultingTid,
  CrashDumpCompleteness& completeness) noexcept;

inline CrashDumpProcessExit ObserveProcessExitAfterDump(HANDLE process) noexcept
{
  const DWORD wait = WaitForSingleObject(process, 0);
  if (wait == WAIT_TIMEOUT) {
    return {false, std::nullopt, std::nullopt};
  }
  if (wait != WAIT_OBJECT_0) {
    return {std::nullopt, std::nullopt, GetLastError()};
  }
  DWORD exitCode = 0;
  if (GetExitCodeProcess(process, &exitCode)) {
    return {true, exitCode, std::nullopt};
  }
  return {true, std::nullopt, GetLastError()};
}

inline std::optional<CrashDumpThreads> CheckCrashDumpThreads(
  const std::filesystem::path& path, std::uint32_t faultingTid, std::wstring& error)
{
  error.clear();
  const auto fail = [&error](std::wstring_view reason, DWORD code) {
    error = std::wstring(reason) + L" (error " + std::to_wstring(code) + L")";
    return std::nullopt;
  };
  const auto ioPath = skydiag::PathForIo(path);
  const skydiag::UniqueHandle file(
    CreateFileW(ioPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (file.get() == INVALID_HANDLE_VALUE) {
    return fail(L"CreateFileW failed", GetLastError());
  }
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(file.get(), &size)) {
    return fail(L"GetFileSizeEx failed", GetLastError());
  }
  const auto readAt = [&file, &fail](std::uint64_t offset, void* buffer, DWORD bytes, std::wstring_view part) {
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(file.get(), position, nullptr, FILE_BEGIN)) {
      const DWORD code = GetLastError();
      fail(L"SetFilePointerEx failed for " + std::wstring(part), code);
      return false;
    }
    DWORD read = 0;
    if (!ReadFile(file.get(), buffer, bytes, &read, nullptr)) {
      const DWORD code = GetLastError();
      fail(L"ReadFile failed for " + std::wstring(part), code);
      return false;
    }
    if (read != bytes) {
      fail(L"ReadFile returned short data for " + std::wstring(part), ERROR_HANDLE_EOF);
      return false;
    }
    return true;
  };

  const auto dumpSize = static_cast<std::uint64_t>(size.QuadPart);
  MINIDUMP_HEADER header{};
  if (!readAt(0, &header, sizeof(header), L"the minidump header")) {
    return std::nullopt;
  }
  if (header.Signature != MINIDUMP_SIGNATURE || (header.Version & 0xffffu) != MINIDUMP_VERSION ||
      header.StreamDirectoryRva < sizeof(header)) {
    return fail(L"the minidump header is invalid", ERROR_BAD_FORMAT);
  }
  const auto directoryStart = static_cast<std::uint64_t>(header.StreamDirectoryRva);
  const auto directoryBytes = static_cast<std::uint64_t>(header.NumberOfStreams) * sizeof(MINIDUMP_DIRECTORY);
  if (directoryStart > dumpSize || directoryBytes > dumpSize - directoryStart) {
    return fail(L"the minidump stream directory is truncated", ERROR_HANDLE_EOF);
  }
  const auto directoryEnd = directoryStart + directoryBytes;

  MINIDUMP_DIRECTORY directory{};
  for (ULONG32 i = 0; i < header.NumberOfStreams; ++i) {
    const auto offset = directoryStart + i * sizeof(directory);
    if (!readAt(offset, &directory, sizeof(directory), L"the minidump stream directory")) {
      return std::nullopt;
    }
    if (directory.StreamType == ThreadListStream) {
      break;
    }
  }
  if (directory.StreamType != ThreadListStream) {
    return fail(L"ThreadListStream is missing", ERROR_NOT_FOUND);
  }
  constexpr auto entriesOffset = offsetof(MINIDUMP_THREAD_LIST, Threads);
  const auto rva = static_cast<std::uint64_t>(directory.Location.Rva);
  const auto streamSize = directory.Location.DataSize;
  if (streamSize < entriesOffset) {
    return fail(L"ThreadListStream is invalid", ERROR_BAD_FORMAT);
  }
  if (rva > dumpSize || streamSize > dumpSize - rva) {
    return fail(L"ThreadListStream is truncated", ERROR_HANDLE_EOF);
  }
  if (rva < sizeof(header)) {
    return fail(L"ThreadListStream overlaps the minidump header", ERROR_BAD_FORMAT);
  }
  if (rva < directoryEnd && directoryStart < rva + streamSize) {
    return fail(L"ThreadListStream overlaps the stream directory", ERROR_BAD_FORMAT);
  }
  ULONG32 threadCount = 0;
  if (!readAt(rva, &threadCount, sizeof(threadCount), L"the ThreadListStream count")) {
    return std::nullopt;
  }
  if (threadCount > (streamSize - entriesOffset) / sizeof(MINIDUMP_THREAD)) {
    return fail(L"ThreadListStream entries are truncated", ERROR_HANDLE_EOF);
  }
  std::array<MINIDUMP_THREAD, 64> threads{};
  for (ULONG32 i = 0; i < threadCount;) {
    const auto count = std::min<ULONG32>(threadCount - i, static_cast<ULONG32>(threads.size()));
    const auto offset = rva + entriesOffset + i * sizeof(MINIDUMP_THREAD);
    if (!readAt(offset, threads.data(), static_cast<DWORD>(count * sizeof(MINIDUMP_THREAD)),
          L"the ThreadListStream entries")) {
      return std::nullopt;
    }
    if (std::any_of(threads.begin(), threads.begin() + count,
          [faultingTid](const MINIDUMP_THREAD& thread) { return thread.ThreadId == faultingTid; })) {
      return CrashDumpThreads{threadCount, true, faultingTid};
    }
    i += count;
  }
  return CrashDumpThreads{threadCount, false, faultingTid};
}

inline std::wstring FormatCrashLogTime(const SYSTEMTIME& time)
{
  wchar_t formatted[13]{};
  std::swprintf(formatted, 13, L"%02u:%02u:%02u.%03u",
    static_cast<unsigned>(time.wHour), static_cast<unsigned>(time.wMinute),
    static_cast<unsigned>(time.wSecond), static_cast<unsigned>(time.wMilliseconds));
  return formatted;
}

inline std::wstring FormatCrashEventReceived(const SYSTEMTIME& receivedAt)
{
  return L" Received at " + FormatCrashLogTime(receivedAt) + L".";
}

inline std::wstring FormatMsAfterCrashEvent(std::uint64_t elapsedMs)
{
  return std::to_wstring(elapsedMs) + L" ms after the crash event";
}

inline std::wstring FormatCrashDumpAttemptStarted(int attempt, const CrashDumpAttemptTiming& timing)
{
  return L"Crash dump attempt " + std::to_wstring(attempt) + L" started at " + FormatCrashLogTime(timing.startedAt) +
    L" (" + FormatMsAfterCrashEvent(timing.afterEventMs) + L").";
}

inline std::wstring FormatCrashDumpAttemptWritten(int attempt, const CrashDumpAttemptTiming& timing)
{
  return L"Crash dump attempt " + std::to_wstring(attempt) + L" written in " + std::to_wstring(timing.durationMs) +
    L" ms (started " + FormatCrashLogTime(timing.startedAt) + L", " + FormatMsAfterCrashEvent(timing.afterEventMs) +
    L").";
}

inline std::wstring FormatCrashDumpAttemptFailure(
  int attempt, std::wstring_view error, const CrashDumpAttemptTiming& timing)
{
  return L"Crash dump attempt " + std::to_wstring(attempt) + L" failed: " + std::wstring(error) +
    L" (started " + FormatCrashLogTime(timing.startedAt) + L", " + FormatMsAfterCrashEvent(timing.afterEventMs) +
    L", took " + std::to_wstring(timing.durationMs) + L" ms).";
}

inline std::wstring FormatCrashDumpFailure(std::wstring_view error, std::uint64_t afterEventMs)
{
  return L"Crash dump failed: " + std::wstring(error) + L" (" + FormatMsAfterCrashEvent(afterEventMs) + L").";
}

inline std::wstring FormatCrashDumpFailureState(int attempt, const CrashDumpFailureState& state)
{
  const wchar_t* signal = L"not available";
  switch (state.signal) {
  case CrashDumpSignalState::kNotAvailable: break;
  case CrashDumpSignalState::kNotSet: signal = L"not set"; break;
  case CrashDumpSignalState::kSet: signal = L"set"; break;
  }

  const std::wstring code = state.processCode ? std::to_wstring(*state.processCode) : L"unknown";
  std::wstring process = L"unknown";
  switch (state.process) {
  case CrashDumpProcessState::kUnknown: break;
  case CrashDumpProcessState::kRunningMemoryReadable:
    process = L"running, memory readable";
    break;
  case CrashDumpProcessState::kRunningMemoryNotReadable:
    process = L"running, memory not readable (error " + code + L")";
    break;
  case CrashDumpProcessState::kRunningMemoryNotChecked:
    process = L"running, memory not checked";
    break;
  case CrashDumpProcessState::kExited:
    process = L"exited (exit code " + code + L")";
    break;
  }

  const std::wstring threads = state.threadCount ? std::to_wstring(*state.threadCount) : L"unknown";
  return L"State after crash dump attempt " + std::to_wstring(attempt) + L": unhandled-exception signal " +
    signal + L"; game process " + process + L"; threads=" + threads + L".";
}

}  // namespace skydiag::helper::internal
