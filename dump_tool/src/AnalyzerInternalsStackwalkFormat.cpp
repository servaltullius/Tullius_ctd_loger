#include "AnalyzerInternals.h"
#include "PapyrusCall.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <utility>
#include <vector>

namespace skydiag::dump_tool::internal::stackwalk {
namespace {

using skydiag::dump_tool::minidump::FindModuleIndexForAddress;
using skydiag::dump_tool::minidump::IsSkseModule;
using skydiag::dump_tool::minidump::ModuleInfo;

std::wstring FormatModulePlusOffset(const std::vector<ModuleInfo>& modules, std::uint64_t addr)
{
  if (auto idx = FindModuleIndexForAddress(modules, addr)) {
    const auto& m = modules[*idx];
    return minidump::ModulePlusOffsetText(m.filename, addr - m.base);
  }
  wchar_t buf[64]{};
  swprintf_s(buf, L"0x%llx", static_cast<unsigned long long>(addr));
  return buf;
}

std::optional<std::pair<std::wstring, DWORD64>> TrySymbolName(HANDLE process, std::uint64_t addr)
{
  alignas(SYMBOL_INFOW) unsigned char symBuf[sizeof(SYMBOL_INFOW) + (MAX_SYM_NAME * sizeof(wchar_t))]{};
  auto* sym = reinterpret_cast<PSYMBOL_INFOW>(symBuf);
  sym->SizeOfStruct = sizeof(SYMBOL_INFOW);
  sym->MaxNameLen = MAX_SYM_NAME;

  DWORD64 displacement = 0;
  if (!SymFromAddrW(process, static_cast<DWORD64>(addr), &displacement, sym) || sym->NameLen == 0) {
    return std::nullopt;
  }
  // Without a PDB, DbgHelp names an address after the nearest exported
  // function below it, however far away. A mod DLL usually exports only
  // SKSEPlugin_Load and friends, so most of its code would be shown as
  // SKSEPlugin_Load+0x7bd57. Keep an export name only when the address is
  // close enough to plausibly be inside that function.
  constexpr DWORD64 kMaxExportSymbolDisplacement = 0x1000;
  IMAGEHLP_MODULEW64 moduleInfo{};
  moduleInfo.SizeOfStruct = sizeof(moduleInfo);
  if (displacement > kMaxExportSymbolDisplacement &&
      SymGetModuleInfoW64(process, static_cast<DWORD64>(addr), &moduleInfo) &&
      (moduleInfo.SymType == SymExport || moduleInfo.SymType == SymVirtual)) {
    return std::nullopt;
  }
  return std::pair{std::wstring(sym->Name, sym->NameLen), displacement};
}

std::wstring FormatSymbolizedFrame(
  HANDLE process,
  const std::vector<ModuleInfo>& modules,
  std::uint64_t addr,
  bool* outHasSymbol,
  bool* outHasSourceLine)
{
  if (outHasSymbol) {
    *outHasSymbol = false;
  }
  if (outHasSourceLine) {
    *outHasSourceLine = false;
  }

  const std::wstring fallback = FormatModulePlusOffset(modules, addr);
  if (!process || addr == 0) {
    return fallback;
  }

  const auto symbol = TrySymbolName(process, addr);
  if (!symbol) {
    return fallback;
  }
  if (outHasSymbol) {
    *outHasSymbol = true;
  }

  std::wstring frame;
  if (auto idx = FindModuleIndexForAddress(modules, addr)) {
    frame = modules[*idx].filename;
    frame += L"!";
  }
  frame += symbol->first;

  wchar_t offBuf[64]{};
  swprintf_s(offBuf, L"+0x%llx", static_cast<unsigned long long>(symbol->second));
  frame += offBuf;

  IMAGEHLP_LINEW64 line{};
  line.SizeOfStruct = sizeof(line);
  DWORD lineDisp = 0;
  if (SymGetLineFromAddrW64(process, static_cast<DWORD64>(addr), &lineDisp, &line) && line.FileName && line.LineNumber > 0) {
    if (outHasSourceLine) {
      *outHasSourceLine = true;
    }
    std::filesystem::path src(line.FileName);
    frame += L" [";
    frame += src.filename().wstring();
    frame += L":";
    frame += std::to_wstring(line.LineNumber);
    frame += L"]";
  }

  return frame;
}

// pcs.size() when no frame is a plugin's.
std::size_t FirstPluginFrame(const std::vector<ModuleInfo>& modules, const std::vector<std::uint64_t>& pcs)
{
  for (std::size_t i = 0; i < pcs.size(); i++) {
    const auto mi = FindModuleIndexForAddress(modules, pcs[i]);
    if (mi && !modules[*mi].is_systemish && !modules[*mi].is_game_exe) {
      return i;
    }
  }
  return pcs.size();
}

std::pair<std::size_t, std::size_t> SelectCallstackFrameRange(
  const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  std::size_t maxFrames)
{
  const std::size_t firstNonSystem = FirstPluginFrame(modules, pcs);
  const std::size_t start = (firstNonSystem != pcs.size() && firstNonSystem > 2) ? (firstNonSystem - 2) : 0;
  return { start, std::min<std::size_t>(pcs.size(), start + maxFrames) };
}

// One frame as shown: with a SkyrimSE.exe function name from the address DB
// when there is no PDB symbol (no PDB exists for the game):
// "SkyrimSE.exe+0xcc90cf (BSReadWriteLock::LockForRead+0xf)".
std::wstring FormatLabeledFrame(
  HANDLE process,
  const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  std::size_t i,
  const std::vector<std::wstring>* frameLabels,
  bool* outHasSymbol,
  bool* outHasSourceLine)
{
  auto frame = FormatSymbolizedFrame(process, modules, pcs[i], outHasSymbol, outHasSourceLine);
  if (!*outHasSymbol && frameLabels && i < frameLabels->size() && !(*frameLabels)[i].empty()) {
    frame += L" (" + (*frameLabels)[i] + L")";
  }
  return frame;
}

}  // namespace

std::vector<std::wstring> FormatCrashCallstackForReport(
  HANDLE process,
  const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  std::size_t maxFrames,
  const std::vector<std::wstring>* frameLabels,
  bool english,
  const std::vector<std::wstring>& windowFrames,
  std::uint32_t* totalFrames,
  std::uint32_t* symbolizedFrames,
  std::uint32_t* sourceLineFrames,
  std::size_t keepFrames)
{
  std::vector<std::wstring> out;
  if (pcs.empty() || maxFrames == 0) {
    return out;
  }
  // The frames above the window are formatted here; the window's own are
  // windowFrames, already formatted and counted.
  const std::size_t start = SelectCallstackFrameRange(modules, pcs, maxFrames).first;
  const auto addLeading = [&](std::size_t i) {
    bool hasSymbol = false;
    bool hasSourceLine = false;
    out.push_back(FormatLabeledFrame(process, modules, pcs, i, frameLabels, &hasSymbol, &hasSourceLine));
    if (totalFrames) {
      *totalFrames += 1;
    }
    if (hasSymbol && symbolizedFrames) {
      *symbolizedFrames += 1;
    }
    if (hasSourceLine && sourceLineFrames) {
      *sourceLineFrames += 1;
    }
  };
  constexpr std::size_t kLeadingShownWhole = 8;
  constexpr std::size_t kLeadingShownCut = 4;
  const std::size_t leading = start <= kLeadingShownWhole ? start : std::min(start, std::max(kLeadingShownCut, keepFrames));
  for (std::size_t i = 0; i < leading; i++) {
    addLeading(i);
  }
  if (leading < start) {
    // Not a frame, so not counted.
    const std::size_t skipped = start - leading;
    out.push_back(english ? L"... " + std::to_wstring(skipped) + L" frames left out"
                          : L"... 프레임 " + std::to_wstring(skipped) + L"개 생략");
  }
  out.insert(out.end(), windowFrames.begin(), windowFrames.end());
  return out;
}

std::vector<CrashBucketFrame> BuildCanonicalCallstackFrames(
  const std::vector<ModuleInfo>& modules,
  std::vector<std::uint64_t> pcs,
  std::size_t maxFrames,
  const std::vector<std::wstring>& frameLabels)
{
  std::vector<CrashBucketFrame> out;
  if (pcs.empty() || maxFrames == 0) {
    return out;
  }
  // ADR-0050: the key uses the frames above a mod's hook code, as when the
  // walk ended there, so such a crash keeps its history.
  for (std::size_t i = 1; i < pcs.size(); ++i) {
    if (!FindModuleIndexForAddress(modules, pcs[i])) {
      pcs.resize(i);
      break;
    }
  }
  // How the script engine came to call a native function differs between
  // captures of one crash and does not name the script, so the key ends there.
  bool scriptCall = false;
  for (std::size_t i = 0; i < pcs.size() && i < frameLabels.size(); ++i) {
    if (frameLabels[i].starts_with(internal::kPapyrusNativeCallLabel)) {
      pcs.resize(i + 1);
      scriptCall = true;
      break;
    }
  }

  const auto add = [&](std::size_t i) {
    if (const auto moduleIndex = FindModuleIndexForAddress(modules, pcs[i])) {
      const auto& module = modules[*moduleIndex];
      out.push_back({ module.filename, pcs[i] - module.base });
    }
  };
  constexpr std::size_t kBucketFrames = 6;
  const auto [start, end] = SelectCallstackFrameRange(modules, pcs, maxFrames);
  std::size_t next = start;
  for (; next < end && out.size() < kBucketFrames; next++) {
    add(next);
  }
  // Many functions of the game share its deep code. With no plugin frame to
  // tell such crashes apart, add the function the script called: the last
  // frames are that function, the method that unpacks its arguments, and the
  // engine's call.
  if (scriptCall && FirstPluginFrame(modules, pcs) == pcs.size()) {
    for (std::size_t i = std::max(next, pcs.size() - std::min<std::size_t>(pcs.size(), 3u)); i < pcs.size(); i++) {
      add(i);
    }
  }
  return out;
}

std::vector<ModalStackFrame> BuildModalProbeFrames(
  HANDLE process,
  const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  std::size_t maxFrames)
{
  std::vector<ModalStackFrame> out;
  const std::size_t n = std::min(pcs.size(), maxFrames);
  out.reserve(n);
  for (std::size_t i = 0; i < n; i++) {
    ModalStackFrame frame{};
    frame.pc = pcs[i];
    if (const auto idx = FindModuleIndexForAddress(modules, pcs[i])) {
      const auto& m = modules[*idx];
      frame.has_module = true;
      frame.module_filename = m.filename;
      frame.module_path = m.path;
      frame.inferred_mod_name = m.inferred_mod_name;
      frame.is_system = m.is_systemish;
      frame.is_game_exe = m.is_game_exe;
      frame.is_skse_runtime = IsSkseModule(m.filename);
      frame.is_hook_framework = m.is_known_hook_framework;
      // Modal entry points live in system DLLs; only those need names.
      if (m.is_systemish && process) {
        if (auto symbol = TrySymbolName(process, pcs[i])) {
          frame.symbol = std::move(symbol->first);
          frame.displacement = static_cast<std::uint64_t>(symbol->second);
        }
      }
    }
    out.push_back(std::move(frame));
  }
  return out;
}

std::vector<std::wstring> FormatCallstackForDisplay(
  HANDLE process,
  const std::vector<ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  std::size_t maxFrames,
  std::uint32_t* outTotalFrames,
  std::uint32_t* outSymbolizedFrames,
  std::uint32_t* outSourceLineFrames,
  bool fromTop,
  const std::vector<std::wstring>* frameLabels)
{
  if (outTotalFrames) {
    *outTotalFrames = 0;
  }
  if (outSymbolizedFrames) {
    *outSymbolizedFrames = 0;
  }
  if (outSourceLineFrames) {
    *outSourceLineFrames = 0;
  }

  std::vector<std::wstring> out;
  if (pcs.empty() || maxFrames == 0) {
    return out;
  }

  // A frozen main thread's top frames show what it waits in (ADR-0009), so
  // freeze stacks start at frame 0; crash stacks skip to the first plugin.
  const auto [start, end] = fromTop
    ? std::pair<std::size_t, std::size_t>{ 0u, std::min<std::size_t>(pcs.size(), maxFrames) }
    : SelectCallstackFrameRange(modules, pcs, maxFrames);
  out.reserve(end - start);
  for (std::size_t i = start; i < end; i++) {
    bool hasSymbol = false;
    bool hasSourceLine = false;
    out.push_back(FormatLabeledFrame(process, modules, pcs, i, frameLabels, &hasSymbol, &hasSourceLine));
    if (outTotalFrames) {
      *outTotalFrames += 1;
    }
    if (hasSymbol && outSymbolizedFrames) {
      *outSymbolizedFrames += 1;
    }
    if (hasSourceLine && outSourceLineFrames) {
      *outSourceLineFrames += 1;
    }
  }
  return out;
}

}  // namespace skydiag::dump_tool::internal::stackwalk
