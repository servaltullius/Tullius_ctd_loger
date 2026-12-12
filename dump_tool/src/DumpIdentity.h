#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace skydiag::dump_tool {

struct DumpIdentity
{
  std::string sha256;
  std::uint64_t size_bytes = 0;
  std::uint64_t last_write_time_utc_100ns = 0;

  [[nodiscard]] bool IsValid() const noexcept
  {
    return sha256.size() == 64u && size_bytes > 0u && last_write_time_utc_100ns > 0u;
  }

  // A generation has its own output directory. History and compatible
  // reviews may follow identical bytes across a timestamp-only change.
  [[nodiscard]] std::string StorageMetadataKey() const;
};

// Lowercase SHA-256 of the exact bytes used for a sidecar or report.
// No encoding conversion or path is included.
std::string ContentSha256(std::string_view bytes);

struct AnalysisInputFile
{
  std::wstring filename;
  std::string sha256;
  bool same_directory = false;
};

// Freeze the input used for analysis, including an unsuccessful lookup.
// Writing the summary must not re-pair a concurrently replaced manifest.
struct IncidentSnapshot
{
  std::vector<AnalysisInputFile> candidates;
  std::wstring path;
  std::string bytes;
  std::string root_id;
};

// dumpFileHandle must be the same still-open file object that owns mappedBytes.
// Metadata and the SHA-256 are read from that single generation even if the
// original path is renamed or replaced while analysis is running.
bool ComputeDumpIdentity(
  void* dumpFileHandle,
  const void* mappedBytes,
  std::uint64_t mappedSize,
  DumpIdentity* out,
  std::wstring* err);

}  // namespace skydiag::dump_tool
