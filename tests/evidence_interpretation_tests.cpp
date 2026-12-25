// Interpretation fixes from the 2026-10-19 full code review, pinned on the
// evidence builder's output:
// - H4: an ENB/ReShade d3d11.dll or dxgi.dll in the game folder is a mod, not
//   a Windows system DLL, wherever the analyzer asks (also in a paired Crash
//   Logger log's frames);
// - M18: the SKSE runtime, Crash Logger and usvfs never own a freeze from the
//   pointer scan, and one weak clue is not called multi-signal support;
// - M20: a fault-location frame alone does not claim the stack agrees;
// - M21: the pointer scan is not called the "Tullius callstack";
// - L9: C++ exception advice matches the default CrashHookMode=1;
// - L10: one missing-master item, Low once the game reached the world;
// - L12/L13: one heartbeat rule for a manual capture on a loading screen, and
//   no crash-during-loading advice for a snapshot there;
// - L16: crash history shows UTF-8 module names as written.

#include <algorithm>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "Analyzer.h"
#include "AnalyzerPipeline.h"
#include "CrashLogger.h"
#include "EvidenceBuilder.h"
#include "FreezeCandidateConsensus.h"
#include "MinidumpUtil.h"
#include "SkyrimDiagShared.h"
#include "Utf.h"

namespace {

using skydiag::dump_tool::AnalysisResult;
using skydiag::dump_tool::ActionableCandidate;
using skydiag::dump_tool::BuildEvidenceAndSummary;
using skydiag::dump_tool::EventRow;
using skydiag::dump_tool::PluginRuleDiagnosis;
using skydiag::dump_tool::SuspectItem;
using skydiag::dump_tool::WideToUtf8;
using skydiag::dump_tool::minidump::IsPassiveHookModule;
using skydiag::dump_tool::minidump::IsSystemishModuleAt;
namespace i18n = skydiag::dump_tool::i18n;

constexpr i18n::Language kLanguages[] = { i18n::Language::kEnglish, i18n::Language::kKorean };
constexpr wchar_t kGameDir[] = L"G:\\Steam\\steamapps\\common\\Skyrim Special Edition\\";

void Require(bool condition, const char* message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

bool Contains(std::wstring_view text, std::wstring_view part)
{
  return text.find(part) != std::wstring_view::npos;
}

bool AnyContains(const std::vector<std::wstring>& lines, std::wstring_view part)
{
  for (const auto& line : lines) {
    if (Contains(line, part)) {
      return true;
    }
  }
  return false;
}

bool AnyStartsWith(const std::vector<std::wstring>& lines, std::wstring_view prefix)
{
  for (const auto& line : lines) {
    if (line.rfind(prefix, 0) == 0) {
      return true;
    }
  }
  return false;
}

SuspectItem MakeSuspect(std::wstring filename, std::wstring path, i18n::ConfidenceLevel level)
{
  SuspectItem s{};
  s.module_filename = std::move(filename);
  s.module_path = std::move(path);
  s.confidence_level = level;
  s.confidence = i18n::ConfidenceText(i18n::Language::kEnglish, level);
  s.score = 12;
  return s;
}

void TestSystemishByPath()
{
  const std::wstring gameD3d11 = std::wstring(kGameDir) + L"d3d11.dll";
  Require(!IsSystemishModuleAt(L"d3d11.dll", gameD3d11), "ENB d3d11.dll in the game folder is a mod");
  Require(!IsSystemishModuleAt(L"DXGI.DLL", std::wstring(kGameDir) + L"DXGI.DLL"), "ReShade dxgi.dll too");
  Require(IsSystemishModuleAt(L"d3d11.dll", L"C:\\Windows\\System32\\d3d11.dll"), "the Windows copy");
  Require(IsSystemishModuleAt(L"d3d11.dll", L""), "without a path only the name is known");
  Require(IsSystemishModuleAt(L"KERNELBASE.dll", std::wstring(kGameDir) + L"KERNELBASE.dll"), "other system names");
  Require(IsSystemishModuleAt(L"Unknown.dll", L"C:\\Windows\\System32\\Unknown.dll"), "anything under Windows");
  Require(!IsSystemishModuleAt(L"ExampleMod.dll", L"G:\\MO2\\mods\\Example\\ExampleMod.dll"), "a mod DLL");
  // 2026-11-07: a freeze report named clr.dll as the suspected mod. The .NET
  // runtime is a Windows component that a mod running .NET code loads.
  Require(
    IsSystemishModuleAt(L"clr.dll", L"C:\\Windows\\Microsoft.NET\\Framework64\\v4.0.30319\\clr.dll"),
    "the .NET Framework runtime");
  Require(
    IsSystemishModuleAt(L"clrjit.dll", L"C:\\Windows\\Microsoft.NET\\Framework64\\v4.0.30319\\clrjit.dll"),
    "its JIT");
  Require(IsSystemishModuleAt(L"clr.dll", L""), "by name without a path (Crash Logger frames)");
  Require(
    IsSystemishModuleAt(L"wpfgfx_v0400.dll", L"C:\\Windows\\Microsoft.NET\\Framework64\\v4.0.30319\\WPF\\wpfgfx_v0400.dll"),
    "any other .NET Framework DLL, by its folder");
  Require(
    IsSystemishModuleAt(L"coreclr.dll", L"C:\\Program Files\\dotnet\\shared\\Microsoft.NETCore.App\\8.0.11\\coreclr.dll"),
    "the .NET runtime of a mod that hosts .NET 5+");
  // The frames right below the runtime on a managed thread's stack are the
  // framework's own libraries, which are no more the mod than clr.dll is.
  Require(
    IsSystemishModuleAt(
      L"mscorlib.ni.dll",
      L"C:\\Windows\\assembly\\NativeImages_v4.0.30319_64\\mscorlib\\0a1b2c\\mscorlib.ni.dll"),
    "a .NET Framework native image, by its folder");
  Require(IsSystemishModuleAt(L"System.Core.ni.dll", L""), "and by its name without a path");
  Require(
    IsSystemishModuleAt(
      L"System.Private.CoreLib.dll",
      L"C:\\Program Files\\dotnet\\shared\\Microsoft.NETCore.App\\8.0.11\\System.Private.CoreLib.dll"),
    "the shared .NET library folder");
  Require(
    IsSystemishModuleAt(
      L"System.Collections.dll",
      L"C:\\Program Files\\dotnet\\shared\\Microsoft.NETCore.App\\8.0.11\\System.Collections.dll"),
    "any library in it");
  Require(
    IsSystemishModuleAt(L"hostfxr.dll", L"G:\\MO2\\mods\\Example\\runtime\\hostfxr.dll"),
    "a .NET runtime a mod ships beside its DLL");
  Require(
    !IsSystemishModuleAt(L"Example.dll", L"D:\\Games\\Windows\\Skyrim\\Data\\SKSE\\Plugins\\Example.dll"),
    "a mod under some folder named Windows stays a mod");
  Require(
    !IsSystemishModuleAt(L"Injected.dll", L"C:\\Windows\\Injected.dll"),
    "a DLL elsewhere under Windows stays a module to name");
  Require(
    !IsSystemishModuleAt(L"NetScriptFramework.Runtime.dll", L"G:\\MO2\\mods\\NSF\\NetScriptFramework.Runtime.dll"),
    "the mod that hosts .NET stays a mod");

  Require(IsPassiveHookModule(L"skse64_1_6_1170.dll"), "SKSE runtime");
  Require(IsPassiveHookModule(L"CrashLoggerSSE.dll"), "Crash Logger");
  Require(IsPassiveHookModule(L"usvfs_x64.dll"), "MO2 usvfs");
  Require(!IsPassiveHookModule(L"hdtsmp64.dll"), "a hook framework that runs its own code");
  Require(!IsPassiveHookModule(L"ExampleMod.dll"), "a mod DLL");
}

AnalysisResult MakeCrashIn(std::wstring faultModule, std::wstring faultPath)
{
  AnalysisResult r{};
  r.dump_path = L"C:\\Logs\\SkyrimDiag_Crash_20261019_120000_000.dmp";
  r.exc_code = 0xC0000005u;
  r.exc_addr = 0x7FF612345678ull;
  r.fault_module_filename = std::move(faultModule);
  r.fault_module_path = std::move(faultPath);
  r.fault_module_plus_offset = r.fault_module_filename + L"+0x1234";
  return r;
}

void TestEnbD3d11FaultIsAMod()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    const std::wstring windowsDll = en ? L"Windows system DLL" : L"Windows 시스템 DLL";

    auto r = MakeCrashIn(L"d3d11.dll", std::wstring(kGameDir) + L"d3d11.dll");
    r.suspects.push_back(MakeSuspect(L"d3d11.dll", r.fault_module_path, i18n::ConfidenceLevel::kMedium));
    r.suspects.push_back(
      MakeSuspect(L"OtherPlugin.dll", L"G:\\MO2\\mods\\Other\\SKSE\\Plugins\\OtherPlugin.dll", i18n::ConfidenceLevel::kMedium));
    r.suspects_from_stackwalk = true;
    BuildEvidenceAndSummary(r, lang);
    Require(!Contains(r.summary_sentence, windowsDll), "the game-folder d3d11.dll is not called a Windows DLL");
    Require(Contains(r.summary_sentence, L"d3d11.dll"), "the summary names the injector DLL");
    for (const auto& e : r.evidence) {
      Require(!Contains(e.title, windowsDll), "no Windows-DLL evidence for it");
    }
    bool candidate = false;
    for (const auto& c : r.actionable_candidates) {
      candidate = candidate || c.module_filename == L"d3d11.dll";
    }
    Require(candidate, "the injector DLL on the stack is a candidate like any mod DLL");
    Require(r.quick_answer.suspect_file == L"d3d11.dll" && r.quick_answer.case_id != "none" &&
              r.quick_answer.case_id != "gpu_driver",
      "quick_answer names the game-folder d3d11.dll proxy as a mod rather than dropping it");

    auto windows = MakeCrashIn(L"d3d11.dll", L"C:\\Windows\\System32\\d3d11.dll");
    windows.suspects.push_back(
      MakeSuspect(L"OtherPlugin.dll", L"G:\\MO2\\mods\\Other\\SKSE\\Plugins\\OtherPlugin.dll", i18n::ConfidenceLevel::kMedium));
    windows.suspects_from_stackwalk = true;
    BuildEvidenceAndSummary(windows, lang);
    Require(Contains(windows.summary_sentence, windowsDll), "the System32 copy is still Windows");
    Require(windows.quick_answer.suspect_file != L"d3d11.dll", "System32 d3d11.dll is not named as a mod in quick_answer");

    // Lock owner inside a game-folder ReShade/ENB proxy (dxgi.dll) is a mod
    // lead, not a GPU driver wait; System32 dxgi.dll remains GPU driver.
    AnalysisResult proxyFreeze{};
    proxyFreeze.dump_path = L"C:\\Logs\\SkyrimDiag_Hang_20261120_010000_000.dmp";
    proxyFreeze.is_hang_like = true;
    proxyFreeze.main_thread_lock_owner.tid = 4012;
    proxyFreeze.main_thread_lock_owner.lock_type = "critical_section";
    proxyFreeze.main_thread_lock_owner.confirmed = true;
    proxyFreeze.main_thread_lock_owner.top_module = L"dxgi.dll";
    proxyFreeze.main_thread_lock_owner.top_module_path = std::wstring(kGameDir) + L"dxgi.dll";
    proxyFreeze.main_thread_lock_owner.top_mod_name = L"ReShade";
    proxyFreeze.main_thread_lock_owner.top_module_is_system = false;
    BuildEvidenceAndSummary(proxyFreeze, lang);
    Require(proxyFreeze.quick_answer.case_id == "lock_owner" && proxyFreeze.quick_answer.suspect_file == L"dxgi.dll",
      "lock owner in game-folder dxgi.dll proxy stays a mod lead");

    AnalysisResult sysFreeze = proxyFreeze;
    sysFreeze.main_thread_lock_owner.top_module_path = L"C:\\Windows\\System32\\dxgi.dll";
    sysFreeze.main_thread_lock_owner.top_mod_name.clear();
    sysFreeze.main_thread_lock_owner.top_module_is_system = true;
    BuildEvidenceAndSummary(sysFreeze, lang);
    Require(sysFreeze.quick_answer.case_id == "gpu_driver",
      "lock owner in System32 dxgi.dll remains a GPU driver lead");
  }
}

using skydiag::dump_tool::minidump::ModuleInfo;

ModuleInfo LoadedModule(std::wstring filename, std::wstring dir, std::uint64_t base)
{
  ModuleInfo m{};
  m.filename = filename;
  m.path = dir + filename;
  m.base = base;
  m.end = base + 0x100000ull;
  return m;
}

// The ENB proxy loads the Windows d3d11.dll too, so the module list holds
// both; the frame addresses tell them apart.
std::vector<ModuleInfo> EnbModules()
{
  return {
    LoadedModule(L"SkyrimSE.exe", kGameDir, 0x7FF612300000ull),
    LoadedModule(L"d3d11.dll", kGameDir, 0x7FF900000000ull),
    LoadedModule(L"d3d11.dll", L"C:\\Windows\\System32\\", 0x7FFA00000000ull),
    LoadedModule(L"KERNEL32.DLL", L"C:\\Windows\\System32\\", 0x7FFB00000000ull),
    LoadedModule(L"ntdll.dll", L"C:\\Windows\\System32\\", 0x7FFC00000000ull),
  };
}

// A crash in the d3d11.dll at `top` (the ENB copy at 0x7FF9..., the Windows
// one at 0x7FFA...), two frames there, then the game and the thread start.
std::string CrashLoggerLogWithD3d11Top(const char* top)
{
  const std::string t(top);
  return "CRASH TIME: 2026-10-19 12:00:00\n"
         "CrashLoggerSSE v1-24-0-0 Jun 28 2026 00:14:22\n\n"
         "Unhandled exception \"EXCEPTION_ACCESS_VIOLATION\" at 0x" + t + "1234 d3d11.dll+0001234\tmov rax, [rcx]\n\n"
         "PROBABLE CALL STACK:\n"
         "\t[ 0] 0x" + t + "1234 d3d11.dll+0001234\n"
         "\t[ 1] 0x" + t + "5678 d3d11.dll+0005678\n"
         "\t[ 2] 0x7FF612340001 SkyrimSE.exe+0040001\n"
         "\t[ 3] 0x7FFB00001000 KERNEL32.DLL+0001000\n"
         "\t[ 4] 0x7FFC00002000 ntdll.dll+0002000\n\n"
         "REGISTERS:\n";
}

AnalysisResult IntegrateD3d11CrashLog(const char* top, const std::filesystem::path& logPath)
{
  {
    std::ofstream log(logPath, std::ios::binary | std::ios::trunc);
    log << CrashLoggerLogWithD3d11Top(top);
  }
  AnalysisResult r = MakeCrashIn(L"d3d11.dll", std::wstring(kGameDir) + L"d3d11.dll");
  r.fault_module_offset = 0x1234u;
  r.crash_logger_log_path = logPath.wstring();
  skydiag::dump_tool::IntegrateCrashLoggerFrameSignals(EnbModules(), &r);
  return r;
}

void TestEnbD3d11CrashLoggerFramesAreAMod()
{
  const auto logPath = std::filesystem::temp_directory_path() / "skydiag_h4_enb_crashlogger.log.txt";
  const auto modules = EnbModules();

  auto enb = IntegrateD3d11CrashLog("7FF90000", logPath);
  Require(enb.crash_logger_direct_fault_module == L"d3d11.dll" && enb.crash_logger_direct_fault_eligible,
    "the fault in the game-folder d3d11.dll is a promotable direct fault");
  Require(enb.crash_logger_first_actionable_probable_module == L"d3d11.dll" &&
            enb.crash_logger_first_actionable_probable_eligible,
    "its top frame is the first actionable frame");
  Require(enb.crash_logger_probable_streak_module == L"d3d11.dll" && enb.crash_logger_probable_streak_length == 2u &&
            enb.crash_logger_probable_streak_eligible,
    "and its two frames a streak");
  Require(enb.crash_logger_frame_signal_strength > 0u, "the frames carry weight");
  BuildEvidenceAndSummary(enb, i18n::Language::kEnglish);
  bool candidate = false;
  for (const auto& c : enb.actionable_candidates) {
    candidate = candidate || c.module_filename == L"d3d11.dll";
  }
  Require(candidate, "the ENB d3d11.dll is a candidate from the Crash Logger frames");

  const std::unordered_map<std::wstring, std::wstring> noCanonical;
  const auto log = CrashLoggerLogWithD3d11Top("7FF90000");
  const auto top = skydiag::dump_tool::ParseCrashLoggerTopModulesFromSignals(
    log, skydiag::dump_tool::crashlogger_core::ParseCrashLoggerFrameSignalsAscii(
      log, skydiag::dump_tool::CrashLoggerSystemNamedModTest(modules)), noCanonical);
  Require(!top.empty() && top.front() == L"d3d11.dll", "and ranks first among the log's modules");

  // The same frames in the Windows copy stay a system DLL.
  auto windows = IntegrateD3d11CrashLog("7FFA0000", logPath);
  Require(!windows.crash_logger_direct_fault_eligible, "a fault in System32's d3d11.dll promotes nothing");
  Require(windows.crash_logger_first_actionable_probable_module.empty() &&
            !windows.crash_logger_first_actionable_probable_eligible,
    "no first actionable frame");
  Require(!windows.crash_logger_probable_streak_eligible, "no streak");
  const auto windowsLog = CrashLoggerLogWithD3d11Top("7FFA0000");
  Require(skydiag::dump_tool::ParseCrashLoggerTopModulesFromSignals(
            windowsLog, skydiag::dump_tool::crashlogger_core::ParseCrashLoggerFrameSignalsAscii(
              windowsLog, skydiag::dump_tool::CrashLoggerSystemNamedModTest(modules)), noCanonical).empty(),
    "nor a top module");
  std::error_code ec;
  std::filesystem::remove(logPath, ec);

  // A frame without an address is judged by name: only when no Windows copy
  // of that name is loaded.
  const auto bothLoaded = skydiag::dump_tool::CrashLoggerSystemNamedModTest(modules);
  Require(!bothLoaded("d3d11.dll", 0u), "both copies loaded: ambiguous, so Windows");
  const std::vector<ModuleInfo> enbOnly = { LoadedModule(L"d3d11.dll", kGameDir, 0x7FF900000000ull) };
  Require(skydiag::dump_tool::CrashLoggerSystemNamedModTest(enbOnly)("D3D11.DLL", 0u), "only the game-folder copy");
}

// A game-folder proxy whose name is a Windows DLL outside IsSystemishModule
// (e.g. OptiScaler/upscaler winmm.dll alongside System32\winmm.dll): frames in
// the game-folder copy must stay promotable instead of being dropped by the
// name-only system-path check and displaced by the plugin below it.
void TestGameFolderProxyWinmmCrashLoggerFramesAreAMod()
{
  const std::vector<ModuleInfo> modules = {
    LoadedModule(L"SkyrimSE.exe", kGameDir, 0x7FF612300000ull),
    LoadedModule(L"hdtsmp64.dll", L"G:\\MO2\\mods\\FSMP\\SKSE\\Plugins\\", 0x7FF700000000ull),
    LoadedModule(L"PDPerfPlugin.dll", L"G:\\MO2\\mods\\Upscaler\\SKSE\\Plugins\\", 0x7FF800000000ull),
    LoadedModule(L"winmm.dll", kGameDir, 0x7FF900000000ull),
    LoadedModule(L"winmm.dll", L"C:\\Windows\\System32\\", 0x7FFA00000000ull),
    LoadedModule(L"KERNEL32.DLL", L"C:\\Windows\\System32\\", 0x7FFB00000000ull),
    LoadedModule(L"ntdll.dll", L"C:\\Windows\\System32\\", 0x7FFC00000000ull),
  };

  const auto makeLog = [](const char* top) {
    const std::string t(top);
    return "CRASH TIME: 2026-11-18 19:22:04\n"
           "CrashLoggerSSE v1-27-0-0 Oct 25 2026 06:20:14\n\n"
           "Unhandled exception \"EXCEPTION_ACCESS_VIOLATION\" at 0x" + t + "1234 WINMM.dll+0001234\tmov rcx, [rbx]\n\n"
           "CALL STACK ([P]robable / [S]tack scan):\n"
           "\t[ 0][P] 0x" + t + "1234 winmm.dll+0001234\n"
           "\t[ 1][P] 0x" + t + "5678 winmm.dll+0005678\n"
           "\t[ 2][P] 0x7FF800001000 PDPerfPlugin.dll+0001000\n"
           "\t[ 3][P] 0x7FF612340001 SkyrimSE.exe+0040001\n"
           "\t[ 4][P] 0x7FFB00001000 KERNEL32.DLL+0001000\n"
           "\t[ 5][P] 0x7FFC00002000 ntdll.dll+0002000\n\n"
           "REGISTERS:\n";
  };

  const auto logPath = std::filesystem::temp_directory_path() / "skydiag_winmm_proxy_crashlogger.log.txt";
  const auto integrate = [&](const char* top) {
    {
      std::ofstream log(logPath, std::ios::binary | std::ios::trunc);
      log << makeLog(top);
    }
    AnalysisResult r = MakeCrashIn(L"winmm.dll", std::wstring(kGameDir) + L"winmm.dll");
    r.fault_module_offset = 0x1234u;
    r.crash_logger_log_path = logPath.wstring();
    skydiag::dump_tool::IntegrateCrashLoggerFrameSignals(modules, &r);
    return r;
  };

  auto proxy = integrate("7FF90000");
  Require(proxy.crash_logger_direct_fault_module == L"winmm.dll" && proxy.crash_logger_direct_fault_eligible,
    "the fault in the game-folder winmm.dll proxy is a promotable direct fault");
  Require(proxy.crash_logger_first_actionable_probable_module == L"winmm.dll" &&
            proxy.crash_logger_first_actionable_probable_eligible,
    "its top frame stays the first actionable frame instead of falling through to PDPerfPlugin.dll");
  Require(proxy.crash_logger_probable_streak_module == L"winmm.dll" && proxy.crash_logger_probable_streak_length == 2u &&
            proxy.crash_logger_probable_streak_eligible,
    "its consecutive proxy frames form a promotable streak");
  Require(proxy.crash_logger_frame_signal_strength == 66u, "direct + first actionable + streak all contribute");

  // The same frames in System32's winmm.dll stay system frames and fall through
  // to the plugin below them.
  auto windows = integrate("7FFA0000");
  Require(!windows.crash_logger_direct_fault_eligible, "a fault in System32's winmm.dll is not promoted");
  Require(windows.crash_logger_first_actionable_probable_module == L"PDPerfPlugin.dll" &&
            windows.crash_logger_first_actionable_probable_eligible,
    "System32's winmm.dll is skipped for the plugin below it");
  Require(!windows.crash_logger_probable_streak_eligible, "System32's winmm.dll frames are not a promotable streak");

  std::error_code ec;
  std::filesystem::remove(logPath, ec);

  const auto pred = skydiag::dump_tool::CrashLoggerSystemNamedModTest(modules);
  Require(pred("winmm.dll", 0x7FF900001234ull), "proxy address is recognized as the mod copy");
  Require(!pred("winmm.dll", 0x7FFA00001234ull), "System32 address stays a system DLL");
  Require(!pred("winmm.dll", 0u), "missing address with both copies loaded stays ambiguous");
  Require(!pred("PDPerfPlugin.dll", 0x7FF800001000ull), "ordinary mod DLLs are not marked system-named");
  Require(!pred("hdtsmp64.dll", 0x7FF700001000ull), "hook frameworks cannot bypass CanPromote via system-named flag");
}

// A GPU driver (nvwgf2umx.dll) or passive hook (skse64_*.dll) with a longer
// run on the probable callstack must not hide a real plugin's first actionable
// frame or consecutive streak once module paths and hook roles are known.
void TestCrashLoggerProbableStreakAndPassiveHookRescan()
{
  const auto logPath = std::filesystem::temp_directory_path() / "skydiag_test_streak_rescan.log";
  const std::vector<ModuleInfo> modules = {
    LoadedModule(
      L"nvwgf2umx.dll",
      L"C:\\Windows\\System32\\DriverStore\\FileRepository\\nv_dispi.inf_amd64_1234\\",
      0x7FFA00000000ull),
    LoadedModule(L"skse64_1_6_1170.dll", kGameDir, 0x7FF900000000ull),
    LoadedModule(L"BuggyMod.dll", L"G:\\MO2\\mods\\BuggyMod\\SKSE\\Plugins\\", 0x7FF800000000ull),
  };

  {
    std::ofstream log(logPath, std::ios::binary | std::ios::trunc);
    log << "Skyrim SSE v1.6.1170\n"
           "Unhandled exception \"EXCEPTION_ACCESS_VIOLATION\" at 0x7FFA00001234 nvwgf2umx.dll+0001234\n\n"
           "PROBABLE CALL STACK:\n"
           "\t[ 0] 0x7FFA00001234 nvwgf2umx.dll+0001234\n"
           "\t[ 1] 0x7FFA00002345 nvwgf2umx.dll+0002345\n"
           "\t[ 2] 0x7FFA00003456 nvwgf2umx.dll+0003456\n"
           "\t[ 3] 0x7FF800001000 BuggyMod.dll+0001000\n"
           "\t[ 4] 0x7FF800002000 BuggyMod.dll+0002000\n";
  }
  AnalysisResult driverRun = MakeCrashIn(
    L"nvwgf2umx.dll",
    L"C:\\Windows\\System32\\DriverStore\\FileRepository\\nv_dispi.inf_amd64_1234\\nvwgf2umx.dll");
  driverRun.crash_logger_log_path = logPath.wstring();
  skydiag::dump_tool::IntegrateCrashLoggerFrameSignals(modules, &driverRun);
  Require(driverRun.crash_logger_first_actionable_probable_module == L"BuggyMod.dll" &&
            driverRun.crash_logger_first_actionable_probable_eligible,
    "driver frames are skipped to find BuggyMod.dll as first actionable frame");
  Require(driverRun.crash_logger_probable_streak_module == L"BuggyMod.dll" &&
            driverRun.crash_logger_probable_streak_length == 2u &&
            driverRun.crash_logger_probable_streak_eligible,
    "a longer DriverStore driver run does not hide BuggyMod.dll's promotable streak");

  {
    std::ofstream log(logPath, std::ios::binary | std::ios::trunc);
    log << "Skyrim SSE v1.6.1170\n"
           "Unhandled exception \"EXCEPTION_ACCESS_VIOLATION\" at 0x7FF900001234 skse64_1_6_1170.dll+0001234\n\n"
           "PROBABLE CALL STACK:\n"
           "\t[ 0] 0x7FF900001234 skse64_1_6_1170.dll+0001234\n"
           "\t[ 1] 0x7FF900002345 skse64_1_6_1170.dll+0002345\n"
           "\t[ 2] 0x7FF800001000 BuggyMod.dll+0001000\n"
           "\t[ 3] 0x7FF800002000 BuggyMod.dll+0002000\n";
  }
  AnalysisResult passiveRun = MakeCrashIn(L"skse64_1_6_1170.dll", std::wstring(kGameDir) + L"skse64_1_6_1170.dll");
  passiveRun.crash_logger_log_path = logPath.wstring();
  skydiag::dump_tool::IntegrateCrashLoggerFrameSignals(modules, &passiveRun);
  Require(passiveRun.crash_logger_first_actionable_probable_module == L"BuggyMod.dll" &&
            passiveRun.crash_logger_first_actionable_probable_eligible,
    "leading passive hook frames (skse64) are skipped to find BuggyMod.dll");
  Require(passiveRun.crash_logger_probable_streak_module == L"BuggyMod.dll" &&
            passiveRun.crash_logger_probable_streak_length == 2u &&
            passiveRun.crash_logger_probable_streak_eligible,
    "leading passive hook frames do not hide BuggyMod.dll's promotable streak");

  std::error_code ec;
  std::filesystem::remove(logPath, ec);
}

void TestCrashLoggerDepthWeightedTopModulesAndHookFrameworkRescan()
{
  const std::filesystem::path logPath =
    std::filesystem::temp_directory_path() / L"skydiag_evidence_depth_and_hook_rescan_test.log";
  const std::vector<skydiag::dump_tool::minidump::ModuleInfo> modules = {
    LoadedModule(L"SkyrimSE.exe", kGameDir, 0x7FF600000000ull),
    LoadedModule(L"ucrtbase.dll", L"C:\\Windows\\System32\\", 0x7FFA10000000ull),
    LoadedModule(L"hdtsmp64.dll", L"G:\\MO2\\mods\\FSMP\\SKSE\\Plugins\\", 0x7FF810000000ull),
    LoadedModule(L"OtherMod.dll", L"G:\\MO2\\mods\\OtherMod\\SKSE\\Plugins\\", 0x7FF820000000ull),
    LoadedModule(L"DirectFault.dll", L"G:\\MO2\\mods\\DirectFault\\SKSE\\Plugins\\", 0x7FF830000000ull),
    LoadedModule(L"DeepCaller.dll", L"G:\\MO2\\mods\\DeepCaller\\SKSE\\Plugins\\", 0x7FF840000000ull),
  };

  // 1) A leading known hook framework (hdtsmp64.dll) must be skipped by the
  //    first_actionable_probable rescan so a single-frame mod DLL behind it is
  //    preserved instead of losing the first actionable signal altogether.
  {
    std::ofstream log(logPath, std::ios::binary | std::ios::trunc);
    log << "Skyrim SSE v1.6.1170\n"
           "Unhandled exception \"EXCEPTION_ACCESS_VIOLATION\" at 0x7FFA10001234 ucrtbase.dll+0001234\n\n"
           "PROBABLE CALL STACK:\n"
           "\t[ 0] 0x7FFA10001234 ucrtbase.dll+0001234\n"
           "\t[ 1] 0x7FF810002345 hdtsmp64.dll+0002345\n"
           "\t[ 2] 0x7FF820003456 OtherMod.dll+0003456\n"
           "\t[ 3] 0x7FF600004567 SkyrimSE.exe+0004567\n";
  }
  AnalysisResult hookSkip = MakeCrashIn(L"ucrtbase.dll", L"C:\\Windows\\System32\\ucrtbase.dll");
  hookSkip.crash_logger_log_path = logPath.wstring();
  skydiag::dump_tool::IntegrateCrashLoggerFrameSignals(modules, &hookSkip);
  Require(hookSkip.crash_logger_first_actionable_probable_module == L"OtherMod.dll" &&
            hookSkip.crash_logger_first_actionable_probable_eligible &&
            hookSkip.crash_logger_first_actionable_probable_depth == 2u,
          "first_actionable_probable rescan must skip known hook frameworks to find OtherMod.dll");

  // 2) Production ParseCrashLoggerTopModules must weight frames by callstack
  //    depth (depth 0 = 16 > 5 frames at depth 7..11 = 9), and deep streak
  //    signal strength must decay compared to a shallow depth-0 signal.
  const std::string depthLog =
    "Skyrim SSE v1.6.1170\n"
    "Unhandled exception \"EXCEPTION_ACCESS_VIOLATION\" at 0x7FF830001000 DirectFault.dll+0001000\n\n"
    "PROBABLE CALL STACK:\n"
    "\t[ 0] 0x7FF830001000 DirectFault.dll+0001000\n"
    "\t[ 1] 0x7FF600000001 SkyrimSE.exe+0000001\n"
    "\t[ 2] 0x7FF600000002 SkyrimSE.exe+0000002\n"
    "\t[ 3] 0x7FF600000003 SkyrimSE.exe+0000003\n"
    "\t[ 4] 0x7FF600000004 SkyrimSE.exe+0000004\n"
    "\t[ 5] 0x7FF600000005 SkyrimSE.exe+0000005\n"
    "\t[ 6] 0x7FF600000006 SkyrimSE.exe+0000006\n"
    "\t[ 7] 0x7FF840000007 DeepCaller.dll+0000007\n"
    "\t[ 8] 0x7FF840000008 DeepCaller.dll+0000008\n"
    "\t[ 9] 0x7FF840000009 DeepCaller.dll+0000009\n"
    "\t[10] 0x7FF84000000A DeepCaller.dll+000000A\n"
    "\t[11] 0x7FF84000000B DeepCaller.dll+000000B\n";
  const std::unordered_map<std::wstring, std::wstring> canonical = {
    { L"directfault.dll", L"DirectFault.dll" },
    { L"deepcaller.dll", L"DeepCaller.dll" },
  };
  const auto topModules = skydiag::dump_tool::ParseCrashLoggerTopModulesFromSignals(
    depthLog, skydiag::dump_tool::crashlogger_core::ParseCrashLoggerFrameSignalsAscii(depthLog), canonical);
  Require(topModules.size() == 2u && topModules[0] == L"DirectFault.dll" && topModules[1] == L"DeepCaller.dll",
          "ParseCrashLoggerTopModules must rank depth-0 DirectFault.dll ahead of depth-7..11 DeepCaller.dll");

  {
    std::ofstream log(logPath, std::ios::binary | std::ios::trunc);
    log << depthLog;
  }
  AnalysisResult deepStreak = MakeCrashIn(L"DirectFault.dll", L"G:\\MO2\\mods\\DirectFault\\SKSE\\Plugins\\DirectFault.dll");
  deepStreak.crash_logger_log_path = logPath.wstring();
  skydiag::dump_tool::IntegrateCrashLoggerFrameSignals(modules, &deepStreak);
  Require(deepStreak.crash_logger_probable_streak_module == L"DeepCaller.dll" &&
            deepStreak.crash_logger_probable_streak_start_depth == 7u &&
            deepStreak.crash_logger_frame_signal_strength == 32u + 20u + 4u,
          "depth-7 probable streak promotion must decay to 4 instead of 14");

  std::error_code ec;
  std::filesystem::remove(logPath, ec);
}

void TestDeepStreakDoesNotShadowShallowStreakAndDeepCallerStaysLow()
{
  // 1) A longer streak beyond kMaxActionableFrameDepth (depth 12..14) must not
  //    shadow a valid shallow 2-frame streak at depth 3..4.
  const std::filesystem::path logPath =
    std::filesystem::temp_directory_path() / "skydiag_deep_streak_rescan_test.log";
  {
    std::ofstream log(logPath, std::ios::binary | std::ios::trunc);
    log <<
      "Skyrim SSE v1.6.1170\n"
      "Unhandled exception \"EXCEPTION_ACCESS_VIOLATION\" at 0x7FF600001000 SkyrimSE.exe+0001000\n\n"
      "PROBABLE CALL STACK:\n"
      "\t[ 0] 0x7FF600000000 SkyrimSE.exe+0000000\n"
      "\t[ 1] 0x7FF600000001 SkyrimSE.exe+0000001\n"
      "\t[ 2] 0x7FF600000002 SkyrimSE.exe+0000002\n"
      "\t[ 3] 0x7FF850000003 RealCaller.dll+0000003\n"
      "\t[ 4] 0x7FF850000004 RealCaller.dll+0000004\n"
      "\t[ 5] 0x7FF600000005 SkyrimSE.exe+0000005\n"
      "\t[ 6] 0x7FF600000006 SkyrimSE.exe+0000006\n"
      "\t[ 7] 0x7FF600000007 SkyrimSE.exe+0000007\n"
      "\t[ 8] 0x7FF600000008 SkyrimSE.exe+0000008\n"
      "\t[ 9] 0x7FF600000009 SkyrimSE.exe+0000009\n"
      "\t[10] 0x7FF60000000A SkyrimSE.exe+000000A\n"
      "\t[11] 0x7FF60000000B SkyrimSE.exe+000000B\n"
      "\t[12] 0x7FF86000000C OuterLoop.dll+000000C\n"
      "\t[13] 0x7FF86000000D OuterLoop.dll+000000D\n"
      "\t[14] 0x7FF86000000E OuterLoop.dll+000000E\n";
  }

  const std::vector<skydiag::dump_tool::minidump::ModuleInfo> modules = {
    LoadedModule(L"SkyrimSE.exe", kGameDir, 0x7FF600000000ull),
    LoadedModule(L"RealCaller.dll", L"G:\\MO2\\mods\\RealCaller\\SKSE\\Plugins\\", 0x7FF850000000ull),
    LoadedModule(L"OuterLoop.dll", L"G:\\MO2\\mods\\OuterLoop\\SKSE\\Plugins\\", 0x7FF860000000ull),
  };
  AnalysisResult rescan = MakeCrashIn(L"SkyrimSE.exe", std::wstring(kGameDir) + L"SkyrimSE.exe");
  rescan.crash_logger_log_path = logPath.wstring();
  skydiag::dump_tool::IntegrateCrashLoggerFrameSignals(modules, &rescan);
  Require(rescan.crash_logger_probable_streak_module == L"RealCaller.dll" &&
            rescan.crash_logger_probable_streak_length == 2u &&
            rescan.crash_logger_probable_streak_start_depth == 3u &&
            rescan.crash_logger_probable_streak_eligible,
          "a deep streak at depth 12..14 must not shadow a valid 2-frame streak at depth 3..4");

  std::error_code ec;
  std::filesystem::remove(logPath, ec);

  // 2) ApplyCrashLoggerCorroborationToSuspects must NOT upgrade a deep caller
  //    (first_depth > 5, Low confidence) to Medium based only on top-module
  //    rank 0 or a deep probable frame signal; a shallow caller (first_depth 3)
  //    still upgrades to Medium.
  auto makeCorroborationCase = [&](std::uint32_t firstDepth, std::size_t frameDepth) {
    AnalysisResult r = MakeCrashIn(L"SkyrimSE.exe", std::wstring(kGameDir) + L"SkyrimSE.exe");
    r.suspects_from_stackwalk = true;
    auto s = MakeSuspect(L"DeepHook.dll", L"G:\\MO2\\mods\\DeepHook\\SKSE\\Plugins\\DeepHook.dll",
                         i18n::ConfidenceLevel::kLow);
    s.score = 12u;
    s.first_depth = firstDepth;
    r.suspects.push_back(std::move(s));
    r.crash_logger_top_modules.push_back(L"DeepHook.dll");
    r.crash_logger_first_actionable_probable_module = L"DeepHook.dll";
    r.crash_logger_first_actionable_probable_depth = frameDepth;
    r.crash_logger_first_actionable_probable_eligible = true;
    const std::vector<skydiag::dump_tool::minidump::ModuleInfo> caseModules = {
      LoadedModule(L"DeepHook.dll", L"G:\\MO2\\mods\\DeepHook\\SKSE\\Plugins\\", 0x7FF870000000ull),
    };
    skydiag::dump_tool::ApplyCrashLoggerCorroborationToSuspects(&r, caseModules);
    return r;
  };

  const AnalysisResult deepCaller = makeCorroborationCase(8u, 8u);
  Require(!deepCaller.suspects.empty() &&
            deepCaller.suspects[0].confidence_level == i18n::ConfidenceLevel::kLow,
          "a deep caller (first_depth > 5) must stay Low under rank-0 / deep-frame corroboration");

  const AnalysisResult shallowCaller = makeCorroborationCase(3u, 3u);
  Require(!shallowCaller.suspects.empty() &&
            shallowCaller.suspects[0].confidence_level == i18n::ConfidenceLevel::kMedium,
          "a shallow caller (first_depth <= 5) still upgrades from Low to Medium when corroborated");
}

AnalysisResult MakePointerScanHang(std::wstring topModule, std::wstring topPath)
{
  AnalysisResult r{};
  r.dump_path = L"C:\\Logs\\SkyrimDiag_Hang_20261019_120000_000.dmp";
  r.suspects.push_back(MakeSuspect(std::move(topModule), std::move(topPath), i18n::ConfidenceLevel::kLow));
  r.suspects.push_back(
    MakeSuspect(L"Second.dll", L"G:\\MO2\\mods\\Second\\SKSE\\Plugins\\Second.dll", i18n::ConfidenceLevel::kLow));
  r.suspects_from_stackwalk = false;
  return r;
}

void TestPassiveHookDoesNotOwnAFreeze()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    auto skse = MakePointerScanHang(L"skse64_1_6_1170.dll", std::wstring(kGameDir) + L"skse64_1_6_1170.dll");
    BuildEvidenceAndSummary(skse, lang);
    Require(skse.is_hang_like, "a hang capture");
    for (const auto& c : skse.actionable_candidates) {
      Require(c.module_filename != L"skse64_1_6_1170.dll", "the SKSE runtime owns no freeze");
    }

    auto hdt = MakePointerScanHang(L"hdtsmp64.dll", L"G:\\MO2\\mods\\HDT\\SKSE\\Plugins\\hdtsmp64.dll");
    BuildEvidenceAndSummary(hdt, lang);
    Require(!hdt.actionable_candidates.empty() && hdt.actionable_candidates[0].module_filename == L"hdtsmp64.dll",
      "a hook framework on top of the main-thread scan stays the weak lead");
    Require(hdt.actionable_candidates[0].family_count == 1u, "one family");
    Require(AnyContains(hdt.recommendations, en ? L"A single weak clue points to" : L"약한 단서 하나가"),
      "one weak clue is called that");
    Require(!AnyContains(hdt.recommendations, en ? L"Partial multi-signal support" : L"부분적인 다중 신호"),
      "not multi-signal support");

    // A single strong signal (ADR-0016 hook stub owner, High) is no weak clue.
    auto stub = MakeCrashIn(L"", L"");
    stub.hook_stub_race.detected = true;
    stub.hook_stub_race.target_module = L"Hooker.dll";
    BuildEvidenceAndSummary(stub, lang);
    Require(!stub.actionable_candidates.empty() &&
              stub.actionable_candidates[0].confidence_level == i18n::ConfidenceLevel::kHigh,
      "the hook stub owner leads at High");
    Require(AnyContains(stub.recommendations, en ? L"One signal points to Hooker.dll" : L"신호 하나가 Hooker.dll"),
      "one signal, named as such");
    Require(!AnyContains(stub.recommendations, en ? L"A single weak clue" : L"약한 단서 하나가"), "not called weak");
  }
}

void TestFrameOnlyFaultLocationDoesNotClaimTheStack()
{
  const std::wstring modPath = L"G:\\MO2\\mods\\Mod\\SKSE\\Plugins\\Mod.dll";
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    const std::wstring stackClaim = en ? L"same-dump stack" : L"같은 덤프의 스택";

    auto r = MakeCrashIn(L"Mod.dll", modPath);
    r.crash_logger_direct_fault_eligible = true;
    r.crash_logger_direct_fault_module = L"Mod.dll";
    BuildEvidenceAndSummary(r, lang);
    Require(!r.actionable_candidates.empty() && r.actionable_candidates[0].status_id == "reference_clue" &&
              r.actionable_candidates[0].confidence_level == i18n::ConfidenceLevel::kLow,
      "a frame-only fault-location clue, Low");
    Require(AnyStartsWith(r.recommendations, en ? L"[Actionable candidate]" : L"[행동 우선 후보]"), "candidate advice");
    Require(!AnyContains(r.recommendations, stackClaim), "no stack agreement without a stack signal");
    Require(AnyContains(r.recommendations, en ? L"If this clue stays isolated" : L"이 단서가 계속 고립되어 있으면"),
      "a lone frame keeps the recapture advice");

    auto withStack = MakeCrashIn(L"Mod.dll", modPath);
    withStack.crash_logger_direct_fault_eligible = true;
    withStack.crash_logger_direct_fault_module = L"Mod.dll";
    withStack.suspects.push_back(MakeSuspect(L"Mod.dll", modPath, i18n::ConfidenceLevel::kMedium));
    withStack.suspects_from_stackwalk = true;
    BuildEvidenceAndSummary(withStack, lang);
    Require(AnyContains(withStack.recommendations, stackClaim), "a stack signal may say both");
  }
}

// A crash in a mod's DLL that the stack walk also lands in. Crash Logger's
// frame names the same fault location, so it adds nothing to the stack, and
// it must take nothing away either: it used to make the lead Low, while the
// same dump without a Crash Logger log got Medium (2026-11-15, four real dumps).
void TestCrashLoggerFrameDoesNotWeakenAFaultDllLead()
{
  const std::wstring modPath = L"G:\\MO2\\mods\\Mod\\SKSE\\Plugins\\Mod.dll";
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    const auto crash = [&](bool crashLoggerFrame, i18n::ConfidenceLevel suspectLevel = i18n::ConfidenceLevel::kHigh,
                           bool objectRefElsewhere = false) {
      auto r = MakeCrashIn(L"Mod.dll", modPath);
      r.suspects.push_back(MakeSuspect(L"Mod.dll", modPath, suspectLevel));
      r.suspects_from_stackwalk = true;
      if (crashLoggerFrame) {
        r.crash_logger_direct_fault_eligible = true;
        r.crash_logger_direct_fault_module = L"Mod.dll";
        r.crash_logger_first_actionable_probable_eligible = true;
        r.crash_logger_first_actionable_probable_module = L"Mod.dll";
      }
      if (objectRefElsewhere) {
        // An NPC from another plugin in a register, from the same log.
        AnalysisResult::CrashLoggerModReference ref{};
        ref.esp_name = L"Other.esp";
        ref.best_object_type = L"Actor*";
        ref.best_location = L"RDX";
        ref.ref_count = 1;
        ref.relevance_score = 16;
        r.crash_logger_log_path = L"crash-2026-11-15-14-12-54.log";
        r.crash_logger_object_refs.push_back(ref);
      }
      BuildEvidenceAndSummary(r, lang);
      return r;
    };
    const auto stackOnly = crash(false);
    const auto withFrame = crash(true);
    Require(!stackOnly.actionable_candidates.empty() &&
              stackOnly.actionable_candidates[0].confidence_level == i18n::ConfidenceLevel::kMedium,
      "the stack alone makes the fault DLL a Medium candidate");
    Require(!withFrame.actionable_candidates.empty(), "a candidate with the frame too");
    const auto& top = withFrame.actionable_candidates[0];
    Require(top.module_filename == L"Mod.dll" && top.confidence_level == i18n::ConfidenceLevel::kMedium &&
              top.status_id == "related" && !top.cross_validated,
      "with Crash Logger's frame it stays Medium: not weaker, and not cross-validated by the same location");
    Require(withFrame.quick_answer.likelihood == "medium" &&
              withFrame.quick_answer.likelihood == stackOnly.quick_answer.likelihood,
      "the quick answer gives the same likelihood with or without the Crash Logger log");
    Require(Contains(withFrame.summary_sentence, en ? L"same-dump stack" : L"같은 덤프의 스택") &&
              Contains(withFrame.summary_sentence, en ? L"(Confidence: Medium)" : L"(신뢰도: 중간)"),
      "the summary says the frame and the stack both land there, at Medium");
    // The other outputs say the same, not "a lone clue" (review of #305).
    const std::wstring isolated = en ? L"If this clue stays isolated" : L"이 단서가 계속 고립되어 있으면";
    Require(!AnyContains(withFrame.recommendations, isolated), "no recapture advice for a Medium lead");
    bool evidenceSaysBoth = false;
    bool evidenceSaysLoneClue = false;
    for (const auto& e : withFrame.evidence) {
      evidenceSaysBoth = evidenceSaysBoth ||
        Contains(e.details, en ? L"Crash Logger's frame and the stack both land in this DLL"
                               : L"Crash Logger 프레임과 스택이 모두 이 DLL을 가리키지만");
      evidenceSaysLoneClue = evidenceSaysLoneClue ||
        Contains(e.details, en ? L"still fault-location only" : L"예외가 난 위치라는 단서만 있습니다");
    }
    Require(evidenceSaysBoth && !evidenceSaysLoneClue, "the evidence says both land there, not that it is a lone clue");

    // A weak stack (a Low suspect: stack weight 3) is Low alone, and so with
    // the frame: the frame does not lift it either.
    const auto weakStackOnly = crash(false, i18n::ConfidenceLevel::kLow);
    const auto weakWithFrame = crash(true, i18n::ConfidenceLevel::kLow);
    Require(!weakStackOnly.actionable_candidates.empty() &&
              weakStackOnly.actionable_candidates[0].confidence_level == i18n::ConfidenceLevel::kLow,
      "a weak stack alone is Low");
    Require(!weakWithFrame.actionable_candidates.empty() &&
              weakWithFrame.actionable_candidates[0].stack_weight < 5u &&
              weakWithFrame.actionable_candidates[0].confidence_level == i18n::ConfidenceLevel::kLow,
      "a weak stack with the frame stays Low");
    Require(AnyContains(weakWithFrame.recommendations, isolated), "a Low lead keeps the recapture advice");

    // An object ref to another plugin from the same Crash Logger log does not
    // turn the fault DLL's lead into a split: the frame is left out of the
    // DLL's own evidence only (the 11/15 OSLAroused and 11/13 PoEProtoItems
    // dumps, which a frame-less consensus over every candidate called split).
    const auto withRef = crash(true, i18n::ConfidenceLevel::kHigh, /*objectRefElsewhere=*/true);
    const ActionableCandidate* dll = nullptr;
    for (const auto& c : withRef.actionable_candidates) {
      dll = c.module_filename == L"Mod.dll" ? &c : dll;
    }
    Require(dll && dll->status_id == "related" && dll->confidence_level == i18n::ConfidenceLevel::kMedium,
      "with an object ref elsewhere the fault DLL stays a related Medium lead, not a conflict");
    Require(withRef.quick_answer.likelihood == "medium", "and the quick answer stays Medium");
  }
}

// A Crash Logger log that may belong to another crash (an ambiguous time
// pairing, or a different exception location) is a Low clue in the evidence
// and raises no candidate; the same log paired cleanly does.
void TestAmbiguousCrashLoggerPairingRaisesNoCandidate()
{
  for (const auto lang : kLanguages) {
    for (const bool ambiguous : { false, true }) {
      auto r = MakeCrashIn(L"SkyrimSE.exe", std::wstring(kGameDir) + L"SkyrimSE.exe");
      r.crash_logger_log_path = L"crash-2026-10-30-16-52-59.log";
      r.crash_logger_first_actionable_probable_eligible = true;
      r.crash_logger_first_actionable_probable_module = L"Mod.dll";
      r.crash_logger_probable_streak_eligible = true;
      r.crash_logger_probable_streak_module = L"Mod.dll";
      r.crash_logger_probable_streak_length = 2;
      r.crash_logger_pairing_ambiguous = ambiguous;
      BuildEvidenceAndSummary(r, lang);
      bool named = false;
      for (const auto& candidate : r.actionable_candidates) {
        named = named || candidate.module_filename == L"Mod.dll";
      }
      if (ambiguous) {
        Require(!named, "an ambiguous Crash Logger pairing raises no candidate");
        Require(!Contains(r.summary_sentence, L"Mod.dll"), "nor names its module in the summary");
      } else {
        Require(named, "the same log paired cleanly raises its frame module");
      }
    }
  }
}

AnalysisResult MakeExeCrashWithFirstChance(bool fromStackwalk, i18n::ConfidenceLevel suspectLevel)
{
  auto r = MakeCrashIn(L"SkyrimSE.exe", std::wstring(kGameDir) + L"SkyrimSE.exe");
  r.suspects.push_back(MakeSuspect(L"Foo.dll", L"G:\\MO2\\mods\\Foo\\SKSE\\Plugins\\Foo.dll", suspectLevel));
  r.suspects_from_stackwalk = fromStackwalk;
  r.first_chance_summary.has_context = true;
  r.first_chance_summary.recent_count = 3;
  r.first_chance_summary.repeated_signature_count = 1;
  r.first_chance_summary.recent_non_system_modules.push_back(L"Foo.dll");
  return r;
}

void TestPointerScanIsNotTheTulliusCallstack()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    const std::wstring callstack = en ? L"Tullius callstack" : L"Tullius 콜스택";

    // Stack scan (2) + first-chance context (3) reached the old score-5 bar.
    auto scan = MakeExeCrashWithFirstChance(/*fromStackwalk=*/false, i18n::ConfidenceLevel::kLow);
    BuildEvidenceAndSummary(scan, lang);
    Require(!scan.actionable_candidates.empty() && scan.actionable_candidates[0].score >= 5u, "the old bar is met");
    Require(!Contains(scan.summary_sentence, callstack), "the summary does not call the stack scan a callstack");
    Require(!AnyContains(scan.recommendations, callstack), "nor does the advice");

    auto walk = MakeExeCrashWithFirstChance(/*fromStackwalk=*/true, i18n::ConfidenceLevel::kMedium);
    BuildEvidenceAndSummary(walk, lang);
    Require(Contains(walk.summary_sentence, callstack), "a real stack walk still is the Tullius callstack");
    Require(AnyContains(walk.recommendations, callstack), "in the advice too");
  }
}

void TestUnconfirmedCppExceptionAdvice()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = MakeCrashIn(L"KERNELBASE.dll", L"C:\\Windows\\System32\\KERNELBASE.dll");
    r.exc_code = 0xE06D7363u;
    BuildEvidenceAndSummary(r, lang);
    Require(AnyContains(r.recommendations, en ? L"set it back to 1 (the default)" : L"기본값 1로 되돌리세요"),
      "CrashHookMode advice is about undoing mode 2");
    Require(!AnyContains(r.recommendations, en ? L"CrashHookMode=1 (fatal only)" : L"CrashHookMode=1(치명 예외만)로 두면"),
      "no advice to set the default that is already set");
    // rc5's plugin also records an unhandled throw without Crash Logger, so a
    // missing Crash Logger log is no reason for doubt.
    Require(Contains(r.summary_sentence, en ? L"only when nothing handled it" : L"어디에서도 처리되지 않은 C++ 예외만"),
      "the summary says what the default mode records");
    Require(Contains(r.summary_sentence, L"abort()"), "including the paths without Crash Logger");
    Require(!Contains(r.summary_sentence, en ? L"no Crash Logger log confirmed it" : L"Crash Logger 로그로 확인하지 못했습니다"),
      "no Crash Logger log is no reason for low confidence");
    Require(!Contains(r.summary_sentence, en ? L"only while Crash Logger reports it" : L"Crash Logger가 크래시로 보고할 때만"),
      "nor is Crash Logger the only way it is recorded");
    for (const auto& line : r.recommendations) {
      Require(!Contains(line, en ? L"only while Crash Logger reports it" : L"Crash Logger가 크래시로 보고할 때만"),
        "the advice agrees");
    }
  }
}

AnalysisResult MakeMissingMasterCrash(bool reachedWorld)
{
  auto r = MakeCrashIn(L"SkyrimSE.exe", std::wstring(kGameDir) + L"SkyrimSE.exe");
  r.missing_masters.push_back(L"Gone.esm");
  PluginRuleDiagnosis pd{};
  pd.rule_id = "MISSING_MASTER";
  pd.confidence_level = i18n::ConfidenceLevel::kHigh;
  pd.confidence = L"High";
  pd.cause = L"A master of an active plugin is not in the plugin list.";
  pd.recommendations.push_back(L"[Required] Install the missing master mod or deactivate the plugin");
  r.plugin_diagnostics.push_back(pd);
  if (reachedWorld) {
    EventRow cell{};
    cell.type = static_cast<std::uint16_t>(skydiag::EventType::kCellChange);
    cell.t_ms = 1000.0;
    r.events.push_back(cell);
  }
  return r;
}

void TestOneMissingMasterItemLowAfterLoad()
{
  for (const bool reachedWorld : { false, true }) {
    auto r = MakeMissingMasterCrash(reachedWorld);
    BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
    std::size_t items = 0;
    for (const auto& e : r.evidence) {
      if (Contains(e.details, L"Gone.esm")) {
        ++items;
        Require(e.confidence_level == (reachedWorld ? i18n::ConfidenceLevel::kLow : i18n::ConfidenceLevel::kHigh),
          "High only before the game reached the world");
        Require(Contains(e.details, L"may be stale") == reachedWorld, "the stale-list note after a load");
      }
    }
    Require(items == 1u, "one evidence item per missing-master finding");
    Require(!AnyStartsWith(r.recommendations, L"[Masters]"), "the rule's advice is not repeated");
    Require(AnyStartsWith(r.recommendations, L"[Required]"), "the rule's advice stays");
  }

  // Without plugin_rules.json the list keeps its own item and advice.
  auto bare = MakeMissingMasterCrash(/*reachedWorld=*/false);
  bare.plugin_diagnostics.clear();
  BuildEvidenceAndSummary(bare, i18n::Language::kEnglish);
  Require(AnyStartsWith(bare.recommendations, L"[Masters]"), "fallback advice");
}

void TestLoadingSnapshotGetsNoCrashAdvice()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    const std::wstring loading = en ? L"[Loading]" : L"[로딩 중]";

    AnalysisResult snapshot{};
    snapshot.dump_path = L"C:\\Logs\\SkyrimDiag_Manual_20261019_120000_000.dmp";
    snapshot.state_flags = skydiag::kState_Loading;
    BuildEvidenceAndSummary(snapshot, lang);
    Require(snapshot.is_snapshot_like, "a snapshot");
    Require(!AnyStartsWith(snapshot.recommendations, loading), "no crash-during-loading advice");

    auto crash = MakeCrashIn(L"SkyrimSE.exe", std::wstring(kGameDir) + L"SkyrimSE.exe");
    crash.state_flags = skydiag::kState_Loading;
    BuildEvidenceAndSummary(crash, lang);
    Require(AnyStartsWith(crash.recommendations, loading), "a crash on a loading screen keeps it");
  }
}

// A manual capture on a loading screen gets one verdict: the freeze state and
// the [Manual] advice both use kNotHangHeartbeatAgeSec, not the helper's
// longer hang threshold.
void TestManualLoadingCaptureHasOneHeartbeatRule()
{
  for (const double age : { 0.4, 20.0 }) {
    const bool fresh = age < skydiag::dump_tool::internal::kNotHangHeartbeatAgeSec;
    skydiag::dump_tool::FreezeSignalInput input{};
    input.is_snapshot_like = true;
    input.is_manual_capture = true;
    input.loading_context = true;
    input.wct = skydiag::dump_tool::internal::WctFreezeSummary{};
    input.wct->has = true;
    input.wct->has_capture = true;
    input.wct->capture_kind = "manual";
    input.wct->isLoading = true;
    input.wct->thresholdSec = 60u;
    input.wct->secondsSinceHeartbeat = age;

    AnalysisResult r{};
    r.dump_path = L"C:\\Logs\\SkyrimDiag_Manual_20261019_120000_000.dmp";
    r.state_flags = skydiag::kState_Loading;
    r.has_wct = true;
    r.wct_json_utf8 = std::string(R"({"capture":{"kind":"manual","secondsSinceHeartbeat":)") +
                      (fresh ? "0.4" : "20.0") + R"(,"thresholdSec":60,"isLoading":true},"threads":[]})";
    r.freeze_analysis = skydiag::dump_tool::BuildFreezeCandidateConsensus(input, i18n::Language::kEnglish);
    BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
    Require(r.is_snapshot_like, "a manual snapshot");
    const bool stuck = r.freeze_analysis.state_id == "loader_stall_likely";
    const bool notAHang = AnyStartsWith(r.recommendations, L"[Manual] At capture time");
    Require(stuck == !fresh, "a stuck load only when the main thread had stopped answering");
    Require(notAHang == fresh, "'not a hang' only when the freeze verdict agrees");
  }
}

// A manual capture of a game stuck in the foreground (the hotkey on an
// endless loading screen, far under the helper's 600 s loading threshold) is
// a freeze, not "a snapshot, nothing to do". In the background, or from a
// helper that does not say where the window was, it stays a snapshot, but its
// wording no longer claims that the game was not stuck.
void TestManualCaptureOfAStalledGame()
{
  const auto make = [](const char* age, const char* foreground) {
    AnalysisResult r{};
    r.dump_path = L"C:\\Logs\\SkyrimDiag_Manual_20261110_120000_000.dmp";
    r.state_flags = skydiag::kState_Loading;
    r.has_wct = true;
    r.wct_json_utf8 = std::string(R"({"capture":{"kind":"manual","secondsSinceHeartbeat":)") + age +
                      R"(,"thresholdSec":600,"isLoading":true)" + foreground + R"(},"threads":[]})";
    return r;
  };
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;

    auto front = make("120.0", R"(,"gameInForeground":true)");
    BuildEvidenceAndSummary(front, lang);
    Require(front.is_hang_like && !front.is_snapshot_like, "stuck with its window in front: a freeze");
    Require(front.quick_answer.kind == "freeze", "and the quick answer says so");
    Require(front.summary_sentence.find(en ? L"heartbeatAge=120.0s, threshold 600s" : L"heartbeatAge=120.0s, 기준 600s") !=
              std::wstring::npos,
      "under the helper's threshold is not written as over it");

    // Windows' "Not Responding" window is in front, not the game's, and a
    // player may have switched away from a frozen game.
    for (const char* where : { R"(,"gameInForeground":false,"gameWindowResponsive":false)",
                               R"(,"gameWindowResponsive":false)" }) {
      auto hung = make("120.0", where);
      BuildEvidenceAndSummary(hung, lang);
      Require(hung.is_hang_like && !hung.is_snapshot_like && hung.quick_answer.kind == "freeze",
        "a window that does not answer is a stuck game wherever it is");
    }

    for (const char* where : { R"(,"gameInForeground":false)", R"(,"gameInForeground":false,"gameWindowResponsive":true)",
                               "" }) {
      auto unknown = make("120.0", where);
      BuildEvidenceAndSummary(unknown, lang);
      Require(unknown.is_snapshot_like, "in the background with a window that answers, or not said: still a snapshot");
      Require(unknown.quick_answer.case_id == "manual_snapshot_unresponsive", "with its own quick answer");
      Require(unknown.quick_answer.headline.find(en ? L"had not responded for 120 seconds" : L"120초 동안 응답하지 않았습니다") !=
                std::wstring::npos,
        "that says how long the game had not responded");
      Require(unknown.quick_answer.headline.find(en ? L"not a crash or a freeze" : L"멈춤이 아닙니다") ==
                std::wstring::npos &&
              unknown.quick_answer.action.find(en ? L"Nothing to do:" : L"따로 할 일은 없습니다. 직접") == std::wstring::npos,
        "and does not say it was no freeze");
      Require(unknown.summary_sentence.find(en ? L"had not answered for 120 s" : L"120초 동안 응답하지 않았습니다") !=
                std::wstring::npos,
        "the conclusion says the same");
    }

    for (const char* where : { R"(,"gameInForeground":true)", R"(,"gameWindowResponsive":false)" }) {
      auto fresh = make("0.4", where);
      BuildEvidenceAndSummary(fresh, lang);
      Require(fresh.is_snapshot_like && fresh.quick_answer.case_id == "manual_snapshot",
        "a game that had just answered is a plain snapshot");
    }
  }
}

void TestManualWaitCycleOrder()
{
  const std::string yes = R"([{"tid":22,"isCycle":true}])";
  const std::string no = R"([{"tid":22,"isCycle":false}])";
  for (const auto lang : kLanguages) {
    for (bool first : {false, true}) {
      for (bool second : {false, true}) {
        AnalysisResult r{};
        r.dump_path = L"SkyrimDiag_Manual_20261110_120000_000.dmp";
        r.has_wct = true;
        r.wct_json_utf8 = std::string(R"({"capture":{"kind":"manual","secondsSinceHeartbeat":0.2,)"
          R"("gameInForeground":true,"gameWindowResponsive":true,"thresholdSec":10},"threads":)") +
          (first ? yes : no) + R"(,"capture_passes":2,"passes":[{"threads":)" + (first ? yes : no) +
          R"(},{"threads":)" + (second ? yes : no) + "}]}";
        BuildEvidenceAndSummary(r, lang);
        Require(r.is_hang_like == (first && second) && r.is_snapshot_like == !(first && second),
          "a single sample does not turn a responsive manual capture into a freeze");
      }
    }
    for (const auto* age : {"9.9", "10.0", "17.0"}) {
      AnalysisResult r{};
      r.dump_path = L"SkyrimDiag_Manual_20261110_120000_000.dmp";
      r.has_wct = true;
      r.wct_json_utf8 = std::string(R"({"capture":{"kind":"manual","secondsSinceHeartbeat":)") + age +
        R"(,"gameInForeground":false,"gameWindowResponsive":true,"isLoading":true,"thresholdSec":10},"threads":[]})";
      BuildEvidenceAndSummary(r, lang);
      Require(r.is_snapshot_like && !r.is_hang_like && r.quick_answer.kind != "freeze",
        "an automatic threshold cannot promote an answering background window");
    }
  }
}

void TestHistoryShowsUtf8ModuleNames()
{
  auto r = MakeCrashIn(L"SkyrimSE.exe", std::wstring(kGameDir) + L"SkyrimSE.exe");
  skydiag::dump_tool::ModuleStats stats{};
  stats.module_name = WideToUtf8(L"한글패치.dll");
  stats.total_appearances = 2;
  stats.as_top_suspect = 1;
  stats.total_crashes = 3;
  r.history_stats.push_back(stats);
  BuildEvidenceAndSummary(r, i18n::Language::kKorean);
  bool shown = false;
  for (const auto& e : r.evidence) {
    shown = shown || Contains(e.details, L"한글패치.dll");
  }
  Require(shown, "the Korean module name is readable");
}

// The WCT summary says when a deadlock could have been missed (ADR-0052).
void TestUnreadWaitChainsAreTold()
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    for (const bool unread : { false, true }) {
      AnalysisResult r{};
      r.dump_path = L"C:\\Logs\\SkyrimDiag_Hang_20261224_150138_018.dmp";
      r.has_wct = true;
      r.wct_json_utf8 = std::string(R"({"capture":{"kind":"hang","secondsSinceHeartbeat":11.6,"thresholdSec":10},)") +
        R"("threads":[{"tid":1,"isCycle":false,"nodes":[]},{"tid":2,"isCycle":false,"nodes":[])" +
        (unread ? R"(,"chainRead":false)" : "") + "}]}";
      BuildEvidenceAndSummary(r, lang);
      const auto* told = lang == i18n::Language::kEnglish ? L"Wait chains not read, so as not to delay the dump: 1."
                                                          : L"대기 중인 스레드 1개가 무엇을 기다리는지는 읽지 않았습니다";
      const bool shown = std::any_of(
        r.evidence.begin(), r.evidence.end(), [&](const auto& e) { return Contains(e.details, told); });
      Require(shown == unread, "the threads whose wait chain was not read");
      Require(
        std::none_of(r.evidence.begin(), r.evidence.end(), [](const auto& e) { return Contains(e.details, L"., "); }),
        "the sentence comes after the values");
    }
  }
}

// Text from the dump's WCT stream and from crash_history.json reaches the
// evidence, summary and advice without a fixed buffer: swprintf_s ends the
// process when the text does not fit.
void TestLongDumpTextNeedsNoFixedBuffer()
{
  const std::string kind(4000, 'k');
  for (const char* age : { "1e308", "-1e308" }) {
    for (const bool manual : { false, true }) {
      AnalysisResult r{};
      r.dump_path = manual ? L"C:\\Logs\\SkyrimDiag_Manual_20261019_120000_000.dmp"
                           : L"C:\\Logs\\SkyrimDiag_Hang_20261019_120000_000.dmp";
      r.has_wct = true;
      r.wct_json_utf8 = std::string(R"({"capture":{"kind":")") + kind + R"(","secondsSinceHeartbeat":)" + age +
                        R"(,"thresholdSec":10,"isLoading":false},"threads":[]})";
      r.history_correlation.count = 3;
      r.history_correlation.first_seen = std::string(4000, '9');
      BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
      bool wctShown = false;
      bool historyShown = false;
      for (const auto& e : r.evidence) {
        wctShown = wctShown || Contains(e.details, L"capture=" + std::wstring(4000, L'k') + L", threads=0");
        historyShown = historyShown || Contains(e.details, L"(first: " + std::wstring(4000, L'9') + L")");
      }
      Require(wctShown, "the whole WCT capture kind is in the WCT summary");
      Require(historyShown, "the whole first_seen is in the repeated-pattern evidence");
    }
  }
}

}  // namespace

int main()
{
  try {
    TestSystemishByPath();
    TestEnbD3d11FaultIsAMod();
    TestEnbD3d11CrashLoggerFramesAreAMod();
    TestGameFolderProxyWinmmCrashLoggerFramesAreAMod();
    TestCrashLoggerProbableStreakAndPassiveHookRescan();
    TestCrashLoggerDepthWeightedTopModulesAndHookFrameworkRescan();
    TestDeepStreakDoesNotShadowShallowStreakAndDeepCallerStaysLow();
    TestPassiveHookDoesNotOwnAFreeze();
    TestFrameOnlyFaultLocationDoesNotClaimTheStack();
    TestCrashLoggerFrameDoesNotWeakenAFaultDllLead();
    TestAmbiguousCrashLoggerPairingRaisesNoCandidate();
    TestPointerScanIsNotTheTulliusCallstack();
    TestUnconfirmedCppExceptionAdvice();
    TestOneMissingMasterItemLowAfterLoad();
    TestLoadingSnapshotGetsNoCrashAdvice();
    TestManualLoadingCaptureHasOneHeartbeatRule();
    TestManualCaptureOfAStalledGame();
    TestManualWaitCycleOrder();
    TestHistoryShowsUtf8ModuleNames();
    TestUnreadWaitChainsAreTold();
    TestLongDumpTextNeedsNoFixedBuffer();
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    return 1;
  }
  return 0;
}
