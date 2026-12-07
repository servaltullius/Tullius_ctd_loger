#include "MinidumpUtil.h"

#include "Mo2Index.h"
#include "SkyrimDiagLongPath.h"
#include "Utf.h"

#include <algorithm>
#include <cwctype>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>

#include <nlohmann/json.hpp>

namespace skydiag::dump_tool::minidump {

namespace {

std::wstring LowerCopy(std::wstring_view s)
{
  std::wstring out(s);
  std::transform(out.begin(), out.end(), out.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
  return out;
}

bool StartsWith(std::wstring_view s, std::wstring_view prefix)
{
  return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool EndsWith(std::wstring_view s, std::wstring_view suffix)
{
  return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool IsSkseModuleLower(std::wstring_view lower)
{
  if (lower == L"skse64_loader.dll" || lower == L"skse64_steam_loader.dll" || lower == L"skse64.dll") {
    return true;
  }

  // SKSE runtime binaries usually follow skse64_<runtime>.dll, e.g. skse64_1_6_1170.dll.
  if (StartsWith(lower, L"skse64_") && EndsWith(lower, L".dll")) {
    const std::size_t runtimePos = std::size_t{ 7 };  // length of "skse64_"
    if (lower.size() > runtimePos + std::size_t{ 4 }) {
      const wchar_t c = lower[runtimePos];
      if (c >= L'0' && c <= L'9') {
        return true;
      }
    }
  }

  return false;
}

bool IsLikelyWindowsSystemModulePathLower(std::wstring_view lowerPath)
{
  if (lowerPath.empty()) {
    return false;
  }

  // Typical module paths in dumps:
  // - C:\Windows\System32\...
  // - \??\C:\Windows\System32\...
  // - \SystemRoot\System32\...
  // - C:\Windows\Microsoft.NET\Framework64\v4.0.30319\clr.dll: the .NET
  //   Framework runtime, which a mod or overlay that runs .NET code in the
  //   game loads; never itself the mod (2026-11-07: a freeze report named
  //   clr.dll as the suspected mod, with High confidence).
  // - C:\Windows\assembly\NativeImages_v4.0.30319_64\mscorlib\<id>\mscorlib.ni.dll:
  //   the .NET Framework's precompiled libraries, the frames right below
  //   clr.dll on a managed thread's stack.
  // - C:\Program Files\dotnet\shared\Microsoft.NETCore.App\8.0.11\System.Private.CoreLib.dll:
  //   the shared .NET (Core) runtime and its libraries.
  // Only these folders, not everything under C:\Windows: a DLL some other
  // software put elsewhere in there stays a module to name.
  const bool hasWindowsSystemDir =
    (lowerPath.find(L"\\windows\\system32\\") != std::wstring::npos) ||
    (lowerPath.find(L"\\windows\\syswow64\\") != std::wstring::npos) ||
    (lowerPath.find(L"\\windows\\winsxs\\") != std::wstring::npos) ||
    (lowerPath.find(L"\\windows\\microsoft.net\\") != std::wstring::npos) ||
    (lowerPath.find(L"\\windows\\assembly\\") != std::wstring::npos) ||
    (lowerPath.find(L"\\dotnet\\shared\\microsoft.") != std::wstring::npos) ||
    (lowerPath.find(L"\\systemroot\\system32\\") != std::wstring::npos);
  return hasWindowsSystemDir;
}

std::vector<std::wstring> DefaultHookFrameworkDlls()
{
  return {
    L"enginefixes.dll",
    L"ssedisplaytweaks.dll",
    L"po3_tweaks.dll",
    L"hdtssephysics.dll",
    L"hdtsmp64.dll",
    L"storageutil.dll",
    L"crashlogger.dll",
    L"crashloggersse.dll",
    L"usvfs_x64.dll",
    L"uvsfs64.dll",
    L"sl.interposer.dll",
    L"skse64.dll",
    L"skse64_loader.dll",
    L"skse64_steam_loader.dll",
  };
}

std::string ModuleVersionString(const VS_FIXEDFILEINFO& info)
{
  if (info.dwSignature != VS_FFI_SIGNATURE) {
    return {};
  }
  const auto major = static_cast<unsigned>(HIWORD(info.dwFileVersionMS));
  const auto minor = static_cast<unsigned>(LOWORD(info.dwFileVersionMS));
  const auto build = static_cast<unsigned>(HIWORD(info.dwFileVersionLS));
  const auto revision = static_cast<unsigned>(LOWORD(info.dwFileVersionLS));
  return std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(build) + "." + std::to_string(revision);
}

std::mutex g_hookFrameworksMutex;
std::vector<std::wstring> g_hookFrameworkDlls = DefaultHookFrameworkDlls();

}  // namespace

bool MappedFile::Open(const std::wstring& path, std::wstring* err)
{
  Close();

  // A dump in a long output folder (SkyrimDiagLongPath.h).
  HANDLE rawFile = CreateFileW(
    skydiag::PathForIo(path).c_str(),
    GENERIC_READ,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL,
    nullptr);
  if (rawFile == INVALID_HANDLE_VALUE) {
    if (err) *err = L"CreateFileW failed: " + std::to_wstring(GetLastError());
    return false;
  }
  skydiag::UniqueHandle fileGuard(rawFile);

  LARGE_INTEGER sz{};
  if (!GetFileSizeEx(fileGuard.get(), &sz)) {
    if (err) *err = L"GetFileSizeEx failed: " + std::to_wstring(GetLastError());
    return false;
  }
  if (sz.QuadPart <= 0) {
    if (err) *err = L"File is empty";
    return false;
  }

  skydiag::UniqueHandle mappingGuard(
    CreateFileMappingW(fileGuard.get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
  if (!mappingGuard) {
    if (err) *err = L"CreateFileMappingW failed: " + std::to_wstring(GetLastError());
    return false;
  }

  void* rawView = MapViewOfFile(mappingGuard.get(), FILE_MAP_READ, 0, 0, 0);
  if (!rawView) {
    if (err) *err = L"MapViewOfFile failed: " + std::to_wstring(GetLastError());
    return false;
  }

  // Success — transfer ownership to members.
  file = std::move(fileGuard);
  mapping = std::move(mappingGuard);
  view = rawView;
  size = static_cast<std::uint64_t>(sz.QuadPart);

  if (err) err->clear();
  return true;
}

void MappedFile::Close() noexcept
{
  if (view) {
    UnmapViewOfFile(view);
    view = nullptr;
  }
  mapping.reset();
  file.reset();
  size = 0;
}

MappedFile::~MappedFile()
{
  Close();
}

bool ReadStreamSized(void* dumpBase, std::uint64_t dumpSize, std::uint32_t streamType, void** outPtr, ULONG* outSize)
{
  if (!dumpBase || !outPtr || !outSize || dumpSize < sizeof(MINIDUMP_HEADER)) {
    return false;
  }

  const auto* hdr = static_cast<const MINIDUMP_HEADER*>(dumpBase);
  if (hdr->Signature != MINIDUMP_SIGNATURE) {
    return false;
  }

  const std::uint64_t dirOff = static_cast<std::uint64_t>(hdr->StreamDirectoryRva);
  const std::uint64_t n = static_cast<std::uint64_t>(hdr->NumberOfStreams);
  if (dirOff > dumpSize) {
    return false;
  }
  const std::uint64_t maxDirs = (dumpSize - dirOff) / sizeof(MINIDUMP_DIRECTORY);
  if (n == 0 || n > maxDirs) {
    return false;
  }

  const auto* base = static_cast<const std::uint8_t*>(dumpBase);
  const auto* dirs = reinterpret_cast<const MINIDUMP_DIRECTORY*>(base + dirOff);

  for (std::uint64_t i = 0; i < n; i++) {
    if (dirs[i].StreamType != streamType) {
      continue;
    }

    const std::uint64_t rva = static_cast<std::uint64_t>(dirs[i].Location.Rva);
    const std::uint64_t sz = static_cast<std::uint64_t>(dirs[i].Location.DataSize);
    if (rva > dumpSize) {
      return false;
    }
    if (sz > (dumpSize - rva)) {
      return false;
    }

    *outPtr = const_cast<std::uint8_t*>(base + rva);
    *outSize = static_cast<ULONG>(sz);
    return true;
  }

  return false;
}

bool ReadMinidumpStringUtf8(void* dumpBase, std::uint64_t dumpSize, RVA rva, std::string& out)
{
  out.clear();
  if (!dumpBase || dumpSize < sizeof(std::uint32_t) || rva == 0) {
    return false;
  }

  const std::uint64_t off = static_cast<std::uint64_t>(rva);
  if (off + sizeof(std::uint32_t) > dumpSize) {
    return false;
  }

  const auto* base = static_cast<const std::uint8_t*>(dumpBase);
  const auto* lenPtr = reinterpret_cast<const std::uint32_t*>(base + off);
  const std::uint32_t lenBytes = *lenPtr;

  if ((lenBytes % 2u) != 0u) {
    return false;
  }
  // No Windows path is longer than 32767 characters; a longer string is a
  // damaged or crafted dump.
  constexpr std::uint32_t kMaxStringBytes = 32767u * sizeof(wchar_t);
  if (lenBytes > kMaxStringBytes) {
    return false;
  }
  if (off + sizeof(std::uint32_t) + lenBytes > dumpSize) {
    return false;
  }

  const auto* wbuf = reinterpret_cast<const wchar_t*>(base + off + sizeof(std::uint32_t));
  const std::wstring_view w(wbuf, lenBytes / sizeof(wchar_t));
  out = WideToUtf8(w);
  return true;
}

std::optional<ModuleHit> ModuleForAddress(void* dumpBase, std::uint64_t dumpSize, std::uint64_t addr)
{
  void* ptr = nullptr;
  ULONG size = 0;
  if (!ReadStreamSized(dumpBase, dumpSize, ModuleListStream, &ptr, &size)) {
    return std::nullopt;
  }
  if (size < sizeof(MINIDUMP_MODULE_LIST)) {
    return std::nullopt;
  }

  const auto* list = static_cast<const MINIDUMP_MODULE_LIST*>(ptr);
  const std::uint64_t need =
    static_cast<std::uint64_t>(offsetof(MINIDUMP_MODULE_LIST, Modules)) +
    static_cast<std::uint64_t>(list->NumberOfModules) * static_cast<std::uint64_t>(sizeof(MINIDUMP_MODULE));
  if (need > static_cast<std::uint64_t>(size)) {
    return std::nullopt;
  }

  for (ULONG i = 0; i < list->NumberOfModules; i++) {
    const auto& mod = list->Modules[i];
    const std::uint64_t base = mod.BaseOfImage;
    const std::uint64_t end = base + mod.SizeOfImage;
    if (addr < base || addr >= end) {
      continue;
    }

    std::string utf8;
    if (!ReadMinidumpStringUtf8(dumpBase, dumpSize, mod.ModuleNameRva, utf8)) {
      return std::nullopt;
    }

    const std::wstring wpath = Utf8ToWide(utf8);
    std::filesystem::path p(wpath);
    const auto file = p.filename().wstring();

    ModuleHit hit{};
    hit.base = base;
    hit.path = wpath;
    hit.filename = file;
    hit.plusOffset = ModulePlusOffsetText(file, addr - base);
    return hit;
  }

  return std::nullopt;
}

std::wstring ModulePlusOffsetText(std::wstring_view filename, std::uint64_t offset)
{
  wchar_t hex[32]{};
  swprintf_s(hex, L"+0x%llx", static_cast<unsigned long long>(offset));
  std::wstring out(filename);
  out += hex;
  return out;
}

bool IsGraphicsRuntimeName(std::wstring_view filename)
{
  std::wstring lower(filename);
  std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
  return lower == L"d3d11.dll" || lower == L"d3d12.dll" || lower == L"dxgi.dll" || lower == L"d3d9.dll" ||
         lower == L"opengl32.dll";
}

bool IsSystemishModule(std::wstring_view filename)
{
  std::wstring lower(filename);
  std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });

  const wchar_t* k[] = {
    // Core Windows
    L"kernelbase.dll", L"ntdll.dll",     L"kernel32.dll",  L"ucrtbase.dll",
    L"msvcp140.dll",   L"vcruntime140.dll", L"vcruntime140_1.dll", L"concrt140.dll", L"user32.dll",
    L"gdi32.dll",      L"combase.dll",   L"ole32.dll",     L"ws2_32.dll",
    L"win32u.dll",     L"advapi32.dll",  L"rpcrt4.dll",    L"sechost.dll",
    // Graphics / DirectX runtime
    L"d3d11.dll",      L"d3d12.dll",     L"d3d12core.dll", L"dxgi.dll",      L"d3d9.dll",
    L"opengl32.dll",   L"d3dcompiler_47.dll", L"dxcore.dll",
    // Debugging
    L"dbghelp.dll",    L"dbgcore.dll",
    // .NET runtime (Framework and Core): a mod that runs .NET code in the
    // game loads it; the runtime is not that mod. By name too, since a mod
    // can ship its own copy of the .NET (Core) runtime beside its DLL.
    L"clr.dll",        L"clrjit.dll",    L"coreclr.dll",   L"mscoree.dll",
    L"mscoreei.dll",   L"hostfxr.dll",   L"hostpolicy.dll", L"system.private.corelib.dll",
  };
  for (const auto* m : k) {
    if (lower == m) {
      return true;
    }
  }
  // The .NET Framework's precompiled libraries (mscorlib.ni.dll,
  // System.ni.dll), for a frame known by name only (a Crash Logger log).
  constexpr std::wstring_view kNativeImageSuffix = L".ni.dll";
  return lower.size() > kNativeImageSuffix.size() && EndsWith(lower, kNativeImageSuffix);
}

bool IsLikelyWindowsSystemModulePath(std::wstring_view modulePath)
{
  const std::wstring lower = LowerCopy(modulePath);
  return IsLikelyWindowsSystemModulePathLower(lower);
}

bool IsLocalFixedDrivePath(std::wstring_view path)
{
  // Drive-letter paths only: "\\server\share", "\\?\" and "\\.\" device
  // paths and relative paths are refused outright.
  if (path.size() < 3 || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/')) {
    return false;
  }
  const wchar_t drive = path[0];
  if (!((drive >= L'A' && drive <= L'Z') || (drive >= L'a' && drive <= L'z'))) {
    return false;
  }
  const wchar_t root[] = { drive, L':', L'\\', L'\0' };
  return GetDriveTypeW(root) == DRIVE_FIXED;
}

bool IsSystemishModuleAt(std::wstring_view filename, std::wstring_view modulePath)
{
  const std::wstring lowerPath = LowerCopy(modulePath);
  if (IsLikelyWindowsSystemModulePathLower(lowerPath)) {
    return true;
  }
  // ENB, ReShade and DXVK ship proxies named like the DirectX runtime
  // (d3d11.dll, dxgi.dll, ...). A copy loaded from outside Windows is that
  // injector, a mod to suspect, not the system runtime.
  if (!lowerPath.empty() && IsGraphicsRuntimeName(filename)) {
    return false;
  }
  return IsSystemishModule(filename);
}

bool IsPassiveHookModule(std::wstring_view filename)
{
  const std::wstring lower = LowerCopy(filename);
  return IsSkseModuleLower(lower) || lower == L"crashlogger.dll" || lower == L"crashloggersse.dll" ||
         lower == L"usvfs_x64.dll" || lower == L"uvsfs64.dll";
}

bool IsGameExeModule(std::wstring_view filename)
{
  const std::wstring lower = WideLower(filename);
  return (lower == L"skyrimse.exe" || lower == L"skyrimae.exe" || lower == L"skyrimvr.exe" || lower == L"skyrim.exe");
}

void LoadHookFrameworksFromJson(const std::filesystem::path& jsonPath)
{
  if (jsonPath.empty()) {
    return;
  }

  try {
    std::ifstream f(jsonPath);
    if (!f.is_open()) {
      return;
    }

    const auto j = nlohmann::json::parse(f, nullptr, /*allow_exceptions=*/true);
    if (!j.is_object() || !j.contains("frameworks") || !j["frameworks"].is_array()) {
      return;
    }
    if (!j.contains("version") || !j["version"].is_number_unsigned()) {
      return;  // Reject files without version tag.
    }

    std::vector<std::wstring> loaded;
    loaded.reserve(j["frameworks"].size());
    for (const auto& fw : j["frameworks"]) {
      if (!fw.is_object()) {
        continue;
      }
      const auto it = fw.find("dll");
      if (it == fw.end() || !it->is_string()) {
        continue;
      }
      const std::wstring lower = LowerCopy(Utf8ToWide(it->get<std::string>()));
      if (!lower.empty()) {
        loaded.push_back(lower);
      }
    }

    if (!loaded.empty()) {
      std::lock_guard<std::mutex> lock(g_hookFrameworksMutex);
      g_hookFrameworkDlls = std::move(loaded);
    }
  } catch (...) {
    // Keep defaults on parse/IO errors.
    return;
  }
}

bool IsKnownHookFramework(std::wstring_view filename)
{
  const std::wstring lower = LowerCopy(filename);
  if (IsSkseModuleLower(lower)) {
    return true;
  }
  std::lock_guard<std::mutex> lock(g_hookFrameworksMutex);
  for (const auto& m : g_hookFrameworkDlls) {
    if (lower == m) {
      return true;
    }
  }
  return false;
}

bool IsSkseModule(std::wstring_view filename)
{
  return IsSkseModuleLower(LowerCopy(filename));
}

std::wstring ExternalSoftwareName(std::wstring_view filename, std::wstring_view modulePath)
{
  const std::wstring lowerPath = LowerCopy(modulePath);
  if (IsLikelyWindowsSystemModulePathLower(lowerPath)) {
    return {};
  }

  struct NamedDll
  {
    std::wstring_view filename;
    std::wstring_view software;
  };
  static constexpr NamedDll kNamedDlls[] = {
    { L"nvtelemetrybridge64.dll", L"NVIDIA" },
    { L"nvtelemetryapi64.dll", L"NVIDIA" },
    { L"nvtelemetry64.dll", L"NVIDIA" },
    { L"nvspcap64.dll", L"NVIDIA" },
    { L"gameoverlayrenderer64.dll", L"Steam overlay" },
    { L"discordhook64.dll", L"Discord overlay" },
    { L"rtsshooks64.dll", L"RivaTuner Statistics Server" },
    { L"graphics-hook64.dll", L"OBS Studio" },
  };
  const std::wstring lowerName = LowerCopy(filename);
  for (const auto& dll : kNamedDlls) {
    if (lowerName == dll.filename) {
      return std::wstring(dll.software);
    }
  }

  struct VendorFolder
  {
    std::wstring_view folder;
    std::wstring_view software;
  };
  static constexpr VendorFolder kVendorFolders[] = {
    { L"\\program files\\nvidia corporation\\", L"NVIDIA" },
    { L"\\program files (x86)\\nvidia corporation\\", L"NVIDIA" },
    { L"\\program files\\amd\\", L"AMD" },
    { L"\\program files (x86)\\amd\\", L"AMD" },
    { L"\\program files\\intel\\", L"Intel" },
    { L"\\program files (x86)\\intel\\", L"Intel" },
  };
  for (const auto& vendor : kVendorFolders) {
    if (lowerPath.find(vendor.folder) != std::wstring::npos) {
      return std::wstring(vendor.software);
    }
  }
  return {};
}

bool IsExternalSoftwareModule(std::wstring_view filename, std::wstring_view modulePath)
{
  return !ExternalSoftwareName(filename, modulePath).empty();
}

std::vector<ModuleInfo> LoadAllModules(void* dumpBase, std::uint64_t dumpSize)
{
  std::vector<ModuleInfo> out;

  void* ptr = nullptr;
  ULONG size = 0;
  if (!ReadStreamSized(dumpBase, dumpSize, ModuleListStream, &ptr, &size) || !ptr || size < sizeof(MINIDUMP_MODULE_LIST)) {
    return out;
  }

  const auto* list = static_cast<const MINIDUMP_MODULE_LIST*>(ptr);
  const std::uint64_t need =
    static_cast<std::uint64_t>(offsetof(MINIDUMP_MODULE_LIST, Modules)) +
    static_cast<std::uint64_t>(list->NumberOfModules) * static_cast<std::uint64_t>(sizeof(MINIDUMP_MODULE));
  if (need > static_cast<std::uint64_t>(size)) {
    return out;
  }

  out.reserve(list->NumberOfModules);
  for (ULONG i = 0; i < list->NumberOfModules; i++) {
    const auto& mod = list->Modules[i];
    std::string utf8;
    if (!ReadMinidumpStringUtf8(dumpBase, dumpSize, mod.ModuleNameRva, utf8)) {
      continue;
    }

    ModuleInfo mi{};
    mi.base = mod.BaseOfImage;
    mi.end = mi.base + mod.SizeOfImage;
    mi.time_date_stamp = mod.TimeDateStamp;
    mi.version = ModuleVersionString(mod.VersionInfo);
    mi.path = Utf8ToWide(utf8);
    mi.filename = std::filesystem::path(mi.path).filename().wstring();
    mi.inferred_mod_name = InferMo2ModNameFromPath(mi.path);
    // GPU vendor tools and overlays are not mods: like Windows DLLs they are
    // never a suspect for being on the stack (a fault inside one is reported
    // by the fault module, see EvidenceBuilder).
    mi.external_software = ExternalSoftwareName(mi.filename, mi.path);
    mi.is_systemish = IsSystemishModuleAt(mi.filename, mi.path) || !mi.external_software.empty();
    mi.is_game_exe = IsGameExeModule(mi.filename);
    mi.is_known_hook_framework = IsKnownHookFramework(mi.filename);
    out.push_back(std::move(mi));
  }

  std::sort(out.begin(), out.end(), [](const ModuleInfo& a, const ModuleInfo& b) { return a.base < b.base; });
  return out;
}

std::optional<std::size_t> FindModuleIndexForAddress(const std::vector<ModuleInfo>& mods, std::uint64_t addr)
{
  if (mods.empty()) {
    return std::nullopt;
  }

  // lower_bound by base, then check previous element.
  const auto it = std::upper_bound(mods.begin(), mods.end(), addr, [](std::uint64_t value, const ModuleInfo& m) {
    return value < m.base;
  });

  if (it == mods.begin()) {
    return std::nullopt;
  }
  const auto& cand = *(it - 1);
  if (addr >= cand.base && addr < cand.end) {
    return static_cast<std::size_t>(std::distance(mods.begin(), it - 1));
  }
  return std::nullopt;
}

std::vector<UnloadedModule> LoadUnloadedModules(void* dumpBase, std::uint64_t dumpSize)
{
  std::vector<UnloadedModule> out;
  void* ptr = nullptr;
  ULONG size = 0;
  if (!ReadStreamSized(dumpBase, dumpSize, UnloadedModuleListStream, &ptr, &size) || !ptr ||
      size < sizeof(MINIDUMP_UNLOADED_MODULE_LIST)) {
    return out;
  }
  MINIDUMP_UNLOADED_MODULE_LIST list{};
  std::memcpy(&list, ptr, sizeof(list));
  if (list.SizeOfHeader < sizeof(MINIDUMP_UNLOADED_MODULE_LIST) ||
      list.SizeOfEntry < sizeof(MINIDUMP_UNLOADED_MODULE) || list.SizeOfHeader > size) {
    return out;
  }
  const std::uint64_t need =
    static_cast<std::uint64_t>(list.SizeOfHeader) + static_cast<std::uint64_t>(list.NumberOfEntries) * list.SizeOfEntry;
  if (need > size) {
    return out;
  }
  const auto* bytes = static_cast<const std::uint8_t*>(ptr);
  out.reserve(list.NumberOfEntries);
  for (ULONG32 i = 0; i < list.NumberOfEntries; ++i) {
    MINIDUMP_UNLOADED_MODULE mod{};
    std::memcpy(&mod, bytes + list.SizeOfHeader + static_cast<std::size_t>(i) * list.SizeOfEntry, sizeof(mod));
    std::string utf8;
    if (mod.SizeOfImage == 0 || !ReadMinidumpStringUtf8(dumpBase, dumpSize, mod.ModuleNameRva, utf8)) {
      continue;
    }
    out.push_back({ mod.BaseOfImage, mod.BaseOfImage + mod.SizeOfImage,
                    std::filesystem::path(Utf8ToWide(utf8)).filename().wstring() });
  }
  return out;
}

const UnloadedModule* FindUnloadedModule(const std::vector<UnloadedModule>& mods, std::uint64_t addr)
{
  for (auto it = mods.rbegin(); it != mods.rend(); ++it) {
    if (addr >= it->base && addr < it->end) {
      return &*it;
    }
  }
  return nullptr;
}

std::vector<std::pair<std::uint32_t, std::uint64_t>> LoadThreadStartAddresses(void* dumpBase, std::uint64_t dumpSize)
{
  std::vector<std::pair<std::uint32_t, std::uint64_t>> out;
  void* ptr = nullptr;
  ULONG size = 0;
  if (!ReadStreamSized(dumpBase, dumpSize, ThreadInfoListStream, &ptr, &size) || !ptr ||
      size < sizeof(MINIDUMP_THREAD_INFO_LIST)) {
    return out;
  }
  MINIDUMP_THREAD_INFO_LIST list{};
  std::memcpy(&list, ptr, sizeof(list));
  if (list.SizeOfHeader < sizeof(MINIDUMP_THREAD_INFO_LIST) || list.SizeOfEntry < sizeof(MINIDUMP_THREAD_INFO) ||
      list.SizeOfHeader > size) {
    return out;
  }
  const std::uint64_t need =
    static_cast<std::uint64_t>(list.SizeOfHeader) + static_cast<std::uint64_t>(list.NumberOfEntries) * list.SizeOfEntry;
  if (need > size) {
    return out;
  }
  const auto* bytes = static_cast<const std::uint8_t*>(ptr);
  out.reserve(list.NumberOfEntries);
  for (ULONG32 i = 0; i < list.NumberOfEntries; ++i) {
    MINIDUMP_THREAD_INFO info{};
    std::memcpy(&info, bytes + list.SizeOfHeader + static_cast<std::size_t>(i) * list.SizeOfEntry, sizeof(info));
    out.emplace_back(info.ThreadId, info.StartAddress);
  }
  return out;
}

std::optional<std::span<const MINIDUMP_THREAD>> ReadThreadList(void* dumpBase, std::uint64_t dumpSize)
{
  void* ptr = nullptr;
  ULONG size = 0;
  constexpr auto entriesOffset = offsetof(MINIDUMP_THREAD_LIST, Threads);
  if (!ReadStreamSized(dumpBase, dumpSize, ThreadListStream, &ptr, &size) || !ptr || size < entriesOffset) {
    return std::nullopt;
  }

  const auto* list = static_cast<const MINIDUMP_THREAD_LIST*>(ptr);
  if (list->NumberOfThreads > (size - entriesOffset) / sizeof(MINIDUMP_THREAD)) {
    return std::nullopt;
  }
  return std::span<const MINIDUMP_THREAD>(list->Threads, list->NumberOfThreads);
}

std::vector<ThreadRecord> LoadThreads(void* dumpBase, std::uint64_t dumpSize)
{
  std::vector<ThreadRecord> out;
  const auto threads = ReadThreadList(dumpBase, dumpSize);
  if (!threads) {
    return out;
  }

  out.reserve(threads->size());
  for (const auto& th : *threads) {
    ThreadRecord tr{};
    tr.tid = th.ThreadId;
    tr.stack = th.Stack;
    tr.context = th.ThreadContext;
    out.push_back(std::move(tr));
  }
  return out;
}

bool ReadThreadContextWin64(void* dumpBase, std::uint64_t dumpSize, const ThreadRecord& tr, CONTEXT& out)
{
  if (!dumpBase) {
    return false;
  }
  const std::uint64_t rva = static_cast<std::uint64_t>(tr.context.Rva);
  const std::uint64_t sz = static_cast<std::uint64_t>(tr.context.DataSize);
  if (rva == 0 || sz == 0 || rva > dumpSize || sz > (dumpSize - rva)) {
    return false;
  }

  const auto* base = static_cast<const std::uint8_t*>(dumpBase);
  const std::size_t copyN = static_cast<std::size_t>(std::min<std::uint64_t>(sz, sizeof(CONTEXT)));
  std::memset(&out, 0, sizeof(out));
  std::memcpy(&out, base + rva, copyN);
  return true;
}

bool GetThreadContextBytes(
  void* dumpBase,
  std::uint64_t dumpSize,
  const ThreadRecord& tr,
  const std::uint8_t*& outPtr,
  std::size_t& outSize)
{
  outPtr = nullptr;
  outSize = 0;
  const std::uint64_t rva = static_cast<std::uint64_t>(tr.context.Rva);
  const std::uint64_t sz = static_cast<std::uint64_t>(tr.context.DataSize);
  if (!dumpBase || rva == 0 || sz == 0 || rva > dumpSize || sz > (dumpSize - rva)) {
    return false;
  }
  outPtr = static_cast<const std::uint8_t*>(dumpBase) + rva;
  outSize = static_cast<std::size_t>(sz);
  return true;
}

bool GetThreadStackBytes(
  void* dumpBase,
  std::uint64_t dumpSize,
  const ThreadRecord& tr,
  const std::uint8_t*& outPtr,
  std::size_t& outSize,
  std::uint64_t& outBaseAddr)
{
  outPtr = nullptr;
  outSize = 0;
  outBaseAddr = 0;

  const std::uint64_t rva = static_cast<std::uint64_t>(tr.stack.Memory.Rva);
  const std::uint64_t sz = static_cast<std::uint64_t>(tr.stack.Memory.DataSize);
  if (!dumpBase || rva == 0 || sz == 0 || rva > dumpSize || sz > (dumpSize - rva)) {
    return false;
  }

  const auto* base = static_cast<const std::uint8_t*>(dumpBase);
  outPtr = base + rva;
  outSize = static_cast<std::size_t>(sz);
  outBaseAddr = tr.stack.StartOfMemoryRange;
  return true;
}

}  // namespace skydiag::dump_tool::minidump
