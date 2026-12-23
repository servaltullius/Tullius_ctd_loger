// What the 2026-10-12 crash test (tools/crash_tester) showed the reports got
// wrong, pinned with the shapes of those real captures:
// - a freeze whose main thread waited in the engine for a game job thread
//   that was stuck inside a plugin named only the main thread's call path;
// - an unhandled C++ exception that Crash Logger also logged was described as
//   a possibly caught throw, with advice to set the CrashHookMode already set;
// - the SKSE runtime, the path SKSE tasks take, came up as a candidate and as
//   a "nearby DLL" to compare.

#include <algorithm>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "Analyzer.h"
#include "AnalyzerInternals.h"
#include "AnalyzerPipeline.h"
#include "Bucket.h"
#include "EvidenceBuilder.h"
#include "EvidenceBuilderPrivate.h"
#include "FreezeCandidateConsensus.h"
#include "MainThreadWait.h"
#include "NextAction.h"
#include "OutputWriterPipeline.h"

namespace skydiag::dump_tool::internal::stackwalk {
std::vector<SuspectItem> ComputeCallstackSuspectsFromAddrs(
  const std::vector<minidump::ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  i18n::Language lang,
  bool walkReachedThreadStart = true);

std::vector<std::wstring> FormatCallstackForDisplay(
  HANDLE process,
  const std::vector<minidump::ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  std::size_t maxFrames,
  std::uint32_t* outTotalFrames,
  std::uint32_t* outSymbolizedFrames,
  std::uint32_t* outSourceLineFrames,
  bool fromTop,
  const std::vector<std::wstring>* frameLabels);

std::vector<std::wstring> FormatCrashCallstackForReport(
  HANDLE process,
  const std::vector<minidump::ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  std::size_t maxFrames,
  const std::vector<std::wstring>* frameLabels,
  bool english,
  const std::vector<std::wstring>& windowFrames,
  std::uint32_t* totalFrames,
  std::uint32_t* symbolizedFrames,
  std::uint32_t* sourceLineFrames,
  std::size_t keepFrames = 0);

std::vector<CrashBucketFrame> BuildCanonicalCallstackFrames(
  const std::vector<minidump::ModuleInfo>& modules,
  std::vector<std::uint64_t> pcs,
  std::size_t maxFrames,
  const std::vector<std::wstring>& frameLabels);
}

namespace {

using skydiag::dump_tool::AnalysisResult;
using skydiag::dump_tool::BuildEvidenceAndSummary;
using skydiag::dump_tool::SelectNextActionIndex;
using skydiag::dump_tool::SuspectItem;
namespace i18n = skydiag::dump_tool::i18n;

void Require(bool condition, const char* message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

bool Contains(const std::wstring& text, std::wstring_view part)
{
  return text.find(part) != std::wstring::npos;
}

bool AnyStartsWith(const std::vector<std::wstring>& lines, std::wstring_view prefix, std::wstring_view part = L"")
{
  for (const auto& line : lines) {
    if (line.rfind(prefix, 0) == 0 && Contains(line, part)) {
      return true;
    }
  }
  return false;
}

SuspectItem Suspect(std::wstring module, std::wstring modName, i18n::ConfidenceLevel level)
{
  SuspectItem s{};
  s.module_filename = std::move(module);
  s.inferred_mod_name = std::move(modName);
  s.confidence_level = level;
  s.score = 1;
  return s;
}

// SkyrimDiag_Hang_20261012_191024_970 after the fix: the lead the analyzer
// puts first, then the main thread's call path (demoted).
AnalysisResult MakeBlockedFreeze(std::wstring module, std::string state)
{
  AnalysisResult r{};
  r.dump_path = L"C:\\Logs\\SkyrimDiag_Hang_20261012_191024_970.dmp";
  r.freeze_analysis.has_analysis = true;
  r.freeze_analysis.state_id = "freeze_ambiguous";
  auto& wait = r.main_thread_wait;
  wait.kind = "engine_wait";
  wait.wait_class = "sync";
  wait.wait_api = L"KERNELBASE.dll!WaitForSingleObjectEx";
  wait.waiting_module = L"SkyrimSE.exe";
  wait.path_modules = { L"hdtsmp64.dll" };
  wait.blocked_thread_tid = 40400;
  wait.blocked_module = module;
  wait.blocked_mod_name = L"CrashTester (dev test)";
  wait.blocked_state = std::move(state);
  wait.blocked_top = L"KERNELBASE.dll!SleepEx";
  wait.blocked_thread_count = 1;
  r.suspects = {
    Suspect(module, L"CrashTester (dev test)", i18n::ConfidenceLevel::kMedium),
    Suspect(L"hdtsmp64.dll", L"FSMP", i18n::ConfidenceLevel::kLow),
  };
  r.suspects_from_stackwalk = true;
  r.suspects_from_main_thread = true;
  return r;
}

void TestBlockedGameThreadLeadsTheFreezeReport()
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = MakeBlockedFreeze(L"CrashTester.dll", "waiting_in_plugin");
    BuildEvidenceAndSummary(r, lang);
    Require(Contains(r.summary_sentence, en ? L"that thread (tid 40400) was waiting inside CrashTester (dev test) (CrashTester.dll)"
                                            : L"그 스레드(tid 40400)는 CrashTester (dev test) (CrashTester.dll) 코드 안에서 대기 중이었습니다"),
      "the summary names the plugin holding the thread the main thread waited for");
    Require(!Contains(r.summary_sentence, en ? L"cannot tell what the engine was waiting for" : L"무엇을 기다렸는지는"),
      "no longer says the wait cannot be explained");
    const auto next = SelectNextActionIndex(r.recommendations);
    Require(next != std::wstring::npos &&
              r.recommendations[next].rfind(en ? L"[Main thread]" : L"[메인 스레드]", 0) == 0 &&
              Contains(r.recommendations[next], L"CrashTester.dll"),
      "the next action is the blocked plugin");
    Require(!AnyStartsWith(r.recommendations, en ? L"[Main thread]" : L"[메인 스레드]", L"hdtsmp64.dll"),
      "the main thread's call path is not the advice");
    bool hasEvidence = false;
    for (const auto& e : r.evidence) {
      hasEvidence = hasEvidence || (e.confidence_level == i18n::ConfidenceLevel::kMedium &&
        Contains(e.title, en ? L"was inside plugin code" : L"플러그인 코드 안에 있었음") && Contains(e.details, L"tid 40400"));
    }
    Require(hasEvidence, "evidence item for the blocked thread");
    bool blockedIsCandidate = false;
    for (const auto& c : r.actionable_candidates) {
      Require(c.module_filename != L"hdtsmp64.dll", "the main thread's call path is not a candidate");
      blockedIsCandidate = blockedIsCandidate || c.module_filename == L"CrashTester.dll";
    }
    Require(!r.actionable_candidates.empty() && blockedIsCandidate &&
              r.actionable_candidates.front().module_filename == L"CrashTester.dll",
      "the blocked plugin leads the actionable candidates, not only the summary");
  }

  auto r = MakeBlockedFreeze(L"CrashTester.dll", "waiting_in_plugin");
  BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
  const auto summary = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", false);
  const auto& blocked = summary["freeze_analysis"]["main_thread_wait"]["blocked_thread"];
  Require(blocked["tid"] == 40400 && blocked["module"] == "CrashTester.dll" && blocked["state"] == "waiting_in_plugin",
    "summary JSON blocked_thread");
  const auto report = skydiag::dump_tool::BuildReportText(r, summary, false);
  Require(report.find("blocked_tid=40400 blocked_module=CrashTester.dll blocked_state=waiting_in_plugin") != std::string::npos,
    "report main_thread_wait line");

  const auto keys = skydiag::dump_tool::CollectHistoryCandidateKeys(r);
  // As a candidate it is recorded like any other: by mod name and DLL name.
  Require(!keys.empty(), "history records the blocked plugin");
  for (const auto& key : keys) {
    Require(key.find("crashtester") != std::string::npos && key.find("hdtsmp") == std::string::npos,
      "history records the blocked plugin, not the call path");
  }
}

// Review L7: the blocked thread was found by walking that thread, so the
// plugin's candidate does not weaken when the main thread's own suspects came
// from the pointer-scan fallback.
void TestBlockedLeadKeepsItsWeightWithoutMainThreadWalk()
{
  auto walked = MakeBlockedFreeze(L"CrashTester.dll", "waiting_in_plugin");
  BuildEvidenceAndSummary(walked, i18n::Language::kEnglish);
  auto scanned = MakeBlockedFreeze(L"CrashTester.dll", "waiting_in_plugin");
  scanned.suspects_from_stackwalk = false;
  scanned.suspects[1].confidence_level = i18n::ConfidenceLevel::kMedium;
  // The step AnalyzeDump runs after a pointer-scan fallback.
  skydiag::dump_tool::CapPointerScanSuspectConfidence(scanned);
  Require(scanned.suspects[0].confidence_level == i18n::ConfidenceLevel::kMedium, "the blocked plugin keeps Medium");
  Require(scanned.suspects[1].confidence_level == i18n::ConfidenceLevel::kLow, "the scanned suspects are Low");
  BuildEvidenceAndSummary(scanned, i18n::Language::kEnglish);
  Require(!walked.actionable_candidates.empty() && !scanned.actionable_candidates.empty(), "candidates");
  const auto& a = walked.actionable_candidates.front();
  const auto& b = scanned.actionable_candidates.front();
  Require(b.module_filename == L"CrashTester.dll", "the blocked plugin still leads");
  Require(a.score == b.score && a.status_id == b.status_id && a.confidence_level == b.confidence_level,
    "with the same weight, status and confidence as after a main-thread walk");
}

void TestBlockedPluginSplitsTheHangBucket()
{
  const auto key = [](std::wstring module, std::string state) {
    auto r = MakeBlockedFreeze(std::move(module), std::move(state));
    skydiag::dump_tool::internal::ComputeCrashBucket(r);
    return r.crash_bucket_key;
  };
  const auto sleeping = key(L"CrashTester.dll", "waiting_in_plugin");
  Require(sleeping.rfind(L"HANG1-", 0) == 0, "a wait bucket");
  Require(sleeping == key(L"CRASHTESTER.DLL", "waiting_in_plugin"), "the same plugin and state share a bucket");
  Require(sleeping != key(L"CrashTester.dll", "engine_call_from_plugin"), "the state splits it");
  Require(sleeping != key(L"Other.dll", "waiting_in_plugin"), "another plugin splits it");
  auto plain = MakeBlockedFreeze(L"CrashTester.dll", "waiting_in_plugin");
  plain.main_thread_wait.blocked_thread_tid = 0;
  plain.main_thread_wait.blocked_module.clear();
  skydiag::dump_tool::internal::ComputeCrashBucket(plain);
  Require(plain.crash_bucket_key != sleeping, "a plain engine wait keeps its own bucket");
}

void TestCrashLoggerThreadDumpDeadlockRespectsLogPairing()
{
  using skydiag::dump_tool::BuildFreezeCandidateConsensus;
  using skydiag::dump_tool::CrashLoggerThreadDumpSignals;
  using skydiag::dump_tool::EvaluateCrashLoggerThreadDumpDeadlock;
  using skydiag::dump_tool::FreezeSignalInput;

  const auto analyze = [](bool ambiguous) {
    constexpr auto lang = i18n::Language::kEnglish;
    AnalysisResult r{};
    r.dump_path = L"SkyrimDiag_Hang_20261018_100012_000.dmp";
    r.crash_logger_log_path = L"threaddump-2026-10-18-10-00-00.log";
    r.crash_logger_pairing_ambiguous = ambiguous;
    auto& owner = r.main_thread_lock_owner;
    owner.tid = 40;
    owner.lock_type = "critical_section";
    owner.confirmed = true;
    owner.blocked_without_wait_object = true;
    owner.context_switches_stable = true;
    owner.ip_state = "not_after_syscall";
    owner.top_module = L"nvwgf2umx.dll";

    CrashLoggerThreadDumpSignals signals{};
    signals.crash_logger_tid = 41;
    signals.crash_logger_module = L"CrashLogger.dll";
    signals.is_thread_dump_log = true;
    signals.pairing_ambiguous = r.crash_logger_pairing_ambiguous;
    signals.thread_dump_records = 1;
    signals.thread_dump_total_threads = 2;
    signals.log_before_dump = true;
    signals.freeze_started_after_thread_dump = true;
    signals.log_stopped_before_capture = true;
    r.crash_logger_thread_dump_deadlock = EvaluateCrashLoggerThreadDumpDeadlock(owner, signals);

    FreezeSignalInput freeze{};
    freeze.is_hang_like = true;
    freeze.lock_owner = owner;
    freeze.crash_logger_thread_dump_deadlock = r.crash_logger_thread_dump_deadlock;
    r.freeze_analysis = BuildFreezeCandidateConsensus(freeze, lang);
    BuildEvidenceAndSummary(r, lang);
    return r;
  };

  const auto paired = analyze(false);
  Require(paired.crash_logger_thread_dump_deadlock.detected, "an unambiguous truncated thread dump still detects deadlock");
  Require(paired.freeze_analysis.state_id == "crash_logger_thread_dump_deadlock" &&
            paired.freeze_analysis.confidence_level == i18n::ConfidenceLevel::kHigh,
    "the unambiguous thread dump still yields a high-confidence deadlock");
  Require(paired.quick_answer.case_id == "crash_logger_thread_dump", "the unambiguous deadlock leads the quick answer");

  const auto ambiguous = analyze(true);
  Require(!ambiguous.crash_logger_thread_dump_deadlock.detected, "an ambiguous thread dump must not establish deadlock");
  Require(ambiguous.freeze_analysis.state_id == "lock_owner_wait", "the ambiguous log leaves the dump's lock-owner wait");
  Require(ambiguous.quick_answer.case_id == "gpu_driver", "the quick answer uses the observed lock owner");
}

AnalysisResult MakeCppCrash(std::wstring crashLoggerType)
{
  AnalysisResult r{};
  r.dump_path = L"C:\\Logs\\SkyrimDiag_Crash_20261012_192248_896.dmp";
  r.exc_code = 0xE06D7363u;
  r.fault_module_filename = L"KERNELBASE.dll";
  r.crash_logger_exception_type = std::move(crashLoggerType);
  return r;
}

void TestConfirmedCppExceptionIsARealCrash()
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = MakeCppCrash(L"C++ Exception");
    Require(skydiag::dump_tool::IsCrashLoggerConfirmedCppException(r), "Crash Logger's C++ Exception line confirms it");
    BuildEvidenceAndSummary(r, lang);
    Require(AnyStartsWith(r.recommendations, en ? L"[Interpretation]" : L"[해석]", en ? L"real CTD" : L"실제 CTD"),
      "explained as a real crash");
    Require(!AnyStartsWith(r.recommendations, en ? L"[Config]" : L"[설정]"), "no CrashHookMode advice");
    Require(!AnyStartsWith(r.recommendations, en ? L"[Interpretation]" : L"[해석]", en ? L"false positive" : L"오탐일 수"),
      "not called a possible false positive");
  }

  auto unconfirmed = MakeCppCrash(L"");
  Require(!skydiag::dump_tool::IsCrashLoggerConfirmedCppException(unconfirmed), "no Crash Logger line, no confirmation");
  BuildEvidenceAndSummary(unconfirmed, i18n::Language::kEnglish);
  Require(AnyStartsWith(unconfirmed.recommendations, L"[Config]"), "without Crash Logger the old caution stays");

  auto other = MakeCppCrash(L"EXCEPTION_ACCESS_VIOLATION");
  Require(!skydiag::dump_tool::IsCrashLoggerConfirmedCppException(other), "only Crash Logger's C++ exception counts");
}

void TestSkseRuntimeIsThePathNotASuspect()
{
  using skydiag::dump_tool::minidump::ModuleInfo;
  const auto module = [](std::wstring name, std::uint64_t base) {
    ModuleInfo m{};
    m.filename = std::move(name);
    m.path = L"G:\\mods\\x\\SKSE\\Plugins\\" + m.filename;
    m.base = base;
    m.end = base + 0x1000;
    return m;
  };
  const std::vector<ModuleInfo> modules = {
    module(L"CrashTester.dll", 0x10000), module(L"skse64_1_6_1170.dll", 0x20000),
  };
  const auto below = skydiag::dump_tool::internal::stackwalk::ComputeCallstackSuspectsFromAddrs(
    modules, { 0x10100, 0x10200, 0x20100 }, i18n::Language::kEnglish);
  Require(below.size() == 1u && below[0].module_filename == L"CrashTester.dll", "SKSE below a plugin is the path");
  const auto faulting = skydiag::dump_tool::internal::stackwalk::ComputeCallstackSuspectsFromAddrs(
    modules, { 0x20100, 0x10100 }, i18n::Language::kEnglish);
  bool hasSkse = false;
  for (const auto& s : faulting) {
    hasSkse = hasSkse || s.module_filename == L"skse64_1_6_1170.dll";
  }
  Require(hasSkse, "SKSE that faulted is still a suspect");

  // A thread-entry hook shape (game x3, plugin, game, system) is left out only
  // when the walk reached the thread start; a walk cut on a system frame
  // without unwind data hides what lies below it.
  std::vector<ModuleInfo> hookModules = {
    module(L"SkyrimSE.exe", 0x30000), module(L"Hook.dll", 0x40000), module(L"KERNELBASE.dll", 0x50000),
  };
  hookModules[0].is_game_exe = true;
  hookModules[2].is_systemish = true;
  const std::vector<std::uint64_t> hookStack = { 0x30100, 0x30200, 0x30300, 0x40100, 0x30400, 0x50100 };
  Require(skydiag::dump_tool::internal::stackwalk::ComputeCallstackSuspectsFromAddrs(
            hookModules, hookStack, i18n::Language::kEnglish, /*walkReachedThreadStart=*/true).empty(),
          "a thread-entry hook of a complete walk is no suspect");
  const auto cut = skydiag::dump_tool::internal::stackwalk::ComputeCallstackSuspectsFromAddrs(
    hookModules, hookStack, i18n::Language::kEnglish, /*walkReachedThreadStart=*/false);
  Require(cut.size() == 1u && cut[0].module_filename == L"Hook.dll", "a cut walk keeps the plugin a suspect");

  AnalysisResult r{};
  r.fault_module_filename = L"CrashTester.dll";
  r.crash_logger_top_modules = { L"CrashTester.dll", L"skse64_1_6_1170.dll" };
  Require(!skydiag::dump_tool::internal::HasNearbyProbableDll(r), "SKSE is not a nearby DLL to compare");
  r.crash_logger_top_modules.push_back(L"NPCWaterAIFix.dll");
  Require(skydiag::dump_tool::internal::HasNearbyProbableDll(r), "another plugin is");
}

// 2026-11-09: a crash's own game frames above the first plugin frame
// (LockForRead <- GetExtraData <- GetDisplayFullName <- IsInCombat, above a
// condition hook) were cut from the shown stack, which started two frames
// above the plugin. The report and the viewer show it from frame 0; the list
// signatures read keeps its window.
void TestCrashStackIsShownFromTheTop()
{
  using skydiag::dump_tool::minidump::ModuleInfo;
  namespace sw = skydiag::dump_tool::internal::stackwalk;
  std::vector<ModuleInfo> modules(2);
  modules[0].filename = L"SkyrimSE.exe";
  modules[0].base = 0x10000;
  modules[0].end = 0x20000;
  modules[0].is_game_exe = true;
  modules[1].filename = L"Hook.dll";
  modules[1].base = 0x30000;
  modules[1].end = 0x31000;

  // Six game frames, then the plugin, then game frames.
  const std::vector<std::uint64_t> pcs = { 0x10100, 0x10200, 0x10300, 0x10400, 0x10500, 0x10600, 0x30100, 0x10700 };
  std::uint32_t total = 0;
  const auto window = sw::FormatCallstackForDisplay(nullptr, modules, pcs, 12u, &total, nullptr, nullptr, false, nullptr);
  Require(window.front() == L"SkyrimSE.exe+0x500", "the signature list still starts two frames above the plugin");
  Require(total == window.size(), "counted as the window so far");

  const auto shown =
    sw::FormatCrashCallstackForReport(nullptr, modules, pcs, 12u, nullptr, true, window, &total, nullptr, nullptr);
  Require(shown.size() == pcs.size(), "every frame is shown");
  Require(shown.front() == L"SkyrimSE.exe+0x100", "from frame 0");
  Require(shown[6] == L"Hook.dll+0x100", "the plugin frame in its place");
  Require(total == shown.size(), "the frame count describes the frames shown");

  // Twelve game frames above the plugin: the first four, a line for the rest,
  // then the window.
  std::vector<std::uint64_t> deep;
  for (std::uint64_t i = 0; i < 12; i++) {
    deep.push_back(0x10100 + i * 0x10);
  }
  deep.push_back(0x30100);
  std::uint32_t deepTotal = 0;
  const auto deepWindow =
    sw::FormatCallstackForDisplay(nullptr, modules, deep, 12u, &deepTotal, nullptr, nullptr, false, nullptr);
  const auto cut =
    sw::FormatCrashCallstackForReport(nullptr, modules, deep, 12u, nullptr, true, deepWindow, &deepTotal, nullptr, nullptr);
  Require(cut.size() == 4u + 1u + 3u, "four, the line, and the window from two above the plugin");
  Require(cut[4] == L"... 6 frames left out", "says how many are left out");
  Require(cut[7] == L"Hook.dll+0x100", "the plugin frame");
  Require(deepTotal == 7u, "the left-out line is no frame");
  const auto cutKo = sw::FormatCrashCallstackForReport(
    nullptr, modules, deep, 12u, nullptr, false, deepWindow, nullptr, nullptr, nullptr);
  Require(cutKo[4] == L"... 프레임 6개 생략", "in Korean too");
  // ADR-0050: down to a frame the report tells of, however deep it is.
  const auto kept = sw::FormatCrashCallstackForReport(
    nullptr, modules, deep, 12u, nullptr, true, deepWindow, nullptr, nullptr, nullptr, /*keepFrames=*/7u);
  Require(kept.size() == 7u + 1u + 3u && kept[6] == L"SkyrimSE.exe+0x160" && kept[7] == L"... 3 frames left out",
    "the first seven, then the line");
  const auto all = sw::FormatCrashCallstackForReport(
    nullptr, modules, deep, 12u, nullptr, true, deepWindow, nullptr, nullptr, nullptr, /*keepFrames=*/11u);
  Require(all.size() == deep.size() && all.back() == L"Hook.dll+0x100", "nothing left out, nothing twice");
}

// 2026-12-18: one crash inside a native function got two bucket keys, because
// the script engine had called the function on two paths. Whatever lies below
// the engine's native-call frame must not change the key; whatever lies above
// it must.
void TestScriptEnginePathDoesNotSplitTheCrashBucket()
{
  using skydiag::dump_tool::minidump::ModuleInfo;
  std::vector<ModuleInfo> modules(3);
  modules[0].filename = L"SkyrimSE.exe";
  modules[0].base = 0x10000;
  modules[0].end = 0x20000;
  modules[0].is_game_exe = true;
  modules[1].filename = L"Armor.dll";
  modules[1].base = 0x30000;
  modules[1].end = 0x40000;
  modules[2].filename = L"ScriptEngine.dll";
  modules[2].base = 0x50000;
  modules[2].end = 0x60000;
  constexpr std::uint64_t kNativeCall = 0x10205;

  const auto key = [&](const std::vector<std::uint64_t>& above, const std::vector<std::uint64_t>& below, bool labeled) {
    std::vector<std::uint64_t> pcs = above;
    pcs.push_back(kNativeCall);
    pcs.insert(pcs.end(), below.begin(), below.end());
    std::vector<std::wstring> labels(pcs.size());
    if (labeled) {
      labels[above.size()] = L"BSScript::NF_util::NativeFunctionBase::Call+0x205, ID 104651";
    }
    const auto frames = skydiag::dump_tool::internal::stackwalk::BuildCanonicalCallstackFrames(modules, pcs, 12u, labels);
    return skydiag::dump_tool::ComputeCrashBucketKey(0xC0000005u, L"Armor.dll", 0x100, frames);
  };

  const std::vector<std::vector<std::uint64_t>> paths = {
    {},                                           // the walk ended here
    { 0x50100, 0x50200, 0x10300 },                // through AttemptFunctionCall
    { 0x50300, 0x10300, 0x10400 },                // straight from Update
    { 0x10500, 0x10600, 0x10700, 0x10800 },       // the game's own script engine
    { 0x10500, 0x10600, 0x10700, 0x10800, 0x50100 },  // another plugin far below
  };
  const std::vector<std::vector<std::uint64_t>> crashes = {
    { 0x30100 },
    { 0x30100, 0x30200, 0x30300 },
    { 0x30100, 0x30200, 0x30400 },                // another native function
    { 0x10900, 0x10A00 },                         // a native function of the game itself
    { 0x10900, 0x10A00, 0x10B00, 0x30300 },       // in game code that a plugin's function called
    // Deep in game code that three native functions of the game share.
    { 0x10900, 0x10A00, 0x10B00, 0x10C00, 0x10D00, 0x10E00, 0x11000, 0x12000 },
    { 0x10900, 0x10A00, 0x10B00, 0x10C00, 0x10D00, 0x10E00, 0x11100, 0x12000 },
    { 0x10900, 0x10A00, 0x10B00, 0x10C00, 0x10D00, 0x10E00, 0x11000, 0x12100 },
  };
  std::vector<std::wstring> keys;
  for (const auto& crash : crashes) {
    keys.push_back(key(crash, paths.front(), true));
    for (const auto& path : paths) {
      Require(key(crash, path, true) == keys.back(), "the script engine's path must not change the key");
    }
  }
  std::sort(keys.begin(), keys.end());
  Require(std::adjacent_find(keys.begin(), keys.end()) == keys.end(), "different crashes keep different keys");
  // A plugin's own crash is told by its innermost frames, as without a script.
  const std::vector<std::uint64_t> inPlugin = { 0x30100, 0x30200, 0x30300, 0x30400, 0x30500, 0x30600, 0x30700 };
  const std::vector<std::uint64_t> otherCaller = { 0x30100, 0x30200, 0x30300, 0x30400, 0x30500, 0x30600, 0x30800 };
  Require(key(inPlugin, paths[1], true) == key(otherCaller, paths[1], true),
    "a deep plugin crash is one crash whichever of its functions the script called");
  Require(key(crashes[1], paths[1], false) != key(crashes[1], paths[2], false),
    "without the native-call frame the callers still count");
}

const skydiag::dump_tool::EvidenceItem* FindEvidence(const AnalysisResult& r, std::wstring_view titlePart)
{
  for (const auto& e : r.evidence) {
    if (Contains(e.title, titlePart)) {
      return &e;
    }
  }
  return nullptr;
}

// The evidence line lists the signature window; when the shown stack starts
// higher, its title says the line is around the first plugin frame.
void TestCallstackEvidenceTitleSaysWhereItStarts()
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    const std::wstring_view prefix = en ? L"Callstack (primary thread)" : L"콜스택(대표 스레드)";

    AnalysisResult around{};
    around.stackwalk_primary_tid = 7;
    around.stackwalk_primary_frames = { L"SkyrimSE.exe+0x500", L"SkyrimSE.exe+0x600", L"Hook.dll+0x100" };
    around.stackwalk_display_frames = { L"SkyrimSE.exe+0x100", L"SkyrimSE.exe+0x200", L"SkyrimSE.exe+0x500",
      L"SkyrimSE.exe+0x600", L"Hook.dll+0x100" };
    BuildEvidenceAndSummary(around, lang);
    const auto* aroundLine = FindEvidence(around, prefix);
    Require(aroundLine && Contains(aroundLine->title, en ? L"around the first plugin frame" : L"첫 모드 프레임 주변"),
      "a window below the top is titled around the first plugin frame");

    AnalysisResult top{};
    top.stackwalk_primary_tid = 7;
    top.stackwalk_primary_frames = { L"Hook.dll+0x100", L"SkyrimSE.exe+0x700" };
    top.stackwalk_display_frames = top.stackwalk_primary_frames;
    BuildEvidenceAndSummary(top, lang);
    const auto* topLine = FindEvidence(top, prefix);
    Require(topLine && Contains(topLine->title, en ? L"top frames" : L"상위 프레임"),
      "a window from frame 0 keeps the top frames title");

    // A freeze shows the window from the top and no separate display list.
    AnalysisResult freeze{};
    freeze.stackwalk_primary_tid = 7;
    freeze.stackwalk_primary_frames = { L"SkyrimSE.exe+0x100" };
    BuildEvidenceAndSummary(freeze, lang);
    const auto* freezeLine = FindEvidence(freeze, prefix);
    Require(freezeLine && Contains(freezeLine->title, en ? L"top frames" : L"상위 프레임"),
      "no display list keeps the top frames title");
  }
}

// A walk cut short says where and why, so a missing suspect is explained.
void TestTruncatedCallStackIsExplained()
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    AnalysisResult r{};
    r.exc_code = 0xC0000005u;
    r.stackwalk_primary_tid = 7;
    r.stackwalk_primary_frames = { L"SkyrimSE.exe+0x1234" };
    r.stackwalk_truncation = "outside_modules";
    r.stackwalk_truncation_depth = 3;
    r.stackwalk_truncation_address = 0x7FF912340000ull;
    r.stackwalk_truncation_unloaded_module = L"FailedPlugin.dll";
    BuildEvidenceAndSummary(r, lang);
    const auto* cut = FindEvidence(r, en ? L"Call stack cut short" : L"콜스택이 중간에 끊김");
    Require(cut != nullptr, "the cut is reported");
    Require(Contains(cut->details, L"FailedPlugin.dll") && Contains(cut->details, L"0x7ff912340000"),
      "names the unloaded DLL and the address");
    Require(Contains(cut->details, en ? L"after 3 frames" : L"3번째 프레임"), "says how far the walk got");
  }

  // A Windows DLL without unwind data: the old-dump-after-update hint.
  AnalysisResult old{};
  old.stackwalk_primary_frames = { L"ntdll.dll+0x1" };
  old.stackwalk_truncation = "no_unwind_info";
  old.stackwalk_truncation_depth = 2;
  old.stackwalk_truncation_module = L"ntdll.dll";
  BuildEvidenceAndSummary(old, i18n::Language::kEnglish);
  const auto* noUnwind = FindEvidence(old, L"Call stack cut short");
  Require(noUnwind && Contains(noUnwind->details, L"ntdll.dll has no unwind data") &&
            Contains(noUnwind->details, L"Windows update"),
    "a system DLL without unwind data points at the Windows update case");

  // A complete walk says nothing.
  AnalysisResult whole{};
  whole.stackwalk_primary_frames = { L"SkyrimSE.exe+0x1234" };
  BuildEvidenceAndSummary(whole, i18n::Language::kEnglish);
  Require(!FindEvidence(whole, L"Call stack cut short"), "no report for a complete walk");

  AnalysisResult gone{};
  gone.exc_code = 0xC0000005u;
  gone.fault_unloaded_module = L"FailedPlugin.dll";
  BuildEvidenceAndSummary(gone, i18n::Language::kKorean);
  const auto* unloaded = FindEvidence(gone, L"언로드된 DLL");
  Require(unloaded && Contains(unloaded->details, L"FailedPlugin.dll"), "a fault in an unloaded DLL names it");
}

// 2026-10-13 17:28:38: an int3 outside every module where the dump holds a
// finished jump to zzzz_TypeMode.dll (ADR-0016). The stack scan and Crash
// Logger pointed at SkyrimUpscaler.dll and a music record instead.
AnalysisResult MakeHookStubRace(std::wstring module, std::uint64_t stub)
{
  AnalysisResult r{};
  r.dump_path = L"C:\\Logs\\SkyrimDiag_Crash_20261013_172838_711.dmp";
  r.exc_code = 0x80000003u;
  r.exc_addr = stub;
  r.hook_stub_race.detected = true;
  r.hook_stub_race.stub_address = stub;
  r.hook_stub_race.target_module = std::move(module);
  r.hook_stub_race.target_mod_name = L"Typing Mode";
  r.hook_stub_race.target_offset = 0x1BFC0u;
  r.hook_stub_race.target = 0x7FFA4C4EBFC0ull;
  r.hook_stub_race.call_site = L"SkyrimSE.exe+0xcd8fbb";
  SuspectItem typeMode{};
  typeMode.module_filename = r.hook_stub_race.target_module;
  typeMode.inferred_mod_name = L"Typing Mode";
  typeMode.confidence_level = i18n::ConfidenceLevel::kHigh;
  typeMode.score = 9;
  SuspectItem upscaler{};
  upscaler.module_filename = L"SkyrimUpscaler.dll";
  upscaler.confidence_level = i18n::ConfidenceLevel::kMedium;
  upscaler.score = 8;
  r.suspects = { typeMode, upscaler };
  r.crash_logger_top_modules = { L"SkyrimUpscaler.dll" };
  r.stackwalk_primary_frames = { L"SkyrimSE.exe+0xcd8fc0", L"SkyrimUpscaler.dll+0x285a7c" };
  return r;
}

void TestHookStubRaceNamesTheHookOwner()
{
  for (const bool en : { true, false }) {
    auto r = MakeHookStubRace(L"zzzz_TypeMode.dll", 0x7FF6AA84583Dull);
    BuildEvidenceAndSummary(r, en ? i18n::Language::kEnglish : i18n::Language::kKorean);
    Require(Contains(r.summary_sentence, L"Typing Mode (zzzz_TypeMode.dll)") &&
              Contains(r.summary_sentence, en ? L"(Confidence: High)" : L"(신뢰도: 높음)"),
      "the conclusion names the hook owner");
    Require(!Contains(r.summary_sentence, L"SkyrimUpscaler"), "the stack scan is not the conclusion");
    // Outside every module by definition: nothing to find, no richer dump to ask for.
    Require(!FindEvidence(r, en ? L"Could not determine the fault module" : L"fault module을 특정하지 못함"),
      "no fault-module-unknown item beside the known cause");
    for (const auto& line : r.recommendations) {
      Require(!Contains(line, en ? L"Fault module could not be determined" : L"예외가 난 모듈을 특정하지 못했습니다"),
        "no recapture advice for it");
    }
    Require(!r.actionable_candidates.empty() &&
              r.actionable_candidates[0].display_name == L"zzzz_TypeMode.dll" &&
              r.actionable_candidates[0].confidence_level == i18n::ConfidenceLevel::kHigh,
      "the hook owner is the high-confidence candidate");
    for (const auto& candidate : r.actionable_candidates) {
      Require(candidate.display_name != L"SkyrimUpscaler.dll", "no candidate from the stack scan");
    }
    const auto next = SelectNextActionIndex(r.recommendations);
    Require(next != std::wstring::npos &&
              r.recommendations[next].rfind(en ? L"[Known cause]" : L"[알려진 원인]", 0) == 0 &&
              Contains(r.recommendations[next], L"zzzz_TypeMode.dll"),
      "the next action is the hook owner");
    const auto* evidence = FindEvidence(r, en ? L"Crash in a hook being installed" : L"설치 중인 후킹에서 크래시");
    Require(evidence && Contains(evidence->details, L"0x7ff6aa84583d") &&
              Contains(evidence->details, L"zzzz_TypeMode.dll+0x1bfc0") &&
              Contains(evidence->details, L"SkyrimSE.exe+0xcd8fbb"),
      "the evidence shows the stub, its target and the patched call");
  }

  auto r = MakeHookStubRace(L"zzzz_TypeMode.dll", 0x7FF6AA84583Dull);
  BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
  const auto summary = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", false);
  const auto& race = summary["hook_stub_race"];
  Require(race["stub_address"] == "0x7FF6AA84583D" && race["target_module"] == "zzzz_TypeMode.dll" &&
            race["target_offset"] == "0x1BFC0" && race["call_site"] == "SkyrimSE.exe+0xcd8fbb",
    "summary JSON hook_stub_race");

  const auto key = [](std::wstring module, std::uint64_t stub) {
    auto bucket = MakeHookStubRace(std::move(module), stub);
    skydiag::dump_tool::internal::ComputeCrashBucket(bucket);
    return bucket.crash_bucket_key;
  };
  const auto first = key(L"zzzz_TypeMode.dll", 0x7FF6AA84583Dull);
  Require(first.rfind(L"CTD3-", 0) == 0, "a crash bucket");
  Require(first == key(L"zzzz_TypeMode.dll", 0x7FF6BB000010ull), "the stub address changes per run, the bucket not");
  Require(first != key(L"Other.dll", 0x7FF6AA84583Dull), "another hook owner splits it");
}

}  // namespace

AnalysisResult::CrashLoggerModReference ObjectRef(std::wstring esp, std::wstring type, std::uint32_t relevance)
{
  AnalysisResult::CrashLoggerModReference ref{};
  ref.esp_name = std::move(esp);
  ref.best_object_type = std::move(type);
  ref.best_location = L"RCX";
  ref.ref_count = 1;
  ref.relevance_score = relevance;
  return ref;
}

AnalysisResult MakeExeCrashWithRefs(std::vector<AnalysisResult::CrashLoggerModReference> refs)
{
  AnalysisResult r{};
  r.dump_path = L"SkyrimDiag_Crash_20261014_120000_000.dmp";
  r.exc_code = 0xC0000005u;
  r.fault_module_filename = L"SkyrimSE.exe";
  r.crash_logger_log_path = L"crash-2026-10-14-12-00-00.log";
  r.crash_logger_object_refs = std::move(refs);
  return r;
}

// The 2026-10-07 field crash: the cell the player stood in came from Lux.esp.
// Candidates already skipped it; the summary and advice still named it.
void TestLocationRefIsNotTheCulprit()
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    auto cellOnly = MakeExeCrashWithRefs({ ObjectRef(L"Lux.esp", L"TESObjectCELL*", 14) });
    BuildEvidenceAndSummary(cellOnly, lang);
    Require(!Contains(cellOnly.summary_sentence, L"Lux.esp"), "a cell's plugin is not named in the summary");
    Require(!AnyStartsWith(cellOnly.recommendations, L"[ESP/ESM]", L"Lux.esp"), "no advice to disable the cell's plugin");
    Require(cellOnly.actionable_candidates.empty(), "a cell is not a candidate");

    auto withNpc = MakeExeCrashWithRefs({
      ObjectRef(L"Lux.esp", L"TESWorldSpace*", 14),
      ObjectRef(L"NpcMod.esp", L"TESNPC*", 12),
    });
    BuildEvidenceAndSummary(withNpc, lang);
    Require(Contains(withNpc.summary_sentence, L"NpcMod.esp") && !Contains(withNpc.summary_sentence, L"Lux.esp"),
      "the summary names the first non-location ref");
    Require(AnyStartsWith(withNpc.recommendations, L"[ESP/ESM]", L"NpcMod.esp") || !withNpc.actionable_candidates.empty(),
      "the advice points at the object's plugin");
    Require(!AnyStartsWith(withNpc.recommendations, L"[ESP/ESM]", L"Lux.esp"), "never the worldspace's plugin");
    (void)en;
  }
}

// A Crash Logger log that may be another crash's (an ambiguous pairing, or
// another exception location) raised no candidate, yet its first object ref
// still led the quick answer ("object_ref", Medium), named the plugin in the
// summary, advised disabling it and voted for it in the crash history.
void TestAmbiguousLogNamesNoCulprit()
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    auto paired = MakeExeCrashWithRefs({ ObjectRef(L"NpcMod.esp", L"TESNPC*", 12) });
    BuildEvidenceAndSummary(paired, lang);
    Require(paired.quick_answer.case_id == "object_ref", "a paired log's ref leads (control)");

    auto ambiguous = MakeExeCrashWithRefs({ ObjectRef(L"NpcMod.esp", L"TESNPC*", 12) });
    ambiguous.crash_logger_pairing_ambiguous = true;
    BuildEvidenceAndSummary(ambiguous, lang);
    Require(ambiguous.quick_answer.case_id != "object_ref", "no quick answer from an ambiguous log's ref");
    Require(!Contains(ambiguous.quick_answer.headline, L"NpcMod.esp"), "the quick answer does not name it");
    Require(!Contains(ambiguous.summary_sentence, L"NpcMod.esp"), "the summary does not name it");
    Require(!AnyStartsWith(ambiguous.recommendations, L"[ESP/ESM]", L"NpcMod.esp"), "no advice to disable it");
    Require(ambiguous.actionable_candidates.empty(), "nor a candidate");
    for (const auto& key : skydiag::dump_tool::CollectHistoryCandidateKeys(ambiguous)) {
      Require(key.find("npcmod") == std::string::npos, "nor a vote in the crash history");
    }
  }
}

bool AnyContains(const std::vector<std::wstring>& lines, std::wstring_view needle)
{
  for (const auto& line : lines) {
    if (Contains(line, needle)) {
      return true;
    }
  }
  return false;
}

bool HasEvidenceTitled(const AnalysisResult& r, std::wstring_view title)
{
  for (const auto& e : r.evidence) {
    if (Contains(e.title, title)) {
      return true;
    }
  }
  return false;
}

// "Could not determine the fault module" and "capture again with a richer
// profile" came where nothing was missing: a freeze or snapshot (no
// exception), a forced close, and a jump to no code whose call is known
// (the 2026-10 freed hook trampoline crashes).
void TestFaultModuleUnknownOnlyWhereItIsMissing()
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    const std::wstring_view noModuleEvidence = en ? L"Could not determine the fault module" : L"fault module을 특정하지 못함";
    const std::wstring_view recapture = en ? L"Capture again with a richer crash recapture profile" : L"재수집 설정";
    const auto makeCrash = [] {
      AnalysisResult r{};
      r.dump_path = L"SkyrimDiag_Crash_20261031_120000_000.dmp";
      r.exc_code = 0xC0000005u;
      return r;
    };

    auto unknown = makeCrash();
    BuildEvidenceAndSummary(unknown, lang);
    Require(HasEvidenceTitled(unknown, noModuleEvidence) && AnyContains(unknown.recommendations, recapture),
      "a crash with no module and nothing decoded keeps both (control)");

    auto freeze = MakeBlockedFreeze(L"CrashTester.dll", "waiting_in_plugin");
    BuildEvidenceAndSummary(freeze, lang);
    Require(!HasEvidenceTitled(freeze, noModuleEvidence), "a freeze has no fault module to miss");

    auto jump = makeCrash();
    jump.fault_instruction.verdict = "bad_jump";
    jump.fault_instruction.target_state = "freed";
    jump.fault_instruction.call_site = L"SkyrimUpscaler.dll+0x1A2B3";
    BuildEvidenceAndSummary(jump, lang);
    Require(!HasEvidenceTitled(jump, noModuleEvidence), "a jump to no code is not missing module data");
    Require(!AnyContains(jump.recommendations, recapture), "nor needs a richer dump when its call is known");

    auto forced = makeCrash();
    forced.forced_close.detected = true;
    forced.forced_close.kind = "alt_f4";
    forced.forced_close.seconds_before_crash = 0.2;
    BuildEvidenceAndSummary(forced, lang);
    Require(!AnyContains(forced.recommendations, recapture), "a forced close has nothing to recapture");
  }
}

// The 2026-10 exit crashes: a plugin freed its hook page while PrismaUI still
// called that address as the original function. The analysis named PrismaUI
// "Top suspect (High)" from its call frame and told the player to pass the
// analysis to its author.
void TestCallerOfFreedCodeIsNoSuspect()
{
  const auto makeFreedJump = [](bool forcedClose, std::string targetState) {
    AnalysisResult r{};
    r.dump_path = L"SkyrimDiag_Crash_20261027_160630_435.dmp";
    r.exc_code = 0xC0000005u;
    r.fault_instruction.verdict = "bad_jump";
    r.fault_instruction.access = "execute";
    r.fault_instruction.target_state = std::move(targetState);
    r.fault_instruction.call_site = L"PrismaUI.dll+0x59ce2";
    r.fault_instruction.call_instruction = "call qword ptr [rsp+0x20]";
    r.suspects = { Suspect(L"PrismaUI.dll", L"Prisma UI", i18n::ConfidenceLevel::kHigh) };
    r.suspects_from_stackwalk = true;
    if (forcedClose) {
      r.forced_close.detected = true;
      r.forced_close.kind = "alt_f4";
      r.forced_close.seconds_before_crash = 0.05;
    }
    return r;
  };
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    for (const bool forcedClose : { true, false }) {
      auto r = makeFreedJump(forcedClose, "freed");
      BuildEvidenceAndSummary(r, lang);
      for (const auto& c : r.actionable_candidates) {
        Require(c.module_filename != L"PrismaUI.dll", "the caller of freed code is no candidate");
      }
      Require(!Contains(r.summary_sentence, en ? L"Top suspect: Prisma" : L"유력 후보: Prisma"), "nor the top suspect");
      Require(Contains(r.summary_sentence, en ? L"may be a victim" : L"피해자일 수"), "the summary says it may be a victim");
      Require(r.suspects.front().confidence_level == i18n::ConfidenceLevel::kLow, "its suspect entry is low");
      Require(!Contains(r.quick_answer.suspect_file, L"PrismaUI"), "the quick answer names no suspect");
      Require(!AnyContains(r.recommendations, en ? L"pass the analysis below to the author" : L"거기 나온 모드의 제작자에게"),
        "no advice to report it to the caller's author");
      Require(!AnyContains(r.recommendations, L"Prisma UI") && !AnyContains(r.recommendations, L"PrismaUI.dll"),
        "nor to update, reinstall or disable it (2026-10-31 corpus run)");
      if (forcedClose) {
        Require(r.quick_answer.case_id == "forced_close", "still a forced close");
      }
    }

    // A jump into memory that is only reserved keeps its caller as before
    // (control): nothing says it was a removed hook.
    auto reserved = makeFreedJump(false, "reserved");
    BuildEvidenceAndSummary(reserved, lang);
    Require(Contains(reserved.summary_sentence, en ? L"Top suspect: Prisma" : L"유력 후보: Prisma"),
      "a jump into reserved memory still names the caller (control)");
  }
}

// ADR-0024: the helper recorded the hook pages while the game ran, so the
// freed code has an owner. A stub that started at the address names it
// (following a stub into another recorded stub); otherwise the page's stubs,
// leaving out the game EXE. A malformed page or stub is skipped.
void TestFreedHookIsResolvedFromTheRecord()
{
  using skydiag::dump_tool::HookPageRecordInfo;
  using skydiag::dump_tool::ParseHookPageRecordJson;
  using skydiag::dump_tool::ResolveFreedHook;
  HookPageRecordInfo record{};
  Require(ParseHookPageRecordJson(
            R"({"version":1,"scans":3,"pages":[)"
            R"({"base":"0x7FF6848B0000","size":4096,"last_seen_ms_ago":12000,"stubs":[)"
            R"({"offset":0,"length":14,"kind":"jmp_abs","target":"0x7FFA10001234","module":"OwnerHooks.dll","module_offset":"0x1234"},)"
            R"({"offset":14,"length":14,"kind":"jmp_abs","target":"0x7FFA10005678","module":"OwnerHooks.dll","module_offset":"0x5678"},)"
            R"({"offset":28,"length":14,"kind":"jmp_abs","target":"0x7FF703C00000","module":"SkyrimSE.exe","module_offset":"0x40000"},)"
            R"({"offset":42,"length":14,"kind":"jmp_abs","target":"0x7FF6848C0000","module":"","module_offset":"0x0"},)"
            R"({"offset":56,"length":14,"kind":"jmp_abs","target":7}]},)"
            R"({"base":"0x7FF6848C0000","size":4096,"last_seen_ms_ago":12000,"stubs":[)"
            R"({"offset":0,"length":14,"kind":"jmp_abs","target":"0x7FFA20000010","module":"Chained.dll","module_offset":"0x10"}]},)"
            R"({"base":"bad","size":4096}]})",
            &record),
    "the record parses");
  Require(record.scans == 3u && record.pages.size() == 2u && record.pages[0].stubs.size() == 4u,
    "a malformed page and stub are skipped");
  const auto notOwner = [](const std::wstring& name) { return name == L"SkyrimSE.exe"; };

  auto freed = ResolveFreedHook(record, 0x7FF6848B000Eull, notOwner);
  Require(freed.detected && freed.exact && freed.owner_module == L"OwnerHooks.dll" && freed.owner_offset == 0x5678u &&
            freed.stub_kind == "jmp_abs" && freed.last_seen_ms_ago == 12000u,
    "a stub at the address names its owner");
  Require(freed.page_modules.size() == 1u && freed.page_modules[0].first == L"OwnerHooks.dll" &&
            freed.page_modules[0].second == 2u,
    "the page's stubs per module, the game EXE left out");
  freed = ResolveFreedHook(record, 0x7FF6848B002Aull, notOwner);
  Require(freed.exact && freed.owner_module == L"Chained.dll", "a stub into another recorded stub is followed");
  freed = ResolveFreedHook(record, 0x7FF6848B001Cull, notOwner);
  Require(freed.detected && !freed.exact && freed.owner_module == L"OwnerHooks.dll",
    "a stub into the game EXE names no owner: the page's stubs do");
  freed = ResolveFreedHook(record, 0x7FF6848B0800ull, notOwner);
  Require(freed.detected && !freed.exact && freed.owner_module == L"OwnerHooks.dll", "no stub there: the page's stubs");
  Require(!ResolveFreedHook(record, 0x7FF6848D0000ull, notOwner).detected, "outside every recorded page");
  Require(!ParseHookPageRecordJson("not json", &record) && !record.present, "no record");
}

// ADR-0050: Crash Logger's frames of a plugin that only handed the running
// console command on are no lead, whichever way they name it. A plugin on the
// command's own path and a fault inside the plugin still are.
void TestCrashLoggerFramesBelowAConsoleCommandAreSetAside()
{
  AnalysisResult r{};
  r.console_command = { "CenterOnCell", "COC" };
  r.console_command_passers = { L"CCExtender.dll", L"LexiconSKSE.dll" };
  r.crash_logger_direct_fault_module = L"CCExtender.dll";
  r.crash_logger_direct_fault_eligible = true;
  r.crash_logger_first_actionable_probable_module = L"ccextender.dll";
  r.crash_logger_first_actionable_probable_eligible = true;
  r.crash_logger_probable_streak_module = L"LexiconSKSE.dll";
  r.crash_logger_probable_streak_eligible = true;
  auto onThePath = r;
  onThePath.crash_logger_first_actionable_probable_module = L"WorldHook.dll";
  auto noCommand = r;
  noCommand.console_command_passers.clear();

  skydiag::dump_tool::SetAsideCrashLoggerCommandFrames(&r);
  Require(!r.crash_logger_first_actionable_probable_eligible && !r.crash_logger_probable_streak_eligible,
    "the frames of the plugins that handed the command on");
  Require(r.crash_logger_direct_fault_eligible, "a fault inside one of them stays a lead");
  Require(r.diagnostics.size() == 1u && r.diagnostics[0].starts_with(L"[CrashLogger]"), "the diagnostics say so");
  skydiag::dump_tool::SetAsideCrashLoggerCommandFrames(&onThePath);
  Require(onThePath.crash_logger_first_actionable_probable_eligible, "a plugin on the command's own path");
  skydiag::dump_tool::SetAsideCrashLoggerCommandFrames(&noCommand);
  Require(noCommand.crash_logger_first_actionable_probable_eligible && noCommand.diagnostics.empty(), "no command");

  // Nor are they among the DLLs the report says to compare.
  r.crash_logger_top_modules = { L"ccextender.dll", L"LexiconSKSE.dll" };
  Require(!skydiag::dump_tool::internal::HasNearbyProbableDll(r), "no DLL to compare");
  r.crash_logger_top_modules.push_back(L"WorldHook.dll");
  Require(skydiag::dump_tool::internal::HasNearbyProbableDll(r), "a plugin on the command's own path");
}

// ADR-0027: a stack walk cut at an address in recorded hook code (11/09: a
// detour's call at +0x12, its jump back to the game at +0x27) says so and
// names the next jump recorded there, with its distance.
void TestStackCutInHookCodeIsExplained()
{
  using skydiag::dump_tool::FindHookCodeAt;
  using skydiag::dump_tool::HookPageRecordInfo;
  using skydiag::dump_tool::ParseHookPageRecordJson;
  HookPageRecordInfo record{};
  Require(ParseHookPageRecordJson(
            R"({"version":1,"scans":8,"pages":[)"
            R"({"base":"0x244C6E94000","size":4096,"last_seen_ms_ago":8594,"stubs":[)"
            R"({"offset":39,"length":14,"kind":"jmp_abs","target":"0x7FF7D14EF9E6","module":"SkyrimSE.exe","module_offset":"0x37F9E6"},)"
            R"({"offset":400,"length":14,"kind":"jmp_abs","target":"0x7FF7D1500000","module":"SkyrimSE.exe","module_offset":"0x390000"}]}]})",
            &record),
    "the record parses");
  const auto hook = FindHookCodeAt(record, 0x244C6E94012ull);
  Require(hook.found && hook.page_base == 0x244C6E94000ull, "the address is in the recorded page");
  Require(hook.has_next_stub && hook.next_stub.module_offset == 0x37F9E6u, "the jump right after it, not a later one");
  Require(hook.next_stub_distance == 39u - 0x12u, "and how far after the address it is");
  const auto atStub = FindHookCodeAt(record, 0x244C6E94000ull + 39u);
  Require(atStub.has_next_stub && atStub.next_stub_distance == 0u, "a jump at the address itself");
  const auto beyond = FindHookCodeAt(record, 0x244C6E94100ull);
  Require(beyond.found && !beyond.has_next_stub, "no jump within 64 bytes: the page only");
  Require(!FindHookCodeAt(record, 0x244C6E96000ull).found, "outside every recorded page");

  AnalysisResult r{};
  r.stackwalk_truncation = "outside_modules";
  r.stackwalk_truncation_depth = 17;
  r.stackwalk_truncation_address = 0x244C6E94012ull;
  r.stackwalk_truncation_hook_page = hook.page_base;
  r.stackwalk_truncation_hook_next_jump = L"SkyrimSE.exe+0x37f9e6 (ID 23329+0x776)";
  r.stackwalk_truncation_hook_next_jump_distance = hook.next_stub_distance;
  BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
  const auto* cut = FindEvidence(r, L"Call stack cut short");
  Require(cut && cut->details.find(L"hook code the helper recorded") != std::wstring::npos &&
            cut->details.find(
              L"the next jump recorded there, 21 bytes on, goes to SkyrimSE.exe+0x37f9e6 (ID 23329+0x776)") !=
              std::wstring::npos,
    "the cut is told as hook code, with the next jump recorded there");
  Require(
    cut->details.find(L"continues") == std::wstring::npos, "not as where the code continues: the record cannot say");

  AnalysisResult ko{};
  ko.stackwalk_truncation = r.stackwalk_truncation;
  ko.stackwalk_truncation_depth = r.stackwalk_truncation_depth;
  ko.stackwalk_truncation_address = r.stackwalk_truncation_address;
  ko.stackwalk_truncation_hook_page = r.stackwalk_truncation_hook_page;
  ko.stackwalk_truncation_hook_next_jump = r.stackwalk_truncation_hook_next_jump;
  ko.stackwalk_truncation_hook_next_jump_distance = r.stackwalk_truncation_hook_next_jump_distance;
  BuildEvidenceAndSummary(ko, i18n::Language::kKorean);
  const auto* cutKo = FindEvidence(ko, L"콜스택이 중간에 끊김");
  Require(
    cutKo && cutKo->details.find(
               L"그 주소에서 21바이트 뒤에 기록된 점프는 SkyrimSE.exe+0x37f9e6 (ID 23329+0x776)(으)로 갑니다") !=
               std::wstring::npos,
    "in Korean too");

  // A jump recorded at the address itself, and a page with no jump near it.
  AnalysisResult at{};
  at.stackwalk_truncation = r.stackwalk_truncation;
  at.stackwalk_truncation_depth = r.stackwalk_truncation_depth;
  at.stackwalk_truncation_address = r.stackwalk_truncation_address;
  at.stackwalk_truncation_hook_page = r.stackwalk_truncation_hook_page;
  at.stackwalk_truncation_hook_next_jump = r.stackwalk_truncation_hook_next_jump;
  BuildEvidenceAndSummary(at, i18n::Language::kEnglish);
  const auto* cutAt = FindEvidence(at, L"Call stack cut short");
  Require(
    cutAt && cutAt->details.find(L"the jump recorded at that address goes to SkyrimSE.exe+0x37f9e6") !=
               std::wstring::npos,
    "a jump at the address is told without a distance");

  AnalysisResult bare{};
  bare.stackwalk_truncation = r.stackwalk_truncation;
  bare.stackwalk_truncation_depth = r.stackwalk_truncation_depth;
  bare.stackwalk_truncation_address = r.stackwalk_truncation_address;
  bare.stackwalk_truncation_hook_page = r.stackwalk_truncation_hook_page;
  BuildEvidenceAndSummary(bare, i18n::Language::kEnglish);
  const auto* cutBare = FindEvidence(bare, L"Call stack cut short");
  Require(cutBare && cutBare->details.find(L"hook code the helper recorded") != std::wstring::npos &&
            cutBare->details.find(L"jump") == std::wstring::npos,
    "no jump near the address: the hook code only");
}

// The owner then has a name in the outputs: it leads during play (Medium for
// a recorded stub at the address, Low for the page's stubs), a forced close's
// line for mod authors names it, and the caller stays out.
void TestFreedHookOwnerIsNamed()
{
  const auto makeFreedHookJump = [](bool forcedClose, bool exact) {
    AnalysisResult r{};
    r.dump_path = L"SkyrimDiag_Crash_20261027_160630_435.dmp";
    r.exc_code = 0xC0000005u;
    r.fault_instruction.verdict = "bad_jump";
    r.fault_instruction.access = "execute";
    r.fault_instruction.address = 0x7FF6848B000Eull;
    r.fault_instruction.target_state = "freed";
    r.fault_instruction.call_site = L"PrismaUI.dll+0x59ce2";
    r.fault_instruction.call_instruction = "call qword ptr [rsp+0x20]";
    r.fault_instruction.freed_hook_owner = L"OwnerHooks.dll";
    r.fault_instruction.freed_hook_stub_target = exact ? L"OwnerHooks.dll+0x5678" : L"";
    r.freed_hook.detected = true;
    r.freed_hook.exact = exact;
    r.freed_hook.address = 0x7FF6848B000Eull;
    r.freed_hook.page_base = 0x7FF6848B0000ull;
    r.freed_hook.owner_module = L"OwnerHooks.dll";
    r.freed_hook.owner_offset = exact ? 0x5678u : 0u;
    r.freed_hook.page_modules = { { L"OwnerHooks.dll", 2u } };
    r.suspects = { Suspect(L"PrismaUI.dll", L"Prisma UI", i18n::ConfidenceLevel::kHigh) };
    r.suspects_from_stackwalk = true;
    if (forcedClose) {
      r.forced_close.detected = true;
      r.forced_close.kind = "alt_f4";
      r.forced_close.seconds_before_crash = 0.05;
    }
    return r;
  };
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    for (const bool exact : { true, false }) {
      auto r = makeFreedHookJump(false, exact);
      BuildEvidenceAndSummary(r, lang);
      const auto level = exact ? i18n::ConfidenceLevel::kMedium : i18n::ConfidenceLevel::kLow;
      Require(!r.actionable_candidates.empty() && r.actionable_candidates[0].module_filename == L"OwnerHooks.dll" &&
                r.actionable_candidates[0].confidence_level == level &&
                r.actionable_candidates[0].supporting_families == std::vector<std::string>{ "freed_hook_owner" },
        "the owner is the candidate");
      for (const auto& c : r.actionable_candidates) {
        Require(c.module_filename != L"PrismaUI.dll", "the caller of freed code is no candidate");
      }
      Require(r.quick_answer.suspect_file == L"OwnerHooks.dll", "the quick answer leads with the owner");
      Require(Contains(r.quick_answer.how_it_crashed, L"OwnerHooks.dll"), "how it crashed names it");
      Require(Contains(r.summary_sentence, L"OwnerHooks.dll") && !Contains(r.summary_sentence, L"Top suspect: Prisma"),
        "the summary names the owner, not the caller");
      bool evidenceNamesStub = false;
      for (const auto& e : r.evidence) {
        evidenceNamesStub = evidenceNamesStub || (exact ? Contains(e.details, L"OwnerHooks.dll+0x5678")
                                                        : Contains(e.details, en ? L"most likely OwnerHooks.dll"
                                                                                 : L"OwnerHooks.dll의 후킹일 가능성"));
      }
      Require(evidenceNamesStub, "the evidence says how the record names it");
      const auto summary = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", true);
      Require(summary["freed_hook"]["owner_module"] == "OwnerHooks.dll" && summary["freed_hook"]["exact"] == exact &&
                summary["freed_hook"]["page_base"] == "0x7FF6848B0000",
        "summary JSON freed_hook");
    }

    auto closing = makeFreedHookJump(true, true);
    BuildEvidenceAndSummary(closing, lang);
    Require(closing.quick_answer.case_id == "forced_close", "still a forced close");
    Require(!closing.recommendations.empty() &&
              closing.recommendations[0].rfind(en ? L"[Forced close] " : L"[강제 종료] ", 0) == 0 &&
              Contains(closing.recommendations[0], L"OwnerHooks.dll") &&
              !Contains(closing.recommendations[0], L"Prisma"),
      "the forced-close line names the owner for mod authors, not the caller");
  }
}

// "No WCT cycle: possible busy wait" stayed after the main thread's wait was
// traced to a game thread stuck in a plugin.
void TestBusyWaitLineNeedsAnUnexplainedWait()
{
  const std::string wctJson =
    R"({"threads":[{"tid":1,"isCycle":false}],"capture":{"kind":"hang","secondsSinceHeartbeat":20.0,"thresholdSec":10}})";
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    const std::wstring_view busyWait = en ? L"busy wait" : L"바쁜 대기";

    auto blocked = MakeBlockedFreeze(L"CrashTester.dll", "waiting_in_plugin");
    blocked.has_wct = true;
    blocked.wct_json_utf8 = wctJson;
    BuildEvidenceAndSummary(blocked, lang);
    Require(!AnyContains(blocked.recommendations, busyWait), "no busy wait when the blocked plugin is known");

    auto unexplained = MakeBlockedFreeze(L"CrashTester.dll", "waiting_in_plugin");
    unexplained.main_thread_wait = {};
    unexplained.has_wct = true;
    unexplained.wct_json_utf8 = wctJson;
    BuildEvidenceAndSummary(unexplained, lang);
    Require(AnyContains(unexplained.recommendations, busyWait), "an unexplained freeze keeps it (control)");
  }
}

// A fault inside Crash Logger is its memory probe while it reported another
// crash; the summary said "known hook framework" while the advice explained it.
void TestCrashLoggerSelfFaultSummary()
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    AnalysisResult r{};
    r.dump_path = L"SkyrimDiag_Crash_20261005_122858_100.dmp";
    r.exc_code = 0xC0000005u;
    r.fault_module_filename = L"CrashLogger.dll";
    BuildEvidenceAndSummary(r, lang);
    Require(Contains(r.summary_sentence, en ? L"secondary fault" : L"2차 예외"), "the summary explains the secondary fault");
    Require(!Contains(r.summary_sentence, en ? L"known hook framework" : L"알려진 훅 프레임워크"),
      "Crash Logger is not called a hook framework victim location");
  }
}

// A preserved dump the helper released because the game kept running after
// the exception: the report must not claim the process exited with code 0.
void TestLateRecoveredCleanExitWording()
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    AnalysisResult r{};
    r.dump_path = L"SkyrimDiag_Crash_20261015_120000_001.dmp";
    r.exc_code = 0xC0000005u;
    r.is_filtered_clean_exit = true;
    r.clean_exit_dump_state = "preserved";
    r.clean_exit_filter_context = "late_recovery";
    BuildEvidenceAndSummary(r, lang);
    Require(Contains(r.summary_sentence, en ? L"kept running" : L"계속 실행"), "the summary says the game kept running");
    Require(!Contains(r.summary_sentence, en ? L"code 0" : L"종료 코드 0"), "no exit-code claim for a running game");
    Require(!r.recommendations.empty() && Contains(r.recommendations[0], en ? L"kept running" : L"계속 실행"),
      "the advice says the same");

    // ADR-0032: released with the plugin's "not handled" report still set.
    // Named as the logger: "the plugin" means a suspect mod everywhere else.
    const wchar_t* const leftSet =
      en ? L"Tullius CTD Logger had recorded this exception as one the game did not handle"
         : L"Tullius CTD Logger는 이 예외를 게임이 처리하지 못한 것으로 기록했고";
    Require(!Contains(r.summary_sentence, leftSet), "no word of the plugin's report without one");
    r.clean_exit_unhandled_signal_left_set = true;
    BuildEvidenceAndSummary(r, lang);
    Require(Contains(r.summary_sentence, leftSet), "the summary says the report was never taken back");
    Require(
      Contains(r.summary_sentence, en ? L"(Confidence: Medium)" : L"(신뢰도: 중간)"),
      "the confidence still closes the summary");
    Require(!Contains(r.summary_sentence, en ? L"The plugin" : L"플러그인"), "the logger is not called a plugin");
    // The quick answer and the advice say the same as the summary.
    Require(
      Contains(r.quick_answer.action, en ? L"later in the same session" : L"같은 세션에서 나중에"),
      "the quick answer asks about a later close, not one right after");
    Require(
      !r.recommendations.empty() &&
        Contains(r.recommendations[0], en ? L"treat this dump as that crash" : L"이 덤프를 그 크래시로"),
      "the advice does not rule the dump out");

    // A zero exit after the late recovery was held back for that record.
    r.clean_exit_filter_context = "process_exit";
    BuildEvidenceAndSummary(r, lang);
    Require(Contains(r.summary_sentence, en ? L"code 0" : L"종료 코드 0"), "it still ended with code 0");
    Require(Contains(r.summary_sentence, leftSet), "the summary of a zero exit names the record too");
    Require(
      Contains(r.summary_sentence, en ? L"(Confidence: Medium)" : L"(신뢰도: 중간)") &&
        !Contains(r.summary_sentence, en ? L"(Confidence: High)" : L"(신뢰도: 높음)"),
      "a zero exit with that record is not High");
    r.clean_exit_unhandled_signal_left_set = false;

    r.clean_exit_filter_context = "late_recovery";
    BuildEvidenceAndSummary(r, lang);
    Require(
      Contains(r.quick_answer.action, en ? L"closed right after" : L"그 직후 게임이 꺼진"),
      "a plain late recovery keeps its quick answer");

    r.clean_exit_filter_context = "process_exit";
    BuildEvidenceAndSummary(r, lang);
    Require(Contains(r.summary_sentence, en ? L"code 0" : L"종료 코드 0"), "a zero exit keeps its wording");
    Require(
      Contains(r.summary_sentence, en ? L"(Confidence: High)" : L"(신뢰도: 높음)"),
      "a plain zero exit stays High");
  }
}

int main()
{
  try {
    TestTruncatedCallStackIsExplained();
    TestBlockedGameThreadLeadsTheFreezeReport();
    TestBlockedLeadKeepsItsWeightWithoutMainThreadWalk();
    TestBlockedPluginSplitsTheHangBucket();
    TestCrashLoggerThreadDumpDeadlockRespectsLogPairing();
    TestConfirmedCppExceptionIsARealCrash();
    TestSkseRuntimeIsThePathNotASuspect();
    TestCrashStackIsShownFromTheTop();
    TestScriptEnginePathDoesNotSplitTheCrashBucket();
    TestCallstackEvidenceTitleSaysWhereItStarts();
    TestCrashLoggerFramesBelowAConsoleCommandAreSetAside();
  TestStackCutInHookCodeIsExplained();
    TestHookStubRaceNamesTheHookOwner();
    TestLocationRefIsNotTheCulprit();
    TestAmbiguousLogNamesNoCulprit();
    TestFaultModuleUnknownOnlyWhereItIsMissing();
    TestCallerOfFreedCodeIsNoSuspect();
    TestFreedHookIsResolvedFromTheRecord();
    TestFreedHookOwnerIsNamed();
    TestBusyWaitLineNeedsAnUnexplainedWait();
    TestCrashLoggerSelfFaultSummary();
    TestLateRecoveredCleanExitWording();
    std::puts("crash test findings tests passed");
    return 0;
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "%s\n", ex.what());
    return 1;
  }
}
