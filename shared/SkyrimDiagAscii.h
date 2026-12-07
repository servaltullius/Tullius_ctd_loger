#pragma once

namespace skydiag {

constexpr char ToLowerAscii(char c) noexcept
{
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

}  // namespace skydiag
