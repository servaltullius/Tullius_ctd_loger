#pragma once

#include <Windows.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json_fwd.hpp>

#include "SkyrimDiagUtf.h"
#include "SkyrimDiagWine.h"
#include "SkyrimDiagStringUtil.h"

namespace skydiag::helper {
struct HelperConfig;
}

namespace skydiag::helper::internal {

std::wstring Timestamp();
std::wstring Timestamp(const SYSTEMTIME& localTime);
// Pick the timestamp for an entire capture (dump, WCT, manifest and logs).
// The dump writer still publishes without replacement if another writer races.
std::wstring AvailableCaptureTimestamp(
  const std::filesystem::path& dir, std::wstring_view prefix, const std::wstring& proposed,
  std::wstring_view variant = {});
// Creates the folder and checks that a file can be written in it; err says why not.
bool PrepareWritableOutputDir(const std::filesystem::path& dir, std::wstring* err);
// cfg.outputDir, or the first writable cfg.outputDirFallbacks entry when it
// cannot be written (logged as the first line of the helper log session).
// The configured OutputDir as the helper uses it, without checking it
// (MakeOutputBase checks it and may pick a fallback).
std::filesystem::path ConfiguredOutputBase(const skydiag::helper::HelperConfig& cfg);
std::filesystem::path MakeOutputBase(const skydiag::helper::HelperConfig& cfg);

[[nodiscard]] bool WriteTextFileUtf8(const std::filesystem::path& path, const std::string& s);
// As WriteTextFileUtf8, but fails rather than replace a file already there.
bool CreateTextFileUtf8(const std::filesystem::path& path, const std::string& s);
// As WriteTextFileUtf8, but only replaces a file still there: fails, and
// creates nothing, once it is gone.
bool ReplaceTextFileUtf8(const std::filesystem::path& path, const std::string& s);
// j as indented text for a file, invalid UTF-8 replaced: dump()'s default
// throws on it, which would cost the capture the file it writes.
std::string DumpJsonForFile(const nlohmann::json& j);
bool ReadTextFileUtf8(const std::filesystem::path& path, std::string* out);

std::string TrimAscii(std::string_view s);
std::string LowerAscii(std::string_view s);

using skydiag::EqualsIgnoreCase;
bool IsUnknownModuleField(std::string_view modulePlusOffset);

using skydiag::utf::WideToUtf8;

// True when the helper runs under Wine/Proton (ntdll exports wine_get_version).
using skydiag::IsRunningUnderWine;

struct CrashSummaryInfo
{
  std::uint32_t schemaVersion = 1;
  std::string bucketKey;
  bool unknownFaultModule = true;
  bool candidateConflict = false;
  bool referenceClueOnly = false;
  bool stackwalkDegraded = false;
  bool symbolRuntimeDegraded = false;
  bool firstChanceCandidateWeak = false;
  // ADR-0022: an error while the game was being closed, not a CTD.
  bool forcedClose = false;
};

std::filesystem::path SummaryPathForDump(const std::wstring& dumpPath, const std::filesystem::path& outBase);

bool TryLoadCrashSummaryInfo(const std::filesystem::path& summaryPath, CrashSummaryInfo* out, std::wstring* err);

bool UpdateCrashBucketStats(
  const std::filesystem::path& outBase,
  const CrashSummaryInfo& info,
  std::uint32_t* outUnknownStreak,
  std::uint32_t* outBucketSeenCount,
  std::wstring* err);

}  // namespace skydiag::helper::internal
