#pragma once

#include <Windows.h>

#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json_fwd.hpp>

namespace skydiag::helper {

// The process's threads from one Toolhelp snapshot.
struct ProcessThreads
{
  // The thread ids walked, all of them when complete.
  std::vector<std::uint32_t> ids;
  // The walk ran to its end (ERROR_NO_MORE_FILES). False when the snapshot
  // failed (ids empty) or the walk stopped short (ids partial).
  bool complete = false;
};

ProcessThreads EnumerateProcessThreads(std::uint32_t pid);

// How long the capture may hold back the hang dump, which is written after it
// (ADR-0052).
struct WctCaptureLimits
{
  // From the first sample to the second. The first sample's wait chains are
  // read in this time.
  std::uint32_t sampleIntervalMs = 2000;
  // For reading again the chains in which the first sample found a lock. A
  // deadlock is read again however long that takes.
  std::uint32_t recheckMs = 1000;
};

// Two samples of what every thread of the process does and waits on. The state
// of a thread comes from the system's thread list, and the owner of a critical
// section a thread waits on from the section (ADR-0053). GetThreadWaitChain,
// which takes a list of every thread in the system per call, is asked only
// about threads that can wait on another lock: mainTid first (0: not known)
// with the threads its chain names, however long those take, then the others
// while the limits allow. A chain not read to its end is marked
// "chainRead": false.
bool CaptureWct(
  std::uint32_t pid,
  std::uint32_t mainTid,
  const volatile std::uint32_t* captureStateFlags,
  nlohmann::json& out,
  std::wstring* err,
  HANDLE crashEvent = nullptr,
  const WctCaptureLimits& limits = {});

// Whether a CaptureWct result has a thread whose wait chain is a cycle (a deadlock).
bool WctHasCycle(const nlohmann::json& wct);

}  // namespace skydiag::helper
