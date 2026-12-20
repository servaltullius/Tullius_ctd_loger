#pragma once

#include "SkyrimDiagHandle.h"

#include <cstdint>
#include <optional>

namespace skydiag {

// Observation only. CPU time may stay flat in a legitimate wait, and a
// spinning thread consumes CPU without advancing the game.
inline std::optional<std::uint64_t> ThreadCpu100ns(std::uint32_t pid, std::uint32_t tid) noexcept
{
  if (!pid || !tid) return std::nullopt;
  UniqueHandle handle(OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid));
  if (!handle || GetProcessIdOfThread(handle.get()) != pid) return std::nullopt;
  FILETIME creation{}, exit{}, kernel{}, user{};
  if (!GetThreadTimes(handle.get(), &creation, &exit, &kernel, &user)) return std::nullopt;
  const auto ticks = [](FILETIME value) -> std::uint64_t {
    return (static_cast<std::uint64_t>(value.dwHighDateTime) << 32) | value.dwLowDateTime;
  };
  return ticks(kernel) + ticks(user);
}

}  // namespace skydiag
