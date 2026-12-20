#pragma once

#include "CrashLoggerParseCore.h"
#include "DumpIdentity.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace skydiag::dump_tool {

namespace internal {

std::wstring NormalizeCrashLoggerModuleFilename(std::wstring_view module);
std::wstring CanonicalizeCrashLoggerModule(
  std::string_view moduleUtf8,
  const std::unordered_map<std::wstring, std::wstring>& canonicalByFilenameLower);

}  // namespace internal

struct Mo2FolderCache;
struct Mo2Index;

struct CrashLoggerPairingMetadata
{
  std::uint64_t time_delta_ms = 0;
  std::uint64_t runner_up_time_delta_ms = 0;
  std::uint32_t eligible_candidate_count = 0;
  std::uint32_t nearby_competitor_count = 0;
  std::string selected_kind;
  bool selected_same_directory = false;
  // The selected log's time is not after the dump's.
  bool selected_before_dump = false;
  // FILETIME (UTC); 0 when unknown: the selected log's time from its file
  // name, its last write, and the dump's time.
  std::uint64_t selected_name_time = 0;
  std::uint64_t selected_last_write_time = 0;
  std::uint64_t dump_time = 0;
  bool ambiguous = false;
  bool nearby_automatic_freeze_dump = false;
  std::vector<AnalysisInputFile> candidates;
  std::string visible_inventory_sha256;
  std::uint32_t excluded_count = 0;
  std::uint32_t unreadable_count = 0;
  // The exact bytes used to validate the winner, including a rejected
  // nearest log kept only for its mismatch diagnostic.
  std::optional<std::string> selected_bytes;
};

struct CrashLoggerFreezeDumpThread {
  std::uint32_t exception_tid = 0;
  bool owned_by_crash_logger = false;
};

// Best-effort: locate the Crash Logger SSE/AE log file closest in time to the given dump.
// mo2BaseDir is optional; if provided, we also search typical MO2 folders (overwrite/profiles).
// mo2Index is optional; if provided, we can consult the active MO2 left-pane ordering for config files.
// gameRootDir is optional; if provided, it is used to resolve CrashLogger.ini and relative Crashlog Directory paths.
std::optional<std::filesystem::path> TryFindCrashLoggerLogForDump(
  const std::filesystem::path& dumpPath,
  const std::optional<std::filesystem::path>& mo2BaseDir,
  const Mo2Index* mo2Index,
  const std::optional<std::filesystem::path>& gameRootDir,
  std::wstring* err,
  CrashLoggerPairingMetadata* pairingMetadata = nullptr,
  // The dump is a crash capture whatever its file name says (a second fault
  // dump, ADR-0036): a thread dump's log never pairs with it.
  bool crashCapture = false,
  const Mo2FolderCache* mo2FolderCache = nullptr,
  std::optional<CrashLoggerFreezeDumpThread> freezeDumpThread = std::nullopt,
  std::uint32_t dumpPid = 0,
  std::uint32_t exceptionTid = 0);

// Upper bound for ReadWholeFileUtf8 so a corrupted or runaway log file cannot exhaust memory.
inline constexpr std::uint64_t kMaxReadWholeFileBytes = std::uint64_t{ 64 } * 1024u * 1024u;

// Reads a whole text file as UTF-8/bytes (Crash Logger logs are typically ASCII/UTF-8).
std::optional<std::string> ReadWholeFileUtf8(
  const std::filesystem::path& path,
  std::wstring* err,
  std::uint64_t maxBytes = kMaxReadWholeFileBytes);

// Parse "PROBABLE CALL STACK:" section and return modules sorted by frequency.
// canonicalByFilenameLower maps lowercased filename (e.g. "hdtsmp64.dll") to a canonical display filename (e.g. "hdtSMP64.dll").
// rawSignals contains frames parsed from logUtf8. A mod named like a Windows
// DLL (ENB d3d11.dll) can keep its frame contribution in the module ranking.
std::vector<std::wstring> ParseCrashLoggerTopModulesFromSignals(
  std::string_view logUtf8,
  const crashlogger_core::CrashLoggerFrameSignals& rawSignals,
  const std::unordered_map<std::wstring, std::wstring>& canonicalByFilenameLower);

}  // namespace skydiag::dump_tool
