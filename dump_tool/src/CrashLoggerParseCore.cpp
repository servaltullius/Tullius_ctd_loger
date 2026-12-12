#include "CrashLoggerParseCore.h"
#include "CrashLoggerParseCorePriv.h"

#include <algorithm>
#include <cctype>
#include <charconv>

namespace skydiag::dump_tool {
namespace crashlogger_core {

using detail::FindCaseInsensitiveAscii;
using detail::NextLineAscii;

std::string_view TrimLeftAscii(std::string_view s)
{
  std::size_t i = 0;
  while (i < s.size()) {
    const char c = s[i];
    if (c != ' ' && c != '\t') {
      break;
    }
    i++;
  }
  return s.substr(i);
}

std::string_view TrimRightAscii(std::string_view s)
{
  std::size_t end = s.size();
  while (end > 0) {
    const char c = s[end - 1];
    if (c != ' ' && c != '\t') {
      break;
    }
    end--;
  }
  return s.substr(0, end);
}

std::string_view TrimAscii(std::string_view s)
{
  return TrimRightAscii(TrimLeftAscii(s));
}

bool ContainsCaseInsensitiveAscii(std::string_view haystack, std::string_view needle)
{
  return FindCaseInsensitiveAscii(haystack, needle) != std::string_view::npos;
}

bool StartsWithCaseInsensitiveAscii(std::string_view s, std::string_view prefix)
{
  if (prefix.empty()) {
    return true;
  }
  if (s.size() < prefix.size()) {
    return false;
  }
  for (std::size_t i = 0; i < prefix.size(); i++) {
    const unsigned char a = static_cast<unsigned char>(s[i]);
    const unsigned char b = static_cast<unsigned char>(prefix[i]);
    if (std::tolower(a) != std::tolower(b)) {
      return false;
    }
  }
  return true;
}

bool EqualsCaseInsensitiveAscii(std::string_view a, std::string_view b)
{
  if (a.size() != b.size()) {
    return false;
  }
  return StartsWithCaseInsensitiveAscii(a, b);
}

bool IsSystemishModuleAsciiLower(std::string_view filenameLower)
{
  const char* k[] = {
    // Core Windows
    "kernelbase.dll", "ntdll.dll",       "kernel32.dll",      "ucrtbase.dll",
    "msvcp140.dll",   "vcruntime140.dll","vcruntime140_1.dll","concrt140.dll",
    "user32.dll",     "gdi32.dll",       "combase.dll",       "ole32.dll",
    "ws2_32.dll",     "win32u.dll",      "advapi32.dll",      "rpcrt4.dll",
    "sechost.dll",
    // Graphics / DirectX runtime
    "d3d11.dll",      "d3d12.dll",       "d3d12core.dll",     "dxgi.dll",      "d3d9.dll",
    "opengl32.dll",   "d3dcompiler_47.dll", "dxcore.dll",
    // Debugging
    "dbghelp.dll",    "dbgcore.dll",
    // .NET runtime (Framework and Core), as in minidump::IsSystemishModule
    "clr.dll",        "clrjit.dll",      "coreclr.dll",       "mscoree.dll",
    "mscoreei.dll",   "hostfxr.dll",     "hostpolicy.dll",    "system.private.corelib.dll",
  };
  for (const auto* m : k) {
    if (filenameLower == m) {
      return true;
    }
  }
  // The .NET Framework's precompiled libraries (mscorlib.ni.dll, System.ni.dll).
  constexpr std::string_view kNativeImageSuffix = ".ni.dll";
  return filenameLower.size() > kNativeImageSuffix.size() &&
         filenameLower.substr(filenameLower.size() - kNativeImageSuffix.size()) == kNativeImageSuffix;
}

bool IsGameExeModuleAsciiLower(std::string_view filenameLower)
{
  return filenameLower == "skyrimse.exe" || filenameLower == "skyrimae.exe" ||
         filenameLower == "skyrimvr.exe" || filenameLower == "skyrim.exe";
}

constexpr std::string_view kUnhandledExceptionPrefix = "Unhandled exception \"";

std::optional<CrashLoggerExceptionLine> ParseCrashLoggerExceptionLineAscii(std::string_view logUtf8)
{
  const std::size_t start = logUtf8.find(kUnhandledExceptionPrefix);
  if (start == std::string_view::npos) {
    return std::nullopt;
  }
  const std::size_t lineEnd = logUtf8.find('\n', start);
  std::string_view line = logUtf8.substr(start, lineEnd == std::string_view::npos ? std::string_view::npos : lineEnd - start);
  if (!line.empty() && line.back() == '\r') {
    line.remove_suffix(1);
  }
  line.remove_prefix(kUnhandledExceptionPrefix.size());
  const std::size_t quote = line.find('"');
  if (quote == std::string_view::npos || quote == 0) {
    return std::nullopt;
  }
  CrashLoggerExceptionLine out;
  out.type = std::string(line.substr(0, quote));
  std::string_view rest = line.substr(quote + 1);
  // " at 0x<address> <module>+<offset>\t<instruction>"
  const std::size_t at = rest.find(" at ");
  if (at != std::string_view::npos) {
    rest = TrimLeftAscii(rest.substr(at + 4));
    const std::size_t afterAddress = rest.find_first_of(" \t");
    const auto addressToken = rest.substr(0, afterAddress);
    if (addressToken.size() > 2 && StartsWithCaseInsensitiveAscii(addressToken, "0x")) {
      std::uint64_t address = 0;
      const auto end = addressToken.data() + addressToken.size();
      const auto parsed = std::from_chars(addressToken.data() + 2, end, address, 16);
      if (parsed.ec == std::errc{} && parsed.ptr == end) {
        out.address = address;
      }
    }
    if (afterAddress != std::string_view::npos) {
      rest = TrimLeftAscii(rest.substr(afterAddress));
      const std::size_t tab = rest.find('\t');
      out.location = std::string(TrimAscii(rest.substr(0, tab)));
      if (tab != std::string_view::npos) {
        out.instruction = std::string(TrimAscii(rest.substr(tab + 1)));
      }
    }
  }
  return out;
}

namespace {

std::uint32_t ParseDecimalId(std::string_view value)
{
  value = TrimAscii(value);
  std::uint32_t id = 0;
  const char* const first = value.data();
  const char* const end = first + value.size();
  const auto parsed = std::from_chars(first, end, id);
  return parsed.ec == std::errc{} && parsed.ptr == end ? id : 0;
}

bool IsCrashLoggerSectionHeading(std::string_view line)
{
  return line.size() > 1 && line.ends_with(':') &&
    std::all_of(line.begin(), line.end() - 1, [](char ch) {
      return (ch >= 'A' && ch <= 'Z') || ch == ' ' || ch == '_';
    });
}

}  // namespace

std::uint32_t ParseCrashLoggerFreezeMainThreadIdAscii(std::string_view logUtf8)
{
  constexpr std::string_view kMainThread = "the main thread (id ";
  const auto pos = logUtf8.find(kMainThread);
  if (pos == std::string_view::npos) {
    return 0;
  }
  const auto rest = logUtf8.substr(pos + kMainThread.size());
  const auto end = rest.find(')');
  return end == std::string_view::npos ? 0 : ParseDecimalId(rest.substr(0, end));
}

CrashLoggerIds ParseCrashLoggerIdsAscii(std::string_view logUtf8)
{
  const auto firstException = logUtf8.find(kUnhandledExceptionPrefix);
  if (firstException != std::string_view::npos &&
      logUtf8.find(kUnhandledExceptionPrefix, firstException + kUnhandledExceptionPrefix.size()) != std::string_view::npos) {
    return {0, 0, true};
  }

  constexpr std::string_view kThreadId = "Exception Thread ID:";
  constexpr std::string_view kProcessId = "Process ID:";
  constexpr std::string_view kCrashThreadId = "Crash Thread ID:";
  std::optional<std::uint32_t> exceptionTid;
  std::optional<std::uint32_t> processId;
  bool inHeader = true;
  bool inProcessInfo = false;
  std::string_view line;
  while (NextLineAscii(logUtf8, line)) {
    line = TrimAscii(line);

    if (IsCrashLoggerSectionHeading(line)) {
      inHeader = false;
      inProcessInfo = line == "PROCESS INFO:";
    }
    if (inHeader && line.starts_with(kThreadId) && !exceptionTid) {
      exceptionTid = ParseDecimalId(line.substr(kThreadId.size()));
    }
    if (inProcessInfo && line.starts_with(kProcessId)) {
      const auto pid = ParseDecimalId(line.substr(kProcessId.size()));
      if (processId && *processId != pid) {
        return {0, 0, true};
      }
      processId = pid;
    }
    if (inProcessInfo && exceptionTid && line.starts_with(kCrashThreadId) &&
        ParseDecimalId(line.substr(kCrashThreadId.size())) != *exceptionTid) {
      exceptionTid = 0;
    }
  }
  return { processId.value_or(0), exceptionTid.value_or(0) };
}

CrashLoggerReport SelectCrashLoggerReportAscii(
  std::string_view text, std::uint32_t processId, std::uint32_t exceptionTid)
{
  const auto ids = ParseCrashLoggerIdsAscii(text);
  if (!ids.conflicting_reports) {
    return {text, ids};
  }
  constexpr CrashLoggerReport unresolved{{}, {0, 0, true}};
  if (!processId || !exceptionTid) {
    return unresolved;
  }
  // A second exception line on its own is not a trustworthy boundary.
  // Require complete reports with individual, usable process headers.
  std::vector<std::size_t> starts;
  std::string_view remaining = text;
  std::string_view line;
  while (NextLineAscii(remaining, line)) {
    if (StartsWithCaseInsensitiveAscii(TrimLeftAscii(line), "CRASH TIME:")) {
      if (starts.size() >= 16) return unresolved;
      starts.push_back(static_cast<std::size_t>(line.data() - text.data()));
    }
  }
  if (starts.size() < 2 || text.substr(0, starts.front()).find(kUnhandledExceptionPrefix) != std::string_view::npos) {
    return unresolved;
  }
  starts.push_back(text.size());
  auto selected = unresolved;
  for (std::size_t i = 1; i < starts.size(); ++i) {
    const auto section = text.substr(starts[i - 1], starts[i] - starts[i - 1]);
    const auto candidate = ParseCrashLoggerIdsAscii(section);
    if (candidate.conflicting_reports || !candidate.process_id ||
        !ParseCrashLoggerExceptionLineAscii(section) || !LooksLikeCrashLoggerLogTextCore(section)) {
      return unresolved;
    }
    if (candidate.process_id == processId) {
      if (selected.isolated || candidate.exception_tid != exceptionTid) {
        return unresolved;
      }
      selected = {section, candidate, true};
    }
  }
  return selected;
}

namespace {

std::optional<std::uint64_t> ParseHexOffset(std::wstring_view s)
{
  if (s.size() >= 2 && s[0] == L'0' && (s[1] == L'x' || s[1] == L'X')) {
    s.remove_prefix(2);
  }
  if (s.empty() || s.size() > 16) {
    return std::nullopt;
  }
  std::uint64_t value = 0;
  for (const wchar_t ch : s) {
    std::uint64_t digit = 0;
    if (ch >= L'0' && ch <= L'9') {
      digit = static_cast<std::uint64_t>(ch - L'0');
    } else if (ch >= L'a' && ch <= L'f') {
      digit = static_cast<std::uint64_t>(ch - L'a') + 10u;
    } else if (ch >= L'A' && ch <= L'F') {
      digit = static_cast<std::uint64_t>(ch - L'A') + 10u;
    } else {
      return std::nullopt;
    }
    value = (value << 4u) | digit;
  }
  return value;
}

std::wstring_view ModuleFilenameFromLocation(std::wstring_view location, std::size_t plus)
{
  std::wstring_view module = location.substr(0, plus);
  const auto slash = module.find_last_of(L"/\\");
  if (slash != std::wstring_view::npos) {
    module.remove_prefix(slash + 1);
  }
  return module;
}

}  // namespace

bool CrashLoggerLocationContradictsDumpFault(
  std::wstring_view location,
  std::wstring_view faultModuleFilename,
  std::uint64_t faultModuleOffset)
{
  if (faultModuleFilename.empty()) {
    return false;
  }
  const std::wstring faultLower = i18n::WideAsciiLower(faultModuleFilename);
  if (faultLower == L"crashlogger.dll" || faultLower == L"crashloggersse.dll") {
    return false;
  }
  const auto plus = location.rfind(L'+');
  if (plus == std::wstring_view::npos || plus == 0) {
    return false;
  }
  const auto offset = ParseHexOffset(location.substr(plus + 1));
  if (!offset) {
    return false;
  }
  const auto module = ModuleFilenameFromLocation(location, plus);
  if (module.empty()) {
    return false;
  }
  return i18n::WideAsciiLower(module) != faultLower || *offset != faultModuleOffset;
}

bool CrashLoggerLocationIs(
  std::wstring_view location,
  std::wstring_view moduleFilename,
  std::uint64_t moduleOffset)
{
  const auto plus = location.rfind(L'+');
  if (moduleFilename.empty() || plus == std::wstring_view::npos || plus == 0) {
    return false;
  }
  const auto offset = ParseHexOffset(location.substr(plus + 1));
  const auto module = ModuleFilenameFromLocation(location, plus);
  return offset && *offset == moduleOffset && !module.empty() &&
         i18n::WideAsciiLower(module) == i18n::WideAsciiLower(moduleFilename);
}

}  // namespace crashlogger_core
}  // namespace skydiag::dump_tool
