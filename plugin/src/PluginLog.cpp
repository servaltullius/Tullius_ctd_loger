// CommonLibSSE-NG must come before any Windows API header (REX/W32/BASE.h).
#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>
#include <SKSE/Version.h>

#include <Windows.h>

#include <optional>

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/null_sink.h>

#include "PluginMainInternal.h"
#include "SkyrimDiagSessionLogs.h"

namespace skydiag::plugin::internal {
namespace {

void InstallFallbackLogger() noexcept
{
  try {
    auto sink = std::make_shared<spdlog::sinks::null_sink_mt>();
    auto logger = std::make_shared<spdlog::logger>("SkyrimDiag fallback", std::move(sink));
    spdlog::set_default_logger(std::move(logger));
    spdlog::set_level(spdlog::level::info);
  } catch (...) {
    // Plugin loading must not fail merely because even the no-op logger could
    // not be allocated. OutputDebugStringW is the last allocation-free notice.
    OutputDebugStringW(L"SkyrimDiag: failed to install fallback logger.\n");
  }
}

} // namespace

// path::string() converts to the ANSI code page and throws for a character
// outside it (a Korean user name on an English Windows). Log text is UTF-8.
std::string PathForLog(const std::filesystem::path& path)
{
  try {
    const auto u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
  } catch (...) {
    return "(path)";
  }
}

namespace {

std::optional<std::string> WideToAnsiExact(const std::wstring& wide)
{
  const UINT codePage = GetACP();
  BOOL lossy = FALSE;
  // CP_UTF8 takes neither flag nor the lossy check.
  const DWORD flags = codePage == CP_UTF8 ? 0u : WC_NO_BEST_FIT_CHARS;
  BOOL* lossyOut = codePage == CP_UTF8 ? nullptr : &lossy;
  const int n = WideCharToMultiByte(codePage, flags, wide.c_str(), -1, nullptr, 0, nullptr, lossyOut);
  if (n <= 0 || lossy) {
    return std::nullopt;
  }
  std::string out(static_cast<std::size_t>(n), '\0');
  WideCharToMultiByte(codePage, flags, wide.c_str(), -1, out.data(), n, nullptr, nullptr);
  out.resize(static_cast<std::size_t>(n - 1));
  return out;
}

// spdlog opens its file by an ANSI name. A folder outside the ANSI code page
// has none; its short 8.3 name, where the volume keeps them, does.
std::optional<std::string> AnsiFileName(const std::filesystem::path& path)
{
  if (auto name = WideToAnsiExact(path.wstring())) {
    return name;
  }
  wchar_t shortDir[MAX_PATH * 2]{};
  const DWORD n = GetShortPathNameW(path.parent_path().c_str(), shortDir, static_cast<DWORD>(std::size(shortDir)));
  if (n == 0 || n >= std::size(shortDir)) {
    return std::nullopt;
  }
  return WideToAnsiExact((std::filesystem::path(shortDir) / path.filename()).wstring());
}

// Earlier sessions' SkyrimDiag.log kept as SkyrimDiag.previous.log,
// SkyrimDiag.previous.2.log, and so on. A
// test such as a quit after a freeze is often followed by another launch
// before anyone reads the log, which then started over (2026-10-31).
constexpr std::uint32_t kPluginSessionLogsToKeep = 5;

} // namespace

bool SetupLog() noexcept
{
  try {
    auto path = SKSE::log::log_directory();
    if (!path) {
      InstallFallbackLogger();
      return false;
    }

    *path /= "SkyrimDiag.log";
    // A log that cannot be moved is started over below, as before.
    skydiag::KeepSessionLog(*path, kPluginSessionLogsToKeep);
    const auto fileName = AnsiFileName(*path);
    if (!fileName) {
      InstallFallbackLogger();
      OutputDebugStringW(L"SkyrimDiag: the log folder has no ANSI name; using no-op fallback.\n");
      return false;
    }
    auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(*fileName, true);
    auto logger = std::make_shared<spdlog::logger>("global log", std::move(sink));
    spdlog::set_default_logger(std::move(logger));
    spdlog::set_level(spdlog::level::info);
    spdlog::flush_on(spdlog::level::info);
    return true;
  } catch (...) {
    InstallFallbackLogger();
    OutputDebugStringW(L"SkyrimDiag: file logger setup failed; using no-op fallback.\n");
    return false;
  }
}

} // namespace skydiag::plugin::internal
