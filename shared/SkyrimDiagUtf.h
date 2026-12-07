#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <climits>
#include <string>
#include <string_view>

namespace skydiag::utf {

inline std::wstring AnsiToWide(std::string_view view)
{
  const std::string bytes(view);
  if (bytes.empty() || bytes.size() > static_cast<std::size_t>(INT_MAX)) {
    return {};
  }
  const int len = static_cast<int>(bytes.size());
  const int wideLen = MultiByteToWideChar(CP_ACP, 0, bytes.data(), len, nullptr, 0);
  if (wideLen <= 0) {
    return {};
  }
  std::wstring wide(static_cast<std::size_t>(wideLen), L'\0');
  MultiByteToWideChar(CP_ACP, 0, bytes.data(), len, wide.data(), wideLen);
  return wide;
}

inline std::wstring Utf8ToWide(std::string_view s)
{
  if (s.empty()) {
    return {};
  }

  const int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  if (needed <= 0) {
    return {};
  }

  std::wstring out(static_cast<std::size_t>(needed), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
  return out;
}

inline std::string WideToUtf8(std::wstring_view w)
{
  if (w.empty()) {
    return {};
  }
  const int needed =
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
  if (needed <= 0) {
    return {};
  }
  std::string out(static_cast<std::size_t>(needed), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
  return out;
}

}  // namespace skydiag::utf
