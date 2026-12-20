#include "BsaIndex.h"

#include "Mo2Index.h"
#include "SkyrimDiagStringUtil.h"
#include "Utf.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <unordered_map>

#ifdef _WIN32
#include <Windows.h>
#endif

namespace skydiag::dump_tool {
namespace {

namespace fs = std::filesystem;
using LoadOrder = std::unordered_map<std::wstring, std::size_t>;
using Targets = std::vector<std::vector<BsaProvider>*>;
using Folders = std::unordered_map<std::wstring, std::unordered_map<std::wstring, Targets>>;

constexpr std::size_t kMaxProviders = 8;
constexpr std::uint64_t kMaxIndex = 64ull << 20;
constexpr std::uint64_t kTotalBudget = 256ull << 20;

std::wstring Normalize(std::wstring_view path)
{
  auto name = skydiag::WideLower(path);
  std::replace(name.begin(), name.end(), L'/', L'\\');
  return name;
}

Folders GroupQueries(const std::vector<BsaQuery>& queries)
{
  Folders folders;
  for (auto& q : queries) {
    if (q.path.empty() || q.path.size() > 1024) continue;
    auto path = Normalize(q.path);
    if (path.starts_with(L"data\\")) path.erase(0, 5);
    const auto split = path.rfind(L'\\');
    if (split == std::wstring::npos || split + 1 == path.size() || path.front() == L'\\' ||
        path.find(L':') != std::wstring::npos || path.find(L'\0') != std::wstring::npos ||
        path.find(L"\\\\") != std::wstring::npos || path.starts_with(L"..\\") ||
        path.find(L"\\..\\") != std::wstring::npos) continue;
    folders[path.substr(0, split)][path.substr(split + 1)].push_back(&q.matches);
  }
  return folders;
}

// All on-disk integers below are little-endian. Only called on fixed-size
// headers and records whose complete extent has already been checked.
std::uint32_t U32(const char* p)
{
  const auto* bytes = reinterpret_cast<const unsigned char*>(p);
  return bytes[0] | (std::uint32_t{bytes[1]} << 8) | (std::uint32_t{bytes[2]} << 16) |
         (std::uint32_t{bytes[3]} << 24);
}

bool IndexArchive(const fs::path& file, const std::wstring& mod, const Folders& folders,
                  std::uint64_t& budget, BsaScan& scan, ScriptVisitor* scripts)
{
  std::error_code ec;
  const auto size = fs::file_size(file, ec);
  if (ec || size < 36) return false;
  std::ifstream input(file, std::ios::binary);
  std::array<char, 36> h{};
  if (!input.read(h.data(), h.size()) || U32(h.data()) != 0x00415342u) return false;
  const auto version = U32(h.data() + 4);
  const auto start = U32(h.data() + 8);
  const auto flags = U32(h.data() + 12);
  if ((version != 104 && version != 105) || start != h.size() || (flags & 3u) != 3u) return false;
  const std::uint64_t dirs = U32(h.data() + 16);
  const std::uint64_t files = U32(h.data() + 20);
  const std::uint64_t dirBytes = U32(h.data() + 24);
  const std::uint64_t fileBytes = U32(h.data() + 28);
  const std::uint64_t stride = version == 105 ? 24 : 16;
  const auto names = dirs * (stride + 1) + dirBytes + files * 16;
  const auto bytes = names + fileBytes;
  if (bytes > kMaxIndex || bytes > budget) {
    scan.limited = true;
    return false;
  }
  if (dirs > dirBytes || files > fileBytes || start + bytes > size) return false;
  budget -= bytes;
  std::string data(static_cast<std::size_t>(bytes), '\0');
  if (!input.read(data.data(), static_cast<std::streamsize>(bytes))) return false;

  // Folder blocks and the final NUL-separated filename table are parallel.
  // Stored folder offsets include the filename table length. Validate the
  // complete index before handing any member to the optional visitor.
  struct Member { std::wstring leaf; std::uint32_t offset, size; bool compressed; };
  std::vector<Member> members;
  std::uint64_t pos = dirs * stride;
  auto namePos = names;
  std::uint64_t remaining = files;
  std::vector<const Targets*> hits;
  for (std::uint64_t i = 0; i < dirs; ++i) {
    const auto* record = data.data() + i * stride;
    const auto count = U32(record + 8);
    const auto offset = U32(record + (version == 105 ? 16 : 12));
    if (count > remaining || pos >= names || offset != start + pos + fileBytes ||
        (version == 105 && U32(record + 20) != 0)) return false;
    remaining -= count;
    const auto length = static_cast<unsigned char>(data[pos++]);
    if (!length || pos + length + 16ull * count > names || data[pos + length - 1] != '\0') return false;
    const std::string_view dir(data.data() + pos, length - 1);
    if (dir.find('\0') != std::string_view::npos) return false;
    const auto normalized = Normalize(Utf8OrAnsiToWide(dir));
    const auto folder = folders.find(normalized);
    pos += length;
    for (std::uint32_t j = 0; j < count; ++j, pos += 16) {
      const auto end = data.find('\0', namePos);
      if (end == std::string::npos || end == namePos) return false;
      if (scripts && normalized == L"scripts" && end - namePos <= 255) {
        auto leaf = Utf8OrAnsiToWide(std::string_view(data.data() + namePos, end - namePos));
        if (skydiag::WideLower(leaf).ends_with(L".pex")) {
          const auto offset = U32(data.data() + pos + 12);
          const auto raw = U32(data.data() + pos + 8);
          const auto lengthBytes = raw & 0x3fffffffu;
          const bool compressed = ((flags & 4u) != 0) != ((raw & 0x40000000u) != 0);
          if (offset < start + bytes || std::uint64_t{offset} + lengthBytes > size) return false;
          if (members.size() >= 100000) {
            scan.limited = true;
            return false;
          }
          // v104 uses zlib. Leave the winning name occupied if unsupported.
          members.push_back({std::move(leaf), offset, compressed && version != 105 ? 0u : lengthBytes, compressed});
        }
      }
      if (folder != folders.end() && end - namePos <= 1024) {
        const std::string_view leaf(data.data() + namePos, end - namePos);
        const auto entry = folder->second.find(skydiag::WideLower(Utf8OrAnsiToWide(leaf)));
        if (entry != folder->second.end()) {
          const std::uint64_t begin = U32(data.data() + pos + 12);
          const auto stored = U32(data.data() + pos + 8) & 0x3fffffffu;
          if (begin < start + bytes || begin + stored > size) return false;
          if (std::find(hits.begin(), hits.end(), &entry->second) == hits.end()) hits.push_back(&entry->second);
        }
      }
      namePos = end + 1;
    }
  }
  if (remaining || pos != names || namePos != bytes) return false;
  if (scripts && !members.empty()) {
    const BsaProvider owner{CleanMo2ModFolderName(mod), file.filename().wstring(), mod};
    for (auto& member : members) {
      scripts->Member(input, owner, std::move(member.leaf), member.offset, member.size, (flags & 256u) != 0,
                      member.compressed);
    }
  }
  for (const auto* hit : hits) {
    for (auto* result : *hit) {
      if (result->size() < kMaxProviders) result->push_back({CleanMo2ModFolderName(mod), file.filename().wstring(), mod});
      else scan.limited = true;
    }
  }
  return true;
}

bool IsLink(const fs::path& path)
{
#ifdef _WIN32
  const auto attributes = GetFileAttributesW(path.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
  std::error_code ec;
  return fs::is_symlink(path, ec);
#endif
}

template <class Visitor>
void ReadList(const fs::path& path, Visitor visit)
{
  std::error_code ec;
  if (IsLink(path) || fs::file_size(path, ec) > (2u << 20) || ec) return;
  std::ifstream in(path, std::ios::binary);
  std::string line;
  while (std::getline(in, line)) {
    if (line.starts_with("\xef\xbb\xbf")) line.erase(0, 3);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (!line.empty() && line.size() <= 65536 && line.front() != '#' && line.front() != ';') {
      visit(skydiag::WideLower(Utf8OrAnsiToWide(line)));
    }
  }
}

void AddPlugin(LoadOrder& names, std::wstring_view plugin)
{
  if (plugin.ends_with(L".esp") || plugin.ends_with(L".esm") || plugin.ends_with(L".esl")) {
    const std::wstring stem(plugin.substr(0, plugin.size() - 4));
    names.emplace(stem + L".bsa", names.size());
    names.emplace(stem + L" - textures.bsa", names.size());
  }
}

LoadOrder ActiveArchives(const fs::path& profile, const fs::path& game)
{
  LoadOrder names;

  // archives.txt can include inactive plugins. Use it for stock archives only
  // when profile-specific INIs are unavailable.
  bool hasList = false;
  bool archiveSection = false;
  ReadList(profile / L"Skyrim.ini", [&](std::wstring line) {
    line.erase(0, line.find_first_not_of(L" \t"));
    if (line.empty()) return;
    line.erase(line.find_last_not_of(L" \t") + 1);
    if (line.front() == L'[') archiveSection = line == L"[archive]";
    const auto eq = line.find(L'=');
    if (!archiveSection || eq == std::wstring::npos) return;
    auto key = line.substr(0, eq);
    key.erase(key.find_last_not_of(L" \t") + 1);
    if (key != L"sresourcearchivelist" && key != L"sresourcearchivelist2") return;
    hasList = true;
    auto from = eq + 1;
    while ((from = line.find_first_not_of(L" \t,", from)) != std::wstring::npos) {
      const auto to = line.find(L',', from);
      auto name = line.substr(from, to - from);
      name.erase(name.find_last_not_of(L" \t") + 1);
      if (name.ends_with(L".bsa")) names.emplace(std::move(name), names.size());
      if (to == std::wstring::npos) break;
      from = to + 1;
    }
  });
  if (!hasList) {
    ReadList(profile / L"archives.txt", [&](const auto& line) {
      if (line.starts_with(L"skyrim - ") && line.ends_with(L".bsa")) names.emplace(line, names.size());
    });
  }
  if (!game.empty()) ReadList(game / L"Skyrim.ccc", [&](const auto& line) { AddPlugin(names, line); });
  ReadList(profile / L"plugins.txt", [&](const auto& line) {
    if (line.front() == L'*') AddPlugin(names, std::wstring_view(line).substr(1));
  });
  return names;
}

}  // namespace

BsaScan TraceBsaProviders(const Mo2Index& index, const fs::path& gameDir, const std::vector<BsaQuery>& queries,
                          ScriptVisitor* scripts)
{
  BsaScan scan;
  const auto folders = GroupQueries(queries);
  if (folders.empty() && !scripts) return scan;
  std::error_code ec;
  if (index.profileDir.empty() || IsLink(index.profileDir.parent_path()) || IsLink(index.profileDir) ||
      (!index.modsDir.empty() && IsLink(index.modsDir)) || !fs::is_directory(index.profileDir, ec) ||
      (index.source == Mo2Index::Source::kAnalysisTime && !fs::is_regular_file(index.modlistPath, ec))) {
    scan.incomplete_folders = true;
    return scan;
  }
  const auto game = gameDir.empty() || IsLink(gameDir) ? fs::path{} : gameDir;
  if (game.empty() && !gameDir.empty()) scan.incomplete_folders = true;
  auto pending = ActiveArchives(index.profileDir, game);
  if (pending.empty()) {
    scan.incomplete_folders = true;
    if (!scripts) return scan;
  }

  struct Archive {
    std::size_t order;
    fs::path file;
    std::wstring provider;
  };
  std::vector<Archive> archives;
  std::size_t directories = 0;
  std::size_t entries = 0;
  auto visit = [&](const fs::path& dir, const std::wstring& provider, bool optional = false) {
    if (dir.empty()) return;
    // An unreadable directory may hide any lower archive with the same
    // filename. A definitely absent directory cannot, but a removed mod
    // also prevents claiming a unique crash-time loose provider.
    if (IsLink(dir)) {
      scan.incomplete_folders = true;
      pending.clear();
      return;
    }
    if (scripts) scripts->Loose(dir, provider);
    if (pending.empty()) return;
    std::error_code error;
    for (fs::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
      if (++entries > 500000 || archives.size() + scan.skipped >= 8192) {
        scan.limited = true;
        scan.incomplete_folders = true;
        pending.clear();
        return;
      }
      const auto& file = it->path();
      if (skydiag::WideLower(file.extension().wstring()) != L".bsa") continue;
      // MO2 hides lower copies of an identically named archive as a whole,
      // even when the winning copy lacks the requested member or is corrupt.
      const auto name = pending.find(skydiag::WideLower(file.filename().wstring()));
      if (name == pending.end()) continue;
      if (IsLink(file) || !it->is_regular_file(error)) {
        ++scan.skipped;
      } else {
        archives.push_back({name->second, file, provider});
      }
      pending.erase(name);
      if (pending.empty()) break;
    }
    if (error) {
      std::error_code check;
      const bool absent = error == std::errc::no_such_file_or_directory && !fs::exists(dir, check) && !check;
      if (!absent || !optional) scan.incomplete_folders = true;
      if (!absent) pending.clear();
    }
  };
  visit(index.overwriteDir, L"overwrite", true);
  for (std::size_t i = 0; i < index.modDirs.size() && i < index.modNames.size(); ++i) {
    if (++directories > 16384) {
      scan.limited = true;
      scan.incomplete_folders = true;
      pending.clear();
      break;
    }
    if (pending.empty() && !scripts) {
      if (scan.incomplete_folders) break;
      if (IsLink(index.modDirs[i]) || !fs::is_directory(index.modDirs[i], ec)) scan.incomplete_folders = true;
      continue;
    }
    visit(index.modDirs[i], index.modNames[i]);
  }
  if ((!pending.empty() || scripts) && !game.empty()) visit(game / L"Data", L"Data");
  // A mod's directory priority chooses the physical BSA. Distinct archives
  // are presented by the current plugin order, later plugins first.
  std::sort(archives.begin(), archives.end(), [](const auto& a, const auto& b) { return a.order > b.order; });
  std::uint64_t budget = kTotalBudget;
  for (const auto& archive : archives) {
    if (IndexArchive(archive.file, archive.provider, folders, budget, scan, scripts)) ++scan.indexed;
    else ++scan.skipped;
  }
  return scan;
}

}  // namespace skydiag::dump_tool
