#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>

namespace skydiag::dump_tool::i18n {

enum class Language : std::uint8_t {
  kEnglish = 0,
  kKorean = 1,
};

inline Language DefaultLanguage()
{
  return Language::kEnglish;
}

// Language for a Windows UI LANGID when no language was requested. Matches the
// WinUI viewer, which follows CurrentUICulture: Korean for a Korean display
// language, English otherwise. The primary language id is the low 10 bits.
inline Language LanguageFromWindowsUiLangId(std::uint16_t langId)
{
  constexpr std::uint16_t kPrimaryLanguageKorean = 0x12;  // LANG_KOREAN
  return (langId & 0x3FFu) == kPrimaryLanguageKorean ? Language::kKorean : Language::kEnglish;
}

inline std::string AsciiLower(std::string_view s)
{
  std::string out;
  out.reserve(s.size());
  for (const char c : s) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

inline std::wstring WideAsciiLower(std::wstring_view value)
{
  std::wstring out(value);
  for (auto& ch : out) {
    if (ch >= L'A' && ch <= L'Z') {
      ch = static_cast<wchar_t>(ch + (L'a' - L'A'));
    }
  }
  return out;
}

inline Language ParseLanguageTokenAscii(std::string_view token)
{
  const std::string t = AsciiLower(token);
  if (t == "en" || t == "eng" || t == "english") {
    return Language::kEnglish;
  }
  if (t == "ko" || t == "kor" || t == "korean") {
    return Language::kKorean;
  }
  return DefaultLanguage();
}

enum class ConfidenceLevel : std::uint8_t {
  kUnknown = 0,
  kHigh = 1,
  kMedium = 2,
  kLow = 3,
};

inline ConfidenceLevel ConfidenceLevelFromLower(std::string_view lower)
{
  if (lower == "high") {
    return ConfidenceLevel::kHigh;
  }
  if (lower == "medium") {
    return ConfidenceLevel::kMedium;
  }
  if (lower == "low") {
    return ConfidenceLevel::kLow;
  }
  return ConfidenceLevel::kUnknown;
}

inline ConfidenceLevel ParseConfidenceLevelAscii(std::string_view value)
{
  return ConfidenceLevelFromLower(AsciiLower(value));
}

inline std::wstring_view ConfidenceLabel(Language lang, ConfidenceLevel level)
{
  if (lang == Language::kEnglish) {
    switch (level) {
      case ConfidenceLevel::kHigh: return L"High";
      case ConfidenceLevel::kMedium: return L"Medium";
      case ConfidenceLevel::kLow: return L"Low";
      default: return L"Unknown";
    }
  }

  switch (level) {
    case ConfidenceLevel::kHigh: return L"높음";
    case ConfidenceLevel::kMedium: return L"중간";
    case ConfidenceLevel::kLow: return L"낮음";
    default: return L"(알 수 없음)";
  }
}

// Convenience: return ConfidenceLabel as owning wstring (replaces duplicated ConfidenceText helpers).
inline std::wstring ConfidenceText(Language lang, ConfidenceLevel level)
{
  return std::wstring(ConfidenceLabel(lang, level));
}

}  // namespace skydiag::dump_tool::i18n

