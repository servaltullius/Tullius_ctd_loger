#pragma once

#include <Windows.h>

#include <cstdint>
#include <cwchar>
#include <optional>
#include <string>
#include <string_view>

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
