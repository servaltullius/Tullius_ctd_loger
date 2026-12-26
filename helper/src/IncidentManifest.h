#pragma once

#include <Windows.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "SkyrimDiagHelper/CrashRecapturePolicy.h"

namespace skydiag::helper {
struct HelperConfig;
struct DumpProfile;
}

namespace skydiag::helper::internal {

struct CrashDumpCompleteness;

nlohmann::json MakeIncidentManifestV1(
  std::string_view captureKind,
  std::wstring_view ts,
  DWORD pid,
  const std::filesystem::path& dumpPath,
  const std::optional<std::filesystem::path>& wctPath,
  const std::optional<std::filesystem::path>& etwPath,
  std::string_view etwStatus,
  std::uint32_t stateFlags,
  const nlohmann::json& context,
  const skydiag::helper::DumpProfile* dumpProfile,
  const skydiag::helper::RecaptureDecision* recaptureDecision,
  const skydiag::helper::HelperConfig& cfg,
  bool includeConfigSnapshot,
  const CrashDumpCompleteness* dumpCompleteness = nullptr);

// Log the outcome. Only a successfully published manifest can receive
// later ETW or recapture updates.
bool WriteIncidentManifest(
  const std::filesystem::path& outBase,
  const std::filesystem::path& manifestPath,
  const nlohmann::json& manifest,
  std::wstring_view label = L"Incident manifest");

bool TryUpdateIncidentManifestEtw(
  const std::filesystem::path& manifestPath,
  const std::filesystem::path& etwPath,
  std::string_view etwStatus,
  std::wstring* err);

// What the helper saw of the incident's exception, for the record of another
// dump of the same incident. An empty object when the manifest has none of it.
nlohmann::json ReadIncidentExceptionContext(const std::filesystem::path& manifestPath);

// A policy match is not a dump. Only a confirmed write supplies a filename.
struct RecaptureOutcome
{
  std::string_view status = "skipped";
  std::string_view reason;
  std::filesystem::path dump;
  DWORD writeError = 0;
  std::uint32_t bucketSeenCount = 0;
};

void RecordIncidentRecaptureOutcome(
  const std::filesystem::path& outBase,
  const std::filesystem::path& manifestPath,
  const skydiag::helper::RecaptureDecision* decision,
  const RecaptureOutcome& outcome);

}  // namespace skydiag::helper::internal
