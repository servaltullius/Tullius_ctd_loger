#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "SkyrimDiagSecondFault.h"

#include "SkyrimDiagHelper/CrashArtifactNames.h"
#include "SkyrimDiagHelper/RegularFileStamp.h"
#include "SkyrimDiagLongPath.h"

namespace skydiag::helper {

// path::string() converts through the ANSI code page: it substitutes '?' for
// characters it cannot represent and can throw when that code page is UTF-8.
// path::u8string() throws on an unpaired UTF-16 surrogate, which an NTFS name
// can hold. The output folder can hold any file a user drops there, so encode
// UTF-8 by hand with U+FFFD for a broken surrogate; this never throws. The
// names retention manages are all ASCII.
inline std::string PathPartUtf8(const std::filesystem::path& part)
{
  const auto& native = part.native();
  std::string out;
  out.reserve(native.size());
  if constexpr (sizeof(std::filesystem::path::value_type) == 1) {
    for (const auto c : native) {
      out.push_back(static_cast<char>(c));
    }
  } else {
    for (std::size_t i = 0; i < native.size(); ++i) {
      std::uint32_t cp = static_cast<std::uint16_t>(native[i]);
      if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1u < native.size()) {
        const std::uint32_t low = static_cast<std::uint16_t>(native[i + 1u]);
        if (low >= 0xDC00u && low <= 0xDFFFu) {
          cp = 0x10000u + ((cp - 0xD800u) << 10u) + (low - 0xDC00u);
          ++i;
        } else {
          cp = 0xFFFDu;
        }
      } else if (cp >= 0xD800u && cp <= 0xDFFFu) {
        cp = 0xFFFDu;
      }
      if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
      } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
      } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
      } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
      }
    }
  }
  return out;
}

inline bool StartsWith(std::string_view s, std::string_view prefix)
{
  return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

inline bool EndsWith(std::string_view s, std::string_view suffix)
{
  return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

inline std::optional<std::string> TryExtractTimestampToken(std::string_view s)
{
  // Search for pattern: YYYYMMDD_HHMMSS (15 chars)
  // Optional precision suffix is supported: YYYYMMDD_HHMMSS_<digits>
  // (e.g., milliseconds as YYYYMMDD_HHMMSS_123).
  auto is_digits = [](std::string_view v) {
    for (const char c : v) {
      const unsigned char uc = static_cast<unsigned char>(c);
      if (!std::isdigit(uc)) {
        return false;
      }
    }
    return true;
  };

  std::optional<std::string> best;
  for (std::size_t i = 0; i + 15 <= s.size(); i++) {
    const std::string_view date = s.substr(i, 8);
    if (!is_digits(date)) {
      continue;
    }
    if (s[i + 8] != '_') {
      continue;
    }
    const std::string_view time = s.substr(i + 9, 6);
    if (!is_digits(time)) {
      continue;
    }
    std::size_t tokenLen = 15;
    const std::size_t suffixSep = i + tokenLen;
    if (suffixSep < s.size() && s[suffixSep] == '_') {
      std::size_t suffixEnd = suffixSep + 1;
      while (suffixEnd < s.size()) {
        const unsigned char uc = static_cast<unsigned char>(s[suffixEnd]);
        if (!std::isdigit(uc)) {
          break;
        }
        suffixEnd++;
      }
      if (suffixEnd > suffixSep + 1) {
        tokenLen = suffixEnd - i;
      }
    }

    best = std::string(s.substr(i, tokenLen));
  }
  return best;
}

struct DatedFile {
  std::filesystem::path path;
  std::string ts;
};

// A sweep may run while the helper and analyzer are still writing. Only a
// regular file in the original inventory, with unchanged metadata, is ours to
// prune. Index by native filename so long and plain directory names agree.
struct RetentionInventory
{
  std::unordered_map<std::filesystem::path, RegularFileStamp> files;
  bool complete = false;

  // Every phase uses the same listing minus files we actually removed.
  // A new arrival during the sweep is only considered on the next pass.
  std::vector<std::filesystem::path> Remaining(const std::filesystem::path& dir) const
  {
    std::vector<std::filesystem::path> paths;
    paths.reserve(files.size());
    for (const auto& entry : files) {
      paths.push_back(dir / entry.first);
    }
    return paths;
  }
};

inline bool RemoveCapturedFile(const std::filesystem::path& file, RetentionInventory* inventory)
{
  if (!inventory) return RemoveRegularFile(file, nullptr);
  const auto it = inventory->files.find(file.filename());
  if (it == inventory->files.end() || !RemoveRegularFile(file, &it->second)) {
    return false;
  }
  inventory->files.erase(it);
  return true;
}

inline std::vector<std::filesystem::path> CollectRegularFiles(
  const std::filesystem::path& dir, RetentionInventory* inventory = nullptr)
{
  std::vector<std::filesystem::path> files;
  std::error_code iterEc;
  const auto entries = ListDirectoryForIo(dir, iterEc);
  if (inventory) {
    inventory->files.clear();
    inventory->complete = !iterEc;
    inventory->files.reserve(entries.size());
  }
  if (iterEc) {
    return files;
  }
  for (const auto& entry : entries) {
    if (entry.directory) {
      continue;
    }
    const auto stamp = ReadRegularFileStamp(entry.path);
    if (!stamp || (entry.lastWrite && (*entry.lastWrite != stamp->lastWrite || entry.size != stamp->size))) {
      if (inventory) inventory->complete = false;
      continue;
    }
    if (inventory) {
      inventory->files.emplace(entry.path.filename(), *stamp);
    }
    files.push_back(entry.path);
  }
  return files;
}

inline bool IsManagedCaptureStem(std::string_view stem, std::string_view prefix, std::string_view ts)
{
  if (!stem.starts_with(prefix) || (ts.size() != 15 && ts.size() != 19)) {
    return false;
  }
  stem.remove_prefix(prefix.size());
  if (!stem.starts_with(ts)) {
    return false;
  }
  stem.remove_prefix(ts.size());
  if (stem.empty()) {
    return true;
  }
  if (prefix == kCrashDumpPrefixAscii) {
    return stem == "_Richer" || stem == "_Full";
  }
  return prefix == second_fault::kFilePrefix && stem.size() > 1 && stem[0] == '-' &&
         stem.find_first_not_of("0123456789", 1) == std::string_view::npos;
}

inline std::string_view IncidentKindForDumpPrefix(std::string_view dumpPrefix)
{
  if (dumpPrefix == kCrashDumpPrefixAscii) {
    return "Crash";
  }
  if (dumpPrefix == "SkyrimDiag_Hang_") {
    return "Hang";
  }
  if (dumpPrefix == "SkyrimDiag_Manual_") {
    return "Manual";
  }
  return {};
}

inline std::vector<DatedFile> CollectFilesByPrefixAndExt(
  const std::vector<std::filesystem::path>& files,
  std::string_view prefix,
  std::string_view ext)
{
  std::vector<DatedFile> out;
  for (const auto& p : files) {
    const auto name = PathPartUtf8(p.filename());
    if (!StartsWith(name, prefix) || !EndsWith(name, ext)) {
      continue;
    }

    const auto stem = std::string_view(name).substr(0, name.size() - ext.size());
    auto tsOpt = TryExtractTimestampToken(stem);
    if (!tsOpt || !IsManagedCaptureStem(stem, prefix, *tsOpt)) {
      continue;
    }
    out.push_back(DatedFile{ p, *tsOpt });
  }

  std::sort(out.begin(), out.end(), [](const DatedFile& a, const DatedFile& b) {
    if (a.ts != b.ts) {
      return a.ts > b.ts;
    }
    return PathPartUtf8(a.path.filename()) < PathPartUtf8(b.path.filename());
  });
  return out;
}

}  // namespace skydiag::helper
