#include "CrashLoggerParseCore.h"
#include "CrashLoggerParseCorePriv.h"

#include <cctype>

namespace skydiag::dump_tool {
namespace crashlogger_core {

using detail::FindCaseInsensitiveAscii;
using detail::NextLineAscii;

CrashLoggerArtifactKind ClassifyCrashLoggerArtifactNameAscii(std::string_view filename)
{
  const auto slash = filename.find_last_of("/\\");
  if (slash != std::string_view::npos) {
    filename.remove_prefix(slash + 1);
  }
  const std::string lower = AsciiLower(filename);
  if (lower.starts_with("threaddump-") || lower.starts_with("threaddump_") ||
      lower.starts_with("thread-dump-") || lower.starts_with("thread_dump_") ||
      lower.starts_with("freezedump-")) {
    return CrashLoggerArtifactKind::kThreadDump;
  }
  if (lower.starts_with("crash-") || lower.starts_with("crash_")) {
    return CrashLoggerArtifactKind::kCrash;
  }
  return CrashLoggerArtifactKind::kUnknown;
}

bool IsBetterCrashLoggerPairCandidate(
  bool hasBest,
  std::uint64_t candidateDiff,
  CrashLoggerArtifactKind candidateKind,
  bool candidateSameDirectory,
  std::wstring_view candidateStablePath,
  std::uint64_t bestDiff,
  CrashLoggerArtifactKind bestKind,
  bool bestSameDirectory,
  std::wstring_view bestStablePath)
{
  if (!hasBest) {
    return true;
  }
  if (candidateDiff != bestDiff) {
    return candidateDiff < bestDiff;
  }
  const bool candidateKindKnown = candidateKind != CrashLoggerArtifactKind::kUnknown;
  const bool bestKindKnown = bestKind != CrashLoggerArtifactKind::kUnknown;
  if (candidateKindKnown != bestKindKnown) {
    return candidateKindKnown;
  }
  if (candidateSameDirectory != bestSameDirectory) {
    return candidateSameDirectory;
  }
  return candidateStablePath < bestStablePath;
}

std::optional<std::string> ParseCrashLoggerVersionAscii(std::string_view logUtf8)
{
  std::string_view remaining = logUtf8;
  std::string_view line;

  // The first line is typically: "CrashLoggerSSE vX.Y.Z"
  for (int i = 0; i < 32 && NextLineAscii(remaining, line); i++) {
    const auto clPos = FindCaseInsensitiveAscii(line, "crashloggersse");
    if (clPos == std::string_view::npos) {
      continue;
    }

    const auto vPos = FindCaseInsensitiveAscii(line, "v", clPos);
    if (vPos == std::string_view::npos || vPos + 1 >= line.size()) {
      continue;
    }
    if (!std::isdigit(static_cast<unsigned char>(line[vPos + 1]))) {
      continue;
    }

    std::size_t end = vPos + 1;
    while (end < line.size()) {
      const unsigned char c = static_cast<unsigned char>(line[end]);
      if (!(std::isdigit(c) || c == '.' || c == '-' || std::isalpha(c))) {
        break;
      }
      end++;
    }

    if (end <= vPos + 1) {
      continue;
    }
    return std::string(line.substr(vPos, end - vPos));
  }

  return std::nullopt;
}

std::optional<std::string> ParseCrashLoggerIniCrashlogDirectoryAscii(std::string_view iniUtf8)
{
  // Read the way Crash Logger reads it (SimpleIni) and the helper reads it
  // (ManualCaptureHotkey.h ParseCrashLoggerCrashlogDirectory): a UTF-8 BOM is
  // skipped, only lines that start with ';' or '#' are comments (a '#' or ';'
  // inside a value is part of the folder name), the last "Crashlog
  // Directory" under [Debug] wins, and a pair of surrounding double quotes is
  // dropped. An empty value means unset.
  if (iniUtf8.size() >= 3 && iniUtf8.substr(0, 3) == "\xEF\xBB\xBF") {
    iniUtf8.remove_prefix(3);
  }

  std::optional<std::string> found;
  bool inDebug = false;
  std::string_view line;
  while (NextLineAscii(iniUtf8, line)) {

    const std::string_view s = TrimAscii(line);
    if (s.empty() || s.front() == ';' || s.front() == '#') {
      continue;
    }

    if (s.front() == '[') {
      const auto close = s.find(']');
      if (close != std::string_view::npos) {
        inDebug = EqualsCaseInsensitiveAscii(TrimAscii(s.substr(1, close - 1)), "debug");
      }
      continue;
    }

    const auto eq = s.find('=');
    if (!inDebug || eq == std::string_view::npos) {
      continue;
    }
    if (!EqualsCaseInsensitiveAscii(TrimAscii(s.substr(0, eq)), "crashlog directory")) {
      continue;
    }

    std::string_view val = TrimAscii(s.substr(eq + 1));
    if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
      val = TrimAscii(val.substr(1, val.size() - 2));
    }
    found = std::string(val);
  }

  if (!found || found->empty()) {
    return std::nullopt;
  }
  return found;
}

bool LooksLikeCrashLoggerLogTextCore(std::string_view utf8Prefix)
{
  if (!ContainsCaseInsensitiveAscii(utf8Prefix, "crashlogger")) {
    return false;
  }
  return ContainsCaseInsensitiveAscii(utf8Prefix, "crash time:") ||
         (ContainsCaseInsensitiveAscii(utf8Prefix, "thread dump") &&
          ContainsCaseInsensitiveAscii(utf8Prefix, "callstack:")) ||
         ContainsCaseInsensitiveAscii(utf8Prefix, "probable call stack") ||
         (ContainsCaseInsensitiveAscii(utf8Prefix, "call stack") &&
          ContainsCaseInsensitiveAscii(utf8Prefix, "[p]robable") &&
          ContainsCaseInsensitiveAscii(utf8Prefix, "[s]tack scan")) ||
         ContainsCaseInsensitiveAscii(utf8Prefix, "process info:");
}

namespace {

bool IsAsciiDigits(std::wstring_view s)
{
  for (wchar_t c : s) {
    if (c < L'0' || c > L'9') return false;
  }
  return true;
}

bool TimestampFieldsOutOfRange(const ParsedTimestamp& ts)
{
  return ts.month < 1 || ts.month > 12 || ts.day < 1 || ts.day > 31 ||
         ts.hour < 0 || ts.hour > 23 || ts.minute < 0 || ts.minute > 59 ||
         ts.second < 0 || ts.second > 59;
}

}  // namespace

// Extract YYYYMMDD_HHMMSS from a filename stem.
std::optional<ParsedTimestamp> TryExtractCompactTimestampFromStem(std::wstring_view stem)
{
  for (std::size_t i = 0; i + 15 <= stem.size(); i++) {
    const std::wstring_view date = stem.substr(i, 8);
    if (!IsAsciiDigits(date)) continue;
    if (stem[i + 8] != L'_') continue;
    const std::wstring_view time = stem.substr(i + 9, 6);
    if (!IsAsciiDigits(time)) continue;

    ParsedTimestamp ts{};
    ts.year   = std::stoi(std::wstring(stem.substr(i, 4)));
    ts.month  = std::stoi(std::wstring(stem.substr(i + 4, 2)));
    ts.day    = std::stoi(std::wstring(stem.substr(i + 6, 2)));
    ts.hour   = std::stoi(std::wstring(stem.substr(i + 9, 2)));
    ts.minute = std::stoi(std::wstring(stem.substr(i + 11, 2)));
    ts.second = std::stoi(std::wstring(stem.substr(i + 13, 2)));

    if (TimestampFieldsOutOfRange(ts)) continue;

    return ts;
  }
  return std::nullopt;
}

// Extract YYYY-MM-DD-HH-MM-SS from a filename stem (Crash Logger format).
std::optional<ParsedTimestamp> TryExtractDashedTimestampFromStem(std::wstring_view stem)
{
  for (std::size_t i = 0; i + 19 <= stem.size(); i++) {
    const std::wstring_view v = stem.substr(i, 19);
    if (v[4] != L'-' || v[7] != L'-' || v[10] != L'-' || v[13] != L'-' || v[16] != L'-') continue;

    const std::wstring_view yS  = v.substr(0, 4);
    const std::wstring_view moS = v.substr(5, 2);
    const std::wstring_view dS  = v.substr(8, 2);
    const std::wstring_view hhS = v.substr(11, 2);
    const std::wstring_view mmS = v.substr(14, 2);
    const std::wstring_view ssS = v.substr(17, 2);
    if (!IsAsciiDigits(yS) || !IsAsciiDigits(moS) || !IsAsciiDigits(dS) ||
        !IsAsciiDigits(hhS) || !IsAsciiDigits(mmS) || !IsAsciiDigits(ssS)) continue;

    ParsedTimestamp ts{};
    ts.year   = std::stoi(std::wstring(yS));
    ts.month  = std::stoi(std::wstring(moS));
    ts.day    = std::stoi(std::wstring(dS));
    ts.hour   = std::stoi(std::wstring(hhS));
    ts.minute = std::stoi(std::wstring(mmS));
    ts.second = std::stoi(std::wstring(ssS));

    if (TimestampFieldsOutOfRange(ts)) continue;

    return ts;
  }
  return std::nullopt;
}

}  // namespace crashlogger_core
}  // namespace skydiag::dump_tool
