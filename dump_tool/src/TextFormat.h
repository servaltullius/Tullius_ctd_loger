#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <string>
#include <string_view>
#include <vector>

namespace skydiag::dump_tool::internal {

inline std::wstring JoinList(const std::vector<std::wstring>& items, std::size_t maxN, std::wstring_view sep)
{
  if (items.empty() || maxN == 0) {
    return {};
  }
  const std::size_t n = std::min<std::size_t>(items.size(), maxN);
  std::wstring out;
  for (std::size_t i = 0; i < n; i++) {
    if (i > 0) {
      out += sep;
    }
    out += items[i];
  }
  if (items.size() > n) {
    out += sep;
    out += L"...";
  }
  return out;
}

// Preserve the legacy separator placement when the list starts with an empty item.
inline std::wstring JoinCommaSeparated(const std::vector<std::wstring>& names)
{
  std::wstring out;
  for (const auto& name : names) {
    if (!out.empty()) {
      out += L", ";
    }
    out += name;
  }
  return out;
}

inline std::wstring NameWithFile(std::wstring_view name, std::wstring_view file)
{
  if (name.empty()) {
    return std::wstring(file);
  }
  std::wstring result(name);
  result += L" (";
  result += file;
  result += L")";
  return result;
}

inline std::string HexUpper(std::uint64_t value)
{
  char text[32]{};
  std::snprintf(text, sizeof(text), "0x%llX", static_cast<unsigned long long>(value));
  return text;
}

inline std::string HexLower(std::uint64_t value)
{
  char text[32]{};
  std::snprintf(text, sizeof(text), "0x%llx", static_cast<unsigned long long>(value));
  return text;
}

inline std::wstring WideHexUpper(std::uint64_t value)
{
  wchar_t text[32]{};
  std::swprintf(text, sizeof(text) / sizeof(text[0]), L"0x%llX", static_cast<unsigned long long>(value));
  return text;
}

inline std::wstring WideHexLower(std::uint64_t value)
{
  wchar_t text[32]{};
  std::swprintf(text, sizeof(text) / sizeof(text[0]), L"0x%llx", static_cast<unsigned long long>(value));
  return text;
}

}  // namespace skydiag::dump_tool::internal
