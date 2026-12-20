#pragma once

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "SkyrimDiagHelper/LogRotation.h"
#include "SkyrimDiagHelper/RetentionFiles.h"
#include "SkyrimDiagHelper/RetentionLimits.h"
#include "SkyrimDiagLongPath.h"
#include "SkyrimDiagSecondFault.h"
#include "SkyrimDiagHelper/CrashArtifactNames.h"

namespace skydiag::helper {

// Never sweep "<stem>_*": a millisecond dump, a recapture and a
// user's own notes may all start with the stem of an older capture.
inline void DeleteAssociatedDumpToolArtifacts(
  const std::filesystem::path& dir, const std::string& stem, RetentionInventory* inventory)
{
  for (const auto* suffix : {
         "_SkyrimDiagSummary.json", "_SkyrimDiagReport.txt", "_SkyrimDiagBlackbox.jsonl",
         "_SkyrimDiagWct.json", "_PluginScan.json", "_GpuDriverEvents.json", "_HelperLog.txt" }) {
    RemoveCapturedFile(dir / (stem + suffix), inventory);
  }
}

inline std::unordered_map<std::string, std::uint32_t> BuildTimestampRefCounts(const std::vector<DatedFile>& dumps)
{
  std::unordered_map<std::string, std::uint32_t> refs;
  refs.reserve(dumps.size());
  for (const auto& dump : dumps) {
    refs[dump.ts] += 1u;
  }
  return refs;
}

// Removes one dump and what was written for it. tsRefs counts the dumps of
// its kind per timestamp; the incident manifest goes with the last of them.
// A dump that cannot be deleted (open in an analysis) keeps its reports, so
// it is not left without them; a later sweep tries again. The inventory, when
// given, is the folder as the sweep found it.
inline void RemoveDumpAndArtifacts(
  const std::filesystem::path& dir,
  const DatedFile& dump,
  std::string_view dumpPrefix,
  std::unordered_map<std::string, std::uint32_t>& tsRefs,
  bool deleteWctForTimestamp,
  bool deleteManualWctForTimestamp,
  bool deleteEtlForStem,
  RetentionInventory* inventory = nullptr)
{
  const std::string_view incidentKind = IncidentKindForDumpPrefix(dumpPrefix);
  const auto& p = dump.path;
  const auto stem = PathPartUtf8(p.stem());
  if (!IsManagedCaptureStem(stem, dumpPrefix, dump.ts) || !RemoveCapturedFile(p, inventory)) {
    return;
  }
  DeleteAssociatedDumpToolArtifacts(dir, stem, inventory);

  if (deleteEtlForStem) {
    auto etl = p;
    etl.replace_extension(".etl");
    RemoveCapturedFile(etl, inventory);
  }

  if (dumpPrefix == second_fault::kFilePrefix && p.extension() == ".dmp") {
    auto record = p;
    record.replace_extension(".json");
    RemoveCapturedFile(record, inventory);
  }

  if (!incidentKind.empty()) {
    auto it = tsRefs.find(dump.ts);
    if (it != tsRefs.end()) {
      if (it->second > 0) {
        --it->second;
      }
      if (it->second == 0) {
        const auto manifest = dir / ("SkyrimDiag_Incident_" + std::string(incidentKind) + "_" + dump.ts + ".json");
        RemoveCapturedFile(manifest, inventory);
        if (incidentKind == "Crash") {
          // A recapture dump (SkyrimDiag_Crash_<ts>_Richer.dmp) writes its
          // own manifest under the same timestamp.
          const auto recaptureManifest = dir / ("SkyrimDiag_Incident_CrashRecapture_" + dump.ts + ".json");
          RemoveCapturedFile(recaptureManifest, inventory);
        }
      }
    }
  }

  if (deleteWctForTimestamp) {
    const auto wct = dir / ("SkyrimDiag_WCT_" + dump.ts + ".json");
    RemoveCapturedFile(wct, inventory);
  }
  if (deleteManualWctForTimestamp) {
    const auto wct = dir / ("SkyrimDiag_WCT_Manual_" + dump.ts + ".json");
    RemoveCapturedFile(wct, inventory);
  }
}

inline void PruneDumpFilesFromCollected(
  const std::filesystem::path& dir,
  const std::vector<DatedFile>& dumps,
  std::string_view dumpPrefix,
  std::uint32_t maxCount,
  bool deleteWctForTimestamp,
  bool deleteManualWctForTimestamp,
  bool deleteEtlForStem,
  RetentionInventory* inventory = nullptr)
{
  if (maxCount == 0 || dumps.size() <= static_cast<std::size_t>(maxCount)) {
    return;
  }

  auto tsRefs = BuildTimestampRefCounts(dumps);
  for (std::size_t i = maxCount; i < dumps.size(); i++) {
    RemoveDumpAndArtifacts(
      dir, dumps[i], dumpPrefix, tsRefs, deleteWctForTimestamp, deleteManualWctForTimestamp, deleteEtlForStem, inventory);
  }
}

// The incident manifest of a crash the helper took for an error of a game
// being closed says so in its context: "forced_close": true (CrashCapture's
// ProcessValidCrashDump). Read as text: this header parses no JSON, and the
// key is written nowhere else in a manifest.
inline bool IsForcedCloseCrashManifest(std::string_view manifestText)
{
  constexpr std::string_view kKey = "\"forced_close\"";
  auto pos = manifestText.find(kKey);
  if (pos == std::string_view::npos) {
    return false;
  }
  pos += kKey.size();
  const auto skipSpace = [&] {
    while (pos < manifestText.size() && std::isspace(static_cast<unsigned char>(manifestText[pos])) != 0) {
      ++pos;
    }
  };
  skipSpace();
  if (pos >= manifestText.size() || manifestText[pos] != ':') {
    return false;
  }
  ++pos;
  skipSpace();
  return manifestText.substr(pos, 4) == "true";
}

// Whether the crash captured at `ts` was such an error. A crash without a
// manifest (EnableIncidentManifest=0, a dump from before the key) is a crash.
inline bool IsForcedCloseCrashTimestamp(const std::filesystem::path& dir, const std::string& ts)
{
  // A manifest with its config snapshot is a few KiB; more than this is not one.
  constexpr std::streamsize kMaxManifestBytes = std::streamsize{ 256 } * 1024;
  std::ifstream in(PathForIo(dir / ("SkyrimDiag_Incident_Crash_" + ts + ".json")), std::ios::binary);
  if (!in) {
    return false;
  }
  std::string text(static_cast<std::size_t>(kMaxManifestBytes), '\0');
  in.read(text.data(), kMaxManifestBytes);
  text.resize(static_cast<std::size_t>(in.gcount()));
  return IsForcedCloseCrashManifest(text);
}

// The crash dumps by count, newest first as collected: the forced-close ones
// under their own limit, the rest under maxCount (RetentionLimits). A
// recapture dump (_Richer, _Full) shares its crash's timestamp and so its
// manifest and its kind.
inline void PruneCrashDumpsFromCollected(
  const std::filesystem::path& dir,
  const std::vector<DatedFile>& dumps,
  std::string_view dumpPrefix,
  std::uint32_t maxCount,
  std::uint32_t maxForcedCloseCount,
  bool deleteWctForTimestamp,
  bool deleteManualWctForTimestamp,
  bool deleteEtlForStem,
  RetentionInventory* inventory = nullptr)
{
  const bool overCount = maxCount != 0 && dumps.size() > static_cast<std::size_t>(maxCount);
  const bool overForcedCloseCount =
    maxForcedCloseCount != 0 && dumps.size() > static_cast<std::size_t>(maxForcedCloseCount);
  if (!overCount && !overForcedCloseCount) {
    return;  // neither kind can be over its limit: no manifest is read
  }

  std::unordered_map<std::string, bool> forcedCloseByTs;
  std::vector<const DatedFile*> crashes;
  std::vector<const DatedFile*> forcedCloses;
  for (const auto& dump : dumps) {
    auto it = forcedCloseByTs.find(dump.ts);
    if (it == forcedCloseByTs.end()) {
      it = forcedCloseByTs.emplace(dump.ts, IsForcedCloseCrashTimestamp(dir, dump.ts)).first;
    }
    (it->second ? forcedCloses : crashes).push_back(&dump);
  }

  auto tsRefs = BuildTimestampRefCounts(dumps);
  const auto prune = [&](const std::vector<const DatedFile*>& kind, std::uint32_t limit) {
    if (limit == 0) {
      return;
    }
    for (std::size_t i = limit; i < kind.size(); i++) {
      RemoveDumpAndArtifacts(
        dir, *kind[i], dumpPrefix, tsRefs, deleteWctForTimestamp, deleteManualWctForTimestamp, deleteEtlForStem, inventory);
    }
  };
  prune(forcedCloses, maxForcedCloseCount);
  prune(crashes, maxCount);
}

inline void PruneEtwTracesFromCollected(
  std::vector<DatedFile> etls, std::uint32_t maxCount, RetentionInventory* inventory)
{
  if (maxCount == 0 || etls.size() <= static_cast<std::size_t>(maxCount)) {
    return;
  }
  std::sort(etls.begin(), etls.end(), [](const DatedFile& a, const DatedFile& b) {
    if (a.ts != b.ts) {
      return a.ts > b.ts;
    }
    return PathPartUtf8(a.path.filename()) < PathPartUtf8(b.path.filename());
  });

  for (std::size_t i = maxCount; i < etls.size(); i++) {
    RemoveCapturedFile(etls[i].path, inventory);
  }
}

// Each dump kind and the files that go with one of its dumps.
struct DumpKindFiles {
  std::string_view prefix;
  bool deleteWctForTimestamp;
  bool deleteManualWctForTimestamp;
  bool deleteEtlForStem;
};

inline constexpr DumpKindFiles kCrashDumpFiles{ kCrashDumpPrefixAscii, false, false, true };
inline constexpr DumpKindFiles kHangDumpFiles{ "SkyrimDiag_Hang_", true, false, true };
inline constexpr DumpKindFiles kManualDumpFiles{ "SkyrimDiag_Manual_", false, true, false };
inline constexpr DumpKindFiles kSecondFaultDumpFiles{ second_fault::kFilePrefix, false, false, false };

// A second fault dump being written (SkyrimDiag_SecondFault_<ts>.dmp.partial)
// is renamed when it is complete. One this old was left by a helper that
// stopped while writing it.
inline constexpr std::chrono::minutes kAbandonedPartialDumpAge{ 10 };

inline void PruneSecondFaultsByCount(
  const std::filesystem::path& dir,
  const std::vector<std::filesystem::path>& files,
  std::uint32_t maxDumps,
  RetentionInventory* inventory)
{
  const auto dumps = CollectFilesByPrefixAndExt(files, kSecondFaultDumpFiles.prefix, ".dmp");
  auto records = CollectFilesByPrefixAndExt(files, kSecondFaultDumpFiles.prefix, ".json");
  std::unordered_set<std::filesystem::path> dumpStems;
  for (const auto& dump : dumps) {
    dumpStems.insert(dump.path.stem());
  }
  std::erase_if(records, [&](const DatedFile& record) {
    // Only the capture record is named as a capture. Other files ending in
    // .json are analysis artifacts and do not take their own place, and a
    // dump's record goes with its dump.
    return dumpStems.contains(record.path.stem());
  });

  auto refs = BuildTimestampRefCounts(dumps);
  if (maxDumps == 0) {
    for (const auto& dump : dumps) {
      RemoveDumpAndArtifacts(dir, dump, kSecondFaultDumpFiles.prefix, refs, false, false, false, inventory);
    }
    // Recording is still enabled when the user disables dump writes.
    maxDumps = second_fault::kDefaultMaxDumps;
  } else {
    records.insert(records.end(), dumps.begin(), dumps.end());
    std::sort(records.begin(), records.end(), [](const DatedFile& a, const DatedFile& b) {
      if (a.ts != b.ts) {
        return a.ts > b.ts;
      }
      return a.path < b.path;
    });
  }
  for (std::size_t i = maxDumps; i < records.size(); ++i) {
    RemoveDumpAndArtifacts(dir, records[i], kSecondFaultDumpFiles.prefix, refs, false, false, false, inventory);
  }
}

// The count limits bound each kind, but a dump of a large load order is
// 0.5-0.9 GB (it holds the code of every loaded module), so the default
// counts alone allow about 40 GB. Past maxTotalBytes the oldest dumps of any
// kind go, with what was written for them: newest first, once one does not
// fit, it and every older one go. Two captures always stay, with every dump
// of their timestamp (a crash recapture, _Full or _Richer, shares its
// crash's):
// - the latest capture, so the folder is never emptied;
// - the newest capture of each kind while it is younger than recentAge, which
//   a viewer may still open after the game exits.
// A newest-of-its-kind that is older (a manual capture from months ago) does
// not hold budget forever. 0 = unlimited.
inline void PruneDumpsOverTotalBytesFromInventory(
  const std::filesystem::path& dir,
  RetentionInventory& snapshot,
  std::uint64_t maxTotalBytes,
  std::chrono::seconds recentAge = std::chrono::hours(24))
{
  if (maxTotalBytes == 0) {
    return;
  }

  struct SizedDump {
    DatedFile dump;
    std::size_t kind = 0;
    std::uint64_t bytes = 0;
  };
  const DumpKindFiles* kinds[] = { &kCrashDumpFiles, &kHangDumpFiles, &kManualDumpFiles };
  std::unordered_map<std::string, std::uint32_t> tsRefs[std::size(kinds)];
  std::string newestOfKind[std::size(kinds)];
  std::vector<SizedDump> all;
  const auto files = snapshot.Remaining(dir);
  auto* inventory = &snapshot;
  for (std::size_t k = 0; k < std::size(kinds); ++k) {
    const auto dumps = CollectFilesByPrefixAndExt(files, kinds[k]->prefix, ".dmp");
    tsRefs[k] = BuildTimestampRefCounts(dumps);
    if (!dumps.empty()) {
      newestOfKind[k] = dumps.front().ts;
    }
    for (const auto& dump : dumps) {
      const auto& stamp = snapshot.files.at(dump.path.filename());
      all.push_back(SizedDump{ dump, k, static_cast<std::uint64_t>(stamp.size) });
    }
  }
  std::sort(all.begin(), all.end(), [](const SizedDump& a, const SizedDump& b) {
    if (a.dump.ts != b.dump.ts) {
      return a.dump.ts > b.dump.ts;
    }
    return PathPartUtf8(a.dump.path.filename()) < PathPartUtf8(b.dump.path.filename());
  });

  const auto latestTs = all.empty() ? std::string{} : all.front().dump.ts;
  const auto now = std::filesystem::file_time_type::clock::now();
  const auto alwaysKept = [&](const SizedDump& entry) {
    if (entry.dump.ts != newestOfKind[entry.kind]) {
      return false;
    }
    if (entry.dump.ts == latestTs) {
      return true;
    }
    return now - snapshot.files.at(entry.dump.path.filename()).lastWrite < recentAge;
  };

  std::uint64_t total = 0;
  std::vector<const SizedDump*> rest;
  for (const auto& entry : all) {
    if (alwaysKept(entry)) {
      total += entry.bytes;
    } else {
      rest.push_back(&entry);
    }
  }
  bool full = false;
  std::vector<const SizedDump*> overLimit;
  for (const auto* entry : rest) {
    if (!full && total + entry->bytes <= maxTotalBytes) {
      total += entry->bytes;
      continue;
    }
    full = true;
    overLimit.push_back(entry);
  }

  // Second faults never displace the other kinds and never get newest
  // protection. Delete them first when there is a budget shortfall. A dump
  // still being written (.dmp.partial) takes its bytes too; one is deleted
  // only once it is old enough to be abandoned.
  auto secondFaultDumps = CollectFilesByPrefixAndExt(files, kSecondFaultDumpFiles.prefix, ".dmp");
  auto secondFaultRefs = BuildTimestampRefCounts(secondFaultDumps);
  const auto partialDumps = CollectFilesByPrefixAndExt(files, kSecondFaultDumpFiles.prefix, ".dmp.partial");
  secondFaultDumps.insert(secondFaultDumps.end(), partialDumps.begin(), partialDumps.end());
  std::stable_sort(secondFaultDumps.begin(), secondFaultDumps.end(), [](const DatedFile& a, const DatedFile& b) {
    return a.ts > b.ts;
  });
  for (const auto& dump : secondFaultDumps) {
    const auto& stamp = snapshot.files.at(dump.path.filename());
    const auto bytes = static_cast<std::uint64_t>(stamp.size);
    if (!full && total + bytes <= maxTotalBytes) {
      total += bytes;
      continue;
    }
    full = true;
    if (EndsWith(PathPartUtf8(dump.path.filename()), ".dmp.partial")) {
      if (now - stamp.lastWrite >= kAbandonedPartialDumpAge) {
        RemoveCapturedFile(dump.path, inventory);
      }
      continue;
    }
    RemoveDumpAndArtifacts(dir, dump, kSecondFaultDumpFiles.prefix, secondFaultRefs, false, false, false, inventory);
  }
  for (const auto* entry : overLimit) {
    const auto& kind = *kinds[entry->kind];
    RemoveDumpAndArtifacts(
      dir,
      entry->dump,
      kind.prefix,
      tsRefs[entry->kind],
      kind.deleteWctForTimestamp,
      kind.deleteManualWctForTimestamp,
      kind.deleteEtlForStem,
      inventory);
  }
}

inline void PruneDumpsOverTotalBytes(
  const std::filesystem::path& dir,
  std::uint64_t maxTotalBytes,
  std::chrono::seconds recentAge = std::chrono::hours(24))
{
  if (maxTotalBytes == 0) {
    return;
  }

  RetentionInventory snapshot;
  CollectRegularFiles(dir, &snapshot);
  PruneDumpsOverTotalBytesFromInventory(dir, snapshot, maxTotalBytes, recentAge);
}

// Only enter an actual cache directory. A junction under the cache root
// may lead to a different output folder, with its own set of live dumps.
inline bool IsRetentionDirectory(const std::filesystem::path& path)
{
#ifdef _WIN32
  BY_HANDLE_FILE_INFORMATION info{};
  return long_path_detail::QueryByHandle(PathForIo(path), &info, FILE_FLAG_OPEN_REPARSE_POINT) &&
    (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == FILE_ATTRIBUTE_DIRECTORY;
#else
  std::error_code ec;
  return std::filesystem::symlink_status(path, ec).type() == std::filesystem::file_type::directory && !ec;
#endif
}

inline bool IsAnalysisCopyName(std::string_view name)
{
  for (const auto base : { "Summary.json", "Report.txt", "Blackbox.jsonl", "Wct.json" }) {
    if (name == base) {
      return true;
    }
    if (!name.starts_with(base)) {
      continue;
    }
    name.remove_prefix(std::char_traits<char>::length(base));
    // AtomicWriteFile uses .tmp.<PID>.<tick>.<counter>.
    if (!name.starts_with(".tmp.")) {
      return false;
    }
    name.remove_prefix(5);
    for (int i = 0; i < 3; ++i) {
      const auto end = name.find_first_not_of("0123456789");
      if (name.empty() || end == 0) {
        return false;
      }
      if (i == 2) {
        return end == std::string_view::npos;
      }
      if (end == std::string_view::npos || name[end] != '.') {
        return false;
      }
      name.remove_prefix(end + 1);
    }
  }
  return false;
}

// .skydiag-analysis/<sha256>/<size>.<mtime>/ is orphaned if no local
// dump has the recorded size. Reuse the inventory taken after pruning.
// Never recursively delete a generation or enter .skydiag-triage.
inline void PruneOrphanedAnalysisCaches(
  const std::filesystem::path& outBase,
  const RetentionInventory& inventory,
  std::chrono::seconds minAge = std::chrono::hours(24))
{
  if (!inventory.complete) {
    return;
  }
  std::unordered_set<std::uint64_t> dumpSizes;
  std::unordered_set<std::string> dumpStems;
  for (const auto& [file, stamp] : inventory.files) {
    const auto ext = PathPartUtf8(file.extension());
    if (ext.size() == 4 && ext[0] == '.' && (ext[1] == 'd' || ext[1] == 'D') &&
        (ext[2] == 'm' || ext[2] == 'M') && (ext[3] == 'p' || ext[3] == 'P')) {
      dumpSizes.insert(static_cast<std::uint64_t>(stamp.size));
      dumpStems.insert(PathPartUtf8(file.stem()));
    }
  }
  const auto now = std::filesystem::file_time_type::clock::now();
  const auto oldEnough = [&](const DirectoryEntryForIo& entry) {
    return entry.lastWrite.has_value() && now - *entry.lastWrite >= minAge;
  };

  const auto cacheBase = PathForIo(outBase, 168);
  const auto analysisBase = cacheBase / ".skydiag-analysis";
  std::error_code ec;
  if (IsRetentionDirectory(analysisBase)) {
    for (const auto& identity : ListDirectoryForIo(analysisBase, ec)) {
      const auto hash = PathPartUtf8(identity.path.filename());
      if (!identity.directory || hash.size() != 64 ||
          hash.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos ||
          !IsRetentionDirectory(identity.path)) {
        continue;
      }
      std::error_code listEc;
      bool pruned = false;
      for (const auto& generation : ListDirectoryForIo(identity.path, listEc)) {
        const auto key = PathPartUtf8(generation.path.filename());
        if (key.size() != 33 || key[16] != '.' || !generation.directory || !oldEnough(generation)) {
          continue;
        }
        std::uint64_t size = 0, time = 0;
        const auto a = std::from_chars(key.data(), key.data() + 16, size, 16);
        const auto b = std::from_chars(key.data() + 17, key.data() + 33, time, 16);
        if (a.ec != std::errc{} || a.ptr != key.data() + 16 ||
            b.ec != std::errc{} || b.ptr != key.data() + 33 ||
            dumpSizes.count(size) != 0 || !IsRetentionDirectory(generation.path)) {
          continue;
        }
        RetentionInventory artifacts;
        const auto files = CollectRegularFiles(generation.path, &artifacts);
        if (!artifacts.complete) {
          continue;
        }
        for (const auto& file : files) {
          if (IsAnalysisCopyName(PathPartUtf8(file.filename())) &&
              now - artifacts.files.at(file.filename()).lastWrite >= minAge) {
            RemoveCapturedFile(file, &artifacts);
          }
        }
        // remove() only succeeds on an empty directory. Keep nested folders,
        // notes, and files that appeared since the listing.
        if (std::filesystem::remove(PathForIo(generation.path), ec)) {
          pruned = true;
        }
      }
      if (pruned) {
        std::filesystem::remove(PathForIo(identity.path), ec);
      }
    }
  }

  const auto locksBase = cacheBase / ".skydiag-locks";
  if (!IsRetentionDirectory(locksBase)) {
    return;
  }
  RetentionInventory locks;
  for (const auto& lock : CollectRegularFiles(locksBase, &locks)) {
    const auto name = PathPartUtf8(lock.filename());
    const auto& stamp = locks.files.at(lock.filename());
    if (!EndsWith(name, ".lock") || stamp.size != 0 || now - stamp.lastWrite < minAge) {
      continue;
    }
    const auto stem = name.substr(0, name.size() - 5);
    const auto ts = TryExtractTimestampToken(stem);
    if (!ts || dumpStems.count(stem) != 0) {
      continue;
    }
    for (const auto prefix : { kCrashDumpFiles.prefix, kHangDumpFiles.prefix, kManualDumpFiles.prefix,
                               kSecondFaultDumpFiles.prefix }) {
      if (IsManagedCaptureStem(stem, prefix, *ts)) {
        // A running analyzer holds the file open exclusively.
        RemoveCapturedFile(lock, &locks);
        break;
      }
    }
  }
}

// Files a helper leaves behind when it stops (or is killed) in the middle of
// something:
// - SkyrimDiag_Released_<ts>.dmp, the dump of a released crash held until
//   the release is settled. A helper holds one at a time, its newest, so the
//   newest is kept for a day and every older one goes.
// - SkyrimDiag_Crash_<ts>.dmp.full.tmp, left by a helper of v0.2.68 to
//   v0.2.75 that stopped while writing a crash dump again at the configured
//   size. Nothing writes one since ADR-0031 took that rewrite out; the ones
//   older than partialMinAge go (the age is from when a rewrite could still
//   be in progress).
// - SkyrimDiag_SecondFault_<ts>.dmp.partial, a second fault dump (ADR-0036)
//   whose helper stopped while writing it (kAbandonedPartialDumpAge).
// - SkyrimDiag_CrashRearm_<...>.marker, a crash generation signaled again for
//   a restarted helper (HelperMain RearmFrozenCrashFromEarlierHelper),
//   deleted when its game exits. A day old, that game is long gone.
// - SkyrimDiag_CrashBucketStats.json.corrupt.<ts> (UpdateCrashBucketStats)
//   and crash_history.json.corrupt.<ts> (the analyzer's history), a file
//   that did not parse, kept as it was; one more came with every failure.
//   The newest is kept for a day, as a held dump.
inline void PruneHelperLeftovers(
  const std::vector<std::filesystem::path>& files,
  std::chrono::seconds heldMaxAge = std::chrono::hours(24),
  std::chrono::seconds partialMinAge = std::chrono::minutes(10),
  RetentionInventory* inventory = nullptr)
{
  const auto now = std::filesystem::file_time_type::clock::now();
  const auto olderThan = [&](const std::filesystem::path& path, std::chrono::seconds age) {
    std::error_code timeEc;
    const auto written = LastWriteTimeForIo(path, timeEc);
    return !timeEc && now - written >= age;
  };

  const auto keepNewestForADay = [&](const std::vector<std::filesystem::path>& newestFirst) {
    for (std::size_t i = 0; i < newestFirst.size(); ++i) {
      if (i > 0 || olderThan(newestFirst[i], heldMaxAge)) {
        RemoveCapturedFile(newestFirst[i], inventory);
      }
    }
  };
  std::vector<std::filesystem::path> released;
  for (const auto& dump : CollectFilesByPrefixAndExt(files, "SkyrimDiag_Released_", ".dmp")) {
    released.push_back(dump.path);
  }
  keepNewestForADay(released);
  for (const char* prefix : { "SkyrimDiag_CrashBucketStats.json.corrupt.", "crash_history.json.corrupt." }) {
    std::vector<std::filesystem::path> copies;
    for (const auto& file : files) {
      const auto name = PathPartUtf8(file.filename());
      if (!StartsWith(name, prefix)) {
        continue;
      }
      const auto stamp = std::string_view(name).substr(std::char_traits<char>::length(prefix));
      const bool utc = stamp.size() == 16 && stamp[8] == 'T' && stamp[15] == 'Z' &&
        stamp.substr(0, 8).find_first_not_of("0123456789") == std::string_view::npos &&
        stamp.substr(9, 6).find_first_not_of("0123456789") == std::string_view::npos;
      if (utc || TryExtractTimestampToken(stamp) == stamp) {
        copies.push_back(file);
      }
    }
    // The <ts> suffix sorts by time.
    std::sort(copies.begin(), copies.end(), [](const auto& a, const auto& b) {
      return PathPartUtf8(a.filename()) > PathPartUtf8(b.filename());
    });
    keepNewestForADay(copies);
  }
  for (const auto& file : files) {
    const auto name = PathPartUtf8(file.filename());
    const auto managedPartial = [&](std::string_view ext) {
      if (!EndsWith(name, ext)) {
        return false;
      }
      const auto stem = std::string_view(name).substr(0, name.size() - ext.size());
      const auto ts = TryExtractTimestampToken(stem);
      if (!ts) {
        return false;
      }
      for (const auto prefix : {kCrashDumpFiles.prefix, kHangDumpFiles.prefix, kManualDumpFiles.prefix,
                                kSecondFaultDumpFiles.prefix, std::string_view("SkyrimDiag_Released_")}) {
        if (IsManagedCaptureStem(stem, prefix, *ts)) {
          return true;
        }
      }
      return false;
    };
    constexpr std::string_view markerPrefix = "SkyrimDiag_CrashRearm_";
    const auto marker = std::string_view(name);
    const bool staleMarker = marker.starts_with(markerPrefix) && marker.ends_with(".marker") &&
      marker.size() > markerPrefix.size() + 7 &&
      marker.substr(markerPrefix.size(), marker.size() - markerPrefix.size() - 7)
        .find_first_not_of("_0123456789") == std::string_view::npos && olderThan(file, heldMaxAge);
    if ((StartsWith(name, kCrashDumpPrefixAscii) && managedPartial(".dmp.full.tmp") && olderThan(file, partialMinAge)) ||
        (managedPartial(".dmp.partial") && olderThan(file, kAbandonedPartialDumpAge)) || staleMarker) {
      RemoveCapturedFile(file, inventory);
    }
  }
}

inline void ApplyRetentionToOutputDir(const std::filesystem::path& outBase, const RetentionLimits& limits)
{
  if (outBase.empty()) {
    return;
  }
  if (!IsDirectoryForIo(outBase)) {
    return;
  }

  RetentionInventory inventory;
  const auto files = CollectRegularFiles(outBase, &inventory);
  const auto pruneByCount = [&](const DumpKindFiles& kind, std::uint32_t maxCount) {
    PruneDumpFilesFromCollected(
      outBase,
      CollectFilesByPrefixAndExt(files, kind.prefix, ".dmp"),
      kind.prefix,
      maxCount,
      kind.deleteWctForTimestamp,
      kind.deleteManualWctForTimestamp,
      kind.deleteEtlForStem, &inventory);
  };
  PruneCrashDumpsFromCollected(
    outBase,
    CollectFilesByPrefixAndExt(files, kCrashDumpFiles.prefix, ".dmp"),
    kCrashDumpFiles.prefix,
    limits.maxCrashDumps,
    limits.maxForcedCloseCrashDumps,
    kCrashDumpFiles.deleteWctForTimestamp,
    kCrashDumpFiles.deleteManualWctForTimestamp,
    kCrashDumpFiles.deleteEtlForStem, &inventory);
  pruneByCount(kHangDumpFiles, limits.maxHangDumps);
  pruneByCount(kManualDumpFiles, limits.maxManualDumps);
  PruneSecondFaultsByCount(outBase, files, limits.maxSecondFaultDumps, &inventory);
  PruneDumpsOverTotalBytesFromInventory(outBase, inventory, static_cast<std::uint64_t>(limits.maxTotalDumpGB) << 30u);

  // The steps above deleted dumps with their traces; a trace already gone
  // must not take one of the MaxEtwTraces places.
  const auto remaining = inventory.Remaining(outBase);
  auto etls = CollectFilesByPrefixAndExt(remaining, "SkyrimDiag_Hang_", ".etl");
  auto crashEtls = CollectFilesByPrefixAndExt(remaining, kCrashDumpPrefixAscii, ".etl");
  etls.insert(etls.end(), crashEtls.begin(), crashEtls.end());
  PruneEtwTracesFromCollected(std::move(etls), limits.maxEtwTraces, &inventory);

  PruneHelperLeftovers(remaining, std::chrono::hours(24), kAbandonedPartialDumpAge, &inventory);
  PruneOrphanedAnalysisCaches(outBase, inventory);
}

}  // namespace skydiag::helper
