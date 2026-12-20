#include "Mo2Index.h"
#include "BsaIndex.h"

#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "SkyrimDiagLongPath.h"

using skydiag::dump_tool::FindMo2ProvidersForDataPath;
using skydiag::dump_tool::InferMo2ModNameFromPath;
using skydiag::dump_tool::TryBuildMo2IndexFromModulePaths;
using skydiag::dump_tool::TryInferMo2BaseDirFromModulePaths;

namespace {

void WriteTextFile(const std::filesystem::path& path, const std::string& text)
{
  std::filesystem::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary);
  assert(out.is_open());
  out << text;
}

void TouchFile(const std::filesystem::path& path)
{
  WriteTextFile(path, "x");
}

std::string U8(const std::filesystem::path& path)
{
  const auto s = path.u8string();
  return std::string(s.begin(), s.end());
}

}  // namespace

// ── InferMo2ModNameFromPath ────────────────────────

static void Test_InferModName_StandardPath()
{
  const auto result = InferMo2ModNameFromPath(L"C:\\MO2\\mods\\CBBE\\SKSE\\Plugins\\cbpc.dll");
  assert(result == L"CBBE");
}

// A folder above MO2 can be named mods too: the mod is the folder below the
// last "\\mods\\", not the first (which named every DLL's mod "MO2" or "mods"
// and merged different mods into one candidate).
static void Test_InferModName_ParentFolderNamedMods()
{
  assert(InferMo2ModNameFromPath(L"D:\\Mods\\MO2\\mods\\Precision\\SKSE\\Plugins\\Precision.dll") == L"Precision");
  assert(InferMo2ModNameFromPath(L"D:\\Lists\\Instance\\MODS\\mods\\Some Mod\\SKSE\\Plugins\\x.dll") == L"Some Mod");
  // A file right under a folder named mods inside the mod is no mod folder.
  assert(InferMo2ModNameFromPath(L"C:\\MO2\\mods\\CBBE\\SKSE\\Plugins\\mods\\x.dll") == L"CBBE");
  const auto base = TryInferMo2BaseDirFromModulePaths(
    { L"D:\\Mods\\MO2\\mods\\Precision\\SKSE\\Plugins\\Precision.dll" });
  assert(base.has_value() && base->wstring() == L"D:\\Mods\\MO2");
}

static void Test_InferModName_CaseInsensitive()
{
  const auto result = InferMo2ModNameFromPath(L"D:\\Modding\\MODS\\SomeHDT\\meshes\\test.nif");
  assert(result == L"SomeHDT");
}

static void Test_InferModName_NoModsDir()
{
  const auto result = InferMo2ModNameFromPath(L"C:\\SkyrimSE\\SkyrimSE.exe");
  assert(result.empty());
}

static void Test_InferModName_EmptyInput()
{
  const auto result = InferMo2ModNameFromPath(L"");
  assert(result.empty());
}

static void Test_InferModName_TrailingMods()
{
  // Path ends with "\\mods\\" but no mod name after
  const auto result = InferMo2ModNameFromPath(L"C:\\MO2\\mods\\");
  assert(result.empty());
}

static void Test_InferModName_NoTrailingBackslash()
{
  // "\\mods\\ModName" with no trailing backslash
  const auto result = InferMo2ModNameFromPath(L"C:\\MO2\\mods\\OnlyMod");
  assert(result.empty());
}

// ── TryInferMo2BaseDirFromModulePaths ──────────────

static void Test_InferBaseDir_SingleMatch()
{
  const std::vector<std::wstring> paths = {
    L"C:\\SkyrimSE\\SkyrimSE.exe",
    L"G:\\Modding\\MO2\\mods\\CBBE\\SKSE\\Plugins\\cbpc.dll",
    L"C:\\Windows\\System32\\ntdll.dll",
  };
  const auto result = TryInferMo2BaseDirFromModulePaths(paths);
  assert(result.has_value());
  assert(result->wstring() == L"G:\\Modding\\MO2");
}

static void Test_InferBaseDir_NoMatch()
{
  const std::vector<std::wstring> paths = {
    L"C:\\SkyrimSE\\SkyrimSE.exe",
    L"C:\\Windows\\System32\\ntdll.dll",
  };
  const auto result = TryInferMo2BaseDirFromModulePaths(paths);
  assert(!result.has_value());
}

static void Test_InferBaseDir_EmptyPaths()
{
  const std::vector<std::wstring> paths = {};
  const auto result = TryInferMo2BaseDirFromModulePaths(paths);
  assert(!result.has_value());
}

static void Test_InferBaseDir_EmptyStringsIgnored()
{
  const std::vector<std::wstring> paths = { L"", L"", L"" };
  const auto result = TryInferMo2BaseDirFromModulePaths(paths);
  assert(!result.has_value());
}

static void Test_ActiveProfileProviderScan_DoesNotIncludeDisabledMods()
{
  const auto base = std::filesystem::temp_directory_path() / "skydiag_mo2_index_active_profile_test";
  std::error_code ec;
  std::filesystem::remove_all(base, ec);

  WriteTextFile(base / "ModOrganizer.ini", "selected_profile=@ByteArray(Default)\n");
  // MO2 writes modlist.txt highest priority first (Profile::doWriteModlist):
  // the mod at the bottom of its left pane, which wins conflicts, is line 1.
  WriteTextFile(
    base / "profiles" / "Default" / "modlist.txt",
    "+Active Winner\n"
    "-Disabled Source\n"
    "+Active Low\n");

  const auto rel = std::filesystem::path("meshes") / "footprints" / "test.nif";
  TouchFile(base / "mods" / "Active Low" / rel);
  TouchFile(base / "mods" / "Active Winner" / rel);
  TouchFile(base / "mods" / "Disabled Source" / rel);

  const std::wstring modulePath = base.wstring() + L"\\mods\\Active Winner\\SKSE\\Plugins\\winner.dll";
  const auto idx = TryBuildMo2IndexFromModulePaths({modulePath});
  assert(idx.has_value());

  const auto providers = FindMo2ProvidersForDataPath(*idx, L"meshes/footprints/test.nif", 8);
  assert(providers.size() == 2);
  assert(providers[0] == L"Active Winner");
  assert(providers[1] == L"Active Low");
  for (const auto& provider : providers) {
    assert(provider != L"Disabled Source");
  }

  std::filesystem::remove_all(base, ec);
}

// Audit F05: a dump kept from one profile and analyzed after switching to
// another described the new profile's mods. The helper now captures the
// profile and its mod list while the game runs; that capture wins over disk.
static void Test_CrashTimeCaptureWinsOverCurrentProfile()
{
  using skydiag::dump_tool::BuildMo2IndexFromCapture;
  using skydiag::dump_tool::Mo2Index;
  using skydiag::dump_tool::TryParseCapturedMo2State;

  const auto base = std::filesystem::temp_directory_path() / "skydiag_mo2_index_capture_test";
  std::error_code ec;
  std::filesystem::remove_all(base, ec);

  // On disk now: MO2 was switched to "Other", whose only mod also has the file.
  WriteTextFile(base / "ModOrganizer.ini", "[General]\nselected_profile=@ByteArray(Other)\n");
  WriteTextFile(base / "profiles" / "Other" / "modlist.txt", "+Other Mod\n");
  const auto rel = std::filesystem::path("meshes") / "capture" / "test.nif";
  TouchFile(base / "mods" / "Other Mod" / rel);
  TouchFile(base / "mods" / "Crash Low" / rel);
  TouchFile(base / "mods" / "Crash Winner" / rel);

  nlohmann::json scan = {
    { "plugins_source", "mo2_profile" },
    { "mo2",
      {
        { "status", "captured" },
        { "base_dir", U8(base) },
        { "mods_dir", U8((base / "mods")) },
        { "profiles_dir", U8((base / "profiles")) },
        { "overwrite_dir", U8((base / "overwrite")) },
        { "profile", "Crash" },
        // "Removed Since" was enabled at the crash and deleted afterwards.
        { "enabled_mods", { "Crash Winner", "Removed Since", "Crash Low" } },
      } },
  };
  const auto captured = TryParseCapturedMo2State(scan.dump());
  assert(captured.has_value());
  assert(captured->profileName == L"Crash");
  const auto idx = BuildMo2IndexFromCapture(*captured);
  assert(idx.source == Mo2Index::Source::kCrashTime);
  assert(idx.profileName == L"Crash");

  const auto providers = FindMo2ProvidersForDataPath(idx, L"meshes/capture/test.nif", 8);
  assert(providers.size() == 2);
  assert(providers[0] == L"Crash Winner");
  assert(providers[1] == L"Crash Low");

  // The disk inference still describes the profile MO2 is on now.
  const auto now = TryBuildMo2IndexFromModulePaths({ base.wstring() + L"\\mods\\Other Mod\\x.dll" });
  assert(now.has_value() && now->source == Mo2Index::Source::kAnalysisTime && now->profileName == L"Other");

  // Anything but a completed capture leaves the analyzer on its disk fallback.
  scan["mo2"]["status"] = "no_modlist";
  assert(!TryParseCapturedMo2State(scan.dump()).has_value());
  scan.erase("mo2");
  assert(!TryParseCapturedMo2State(scan.dump()).has_value());
  assert(!TryParseCapturedMo2State("not json").has_value());
  assert(!TryParseCapturedMo2State("").has_value());

  std::filesystem::remove_all(base, ec);
}

// Folder names from a real MO2 setup that installed Nexus archives without
// metadata, and names that must stay as they are.
static void Test_CleanMo2ModFolderName()
{
  using skydiag::dump_tool::CleanMo2ModFolderName;
  assert(CleanMo2ModFolderName(L"SmoothCam 41252 1.8.1 2026") == L"SmoothCam");
  assert(CleanMo2ModFolderName(L"CrashLogger 59818 1.25.0 2026-08-21T09-21Z yIjvuh041") == L"CrashLogger");
  assert(CleanMo2ModFolderName(L"Texture Downscaler 187049 2.6.0 2026-09-28T13-25Z 6XybdasXK") == L"Texture Downscaler");
  assert(CleanMo2ModFolderName(L"Address Library All in One (1.7.104.0) v13 32444 13 2026-08-27T15-29Z Ae46W7Fw2") ==
         L"Address Library All in One (1.7.104.0) v13");
  assert(CleanMo2ModFolderName(L"LoadAccel 0.3.1 - SE 1.5.97 and AE 1.6.1170 193880 0.3.1 2026") ==
         L"LoadAccel 0.3.1 - SE 1.5.97 and AE 1.6.1170");
  assert(CleanMo2ModFolderName(L"Skyrim Performance Solution (SPS) - BETA 194164 1.0.54 2026") ==
         L"Skyrim Performance Solution (SPS) - BETA");

  assert(CleanMo2ModFolderName(L"Tullius Hair 3 XML Pack 1004 fix") == L"Tullius Hair 3 XML Pack 1004 fix");
  assert(CleanMo2ModFolderName(L"Heels Sound - 2025 Edition") == L"Heels Sound - 2025 Edition");
  assert(CleanMo2ModFolderName(L"Engine Fixes - Main File") == L"Engine Fixes - Main File");
  assert(CleanMo2ModFolderName(L"SkyrimUpscalerAIOBuild16-Hotfix1") == L"SkyrimUpscalerAIOBuild16-Hotfix1");
  assert(CleanMo2ModFolderName(L"Mod 2026") == L"Mod 2026");
  assert(CleanMo2ModFolderName(L"") == L"");

  assert(InferMo2ModNameFromPath(L"G:\\TAKEALOOK\\mods\\SmoothCam 41252 1.8.1 2026\\SKSE\\Plugins\\SmoothCam.dll") ==
         L"SmoothCam");
}

// The folder cache rules out mods without a folder once and gives the same
// providers, in the same order, as asking the disk for each file.
void Test_FolderCacheGivesTheSameProviders()
{
  const auto base = std::filesystem::temp_directory_path() / "skydiag_mo2_folder_cache";
  std::error_code ec;
  std::filesystem::remove_all(base, ec);
  TouchFile(base / "mods" / "Winner" / "meshes" / "actors" / "a.nif");
  TouchFile(base / "mods" / "Winner" / "meshes" / "actors" / "b.nif");
  TouchFile(base / "mods" / "TexturesOnly" / "textures" / "a.dds");
  TouchFile(base / "mods" / "Loser" / "meshes" / "actors" / "a.nif");
  TouchFile(base / "mods" / "Loser" / "meshes" / "clutter" / "c.nif");
  std::filesystem::create_directories(base / "mods" / "EspOnly");

  skydiag::dump_tool::Mo2Index idx{};
  idx.overwriteDir = base / "overwrite";
  for (const char* name : { "Winner", "TexturesOnly", "EspOnly", "Loser" }) {
    idx.modDirs.push_back(base / "mods" / name);
    idx.modNames.push_back(std::filesystem::path(name).wstring());
  }

  skydiag::dump_tool::Mo2FolderCache cache;
  // Lower case and forward slashes: the Linux CI build has a case-sensitive
  // file system and no backslash separator (Windows has neither).
  for (const wchar_t* path : { L"meshes/actors/a.nif", L"meshes/actors/b.nif", L"meshes/clutter/c.nif", L"meshes/none.nif" }) {
    assert(FindMo2ProvidersForDataPath(idx, path, 8, &cache) == FindMo2ProvidersForDataPath(idx, path, 8));
  }
  const auto a = FindMo2ProvidersForDataPath(idx, L"meshes/actors/a.nif", 8, &cache);
  assert(a.size() == 2 && a[0] == L"Winner" && a[1] == L"Loser");
  const auto& meshes = cache.presence.at(L"meshes");
  assert(meshes.size() == 4 && meshes[1] == 2u && meshes[2] == 2u);  // ruled out once
  assert(cache.presence.at(L"meshes\\actors")[3] == 1u);
  std::filesystem::remove_all(base, ec);
}

// A file is found in a mod and in overwrite when its path passes MAX_PATH. A
// folder with the name of the file provides nothing.
static void Test_ProvidersPastMaxPath()
{
  const auto base = std::filesystem::temp_directory_path() / "skydiag_mo2_long_paths";
  std::error_code ec;
  skydiag::RemoveAllForIo(skydiag::ExtendedLengthPath(base), ec);

  const std::string longName = "Winner " + std::string(140, 'w');
  const std::string deepFolder = "variants " + std::string(90, 'v');
  const auto rel = std::filesystem::path("meshes") / "animations" / deepFolder / "attack.hkx";
  const auto touch = [&](const std::filesystem::path& file) {
    const bool made = skydiag::CreateDirectoriesForIo(file.parent_path(), ec);
    assert(made);
    std::ofstream out(skydiag::PathForIo(file), std::ios::binary);
    out << "x";
    assert(out.good());
  };

  skydiag::dump_tool::Mo2Index idx{};
  idx.overwriteDir = base / ("overwrite " + std::string(200, 'o'));
  for (const std::string& name : { longName, std::string("Loser"), longName + " folder" }) {
    idx.modDirs.push_back(base / "mods" / name);
    idx.modNames.push_back(std::filesystem::path(name).wstring());
  }
  touch(idx.overwriteDir / rel);
  touch(idx.modDirs[0] / rel);
  touch(idx.modDirs[1] / rel);
  touch(idx.modDirs[2] / rel / "other.nif");
  assert((idx.modDirs[0] / rel).native().size() >= 260);

  skydiag::dump_tool::Mo2FolderCache cache;
  for (auto* folders : { static_cast<skydiag::dump_tool::Mo2FolderCache*>(nullptr), &cache }) {
    const auto providers = FindMo2ProvidersForDataPath(idx, rel.wstring(), 8, folders);
    assert(providers.size() == 3);
    assert(providers[0] == L"overwrite");
    assert(providers[1] == idx.modNames[0]);
    assert(providers[2] == L"Loser");
  }
  skydiag::RemoveAllForIo(skydiag::ExtendedLengthPath(base), ec);
}

// A minimal named index, two folders sharing a basename, two files in
// the second folder. Store one byte per file. No payload needs decoding.
static std::string MakeBsa(unsigned version)
{
  std::string out;
  auto word = [&](unsigned value) {
    for (unsigned i = 0; i < 4; ++i) out.push_back(static_cast<char>((value >> (8 * i)) & 255));
  };
  const std::string names("arc.nif\0arc.nif\0light.nif\0", 26);
  const unsigned blocks = 36 + 2 * (version == 105 ? 24 : 16);
  const unsigned start = blocks + 2 + 10 + 11 + 3 * 16 + static_cast<unsigned>(names.size());
  for (unsigned v : {0x00415342u, version, 36u, 7u, 2u, 3u, 21u, 26u, 1u}) word(v);
  auto record = [&](unsigned count, unsigned pos) {
    word(0);
    word(0);
    word(count);
    if (version == 105) word(0);
    word(pos + static_cast<unsigned>(names.size()));
    if (version == 105) word(0);
  };
  record(1, blocks);
  record(2, blocks + 1 + 10 + 16);
  auto file = [&](unsigned offset) {
    word(0);
    word(0);
    word(0x40000001);
    word(start + offset);
  };
  out.append("\x0ameshes\\fx\0", 11);
  file(0);
  out.append("\x0bmeshes\\sky\0", 12);
  file(1);
  file(2);
  return out + names + "abc";
}

static void Test_ArchiveMembers()
{
  using namespace skydiag::dump_tool;
  namespace fs = std::filesystem;
  const auto root = fs::temp_directory_path() / ("skydiag-bsa-" + std::to_string(
    std::chrono::steady_clock::now().time_since_epoch().count()));
  Mo2Index idx;
  idx.profileDir = root / "profile";
  idx.modlistPath = idx.profileDir / "modlist.txt";
  idx.modDirs = {root / "High", root / "Low"};
  idx.modNames = {L"High", L"Low"};
  idx.overwriteDir = root / "overwrite";
  WriteTextFile(idx.modlistPath, "+High\n+Low\n");
  WriteTextFile(idx.profileDir / "plugins.txt", "\xef\xbb\xbf*Arc.esp\r\n*Light.esl\n*Broken.esp\nOff.esp\n");
  WriteTextFile(idx.profileDir / "archives.txt", "Off.bsa\n");
  WriteTextFile(idx.profileDir / "Skyrim.ini", " [Archive]  \n  sResourceArchiveList2 = Stock.bsa, Other.bsa\n");
  const auto newer = MakeBsa(105);
  const auto older = MakeBsa(104);
  WriteTextFile(idx.modDirs[0] / "Off.bsa", newer);
  WriteTextFile(idx.modDirs[0] / "Light - Textures.bsa", newer);
  WriteTextFile(idx.modDirs[1] / "light - textures.bsa", older);
  WriteTextFile(idx.modDirs[0] / "Arc.bsa", newer);
  WriteTextFile(idx.overwriteDir / "Arc.bsa", older);
  WriteTextFile(idx.modDirs[0] / "Broken.bsa", newer.substr(0, newer.size() - 4));
  WriteTextFile(idx.modDirs[1] / "Broken.bsa", newer);
  WriteTextFile(root / "Data" / "Stock.bsa", newer);
  WriteTextFile(root / "Skyrim.ccc", "Free.esm\n");
  WriteTextFile(root / "Data" / "Free.bsa", older);
  std::vector<BsaProvider> targets, duplicate, wrong, unsafe;
  const auto scan = TraceBsaProviders(idx, root, {
    {L"Data/Meshes/Sky/LIGHT.NIF", targets}, {L"meshes\\sky\\light.nif", duplicate},
    {L"meshes\\fx\\light.nif", wrong}, {L"..\\meshes\\sky\\light.nif", unsafe}});
  assert(scan.indexed == 4 && scan.skipped == 1 && !scan.limited);
  assert(targets.size() == 4 && duplicate.size() == 4 && wrong.empty() && unsafe.empty());
  assert(targets[1].mod == L"overwrite" && targets[1].archive == L"Arc.bsa");
  assert(targets.front().mod == L"High" && targets.front().archive == L"Light - Textures.bsa");
  assert(targets[2].mod == L"Data" && targets[3].mod == L"Data");

  // The first member would match. Reject the whole archive when later
  // metadata, counts or the matched extent are invalid.
  for (const auto pos : {0u, 4u, 8u, 12u, 16u, 20u, 24u, 28u, 52u, 56u, 84u, 107u, 111u}) {
    auto bad = newer;
    bad[pos] = static_cast<char>(pos == 12 ? 0 : 255);
    WriteTextFile(idx.modDirs[0] / "Broken.bsa", bad);
    targets.clear();
    const auto check = TraceBsaProviders(idx, root, {{L"meshes\\fx\\arc.nif", targets}});
    assert(check.skipped == 1 && targets.size() == 4);
  }
  // A non-directory in place of a priority folder cannot establish that a
  // lower archive is visible. A removed folder also invalidates attribution.
  WriteTextFile(root / "Unreadable", "not a directory");
  idx.modDirs.front() = root / "Unreadable";
  targets.clear();
  const auto blocked = TraceBsaProviders(idx, root, {{L"meshes\\sky\\light.nif", targets}});
  assert(blocked.incomplete_folders && targets.size() == 1 && targets[0].mod == L"overwrite");
  std::error_code linkError;
  fs::create_directory_symlink(root / "High", root / "Redirect", linkError);
  if (!linkError) {
    idx.modDirs.front() = root / "Redirect";
    targets.clear();
    const auto redirected = TraceBsaProviders(idx, root, {{L"meshes\\sky\\light.nif", targets}});
    assert(redirected.incomplete_folders && targets.size() == 1 && targets[0].mod == L"overwrite");
  }
  idx.modDirs.front() = root / "Removed";
  targets.clear();
  const auto removed = TraceBsaProviders(idx, root, {{L"meshes\\sky\\light.nif", targets}});
  assert(removed.incomplete_folders);
  idx.modlistPath.clear();
  targets.clear();
  TraceBsaProviders(idx, root, {{L"meshes\\sky\\light.nif", targets}});
  assert(targets.empty());
  std::error_code ec;
  fs::remove_all(root, ec);
}

int main()
{
  Test_ArchiveMembers();
  Test_FolderCacheGivesTheSameProviders();
  Test_ProvidersPastMaxPath();
  Test_CleanMo2ModFolderName();
  Test_InferModName_StandardPath();
  Test_InferModName_CaseInsensitive();
  Test_InferModName_ParentFolderNamedMods();
  Test_InferModName_NoModsDir();
  Test_InferModName_EmptyInput();
  Test_InferModName_TrailingMods();
  Test_InferModName_NoTrailingBackslash();

  Test_InferBaseDir_SingleMatch();
  Test_InferBaseDir_NoMatch();
  Test_InferBaseDir_EmptyPaths();
  Test_InferBaseDir_EmptyStringsIgnored();
  Test_ActiveProfileProviderScan_DoesNotIncludeDisabledMods();
  Test_CrashTimeCaptureWinsOverCurrentProfile();

  return 0;
}
