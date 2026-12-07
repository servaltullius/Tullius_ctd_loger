#pragma once

#include <Windows.h>

#include <cstdint>

namespace skydiag::plugin {

inline std::uint64_t QpcNow() noexcept
{
  LARGE_INTEGER li{};
  QueryPerformanceCounter(&li);
  return static_cast<std::uint64_t>(li.QuadPart);
}

}  // namespace skydiag::plugin
