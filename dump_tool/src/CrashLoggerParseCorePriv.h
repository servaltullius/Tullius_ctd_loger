#pragma once

#include <string_view>

namespace skydiag::dump_tool::crashlogger_core::detail {

inline char ToLowerAsciiChar(char c) noexcept
{
  const unsigned char uc = static_cast<unsigned char>(c);
  return (uc >= 'A' && uc <= 'Z') ? static_cast<char>(uc + ('a' - 'A')) : c;
}

inline std::size_t FindCaseInsensitiveAscii(std::string_view haystack, std::string_view needle, std::size_t startPos = 0) noexcept
{
  if (startPos > haystack.size()) {
    return std::string_view::npos;
  }
  if (needle.empty()) {
    return startPos;
  }
  if (needle.size() > haystack.size() - startPos) {
    return std::string_view::npos;
  }
  const char firstLower = ToLowerAsciiChar(needle[0]);
  const std::size_t limit = haystack.size() - needle.size();
  for (std::size_t i = startPos; i <= limit; ++i) {
    if (ToLowerAsciiChar(haystack[i]) != firstLower) {
      continue;
    }
    std::size_t j = 1;
    while (j < needle.size() && ToLowerAsciiChar(haystack[i + j]) == ToLowerAsciiChar(needle[j])) {
      ++j;
    }
    if (j == needle.size()) {
      return i;
    }
  }
  return std::string_view::npos;
}

inline bool NextLineAscii(std::string_view& remaining, std::string_view& line) noexcept
{
  if (remaining.empty()) {
    return false;
  }
  const std::size_t eol = remaining.find('\n');
  if (eol == std::string_view::npos) {
    line = remaining;
    remaining = {};
  } else {
    line = remaining.substr(0, eol);
    remaining.remove_prefix(eol + 1);
  }
  if (!line.empty() && line.back() == '\r') {
    line.remove_suffix(1);
  }
  return true;
}

}  // namespace skydiag::dump_tool::crashlogger_core::detail
