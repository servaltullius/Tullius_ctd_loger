#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <string>

namespace skydiag::dump_tool::fault_instruction {

inline constexpr int kRsp = 4;

inline std::string Hex(std::uint64_t value, bool upper = true)
{
  std::array<char, 24> buf{};
  std::snprintf(buf.data(), buf.size(), upper ? "0x%llX" : "0x%llx", static_cast<unsigned long long>(value));
  return buf.data();
}


}  // namespace skydiag::dump_tool::fault_instruction
