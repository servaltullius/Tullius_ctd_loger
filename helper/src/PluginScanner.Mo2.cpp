#include "PluginScannerInternal.h"

#include <ShlObj.h>

#include <sstream>
#include <unordered_set>

#include "HelperCommon.h"
#include "SkyrimDiagQSettings.h"
#include "SkyrimDiagStringUtil.h"

namespace skydiag::helper {
namespace {

using skydiag::WideLower;
using internal::ExistsNoThrow;

// ModOrganizer.ini's selected_profile, as QSettings wrote it (DecodeQSettingsIniValue).
std::string ParseSelectedProfileValue(std::string raw)
{
  return skydiag::DecodeQSettingsIniValue(std::move(raw));
}

std::filesystem::path ResolveMo2IniFromModulePath(const std::filesystem::path& modulePath)
{
  if (modulePath.empty()) {
    return {};
  }

  const std::wstring moduleLower = WideLower(modulePath.filename().wstring());
  if (moduleLower != L"usvfs_x64.dll" && moduleLower != L"uvsfs64.dll") {
    return {};
  }

  std::vector<std::filesystem::path> candidates;
  if (modulePath.has_parent_path()) {
    candidates.push_back(modulePath.parent_path() / "ModOrganizer.ini");
    if (modulePath.parent_path().has_parent_path()) {
      candidates.push_back(modulePath.parent_path().parent_path() / "ModOrganizer.ini");
    }
  }

  for (const auto& candidate : candidates) {
    if (ExistsNoThrow(candidate)) {
      return candidate;
    }
  }
  return {};
}

}  // namespace

namespace internal {

// Portable ModOrganizer.ini files that may belong to the running MO2: next to
// or above the game folder, then next to the loaded usvfs DLL. Existing files
// only, in that order, without duplicates.
std::vector<Mo2InstanceCandidate> CollectPortableMo2Inis(
  const std::filesystem::path& gameExeDir,
  const std::vector<std::wstring>* modulePaths)
{
  std::vector<Mo2InstanceCandidate> out;
  std::unordered_set<std::wstring> seenInis;
  const auto add = [&](const std::filesystem::path& ini) {
    if (ini.empty() || !ExistsNoThrow(ini)) {
      return;
    }
    const auto normalized = ini.lexically_normal();
    if (!seenInis.insert(WideLower(normalized.wstring())).second) {
      return;
    }
    // MO2 always runs the portable instance of an install holding portable.txt.
    out.push_back(Mo2InstanceCandidate{ normalized, ExistsNoThrow(normalized.parent_path() / L"portable.txt") });
  };
  add(gameExeDir / "ModOrganizer.ini");
  add(gameExeDir.parent_path() / "ModOrganizer.ini");
  if (modulePaths) {
    std::unordered_set<std::wstring> seenModules;
    for (const auto& rawPath : *modulePaths) {
      if (rawPath.empty() || !seenModules.insert(WideLower(rawPath)).second) {
        continue;
      }
      add(ResolveMo2IniFromModulePath(std::filesystem::path(rawPath)));
    }
  }
  return out;
}

// A global (non-portable) MO2 instance keeps its ModOrganizer.ini under
// %LOCALAPPDATA%\ModOrganizer\<instance>, not next to ModOrganizer.exe; MO2
// records the instance it runs as CurrentInstance (empty for portable).
std::filesystem::path FindGlobalMo2InstanceIni()
{
  wchar_t name[512]{};
  DWORD bytes = sizeof(name);
  if (RegGetValueW(
        HKEY_CURRENT_USER, L"Software\\Mod Organizer Team\\Mod Organizer", L"CurrentInstance", RRF_RT_REG_SZ, nullptr,
        name, &bytes) != ERROR_SUCCESS ||
      name[0] == L'\0') {
    return {};
  }
  wchar_t* localAppData = nullptr;
  std::filesystem::path ini;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData) {
    ini = std::filesystem::path(localAppData) / L"ModOrganizer" / name / L"ModOrganizer.ini";
  }
  CoTaskMemFree(localAppData);
  std::error_code ec;
  return (!ini.empty() && std::filesystem::is_regular_file(ini, ec)) ? ini : std::filesystem::path{};
}

}  // namespace internal

using internal::PathToUtf8;
using internal::StripUtf8BomInPlace;
using internal::TrimAsciiInPlace;
using internal::Utf8ToPath;

Mo2InstanceChoice ChooseMo2InstanceIni(
  const std::vector<Mo2InstanceCandidate>& portableInis,
  const std::filesystem::path& globalInstanceIni)
{
  Mo2InstanceChoice choice{};
  for (const auto& candidate : portableInis) {
    if (candidate.portableLocked) {
      choice.ini = candidate.ini;
      choice.source = "portable_locked";
      return choice;
    }
  }
  if (!globalInstanceIni.empty()) {
    choice.ini = globalInstanceIni;
    choice.source = "global";
    // A portable ModOrganizer.ini is around too. MO2 would pick the global
    // instance, but one started with an explicit instance argument may not.
    choice.ambiguous = !portableInis.empty();
    return choice;
  }
  if (!portableInis.empty()) {
    choice.ini = portableInis.front().ini;
    choice.source = "portable";
  }
  return choice;
}

Mo2IniSettings ParseMo2Ini(const std::string& content)
{
  Mo2IniSettings settings{};
  std::istringstream in(content);
  std::string line;
  std::string section;
  bool firstLine = true;
  while (std::getline(in, line)) {
    if (firstLine) {
      StripUtf8BomInPlace(line);
      firstLine = false;
    }
    TrimAsciiInPlace(line);
    if (line.empty() || line[0] == '#' || line[0] == ';') {
      continue;
    }
    if (line.front() == '[' && line.back() == ']') {
      section = internal::LowerAscii(line.substr(1, line.size() - 2));
      continue;
    }
    const auto eq = line.find('=');
    if (eq == std::string::npos) {
      continue;
    }
    std::string key = line.substr(0, eq);
    TrimAsciiInPlace(key);
    key = internal::LowerAscii(key);
    const std::string value = ParseSelectedProfileValue(line.substr(eq + 1));
    if (section == "general" && key == "selected_profile") {
      settings.selected_profile = value;
    } else if (section == "settings") {
      if (key == "base_directory") {
        settings.base_directory = value;
      } else if (key == "mod_directory") {
        settings.mod_directory = value;
      } else if (key == "profiles_directory") {
        settings.profiles_directory = value;
      } else if (key == "overwrite_directory") {
        settings.overwrite_directory = value;
      }
    }
  }
  return settings;
}

std::filesystem::path ResolveMo2Directory(
  const std::string& configured,
  const std::filesystem::path& baseDir,
  const wchar_t* defaultLeaf)
{
  if (configured.empty()) {
    return (baseDir / defaultLeaf).lexically_normal();
  }
  std::string value = configured;
  constexpr std::string_view kBaseDir = "%base_dir%";
  if (const auto pos = internal::LowerAscii(value).find(kBaseDir); pos != std::string::npos) {
    value = value.substr(0, pos) + PathToUtf8(baseDir) + value.substr(pos + kBaseDir.size());
  }
  std::filesystem::path path = Utf8ToPath(value);
  if (path.is_relative()) {
    path = baseDir / path;
  }
  return path.lexically_normal();
}

std::vector<std::string> ParseMo2EnabledModsWinnerFirst(const std::string& modlistContent)
{
  // MO2 writes modlist.txt highest priority first (Profile::doWriteModlist):
  // "+Name" enabled, "-Name" disabled, "*Name" unmanaged (DLC, Creation Club).
  std::vector<std::string> mods;
  std::unordered_set<std::string> seen;
  std::istringstream in(modlistContent);
  std::string line;
  bool firstLine = true;
  while (std::getline(in, line)) {
    if (firstLine) {
      StripUtf8BomInPlace(line);
      firstLine = false;
    }
    TrimAsciiInPlace(line);
    if (line.size() < 2 || line[0] != '+') {
      continue;
    }
    std::string name = line.substr(1);
    TrimAsciiInPlace(name);
    if (!name.empty() && seen.insert(internal::LowerAscii(name)).second) {
      mods.push_back(std::move(name));
    }
  }
  return mods;
}

}  // namespace skydiag::helper
