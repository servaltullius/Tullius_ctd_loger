#include "CrashLogger.h"
#include "AnalyzerScoringPolicy.h"
#include "CrashLoggerParseCore.h"
#include "MinidumpUtil.h"
#include "Mo2Index.h"
#include "Utf.h"

#include <Windows.h>

#include <KnownFolders.h>
#include <ShlObj.h>

#include <algorithm>
#include <filesystem>
#include <limits>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace skydiag::dump_tool {
namespace {

using minidump::WideLower;
using internal::CanonicalizeCrashLoggerModule;
using minidump::IsSystemishModule;
using minidump::IsGameExeModule;
using minidump::IsExternalSoftwareModule;

// One spelling per folder: "...\SKSE\" from CrashLogger.ini and the default
// "...\SKSE" must not be searched twice, or the same log competes with itself
// and the pairing turns ambiguous (review L17).
std::wstring CrashLoggerDirectoryKey(const std::filesystem::path& dir)
{
  std::wstring key = WideLower(dir.lexically_normal().wstring());
  while (key.size() > 3 && (key.back() == L'\\' || key.back() == L'/')) {
    key.pop_back();
  }
  return key;
}

struct NormalizedCrashLoggerFrameSignals
{
  std::vector<std::wstring> probable_modules_in_order;
  std::vector<std::size_t> probable_frame_depths;
  std::vector<bool> probable_frame_is_thread_entry_hook;  // ThreadEntryHooks.h
  std::vector<bool> probable_frame_in_system_named_mod;   // ENB/ReShade d3d11.dll, dxgi.dll
};

enum class DumpIncidentKind {
  kUnknown,
  kCrash,
  kThreadDump,
};

DumpIncidentKind ClassifyDumpIncidentKind(const std::filesystem::path& dumpPath)
{
  const std::wstring lower = WideLower(dumpPath.stem().wstring());
  if (lower.find(L"_crash_") != std::wstring::npos || lower.starts_with(L"crash-") ||
      lower.starts_with(L"crash_")) {
    return DumpIncidentKind::kCrash;
  }
  if (lower.find(L"_hang_") != std::wstring::npos || lower.find(L"_manual_") != std::wstring::npos ||
      lower.find(L"thread") != std::wstring::npos || lower.starts_with(L"hang-") ||
      lower.starts_with(L"hang_")) {
    return DumpIncidentKind::kThreadDump;
  }
  return DumpIncidentKind::kUnknown;
}

bool IsKnownArtifactKindMismatch(
  DumpIncidentKind dumpKind,
  crashlogger_core::CrashLoggerArtifactKind artifactKind)
{
  if (dumpKind == DumpIncidentKind::kCrash) {
    return artifactKind == crashlogger_core::CrashLoggerArtifactKind::kThreadDump;
  }
  if (dumpKind == DumpIncidentKind::kThreadDump) {
    return artifactKind == crashlogger_core::CrashLoggerArtifactKind::kCrash;
  }
  return false;
}

NormalizedCrashLoggerFrameSignals BuildNormalizedCrashLoggerFrameSignals(
  const crashlogger_core::CrashLoggerFrameSignals& raw,
  const std::unordered_map<std::wstring, std::wstring>& canonicalByFilenameLower)
{
  NormalizedCrashLoggerFrameSignals normalized{};
  normalized.probable_modules_in_order.reserve(raw.probable_modules_in_order.size());
  normalized.probable_frame_depths = raw.probable_frame_depths;
  while (normalized.probable_frame_depths.size() < raw.probable_modules_in_order.size()) {
    normalized.probable_frame_depths.push_back(normalized.probable_frame_depths.size());
  }
  normalized.probable_frame_is_thread_entry_hook = raw.probable_frame_is_thread_entry_hook;
  normalized.probable_frame_is_thread_entry_hook.resize(raw.probable_modules_in_order.size(), false);
  normalized.probable_frame_in_system_named_mod = raw.probable_frame_in_system_named_mod;
  normalized.probable_frame_in_system_named_mod.resize(raw.probable_modules_in_order.size(), false);
  for (const auto& module : raw.probable_modules_in_order) {
    normalized.probable_modules_in_order.push_back(CanonicalizeCrashLoggerModule(module, canonicalByFilenameLower));
  }
  return normalized;
}

std::optional<std::wstring> TryGetDocumentsKnownFolder()
{
  PWSTR path = nullptr;
  const HRESULT hr = SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_DEFAULT, nullptr, &path);
  if (FAILED(hr) || !path) {
    return std::nullopt;
  }
  std::wstring out(path);
  CoTaskMemFree(path);
  return out;
}

std::uint64_t FileTimeToU64(const FILETIME& ft)
{
  ULARGE_INTEGER u{};
  u.LowPart = ft.dwLowDateTime;
  u.HighPart = ft.dwHighDateTime;
  return static_cast<std::uint64_t>(u.QuadPart);
}

std::uint64_t AbsDiffU64(std::uint64_t a, std::uint64_t b)
{
  return (a > b) ? (a - b) : (b - a);
}

bool TryGetFileLastWriteTimeU64(const std::wstring& path, std::uint64_t& out, std::wstring* err)
{
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
    if (err) *err = L"GetFileAttributesExW failed: " + std::to_wstring(GetLastError());
    return false;
  }
  out = FileTimeToU64(fad.ftLastWriteTime);
  if (err) err->clear();
  return true;
}

// A time read from a file name is local time: as a UTC FILETIME, or nullopt
// when Windows cannot convert it (Feb 30, say).
std::optional<std::uint64_t> LocalTimestampToFileTimeUtc(const crashlogger_core::ParsedTimestamp& ts)
{
  SYSTEMTIME local{};
  local.wYear = static_cast<WORD>(ts.year);
  local.wMonth = static_cast<WORD>(ts.month);
  local.wDay = static_cast<WORD>(ts.day);
  local.wHour = static_cast<WORD>(ts.hour);
  local.wMinute = static_cast<WORD>(ts.minute);
  local.wSecond = static_cast<WORD>(ts.second);

  SYSTEMTIME utc{};
  if (!TzSpecificLocalTimeToSystemTime(nullptr, &local, &utc)) {
    return std::nullopt;
  }

  FILETIME ft{};
  if (!SystemTimeToFileTime(&utc, &ft)) {
    return std::nullopt;
  }
  return FileTimeToU64(ft);
}

// YYYYMMDD_HHMMSS (our dumps). The parsers are crashlogger_core's, which the
// tests cover; this file kept its own copies before.
std::optional<std::uint64_t> TryParseLocalTimestampInFilenameToFileTimeUtc(std::wstring_view stem)
{
  const auto ts = crashlogger_core::TryExtractCompactTimestampFromStem(stem);
  return ts ? LocalTimestampToFileTimeUtc(*ts) : std::nullopt;
}

// YYYY-MM-DD-HH-MM-SS (Crash Logger's logs).
std::optional<std::uint64_t> TryParseCrashLoggerTimestampInFilenameToFileTimeUtc(std::wstring_view stem)
{
  const auto ts = crashlogger_core::TryExtractDashedTimestampFromStem(stem);
  return ts ? LocalTimestampToFileTimeUtc(*ts) : std::nullopt;
}

std::uint64_t BestEffortDumpTimestampFileTimeUtc(const std::filesystem::path& dumpPath)
{
  const std::wstring stem = dumpPath.stem().wstring();
  if (auto ft = TryParseLocalTimestampInFilenameToFileTimeUtc(stem)) {
    return *ft;
  }

  std::uint64_t ft = 0;
  std::wstring ignored;
  if (TryGetFileLastWriteTimeU64(dumpPath.wstring(), ft, &ignored)) {
    return ft;
  }

  // Fall back to "now" (should be rare).
  FILETIME now{};
  GetSystemTimeAsFileTime(&now);
  return FileTimeToU64(now);
}

enum class LogReadMode { kPrefix, kWhole };

std::optional<std::string> ReadLogBytes(
  const std::filesystem::path& path, std::uint64_t maxBytes, LogReadMode mode, std::wstring* err)
{
  HANDLE file = CreateFileW(
    path.c_str(),
    GENERIC_READ,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL,
    nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    if (err) *err = L"CreateFileW failed: " + std::to_wstring(GetLastError());
    return std::nullopt;
  }

  std::size_t bytes = static_cast<std::size_t>(maxBytes);
  if (mode == LogReadMode::kWhole) {
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(file, &sz) || sz.QuadPart <= 0) {
      const DWORD le = GetLastError();
      CloseHandle(file);
      if (err) *err = L"GetFileSizeEx failed: " + std::to_wstring(le);
      return std::nullopt;
    }
    if (maxBytes > 0u && static_cast<std::uint64_t>(sz.QuadPart) > maxBytes) {
      CloseHandle(file);
      if (err) {
        *err = L"File exceeds size limit (" + std::to_wstring(sz.QuadPart) + L" > " +
          std::to_wstring(maxBytes) + L" bytes)";
      }
      return std::nullopt;
    }
    bytes = static_cast<std::size_t>(sz.QuadPart);
  }

  std::string out(bytes, '\0');
  std::size_t off = 0;
  while (off < out.size()) {
    DWORD got = 0;
    const DWORD want = static_cast<DWORD>(std::min<std::size_t>(out.size() - off, 1u << 20));
    if (!ReadFile(file, out.data() + off, want, &got, nullptr)) {
      const DWORD le = GetLastError();
      CloseHandle(file);
      if (err) *err = L"ReadFile failed: " + std::to_wstring(le);
      return std::nullopt;
    }
    off += got;
    if (got == 0 || mode == LogReadMode::kPrefix) {
      break;
    }
  }

  CloseHandle(file);
  out.resize(off);
  if (err) err->clear();
  return out;
}

bool LooksLikeCrashLoggerLogText(std::string_view utf8Prefix)
{
  return crashlogger_core::LooksLikeCrashLoggerLogTextCore(utf8Prefix);
}

std::vector<std::filesystem::path> BuildCrashLoggerCandidateDirs(
  const std::optional<std::filesystem::path>& mo2BaseDir, std::unordered_set<std::wstring>& viewerDirs)
{
  std::vector<std::filesystem::path> dirs;
  std::error_code ec;

  // Documents\My Games\...\SKSE
  if (auto docs = TryGetDocumentsKnownFolder()) {
    const std::filesystem::path docRoot(*docs);
    const std::filesystem::path se = docRoot / L"My Games" / L"Skyrim Special Edition" / L"SKSE";
    // GOG and Epic keep their documents under their own folder names.
    const std::filesystem::path gog = docRoot / L"My Games" / L"Skyrim Special Edition GOG" / L"SKSE";
    const std::filesystem::path epic = docRoot / L"My Games" / L"Skyrim Special Edition EPIC" / L"SKSE";
    const std::filesystem::path vr = docRoot / L"My Games" / L"Skyrim VR" / L"SKSE";

    const std::filesystem::path variants[] = {
      se,
      se / L"CrashLogger",
      se / L"CrashLogs",
      se / L"Crashlogs",
      gog,
      gog / L"CrashLogger",
      gog / L"CrashLogs",
      gog / L"Crashlogs",
      epic,
      epic / L"CrashLogger",
      epic / L"CrashLogs",
      epic / L"Crashlogs",
      vr,
      vr / L"CrashLogger",
      vr / L"CrashLogs",
      vr / L"Crashlogs",
    };
    for (const auto& d : variants) {
      if (std::filesystem::is_directory(d, ec)) {
        dirs.push_back(d);
      }
    }
  }

  // The viewer can enumerate the adjacent folder and these standard
  // directories without learning the user's MO2 or custom absolute paths.
  for (const auto& dir : dirs) {
    viewerDirs.insert(CrashLoggerDirectoryKey(dir));
  }

  // MO2 base (optional): <base>\overwrite\... and <base>\profiles\<name>\...
  if (mo2BaseDir) {
    const std::filesystem::path& base = *mo2BaseDir;
    const std::filesystem::path overwrite = base / L"overwrite";
    const std::filesystem::path profiles = base / L"profiles";

    const std::filesystem::path owVariants[] = {
      overwrite / L"SKSE",
      overwrite / L"SKSE" / L"CrashLogger",
      overwrite / L"SKSE" / L"CrashLogs",
      overwrite / L"SKSE" / L"Crashlogs",
    };
    for (const auto& d : owVariants) {
      if (std::filesystem::is_directory(d, ec)) {
        dirs.push_back(d);
      }
    }

    if (std::filesystem::is_directory(profiles, ec)) {
      // increment(ec): the range-for's operator++ throws when a folder becomes
      // unreadable mid-scan, and a failed check no longer ends the scan.
      for (std::filesystem::directory_iterator it(profiles, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& ent = *it;
        if (!ent.is_directory(ec)) {
          continue;
        }
        const auto& p = ent.path();
        const std::filesystem::path pv[] = {
          p / L"SKSE",
          p / L"SKSE" / L"CrashLogger",
          p / L"SKSE" / L"CrashLogs",
          p / L"SKSE" / L"Crashlogs",
        };
        for (const auto& d : pv) {
          if (std::filesystem::is_directory(d, ec)) {
            dirs.push_back(d);
          }
        }
      }
    }
  }

  return dirs;
}

std::optional<std::filesystem::path> TryFindCrashLoggerIniPath(
  const Mo2Index* mo2Index,
  const std::optional<std::filesystem::path>& gameRootDir,
  const Mo2FolderCache* mo2FolderCache)
{
  std::error_code ec;

  const auto tryPath = [&](const std::filesystem::path& p) -> std::optional<std::filesystem::path> {
    if (p.empty()) {
      return std::nullopt;
    }
    if (std::filesystem::is_regular_file(p, ec)) {
      return p;
    }
    return std::nullopt;
  };

  const std::filesystem::path relVariants[] = {
    std::filesystem::path(L"SKSE") / L"Plugins" / L"CrashLogger.ini",
    std::filesystem::path(L"Data") / L"SKSE" / L"Plugins" / L"CrashLogger.ini",
  };

  // MO2: overwrite wins, then enabled mods by priority (winner-first ordering).
  if (mo2Index) {
    for (const auto& rel : relVariants) {
      if (auto p = tryPath(mo2Index->overwriteDir / rel)) {
        return p;
      }
    }
    const auto findPresence = [&](const wchar_t* key) -> const std::vector<std::uint8_t>* {
      if (!mo2FolderCache) {
        return nullptr;
      }
      const auto it = mo2FolderCache->presence.find(key);
      if (it == mo2FolderCache->presence.end() || it->second.size() != mo2Index->modDirs.size()) {
        return nullptr;
      }
      return &it->second;
    };
    const auto* sksePresence = findPresence(L"skse");
    const auto* sksePluginsPresence = findPresence(L"skse\\plugins");
    const auto* dataPresence = findPresence(L"data");
    const auto* dataSksePresence = findPresence(L"data\\skse");
    const auto* dataSksePluginsPresence = findPresence(L"data\\skse\\plugins");
    const auto knownAbsent = [](const std::vector<std::uint8_t>* presence, std::size_t idx) {
      return presence && (*presence)[idx] == 2u;
    };

    for (std::size_t i = 0; i < mo2Index->modDirs.size(); ++i) {
      const auto& modDir = mo2Index->modDirs[i];
      if (!knownAbsent(sksePresence, i) && !knownAbsent(sksePluginsPresence, i)) {
        if (auto p = tryPath(modDir / relVariants[0])) {
          return p;
        }
      }
      if (!knownAbsent(dataPresence, i) && !knownAbsent(dataSksePresence, i) &&
          !knownAbsent(dataSksePluginsPresence, i)) {
        if (auto p = tryPath(modDir / relVariants[1])) {
          return p;
        }
      }
    }
  }

  // Non-MO2 / fallback: game root Data/SKSE/Plugins/CrashLogger.ini.
  if (gameRootDir) {
    if (auto p = tryPath((*gameRootDir) / L"Data" / L"SKSE" / L"Plugins" / L"CrashLogger.ini")) {
      return p;
    }
  }

  return std::nullopt;
}

std::optional<std::filesystem::path> TryReadCrashLoggerCrashlogDirFromIni(
  const Mo2Index* mo2Index,
  const std::optional<std::filesystem::path>& gameRootDir,
  const Mo2FolderCache* mo2FolderCache)
{
  const auto iniPath = TryFindCrashLoggerIniPath(mo2Index, gameRootDir, mo2FolderCache);
  if (!iniPath) {
    return std::nullopt;
  }

  std::wstring readErr;
  const auto iniUtf8 = ReadWholeFileUtf8(*iniPath, &readErr);
  if (!iniUtf8) {
    return std::nullopt;
  }

  const auto dirUtf8 = crashlogger_core::ParseCrashLoggerIniCrashlogDirectoryAscii(*iniUtf8);
  if (!dirUtf8 || dirUtf8->empty()) {
    return std::nullopt;
  }

  // A value saved in the ANSI code page (Notepad on a Korean system) is not
  // UTF-8; read it as the helper does rather than as replacement characters.
  std::wstring w = Utf8OrAnsiToWide(*dirUtf8);
  while (!w.empty() && (w.front() == L' ' || w.front() == L'\t')) {
    w.erase(w.begin());
  }
  while (!w.empty() && (w.back() == L' ' || w.back() == L'\t')) {
    w.pop_back();
  }
  if (w.empty()) {
    return std::nullopt;
  }

  std::filesystem::path p(w);
  if (p.empty()) {
    return std::nullopt;
  }

  // CrashLogger treats a relative Crashlog Directory as relative to the game process working directory (typically the game root).
  // For offline analysis, only resolve relative paths when we have a gameRootDir hint.
  if (p.is_relative()) {
    if (gameRootDir) {
      return (*gameRootDir) / p;
    }
    return std::nullopt;
  }

  return p;
}

}  // namespace

namespace internal {

std::wstring NormalizeCrashLoggerModuleFilename(std::wstring_view module)
{
  if (module.empty()) {
    return {};
  }

  const std::size_t pathPos = module.find_last_of(L"\\/");
  if (pathPos == std::wstring_view::npos) {
    return std::wstring(module);
  }

  return std::wstring(module.substr(pathPos + 1));
}

std::wstring CanonicalizeCrashLoggerModule(
  std::string_view moduleUtf8,
  const std::unordered_map<std::wstring, std::wstring>& canonicalByFilenameLower)
{
  const std::wstring module = NormalizeCrashLoggerModuleFilename(Utf8ToWide(std::string(moduleUtf8)));
  const std::wstring key = WideLower(module);
  if (const auto it = canonicalByFilenameLower.find(key); it != canonicalByFilenameLower.end()) {
    return it->second;
  }
  return module;
}

}  // namespace internal

std::optional<std::filesystem::path> TryFindCrashLoggerLogForDump(
  const std::filesystem::path& dumpPath,
  const std::optional<std::filesystem::path>& mo2BaseDir,
  const Mo2Index* mo2Index,
  const std::optional<std::filesystem::path>& gameRootDir,
  std::wstring* err,
  CrashLoggerPairingMetadata* pairingMetadata,
  bool crashCapture,
  const Mo2FolderCache* mo2FolderCache,
  std::optional<CrashLoggerFreezeDumpThread> freezeDumpThread,
  std::uint32_t dumpPid,
  std::uint32_t exceptionTid)
{
  if (pairingMetadata) {
    *pairingMetadata = {};
  }
  const std::uint64_t targetTime = BestEffortDumpTimestampFileTimeUtc(dumpPath);
  std::unordered_set<std::wstring> viewerDirs;
  auto dirs = BuildCrashLoggerCandidateDirs(mo2BaseDir, viewerDirs);

  // Search an explicitly co-located log and use that provenance as a
  // deterministic tie-breaker after timestamp distance and filename-derived
  // incident kind.
  {
    std::error_code parentEc;
    const auto parent = dumpPath.parent_path();
    if (!parent.empty() && std::filesystem::is_directory(parent, parentEc)) {
      dirs.insert(dirs.begin(), parent);
    }
  }

  // If the user configured CrashLogger.ini Crashlog Directory, also search there.
  if (auto customDir = TryReadCrashLoggerCrashlogDirFromIni(mo2Index, gameRootDir, mo2FolderCache)) {
    std::error_code ec;
    if (std::filesystem::is_directory(*customDir, ec)) {
      const std::wstring key = CrashLoggerDirectoryKey(*customDir);
      bool already = false;
      for (const auto& d : dirs) {
        if (CrashLoggerDirectoryKey(d) == key) {
          already = true;
          break;
        }
      }
      if (!already) {
        dirs.push_back(*customDir);
      }
    }
  }

  // Crash Logger logs should be created around the crash moment. If nothing is close in time, don't attach an older
  // unrelated log (confusing).
  struct PairCandidate
  {
    std::filesystem::path path;
    std::uint64_t diff = 0;
    crashlogger_core::CrashLoggerArtifactKind artifactKind =
      crashlogger_core::CrashLoggerArtifactKind::kUnknown;
    bool sameDirectory = false;
    std::wstring stablePath;
    bool beforeDump = false;
    std::uint64_t nameTime = 0;  // 0: the time came from the last write
    bool excluded = false;
    bool incomplete = false;
    bool unreadable = false;
  };
  const auto incompatible = [&](const std::string& bytes) {
    const auto ids = crashlogger_core::SelectCrashLoggerReportAscii(bytes, dumpPid, exceptionTid).ids;
    return ids.conflicting_reports || (dumpPid && ids.process_id && dumpPid != ids.process_id);
  };
  std::vector<PairCandidate> candidates;
  std::unordered_set<std::wstring> seenPaths;
  std::vector<std::string> visibleInputs;
  constexpr auto kPrefixBytes = std::size_t{256} * 1024u;
  constexpr auto kMaxCandidateBytes = std::uint64_t{16} * 1024u * 1024u;
  std::uint64_t fingerprintBudget = std::uint64_t{32} * 1024u * 1024u;
  const DumpIncidentKind dumpKind = crashCapture ? DumpIncidentKind::kCrash : ClassifyDumpIncidentKind(dumpPath);
  const std::wstring dumpParentLower = WideLower(dumpPath.parent_path().wstring());

  // Preserve search priority while preventing the same physical directory
  // from affecting tie behavior more than once.
  std::vector<std::filesystem::path> uniqueDirs;
  std::vector<std::wstring> uniqueDirKeys;
  for (const auto& dir : dirs) {
    const std::wstring key = CrashLoggerDirectoryKey(dir);
    if (std::find(uniqueDirKeys.begin(), uniqueDirKeys.end(), key) == uniqueDirKeys.end()) {
      uniqueDirKeys.push_back(key);
      uniqueDirs.push_back(dir);
    }
  }

  std::error_code ec;
  for (const auto& dir : uniqueDirs) {
    const bool standard = viewerDirs.contains(CrashLoggerDirectoryKey(dir));
    ec.clear();
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
      const auto& ent = *it;
      if (!ent.is_regular_file(ec)) {
        continue;
      }

      const auto& p = ent.path();
      const std::wstring ext = WideLower(p.extension().wstring());
      if (ext != L".log" && ext != L".txt") {
        continue;
      }

      const auto filename = WideLower(p.filename().wstring());
      if (filename.starts_with(L"freezedump-")) {
        if (!freezeDumpThread || !pairingMetadata || pairingMetadata->nearby_automatic_freeze_dump) {
          continue;
        }
        // An automatic freeze log can corroborate an exception without
        // becoming a paired crash log or evidence of a hotkey-induced stall.
        constexpr auto kSecond = crashlogger_core::kCrashLoggerFileTimeTicksPerSecond;
        const auto start = TryParseCrashLoggerTimestampInFilenameToFileTimeUtc(p.stem().wstring());
        if (!start || targetTime < *start || targetTime - *start > 300u * kSecond) {
          continue;
        }
        if (targetTime - *start > 30u * kSecond) {
          std::uint64_t lastWrite = 0;
          if (!TryGetFileLastWriteTimeU64(p.wstring(), lastWrite, nullptr) ||
              (targetTime > lastWrite && targetTime - lastWrite > 10u * kSecond)) {
            continue;
          }
        }
        const auto header = ReadLogBytes(p, 1024u, LogReadMode::kPrefix, nullptr);
        if (!header ||
            !crashlogger_core::ContainsCaseInsensitiveAscii(*header, "THREAD DUMP (Automatic Freeze Detection)") ||
            !crashlogger_core::ParseCrashLoggerVersionAscii(*header).has_value()) {
          continue;
        }
        const auto log = ReadWholeFileUtf8(p, nullptr);
        if (!log || freezeDumpThread->exception_tid == 0u ||
            crashlogger_core::ParseCrashLoggerFreezeMainThreadIdAscii(*log) == freezeDumpThread->exception_tid) {
          continue;
        }
        pairingMetadata->nearby_automatic_freeze_dump = freezeDumpThread->owned_by_crash_logger ||
          crashlogger_core::ParseCrashLoggerThreadDumpProgressAscii(*log).current_thread_id == freezeDumpThread->exception_tid;
        continue;
      }
      const auto artifactKind = crashlogger_core::ClassifyCrashLoggerArtifactNameAscii(WideToUtf8(filename));
      if (IsKnownArtifactKindMismatch(dumpKind, artifactKind)) {
        continue;
      }

      std::uint64_t ft = 0;
      std::uint64_t nameTime = 0;
      if (auto nameFt = TryParseCrashLoggerTimestampInFilenameToFileTimeUtc(p.stem().wstring())) {
        ft = *nameFt;
        nameTime = *nameFt;
      } else {
        std::wstring timeErr;
        if (!TryGetFileLastWriteTimeU64(p.wstring(), ft, &timeErr)) {
          continue;
        }
      }

      // The time window drops nearly every log in a long-lived folder; check
      // it before reading 256 KB of each one (review L19).
      const std::uint64_t diff = AbsDiffU64(ft, targetTime);
      if (!crashlogger_core::IsCrashLoggerPairingDiffAllowed(diff)) {
        continue;
      }

      std::wstring prefixErr;
      auto prefix = ReadLogBytes(p, kPrefixBytes, LogReadMode::kPrefix, &prefixErr);
      if (!prefix) {
        continue;
      }
      if (!LooksLikeCrashLoggerLogText(*prefix)) {
        continue;
      }
      const bool sameDirectory = WideLower(p.parent_path().wstring()) == dumpParentLower;
      const std::wstring stablePath = WideLower(p.lexically_normal().wstring());
      // The same file reached through two spellings of its folder is one
      // candidate, not a nearby competitor.
      if (!seenPaths.insert(stablePath).second) {
        continue;
      }
      // Even beyond the per-file hash budget, additions, removals and
      // changed headers must invalidate the viewer's cached choice. Hash
      // bytes already read, without another pass over large files.
      if (pairingMetadata && (sameDirectory || standard)) {
        const auto key = std::string(sameDirectory ? "local\n" : "documents\n") + WideToUtf8(p.filename().wstring()) +
          "\n" + std::to_string(nameTime ? 0u : ft) + "\n" + ContentSha256(*prefix);
        visibleInputs.push_back(ContentSha256(key));
      }
      // Record the inputs even for a rejected log: replacing it with a
      // matching one should invalidate a saved analysis. Bound the extra
      // reads on a folder with many large logs. The winner is always hashed
      // from the bytes actually parsed in IntegrateCrashLoggerLog.
      bool complete = prefix->size() < kPrefixBytes;
      if (pairingMetadata && pairingMetadata->candidates.size() < 32u) {
        if (!complete && fingerprintBudget > 0) {
          const auto limit = (std::min)(fingerprintBudget, kMaxCandidateBytes);
          if (auto all = ReadWholeFileUtf8(p, nullptr, limit)) {
            fingerprintBudget -= all->size();
            prefix = std::move(all);
            complete = true;
          }
        }
        pairingMetadata->candidates.push_back(
          {p.filename().wstring(), complete ? ContentSha256(*prefix) : std::string{}, sameDirectory});
      }
      candidates.push_back({ p, diff, artifactKind, sameDirectory, stablePath, ft <= targetTime, nameTime,
                             complete && incompatible(*prefix), !complete });
    }
  }

  if (pairingMetadata && !visibleInputs.empty()) {
    std::sort(visibleInputs.begin(), visibleInputs.end());
    std::string joined;
    joined.reserve(visibleInputs.size() * 64u);
    for (const auto& key : visibleInputs) {
      joined += key;
    }
    pairingMetadata->visible_inventory_sha256 = ContentSha256(joined);
  }

  if (candidates.empty()) {
    if (err) err->clear();
    return std::nullopt;
  }

  std::sort(candidates.begin(), candidates.end(), [](const PairCandidate& a, const PairCandidate& b) {
    return crashlogger_core::IsBetterCrashLoggerPairCandidate(
      true,
      a.diff,
      a.artifactKind,
      a.sameDirectory,
      a.stablePath,
      b.diff,
      b.artifactKind,
      b.sameDirectory,
      b.stablePath);
  });

  // A second report can start well past the 256 KiB prefix. Never let
  // an unreadable or mixed winner hide the next compatible report.
  // Check incomplete candidates in rank order, with one full log's worth
  // of extra I/O across the entire directory. Small complete alternatives
  // remain eligible even when that budget is spent.
  bool foundWinner = false;
  std::uint64_t validationBudget = kMaxReadWholeFileBytes;
  for (auto& c : candidates) {
    if (!c.incomplete && (c.excluded || foundWinner)) {
      continue;
    }
    const auto limit = c.incomplete ? validationBudget : kMaxReadWholeFileBytes;
    auto bytes = limit ? ReadWholeFileUtf8(c.path, nullptr, limit) : std::nullopt;
    if (!bytes || !LooksLikeCrashLoggerLogText(*bytes)) {
      c.unreadable = true;
      continue;
    }
    if (c.incomplete) {
      validationBudget -= bytes->size();
    }
    c.excluded = incompatible(*bytes);
    if (!foundWinner && !c.excluded) {
      foundWinner = true;
      if (pairingMetadata) {
        pairingMetadata->selected_bytes = std::move(bytes);
      }
    }
  }
  const auto unavailable = std::erase_if(candidates, [](const PairCandidate& c) { return c.unreadable; });
  if (pairingMetadata) {
    pairingMetadata->unreadable_count = static_cast<std::uint32_t>(unavailable);
  }
  if (candidates.empty()) {
    if (err) *err = L"No candidate could be verified within the log read limit.";
    return std::nullopt;
  }

  // Exclusions must precede ambiguity and runner-up calculations. When
  // every log is excluded retain the nearest one solely to explain why.
  const auto rejected = std::count_if(candidates.begin(), candidates.end(),
    [](const PairCandidate& c) { return c.excluded; });
  if (pairingMetadata) {
    pairingMetadata->excluded_count = static_cast<std::uint32_t>(rejected);
  }
  if (static_cast<std::size_t>(rejected) == candidates.size()) {
    candidates.resize(1u);
    if (pairingMetadata) {
      auto rejectedBytes = ReadWholeFileUtf8(candidates.front().path, nullptr);
      // If a writer replaced this log, never attribute those unranked
      // bytes to the dump. A later open will detect the new input.
      if (!rejectedBytes || !incompatible(*rejectedBytes)) {
        if (err) *err = L"Rejected log changed during analysis.";
        return std::nullopt;
      }
      pairingMetadata->selected_bytes = std::move(rejectedBytes);
    }
  } else if (rejected) {
    std::erase_if(candidates, [](const PairCandidate& c) { return c.excluded; });
  }
  // A copied report beside the dump and its original in Documents are
  // separate cache inputs but describe one event. Compare the full bytes
  // actually selected. Unreadable, truncated or differently named logs
  // retain their vote against an unambiguous pairing.
  if (pairingMetadata && pairingMetadata->selected_bytes && candidates.size() > 1) {
    const auto winner = candidates.front();
    const auto& selected = *pairingMetadata->selected_bytes;
    std::uint64_t copyBudget = kMaxReadWholeFileBytes;
    std::erase_if(candidates, [&](const PairCandidate& candidate) {
      if (candidate.stablePath == winner.stablePath || candidate.diff != winner.diff ||
          !winner.nameTime || candidate.nameTime != winner.nameTime ||
          WideLower(candidate.path.filename().wstring()) != WideLower(winner.path.filename().wstring()) ||
          selected.empty() || selected.size() > copyBudget) return false;
      copyBudget -= selected.size();
      auto other = ReadWholeFileUtf8(candidate.path, nullptr, selected.size());
      return other && *other == selected;
    });
  }
  const auto& best = candidates.front();
  if (pairingMetadata) {
    pairingMetadata->time_delta_ms = best.diff / 10'000ull;
    pairingMetadata->eligible_candidate_count = static_cast<std::uint32_t>(
      std::min<std::size_t>(best.excluded ? 0u : candidates.size(), std::numeric_limits<std::uint32_t>::max()));
    pairingMetadata->selected_same_directory = best.sameDirectory;
    pairingMetadata->selected_before_dump = best.beforeDump;
    pairingMetadata->selected_name_time = best.nameTime;
    pairingMetadata->dump_time = targetTime;
    std::wstring lastWriteErr;
    if (!TryGetFileLastWriteTimeU64(best.path.wstring(), pairingMetadata->selected_last_write_time, &lastWriteErr)) {
      pairingMetadata->selected_last_write_time = 0;
    }
    switch (best.artifactKind) {
      case crashlogger_core::CrashLoggerArtifactKind::kCrash:
        pairingMetadata->selected_kind = "crash";
        break;
      case crashlogger_core::CrashLoggerArtifactKind::kThreadDump:
        pairingMetadata->selected_kind = "thread_dump";
        break;
      case crashlogger_core::CrashLoggerArtifactKind::kUnknown:
        pairingMetadata->selected_kind = "unknown";
        break;
    }

    if (candidates.size() > 1u) {
      pairingMetadata->runner_up_time_delta_ms = candidates[1].diff / 10'000ull;
    }
    for (std::size_t i = 1; i < candidates.size(); ++i) {
      if (crashlogger_core::IsCrashLoggerPairingAmbiguous(best.diff, candidates[i].diff)) {
        pairingMetadata->nearby_competitor_count += 1u;
      }
    }
    pairingMetadata->ambiguous = pairingMetadata->nearby_competitor_count > 0u;
  }
  if (err) err->clear();
  return best.path;
}

std::optional<std::string> ReadWholeFileUtf8(
  const std::filesystem::path& path,
  std::wstring* err,
  std::uint64_t maxBytes)
{
  return ReadLogBytes(path, maxBytes, LogReadMode::kWhole, err);
}

std::vector<std::wstring> ParseCrashLoggerTopModulesFromSignals(
  std::string_view logUtf8,
  const crashlogger_core::CrashLoggerFrameSignals& rawSignals,
  const std::unordered_map<std::wstring, std::wstring>& canonicalByFilenameLower)
{
  const auto normalizedSignals =
    BuildNormalizedCrashLoggerFrameSignals(rawSignals, canonicalByFilenameLower);

  struct ModuleCount
  {
    std::wstring display_name;
    std::uint32_t count = 0;
    std::size_t first = 0;  // position in the call stack; ties keep stack order
  };

  std::unordered_map<std::wstring, ModuleCount> freqByLower;
  for (std::size_t i = 0; i < normalizedSignals.probable_modules_in_order.size(); ++i) {
    const auto& module = normalizedSignals.probable_modules_in_order[i];
    const bool systemish =
      IsSystemishModule(module) && !normalizedSignals.probable_frame_in_system_named_mod[i];
    if (systemish || IsExternalSoftwareModule(module) || IsGameExeModule(module) ||
        normalizedSignals.probable_frame_is_thread_entry_hook[i]) {
      continue;
    }

    const std::wstring lower = WideLower(module);
    auto& entry = freqByLower[lower];
    if (entry.display_name.empty()) {
      entry.display_name = module;
      entry.first = freqByLower.size();
    }
    const std::size_t depth =
      i < normalizedSignals.probable_frame_depths.size() ? normalizedSignals.probable_frame_depths[i] : i;
    entry.count += internal::policy::CallstackFrameWeight(depth);
  }

  if (freqByLower.empty()) {
    const auto modulesLower = crashlogger_core::ParseCrashLoggerTopModulesAsciiLower(logUtf8);
    std::vector<std::wstring> orderedFallback;
    orderedFallback.reserve(std::min<std::size_t>(modulesLower.size(), 8));
    std::vector<std::wstring> seenLower;
    for (const auto& moduleLower : modulesLower) {
      std::wstring disp = CanonicalizeCrashLoggerModule(moduleLower, canonicalByFilenameLower);
      if (IsSystemishModule(disp) || IsExternalSoftwareModule(disp) || IsGameExeModule(disp)) {
        continue;
      }
      const std::wstring key = WideLower(disp);
      if (std::find(seenLower.begin(), seenLower.end(), key) != seenLower.end()) {
        continue;
      }
      seenLower.push_back(key);
      orderedFallback.push_back(std::move(disp));
      if (orderedFallback.size() >= 8) {
        break;
      }
    }
    // The core parser already ranked thread-dump modules by occurrence count.
    // Preserve that order instead of converting every unique result back to
    // count=1 and accidentally re-sorting it alphabetically.
    return orderedFallback;
  }

  std::vector<ModuleCount> ranked;
  ranked.reserve(freqByLower.size());
  for (const auto& [_, entry] : freqByLower) {
    ranked.push_back(entry);
  }
  std::sort(ranked.begin(), ranked.end(), [](const ModuleCount& a, const ModuleCount& b) {
    if (a.count != b.count) {
      return a.count > b.count;
    }
    return a.first < b.first;
  });

  std::vector<std::wstring> out;
  out.reserve(std::min<std::size_t>(ranked.size(), 8));
  for (const auto& row : ranked) {
    out.push_back(row.display_name);
    if (out.size() >= 8) {
      break;
    }
  }

  return out;
}

}  // namespace skydiag::dump_tool
