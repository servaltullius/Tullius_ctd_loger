#include "AnalyzerInternals.h"
#include "AnalyzerInternalsStackwalkPriv.h"
#include "AnalyzerPipeline.h"
#include "CrashHistory.h"
#include "EvidenceBuilder.h"
#include "NextAction.h"
#include "OutputWriterPipeline.h"
#include "ProcessExit.h"
#include "SkyrimDiagShared.h"
#include "Utf.h"

#include <array>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <nlohmann/json.hpp>

namespace {

using namespace skydiag::dump_tool;
using namespace skydiag::dump_tool::internal;

using ExitFunction = ProcessExitFrame::ExitFunction;
using Module = ProcessExitFrame::ModuleKind;
using Initiator = ProcessExitInfo::Initiator;
namespace sw = skydiag::dump_tool::internal::stackwalk_internal;
namespace ee = skydiag::dump_tool::earlier_exception;

constexpr std::uint64_t kLdr = 0x1000;
constexpr std::uint64_t kRtl = 0x2000;

void Require(bool pass, const char* message)
{
  if (!pass) {
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
  }
}

ProcessExitFrame NtdllFrame(std::optional<std::uint64_t> unwindStart)
{
  return { Module::kSystem, L"ntdll.dll", {}, IdentifyProcessExitFunction(unwindStart, kLdr, kRtl) };
}

void TestFrameEvidence()
{
  const AnalysisResult r{};
  Require(ClassifyProcessExit(std::array{ NtdllFrame(kLdr) }, r).detected, "LdrShutdownProcess confirms a shutdown");
  Require(ClassifyProcessExit(std::array{ NtdllFrame(kRtl) }, r).detected, "RtlExitUserProcess confirms a shutdown");
  Require(!ClassifyProcessExit(std::array{ NtdllFrame(0x3100) }, r).detected, "LdrUnloadDll is not a shutdown");
  Require(IdentifyProcessExitFunction(kLdr, 0, kRtl) == ExitFunction::kNone,
    "even a validated ntdll frame must have a matching named export");
  Require(!ClassifyProcessExit(std::array{ NtdllFrame({}) }, r).detected,
    "an unnamed ntdll frame cannot contribute");
}

void TestWalkEvidence()
{
  constexpr std::uint64_t kBase = 0x180000000ull;
  constexpr std::uint64_t kGame = 0x140000000ull;
  constexpr std::uint64_t kStack = 0x100000ull;
  constexpr std::size_t kSize = 0x6000;
  std::vector<std::uint8_t> image(kSize);
  const auto putImage = [&](std::size_t at, const auto& data) {
    std::memcpy(image.data() + at, &data, sizeof(data));
  };

  IMAGE_DOS_HEADER dos{};
  dos.e_magic = IMAGE_DOS_SIGNATURE;
  dos.e_lfanew = 0x80;
  putImage(0, dos);
  IMAGE_NT_HEADERS64 nt{};
  nt.Signature = IMAGE_NT_SIGNATURE;
  nt.OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
  nt.OptionalHeader.SizeOfImage = kSize;
  const RUNTIME_FUNCTION entries[] = {
    { 0x1000, 0x1040, 0x4200 }, { 0x2000, 0x2040, 0x4200 },
    { 0x3000, 0x3040, 0x4200 }, { 0x3100, 0x3140, 0x4200 }, { 0x3300, 0x3340, 0x4200 },
  };
  nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION] = { 0x4000, sizeof(entries) };
  nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT] = { 0x4500, 0x500 };
  putImage(0x80, nt);
  putImage(0x4000, entries);
  const std::uint8_t unwind[4] = { 1, 0, 0, 0 };
  putImage(0x4200, unwind);

  IMAGE_EXPORT_DIRECTORY exports{};
  exports.NumberOfNames = exports.NumberOfFunctions = 4;
  exports.AddressOfFunctions = 0x4600;
  exports.AddressOfNameOrdinals = 0x4610;
  exports.AddressOfNames = 0x4620;
  putImage(0x4500, exports);
  const DWORD functions[] = { 0x3000, 0x1000, 0x3100, 0x2000 };
  const WORD ordinals[] = { 0, 1, 2, 3 };
  const DWORD names[] = { 0x4640, 0x4670, 0x46a0, 0x46d0 };
  putImage(0x4600, functions);
  putImage(0x4610, ordinals);
  putImage(0x4620, names);
  putImage(0x4640, "KiUserExceptionDispatcher");
  putImage(0x4670, "LdrShutdownProcess");
  putImage(0x46a0, "LdrUnloadDll");
  putImage(0x46d0, "RtlExitUserProcess");

  std::vector<minidump::ModuleInfo> modules(2);
  modules[0].base = kGame;
  modules[0].end = kGame + kSize;
  modules[0].is_game_exe = true;
  modules[0].filename = L"SkyrimSE.exe";
  modules[1].base = kBase;
  modules[1].end = kBase + kSize;
  modules[1].filename = L"ntdll.dll";
  modules[1].path = L"C:\\Windows\\System32\\ntdll.dll";

  sw::MinidumpMemoryView mem;
  mem.ranges.push_back({ kBase, kBase + kSize, image.data() });
  const sw::DumpImageData images(mem, modules);
  mem.dump_images = &images;
  constexpr std::string_view exitNames[] = { "RtlExitUserProcess", "LdrShutdownProcess" };
  const auto exactExports = images.ReadExports(modules[1], exitNames);
  Require(exactExports.size() == 2 && exactExports[0].name == exitNames[0] &&
          exactExports[1].name == exitNames[1], "the lookup reads only requested exports without RVA sorting");
  AnalysisResult r{};
  const ee::ReadMemory noStack = [](std::uint64_t, void*, std::size_t) { return false; };
  const auto run = [&](const std::vector<std::uint64_t>& pcs) {
    return sw::FindProcessExit(nullptr, mem, modules, pcs, {}, noStack, r);
  };
  const auto ldr = kBase + 0x1010;
  const auto rtl = kBase + 0x2010;
  const auto inGame = kGame + 0x1200;
  Require(run({ ldr, rtl, inGame }).initiator == Initiator::kGame, "exact export starts identify the normal exit walk");
  Require(!run({ kBase + 0x3140, inGame }).detected, "the fault PC is not adjusted into a neighboring function");
  Require(!run({ kBase + 0x1040, inGame }).detected, "frame zero uses the exception PC");
  Require(run({ inGame, kBase + 0x1040, inGame }).detected, "a caller return PC just past a function uses pc minus one");
  Require(!run({ inGame, kBase + 0x1050, kBase + 0x2050, inGame }).detected,
    "even adjacent export names do not establish a shutdown without .pdata");
  Require(!run({ ldr, rtl, kBase + 0x3010, inGame }).detected, "an exact dispatcher export on the caller side prevents classification");
  Require(run({ kBase + 0x3010, ldr, rtl, inGame }).detected, "a dispatcher symbol on the cleanup side is not a caller");

  // Unnamed dispatcher. A breakpoint can call ExitProcess from its handler
  // even though ADR-0039 deliberately does not use that exception for blame.
  std::vector<std::uint8_t> stack(0x1000);
  const auto putStack = [&](std::size_t at, const auto& data) {
    std::memcpy(stack.data() + at, &data, sizeof(data));
  };
  const auto unnamedDispatcher = kBase + 0x3310;
  putStack(ee::kContextFlagsOffset, ee::kContextAmd64 | ee::kContextControlBit);
  putStack(ee::kContextSegCsOffset, ee::kUserCodeSegment);
  putStack(ee::kContextRipOffset, inGame);
  putStack(ee::kContextRspOffset, kStack + 0x800);
  putStack(0x4f0, std::uint32_t{ 0x80000003u });
  putStack(0x4f0 + ee::kRecordAddressOffset, inGame);
  const ee::ReadMemory readStack = [&](std::uint64_t at, void* dst, std::size_t size) {
    if (at < kStack || at - kStack > stack.size() || size > stack.size() - (at - kStack)) {
      return false;
    }
    std::memcpy(dst, stack.data() + (at - kStack), size);
    return true;
  };
  const std::vector<ee::Frame> frames{
    { ldr, 0, true }, { rtl, 0, true }, { unnamedDispatcher, kStack, true }, { inGame, 0, false },
  };
  Require(!ee::FindEarliest(frames, readStack), "ADR-0039 still excludes the breakpoint from ordinary attribution");
  Require(!sw::FindProcessExit(nullptr, mem, modules, { ldr, rtl, unnamedDispatcher, inGame }, frames, readStack, r).detected,
    "a shutdown called while handling an unnamed breakpoint is not a process-exit crash");
  putStack(0x4f0, std::uint32_t{ 0u });
  Require(!sw::FindProcessExit(nullptr, mem, modules, { ldr, rtl, unnamedDispatcher, inGame }, frames, readStack, r).detected,
    "the structural dispatcher guard is independent of exception code severity");
  const std::vector<ee::Frame> handlerCrash{
    { inGame, 0, false }, { unnamedDispatcher, kStack, true }, { inGame, 0, false }, { ldr, 0, true },
  };
  Require(!sw::FindProcessExit(nullptr, mem, modules, { inGame, unnamedDispatcher, inGame, ldr }, handlerCrash, readStack, r)
             .detected, "a crash in an exception handler keeps its own verdict wherever the dispatcher is");
}

void TestModuleKinds()
{
  const auto kind = [](const wchar_t* filename, const wchar_t* path) {
    minidump::ModuleInfo module{};
    module.filename = filename;
    module.path = path;
    module.is_game_exe = minidump::IsGameExeModule(filename);
    return ProcessExitModuleKind(module);
  };
  Require(kind(L"SkyrimSE.exe", L"G:\\Game\\SkyrimSE.exe") == Module::kGame, "the game executable is the game");
  Require(kind(L"kernel32.dll", L"C:\\Windows\\System32\\kernel32.dll") == Module::kSystem, "Windows DLLs are skipped");
  for (const auto* passive : { L"usvfs_x64.dll", L"skse64_1_6_1170.dll", L"CrashLogger.dll" }) {
    Require(kind(passive, L"G:\\Mods\\x.dll") == Module::kSystem, "modules that pass calls on are skipped");
  }
  Require(kind(L"ExitHook.dll", L"G:\\mods\\Exit Hook\\SKSE\\Plugins\\ExitHook.dll") == Module::kMod, "a mod DLL is a mod");
  Require(kind(L"other.exe", L"G:\\other.exe") == Module::kUnknown, "another program is not a mod");
  minidump::ModuleInfo overlay{};
  overlay.filename = L"Overlay64.dll";
  overlay.external_software = L"Overlay";
  overlay.path = L"G:/Game/Data/SKSE/Plugins/Overlay64.dll";
  Require(ProcessExitModuleKind(overlay) == Module::kUnknown, "external software is not a mod");
  Require(kind(L"steam_api64.dll", L"G:/Game/steam_api64.dll") == Module::kUnknown, "Steam API is not a mod");
  Require(kind(L"bink2w64.dll", L"G:/Game/bink2w64.dll") == Module::kUnknown, "the game's video DLL is not a mod");
  Require(kind(L"nvwgf2umx.dll", L"G:/Game/Data/SKSE/Plugins/nvwgf2umx.dll") == Module::kUnknown,
    "graphics drivers are not mods even under a mod path");
  Require(kind(L"nvwgf2umx.dll", L"C:/Windows/System32/DriverStore/FileRepository/nv/nvwgf2umx.dll") == Module::kUnknown,
    "a graphics driver that ends the game is not passed over");
  Require(kind(L"Nested.dll", L"G:/Game/Data/NotSKSE/Plugins/Nested.dll") == Module::kUnknown,
    "the SKSE Plugins folder match respects path components");
  overlay.external_software.clear();
  overlay.is_known_hook_framework = true;
  Require(ProcessExitModuleKind(overlay) == Module::kUnknown, "a known hook framework is not a mod");
  overlay.is_known_hook_framework = false;
  overlay.path = L"G:/mods/Nature/Overlay64.dll";
  overlay.inferred_mod_name = L"Nature";
  Require(ProcessExitModuleKind(overlay) == Module::kMod, "an inferred mod name suffices outside SKSE Plugins");
}

void TestEligibility()
{
  AnalysisResult r{};
  r.exc_tid = 32;
  Require(!CanClassifyProcessExit(r, 32, true, false), "without an exception there is no exit crash");
  r.exc_code = 0xC0000005;
  Require(CanClassifyProcessExit(r, 32, true, false), "the exception thread and context are eligible");
  Require(!CanClassifyProcessExit(r, 33, true, false), "another thread's shutdown frames do not establish this crash");
  Require(!CanClassifyProcessExit(r, 32, false, false),
    "a current thread context or a reconstructed stack is not the exception walk");
  Require(!CanClassifyProcessExit(r, 32, true, true), "ADR-0039's earlier exception takes precedence");
  r.is_filtered_clean_exit = true;
  Require(!CanClassifyProcessExit(r, 32, true, false), "validated clean exit takes precedence");
  r.is_filtered_clean_exit = false;
  r.forced_close.detected = true;
  Require(!CanClassifyProcessExit(r, 32, true, false), "forced close takes precedence");
  r.forced_close.detected = false;
  r.is_second_fault_capture = true;
  Require(!CanClassifyProcessExit(r, 32, true, false), "ADR-0036's second fault keeps its classification");
  r.is_second_fault_capture = false;
  r.incident_second_fault.emplace();
  Require(!CanClassifyProcessExit(r, 32, true, false), "ADR-0036's paired first dump keeps its classification");
  r.incident_second_fault.reset();
  r.dump_path = L"SkyrimDiag_Crash_fixture.dmp";
  r.incident_capture_kind = "manual";
  Require(!CanClassifyProcessExit(r, 32, true, false), "the manifest can identify a manual capture despite a crash filename");
  r.incident_capture_kind.clear();
  for (const char* wct : { R"({"threads":[],"capture":{"kind":"hang"}})", R"({"capture":{"kind":"manual"}})" }) {
    r.wct_json_utf8 = wct;
    Require(!CanClassifyProcessExit(r, 32, true, false), "the WCT capture's kind counts without a thread list");
  }
  r.wct_json_utf8.clear();
  r.incident_capture_kind = "hang";
  Require(!CanClassifyProcessExit(r, 32, true, false), "the manifest can identify a freeze despite a crash filename");
  r.incident_capture_kind = "";
  r.dump_path = L"SkyrimDiag_Manual_fixture.dmp";
  Require(!CanClassifyProcessExit(r, 32, true, false), "a manual capture remains ineligible without a manifest");
  r.dump_path = L"SkyrimDiag_Hang_fixture.dmp";
  Require(!CanClassifyProcessExit(r, 32, true, false), "a freeze remains ineligible without a manifest");
  r.dump_path = L"capture.dmp";
  r.exc_code = 0xe06d7363;
  r.has_blackbox = true;
  r.events.push_back(EventRow{ .t_ms = 100.0, .type = static_cast<std::uint16_t>(skydiag::EventType::kHeartbeat) });
  r.events.push_back(EventRow{ .t_ms = 200.0, .type = static_cast<std::uint16_t>(skydiag::EventType::kCrash) });
  Require(!CanClassifyProcessExit(r, 32, true, false), "a handled throw with a recent heartbeat remains a snapshot");
  BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
  Require(r.is_snapshot_like && !r.is_manual_capture && !r.is_hang_like, "the eligibility check uses the existing snapshot rule");
}

void TestInitiatorAndStartup()
{
  AnalysisResult r{};
  const auto ldr = NtdllFrame(kLdr);
  const auto rtl = NtdllFrame(kRtl);
  const ProcessExitFrame kernel{ Module::kSystem, L"kernel32.dll" };
  const ProcessExitFrame crt{ Module::kSystem, L"ucrtbase.dll" };
  const ProcessExitFrame game{ Module::kGame, L"SkyrimSE.exe" };
  const ProcessExitFrame cleanup{ Module::kMod, L"Precision.dll", L"Precision" };
  const ProcessExitFrame caller{ Module::kMod, L"ExitHook.dll", L"Exit Hook" };
  const ProcessExitFrame unknown{ Module::kUnknown, L"external.exe" };
  const auto withGame = std::array{ cleanup, ldr, rtl, kernel, crt, game };
  const auto gameExit = ClassifyProcessExit(withGame, r);
  Require(gameExit.initiator == Initiator::kGame && gameExit.initiator_module == L"SkyrimSE.exe" &&
          gameExit.initiator_mod.empty(), "skip kernel and CRT to find the game caller");
  const auto moduleExit = ClassifyProcessExit(std::array{ cleanup, ldr, rtl, kernel, caller, game }, r);
  Require(moduleExit.initiator == Initiator::kModule && moduleExit.initiator_module == L"ExitHook.dll" &&
          moduleExit.initiator_mod == L"Exit Hook", "first calling mod, not the cleanup DLL or a later game caller");
  Require(ClassifyProcessExit(std::array{ cleanup, ldr, rtl }, r).initiator == Initiator::kUnknown,
    "the end of the unwind cannot be replaced by a stack scan");
  Require(ClassifyProcessExit(std::array{ ldr, game }, r).initiator == Initiator::kUnknown,
    "an LdrShutdownProcess frame alone cannot establish a caller");
  const ProcessExitFrame handler{ Module::kSystem, L"kernelbase.dll", {}, ExitFunction::kNone, true };
  Require(!ClassifyProcessExit(std::array{ rtl, handler, game }, r).detected,
    "a caller-side UnhandledExceptionFilter frame prevents classification");
  Require(ClassifyProcessExit(std::array{ handler, rtl, game }, r).detected,
    "an exception handler earlier than shutdown by frame index does not veto the exit");
  Require(ClassifyProcessExit(std::array{ rtl, unknown, game }, r).initiator == Initiator::kUnknown,
    "an unrecognized caller cannot make a later frame the initiator");

  Require(!gameExit.during_startup, "without a blackbox, startup is ambiguous");
  r.blackbox_heartbeat_not_started = true;
  r.events.push_back(EventRow{ .type = static_cast<std::uint16_t>(skydiag::EventType::kSessionStart) });
  Require(!ClassifyProcessExit(withGame, r).during_startup, "startup requires a validated blackbox");
  r.has_blackbox = true;
  Require(ClassifyProcessExit(withGame, r).during_startup, "no heartbeat since a recorded session start");
  r.blackbox_heartbeat_not_started = false;
  Require(!ClassifyProcessExit(withGame, r).during_startup, "a started heartbeat defeats the startup inference");
  r.blackbox_heartbeat_not_started = true;
  r.events.push_back(EventRow{ .type = static_cast<std::uint16_t>(skydiag::EventType::kSaveLoadStart) });
  Require(!ClassifyProcessExit(withGame, r).during_startup, "conflicting game activity defeats startup");
  r.events.back().type = static_cast<std::uint16_t>(skydiag::EventType::kLoadStart);
  Require(!ClassifyProcessExit(withGame, r).during_startup, "a load-start event defeats startup");
  r.events.clear();
  Require(!ClassifyProcessExit(withGame, r).during_startup, "missing start telemetry is ambiguous");
}

void TestHistoryRemovalForReclassification(bool automaticFreezeDump)
{
  AnalysisResult r{};
  r.dump_identity = { std::string(64, 'a'), 42, 10000 };
  const auto key = r.dump_identity.sha256 + "." + r.dump_identity.StorageMetadataKey();
  const auto path = std::filesystem::temp_directory_path() /
    (L"process-exit-history-" + std::to_wstring(GetCurrentProcessId()) + L".json");
  CrashHistory history;
  const auto add = [&](std::string identity, const char* mod, const char* date) {
    CrashHistoryEntry row{};
    row.dump_file = "SameStem.dmp";
    row.dump_identity_key = std::move(identity);
    row.top_suspect = mod;
    row.timestamp_utc = date;
    row.all_suspects = { mod };
    history.AddEntry(std::move(row));
  };
  add(key, "Precision.dll", "2026-12-04T01:00:01Z");
  add(std::string(64, 'b') + ".other", "Another.dll", "2026-12-04T01:00:02Z");
  add({}, "Legacy.dll", "2026-12-04T01:00:03Z");
  Require(history.SaveToFile(path), "save stale and unrelated rows");
  RemoveReclassifiedCrashHistoryEntry(path, r);
  Require(history.Load(path) == CrashHistoryLoad::kLoaded && history.GetModuleStats(0).size() == 3,
    "an ordinary analysis does not remove a persisted row");
  r.crash_logger_freeze_dump_exception = automaticFreezeDump;
  r.process_exit.detected = !automaticFreezeDump;
  RemoveReclassifiedCrashHistoryEntry(path, r);
  Require(history.Load(path) == CrashHistoryLoad::kLoaded &&
          history.RemoveEntriesForDumpFile({}, key) == 0u &&
          history.GetModuleStats(0).size() == 2u,
    "reclassifying removes only the exact identity, preserving same-name and legacy rows");
  RemoveReclassifiedCrashHistoryEntry(path, r);
  Require(history.Load(path) == CrashHistoryLoad::kLoaded && history.GetModuleStats(0).size() == 2u,
    "reanalysis is idempotent");
  std::filesystem::remove(path);
}

void TestOutputs()
{
  const auto rtl = NtdllFrame(kRtl);
  const ProcessExitFrame game{ Module::kGame, L"SkyrimSE.exe" };
  const ProcessExitFrame caller{ Module::kMod, L"ExitHook.dll", L"Exit Hook" };
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    for (const auto initiator : { Initiator::kGame, Initiator::kModule, Initiator::kUnknown }) {
      for (const bool startup : { false, true }) {
        AnalysisResult r{};
        r.language = lang;
        r.exc_code = 0xc0000005;
        r.exc_tid = 32;
        r.exc_addr = 0x8000;
        r.dump_path = L"SkyrimDiag_Crash_ProcessExitFixture.dmp";
        r.fault_module_filename = L"Precision.dll";
        r.fault_module_plus_offset = L"Precision.dll+0x10";
        r.stackwalk_primary_frames = { r.fault_module_plus_offset, L"ntdll.dll!RtlExitUserProcess+0x7" };
        r.has_blackbox = true;
        r.blackbox_heartbeat_not_started = startup;
        r.events.push_back(EventRow{ .type = static_cast<std::uint16_t>(skydiag::EventType::kSessionStart) });
        r.suspects.push_back(SuspectItem{ .module_filename = r.fault_module_filename });
        r.actionable_candidates.emplace_back();
        r.crash_logger_direct_fault_eligible = true;
        r.crash_logger_direct_fault_module = L"Precision.dll";
        const ProcessExitFrame callerFrame = initiator == Initiator::kGame ? game
          : initiator == Initiator::kModule ? caller : ProcessExitFrame{};
        r.process_exit = ClassifyProcessExit(std::array{ rtl, callerFrame }, r);
        Require(KeepsOutOfCrashHistory(r), "exit crashes do not enter crash history");
        Require(!KeepsOutOfCrashHistory(AnalysisResult{}), "other captures keep the existing history policy");
        BuildEvidenceAndSummary(r, lang);
        const auto& q = r.quick_answer;
        Require(q.kind == "process_exit_crash" && q.case_id == q.kind && q.suspect_mod.empty() &&
                q.suspect_file.empty() && q.likelihood == "none", "quick answer classifies with no suspect");
        Require(q.headline.find(L"Precision") == std::wstring::npos && q.action.find(L"Precision") == std::wstring::npos,
          "the cleanup DLL appears only in evidence");
        Require(r.summary_sentence == q.headline && r.suspects.empty() && r.actionable_candidates.empty(),
          "the conclusion and candidate lists agree with the quick answer");
        Require(r.recommendations.size() == 1 && r.recommendations.front().ends_with(q.action),
          "the only recommendation matches what to try");
        auto recommendations = r.recommendations;
        recommendations.insert(recommendations.begin(), en ? L"[Top suspect] Disable Precision.dll."
                                                           : L"[유력 후보] Precision.dll을 끄세요.");
        Require(SelectNextActionIndex(recommendations) == 1, "the shutdown recommendation has highest priority");
        Require(r.evidence.size() == 1 && r.evidence.front().details.find(L"Precision.dll") != std::wstring::npos,
          "the evidence identifies the cleanup fault location");
        const auto notAPlayCrash = en ? L"not a crash during play" : L"플레이 중에 튕긴 CTD가 아닙니다";
        const auto savesAreFine = en ? L"Saves are usually unaffected" : L"세이브에는 보통 영향이 없습니다";
        Require((q.headline.find(notAPlayCrash) != std::wstring::npos) == (initiator == Initiator::kGame) &&
                (q.headline.find(savesAreFine) != std::wstring::npos) == (initiator == Initiator::kGame && !startup),
          "only the game branch can rule out an in-play crash or reassure about saves");
        if (startup && initiator != Initiator::kModule) {
          const auto window = q.action.find(en ? L"return to it or save and close it" : L"그쪽으로 돌아가거나, 저장하고 끈 뒤");
          const auto taskManager = q.action.find(en ? L"If there is no window but SkyrimSE.exe" : L"창이 없는데 작업 관리자에 SkyrimSE.exe");
          Require(window < taskManager && taskManager != std::wstring::npos,
            "start with the open window and reserve ending the process for when there is no window");
        }
        if (initiator == Initiator::kModule) {
          Require(q.headline.find(L"Exit Hook (ExitHook.dll)") != std::wstring::npos &&
                  q.headline.find(en ? L"may have intercepted" : L"가로챈 것일 수도") != std::wstring::npos &&
                  q.action.find(en ? L"log, settings, and required versions" : L"로그와 설정, 필요한 버전") != std::wstring::npos &&
                  q.action.find(en ? L"If it keeps happening, share this report" : L"되풀이되면 이 리포트를 공유") != std::wstring::npos,
            "module advice names the caller and qualifies what it means");
        } else if (initiator == Initiator::kUnknown) {
          Require(q.headline.find(en ? L"does not show why it closed" : L"종료된 이유는 이 덤프만으로 알 수 없습니다") !=
                    std::wstring::npos &&
                  q.headline.find(en ? L"closed on its own" : L"스스로 종료") == std::wstring::npos &&
                  q.action.find(en ? L"If you closed the game yourself" : L"직접 껐다면") != std::wstring::npos &&
                  q.action.find(en ? L"share this report" : L"리포트를 공유") != std::wstring::npos,
            "unknown initiator advises sharing an unexpected closure without claiming what caused it");
          Require((q.action.find(en ? L"One possibility is that Skyrim was already running" :
                                  L"다른 스카이림이 이미 켜져 있었을 수 있습니다") != std::wstring::npos) == startup,
            "duplicate-instance possibility is only added to an unknown startup exit");
        } else if (startup) {
          Require(q.headline.find(en ? L"during startup" : L"켜지는 도중") != std::wstring::npos &&
                  q.action.find(en ? L"share this report" : L"리포트를 공유") != std::wstring::npos,
            "game startup advice explains what to try and when to share the report");
        } else {
          Require(q.headline.find(en ? L"Saves are usually unaffected" : L"세이브에는 보통 영향이 없습니다") != std::wstring::npos &&
                  q.action.find(en ? L"If you closed the game yourself" : L"직접 껐다면") != std::wstring::npos,
            "later exit advice distinguishes intentional and unexpected closure");
        }

        const auto summary = BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"process-exit-test", true);
        Require(summary["analysis"].contains("is_process_exit_crash") &&
                summary["analysis"]["is_process_exit_crash"] == true && summary["analysis"]["is_crash_like"] == true &&
                summary["analysis"]["is_forced_close"] == false, "JSON flags keep their existing meanings");
        Require(summary.contains("process_exit"), "detected exit has a process_exit object");
        const auto& exit = summary.at("process_exit");
        const auto expectedId = initiator == Initiator::kGame ? "game" : initiator == Initiator::kModule ? "module" : "unknown";
        Require(exit.size() == 5 && exit["initiator"] == expectedId && exit["during_startup"] == startup &&
                exit["fault_module"] == "Precision.dll" &&
                exit["initiator_module"] == (initiator == Initiator::kGame ? "SkyrimSE.exe"
                  : initiator == Initiator::kModule ? "ExitHook.dll" : "") &&
                exit["initiator_mod"] == (initiator == Initiator::kModule ? "Exit Hook" : ""),
          "JSON contains all five process_exit keys with the right values");
        Require(summary["next_action_index"] == 0 && summary["actionable_candidates"].empty() &&
                summary["suspects"].empty(), "JSON points to the closure recommendation with no blame");
        const auto report = BuildReportText(r, summary, true);
        Require(report.find(en ? "Classification: PROCESS_EXIT_CRASH\n" : "분류: 프로세스 종료 중 오류\n") != std::string::npos &&
                report.find("NextAction: " + WideToUtf8(q.action)) != std::string::npos &&
                report.find(en ? "Actionable candidates:" : "행동 우선 후보:") == std::string::npos &&
                report.find("Precision.dll+0x10") != std::string::npos,
          "the report shows the classification, next action and technical fault location");
        Require(report.find(en ? "Disable" : "끄거나") == std::string::npos, "the report never proposes disabling the fault DLL");
        Require(report.find("CrashLoggerReadingPath:") == std::string::npos, "the exit report omits DLL-first Crash Logger guidance");
        r.process_exit = {};
        Require(BuildReportText(r, summary, true).find("CrashLoggerReadingPath:") != std::string::npos,
          "ordinary reports retain DLL-first Crash Logger guidance");
      }
    }
    const auto ordinary = BuildSummaryJson(AnalysisResult{}, std::filesystem::temp_directory_path(), L"process-exit-test", true);
    Require(ordinary["analysis"]["is_process_exit_crash"] == false && !ordinary.contains("process_exit"),
      "the false flag is always present and the object is conditional");
  }
}

}  // namespace

int main()
{
  TestFrameEvidence();
  TestWalkEvidence();
  TestModuleKinds();
  TestEligibility();
  TestInitiatorAndStartup();
  TestHistoryRemovalForReclassification(false);
  TestHistoryRemovalForReclassification(true);
  TestOutputs();
}
