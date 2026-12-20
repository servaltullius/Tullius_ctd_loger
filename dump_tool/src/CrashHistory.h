#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace skydiag::dump_tool {

struct ModuleBuild
{
  std::string filename;
  std::uint32_t timestamp = 0;
  std::uint64_t image_size = 0;
  bool operator==(const ModuleBuild&) const = default;
};

struct ModuleComparison
{
  std::string filename;
  bool changed = false;
  enum class Presence { kBoth, kAdded, kRemoved };
  Presence presence = Presence::kBoth;
};

struct CrashHistoryEntry
{
  std::uint32_t candidate_key_version = 2;
  std::string timestamp_utc;
  std::string dump_file;
  std::string dump_identity_key;
  std::string bucket_key;
  std::string top_suspect;
  std::string confidence;
  std::string signature_id;
  std::vector<std::string> all_suspects;
  std::vector<std::string> candidate_keys;
  std::vector<ModuleBuild> matched_module_builds;
  std::vector<std::string> captured_plugin_dlls;
  // ADR-0025: when the dump was written (MINIDUMP_HEADER, seconds since
  // 1970), 0 when unknown; timestamp_utc is when it was first analyzed.
  std::uint64_t capture_unix = 0;
  // ADR-0025: the save being loaded when the game crashed; empty otherwise.
  std::string loading_save_key;     // SaveLoadInfo::key
  std::string loading_save_name;    // SaveLoadInfo::name, for reading the file
  std::string loading_fault_place;  // internal::SaveLoadFailurePlace
  std::string loading_attempt_key;  // SaveLoadInfo::attempt_key; empty from older writers
  std::string root_incident_id;     // validated helper manifest only
  bool is_recapture = false;
  std::vector<std::string> related_dump_keys;
  std::string freeze_group_key;
  std::string freeze_episode_key;  // same session and stopped heartbeat
};

struct FreezeRecurrence
{
  std::string key;
  std::string match;  // mechanism / wait_site
  std::size_t occurrences = 0;
  std::uint64_t capture_unix = 0;
  std::string history_fingerprint;  // earlier observations in this group, for saved reports
  std::uint64_t first_capture_unix = 0;
  std::uint64_t previous_capture_unix = 0;
};

struct ModuleStats
{
  std::string module_name;
  std::size_t total_appearances = 0;
  std::size_t as_top_suspect = 0;
  std::size_t total_crashes = 0;
};

struct BucketStats
{
  std::size_t count = 0;
  std::string first_seen;
  std::string last_seen;
};

struct BucketCandidateStats
{
  std::string candidate_key;
  std::size_t count = 0;
};

// ADR-0025: the capture being analyzed, as GetSaveLoadCrashStats compares it.
struct SaveLoadCrashQuery
{
  std::string save_key;
  std::string place;              // this capture's failure place
  // This capture's load attempt (SaveLoadInfo::attempt_key): earlier captures
  // of the same attempt are this failure, not earlier ones.
  std::string attempt_key;
  std::uint64_t capture_unix = 0;  // when this dump was written; 0 unknown
  std::string content_sha256;     // copies of the dump (same bytes) are this capture
  // Only for entries with no capture time: those after this dump's own entry
  // (history order) count as later.
  std::string dump_file;
  std::string dump_identity_key;
  std::string root_incident_id;
  bool is_recapture = false;
};

// ADR-0025: the failed loads of one save before the capture being analyzed.
struct SaveLoadCrashStats
{
  std::size_t count = 0;                // earlier load attempts (copies of one dump, and a freeze and
                                        // the crash of one attempt, count once)
  std::vector<std::string> places;      // distinct failure places (one per attempt), this capture's included
  bool all_places_known = true;
  // Failed loads of other saves before this capture, after the first of these
  // or in the day before it (a broken mod setup fails every save).
  std::size_t other_save_count = 0;
};

// Why a history was or was not loaded: a caller must not save over a file it
// could not read, or every earlier entry is replaced by the new one.
enum class CrashHistoryLoad
{
  kLoaded,
  kMissing,             // no file yet
  kUnreadable,          // there, but it could not be read (locked, no access)
  kDamaged,             // not JSON, or not a crash history
  kUnsupportedVersion,  // a version this analyzer does not know (a newer one wrote it)
};

class CrashHistory
{
public:
  static constexpr std::size_t kMaxEntries = 100;

  CrashHistoryLoad Load(const std::filesystem::path& path);
  bool LoadFromFile(const std::filesystem::path& path) { return Load(path) == CrashHistoryLoad::kLoaded; }
  bool SaveToFile(const std::filesystem::path& path) const;

  void AddEntry(CrashHistoryEntry entry);
  std::vector<ModuleComparison> ComparePreviousModules(
    const CrashHistoryEntry& current) const;
  std::size_t RemoveEntriesForDumpFile(
    std::string_view dumpFile,
    std::string_view dumpIdentityKey = {},
    std::string_view rootId = {}, bool recapture = false);
  std::vector<ModuleStats> GetModuleStats(std::size_t lastN = 0) const;
  FreezeRecurrence GetFreezeRecurrence(const CrashHistoryEntry& current) const;
  BucketStats GetBucketStats(const std::string& bucketKey) const;
  std::vector<BucketCandidateStats> GetBucketCandidateStats(const std::string& bucketKey) const;
  // An empty key counts nothing. "Earlier" is by the dumps' capture times, so
  // the order the dumps were analyzed in does not matter.
  SaveLoadCrashStats GetSaveLoadCrashStats(const SaveLoadCrashQuery& query) const;
  // ADR-0025: the save-load rows a damaged-save judgement reads, as 16 hex
  // digits, leaving out the rows of the dump with this content (SHA-256). The
  // viewer computes the same from crash_history.json
  // (SaveLoadHistoryFingerprint.cs) to tell that a stored summary's judgement
  // no longer matches the history: the sum of FNV-1a 64 over each row's
  // dump_identity_key, loading_save_key, loading_fault_place,
  // loading_attempt_key and capture_unix, joined by U+001F.
  std::string SaveLoadHistoryFingerprint(std::string_view excludeContentSha256,
    std::string_view rootId = {}, bool recapture = false) const;

  std::size_t Size() const { return m_entries.size(); }

private:
  std::vector<CrashHistoryEntry> m_entries;
};

}  // namespace skydiag::dump_tool
