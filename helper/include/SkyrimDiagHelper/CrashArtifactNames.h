#pragma once

#include <string_view>

namespace skydiag::helper {

inline constexpr std::string_view kCrashDumpPrefixAscii = "SkyrimDiag_Crash_";
inline constexpr std::wstring_view kCrashDumpPrefix = L"SkyrimDiag_Crash_";

}  // namespace skydiag::helper
