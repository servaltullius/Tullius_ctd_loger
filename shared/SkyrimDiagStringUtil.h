#pragma once

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

#include <algorithm>
#include <cwctype>
#include <limits>
#include <string>
#include <string_view>

namespace skydiag {

inline std::wstring WideLower(std::wstring_view s)
{
  std::wstring out(s);
  std::transform(out.begin(), out.end(), out.begin(),
    [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
  return out;
}

inline bool EqualsIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept
{
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); i++) {
    if (std::towlower(a[i]) != std::towlower(b[i])) {
      return false;
    }
  }
  return true;
}

namespace string_detail {

constexpr wchar_t PortableInvariantLower(wchar_t ch) noexcept
{
  if (ch >= L'A' && ch <= L'Z') {
    return static_cast<wchar_t>(ch + (L'a' - L'A'));
  }
  if ((ch >= 0x00C0 && ch <= 0x00D6) || (ch >= 0x00D8 && ch <= 0x00DE)) {
    return static_cast<wchar_t>(ch + 0x20);
  }
  if ((ch >= 0x0391 && ch <= 0x03A1) || (ch >= 0x03A3 && ch <= 0x03AB)) {
    return static_cast<wchar_t>(ch + 0x20);
  }
  if (ch >= 0x0410 && ch <= 0x042F) {
    return static_cast<wchar_t>(ch + 0x20);
  }
  if (ch == 0x0401) {
    return static_cast<wchar_t>(0x0451);
  }
  if (ch >= 0xFF21 && ch <= 0xFF3A) {
    return static_cast<wchar_t>(ch + 0x20);
  }
  return ch;
}

}  // namespace string_detail

inline std::wstring InvariantLower(std::wstring_view value)
{
#ifdef _WIN32
  if (!value.empty() && value.size() <= static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
    const std::wstring nullTerminatedValue(value);
    const int length = static_cast<int>(value.size());
    const int required = LCMapStringEx(
      LOCALE_NAME_INVARIANT,
      LCMAP_LOWERCASE,
      nullTerminatedValue.c_str(),
      length,
      nullptr,
      0,
      nullptr,
      nullptr,
      0);
    if (required > 0) {
      std::wstring lowered(static_cast<std::size_t>(required), L'\0');
      if (LCMapStringEx(
            LOCALE_NAME_INVARIANT,
            LCMAP_LOWERCASE,
            nullTerminatedValue.c_str(),
            length,
            lowered.data(),
            required,
            nullptr,
            nullptr,
            0) == required) {
        return lowered;
      }
    }
  }
#endif

  std::wstring lowered;
  lowered.reserve(value.size());
  for (const wchar_t ch : value) {
    lowered.push_back(string_detail::PortableInvariantLower(ch));
  }
  return lowered;
}

}  // namespace skydiag
