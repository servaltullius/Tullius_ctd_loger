#pragma once

#include <Windows.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <string>

#include <nlohmann/json.hpp>

#include "SkyrimDiagLongPath.h"
#include "SkyrimDiagSha256.h"

namespace skydiag {

// Whether outDir holds the finished report of this very dump. Another dump of
// the same name can have left its report there.
inline bool HasPublishedAnalysis(const std::filesystem::path& dump, const std::filesystem::path& outDir)
{
  // OutputWriter publishes the summary last, after its report. Match the
  // identity recorded by the analyzer without hashing a second full dump.
  const auto report = outDir / (dump.stem().wstring() + L"_SkyrimDiagReport.txt");
  const auto summary = outDir / (dump.stem().wstring() + L"_SkyrimDiagSummary.json");
  constexpr auto kMaxOutputBytes = std::uint64_t{64} * 1024u * 1024u;
  std::uint64_t dumpSize{}, dumpTime{}, reportSize{}, summarySize{};
  if (!TryQueryFileSizeAndWriteTimeUtc100nsForIo(dump, &dumpSize, &dumpTime) || !dumpSize ||
      !TryQueryFileSizeAndWriteTimeUtc100nsForIo(report, &reportSize, nullptr) || !reportSize ||
      !TryQueryFileSizeAndWriteTimeUtc100nsForIo(summary, &summarySize, nullptr) || !summarySize ||
      summarySize > kMaxOutputBytes || reportSize > kMaxOutputBytes) {
    return false;
  }
  // A writer can replace a file after the size check. Read only the
  // measured length and reject a truncated or extended publication.
  const auto readExact = [](const std::filesystem::path& path, std::uint64_t size, std::string& bytes) {
    std::ifstream file(PathForIo(path), std::ios::binary);
    bytes.resize(static_cast<std::size_t>(size));
    return file.read(bytes.data(), static_cast<std::streamsize>(size)) &&
      file.peek() == std::char_traits<char>::eof() && !file.bad();
  };
  std::string bytes;
  if (!readExact(summary, summarySize, bytes)) {
    return false;
  }
  const auto json = nlohmann::json::parse(bytes, nullptr, false);
  if (!json.contains("dump_identity")) {
    return false;
  }
  const auto& identity = json["dump_identity"];
  if (!identity.contains("schema") || identity["schema"] != "skydiag.dump_identity.v1" ||
      !identity.contains("size_bytes") || identity["size_bytes"] != dumpSize ||
      !identity.contains("last_write_time_utc_100ns") || identity["last_write_time_utc_100ns"] != dumpTime ||
      !identity.contains("sha256") || !identity["sha256"].is_string()) {
    return false;
  }
  const auto& hash = identity["sha256"].get_ref<const std::string&>();
  if (hash.size() != 64 || hash.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos ||
      !json.contains("artifact_hashes") || !json["artifact_hashes"].contains("report_sha256")) {
    return false;
  }
  const auto& expected = json["artifact_hashes"]["report_sha256"];
  std::string digest;
  return expected.is_string() && readExact(report, reportSize, bytes) &&
    sha256::HashBytes(bytes.data(), bytes.size(), &digest, nullptr) &&
    digest == expected.get_ref<const std::string&>();
}

}  // namespace skydiag
