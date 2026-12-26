// ADR-0054: real hang captures of a game in which two threads wait for each
// other's lock, read by the production analyzer. This program is SkyrimAE.exe;
// copies of the stand-in DLL are the mods on its threads.

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "Analyzer.h"
#include "HangCaptureInternal.h"
#include "HelperLog.h"
#include "HelperRuntimeTestUtils.h"
#include "RetentionWorker.h"
#include "Utf.h"
#include "deadlock_mod.h"

using skydiag::helper::HangDecision;
using skydiag::helper::internal::ClearLog;
using skydiag::helper::internal::ExecuteConfirmedHangCapture;
using skydiag::helper::internal::HangCaptureState;
using skydiag::helper::internal::ShutdownRetentionWorker;
using skydiag::tests::deadlock::HoldOneWaitForOther;
using skydiag::tests::deadlock::LockPlan;
using skydiag::tests::deadlock::RunPlan;
using skydiag::tests::runtime::CloseAttachedProcess;
using skydiag::tests::runtime::FindSingleFileWithExt;
using skydiag::tests::runtime::MakeSelfAttachedProcess;
using skydiag::tests::runtime::MakeSharedLayout;
using skydiag::tests::runtime::MakeTempDir;
using skydiag::tests::runtime::MakeTestConfig;
using skydiag::tests::runtime::Require;

namespace {

RunPlan LoadMod(const std::filesystem::path& standIn, const std::filesystem::path& copy)
{
  std::filesystem::copy_file(standIn, copy);
  const HMODULE module = LoadLibraryW(copy.c_str());
  Require(module != nullptr, "The stand-in DLL must load");
  const auto run = reinterpret_cast<RunPlan>(GetProcAddress(module, "SkydiagFakeModRun"));
  Require(run != nullptr, "The stand-in DLL must export its function");
  return run;
}

void CALLBACK EndWait(ULONG_PTR) {}

// What the main thread does while two threads are deadlocked.
enum class MainThread { kElsewhere, kWaitsBehind, kWaitsForOther, kInDeadlock, kInDeadlockInGameCode };

// main, first and second are whose code each thread runs: a mod's, or the
// game's own. The main thread takes the place of `first` when it is in the
// deadlock itself.
struct Extra
{
  int idle = 0;             // how many more threads sleep in the main thread's code
  RunPlan other = nullptr;  // holds the lock the main thread waits for (kWaitsForOther)
  RunPlan hook = nullptr;   // hooks that second's code waits through, three calls deep
};

skydiag::dump_tool::AnalysisResult AnalyzeDeadlock(
  MainThread mainThread, RunPlan main, RunPlan first, RunPlan second, const Extra& extra = {})
{
  const auto outBase = MakeTempDir(L"skydiag_deadlock_hang_e2e");
  ClearLog(outBase);

  std::array<HANDLE, 3> locks{};
  for (auto& lock : locks) {
    lock = CreateMutexW(nullptr, FALSE, nullptr);
    Require(lock != nullptr, "The test's locks must be created");
  }
  const HANDLE ready = CreateSemaphoreW(nullptr, 0, 16, nullptr);
  const HANDLE go = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  Require(ready && go, "The test's signals must be created");
  const bool inDeadlock = mainThread == MainThread::kInDeadlock || mainThread == MainThread::kInDeadlockInGameCode;
  const LockPlan firstPlan{ locks[0], locks[1], ready, go,
    mainThread == MainThread::kInDeadlockInGameCode ? HoldOneWaitForOther : nullptr };
  std::array<LockPlan, 4> secondPlans{ LockPlan{ locks[1], locks[0], ready, go } };
  for (std::size_t i = 1; i < secondPlans.size(); ++i) {
    secondPlans[i].callback = extra.hook;
    secondPlans[i].inner = &secondPlans[i - 1];
  }
  const LockPlan& secondPlan = extra.hook ? secondPlans.back() : secondPlans.front();
  const LockPlan otherPlan{ locks[2], nullptr, ready, go };
  const HANDLE mainWants = mainThread == MainThread::kWaitsBehind ? locks[0]
    : mainThread == MainThread::kWaitsForOther ? locks[2] : nullptr;
  const LockPlan mainPlan = inDeadlock ? firstPlan : LockPlan{ nullptr, mainWants, ready, go };
  const LockPlan idlePlan{ nullptr, nullptr, ready, go };

  std::vector<std::thread> threads;
  threads.emplace_back([&] { main(&mainPlan); });
  threads.emplace_back([&] { second(&secondPlan); });
  if (!inDeadlock) {
    threads.emplace_back([&] { first(&firstPlan); });
  }
  if (extra.other) {
    threads.emplace_back([&] { extra.other(&otherPlan); });
  }
  for (int i = 0; i < extra.idle; ++i) {
    threads.emplace_back([&] { main(&idlePlan); });
  }
  bool holding = true;
  for (std::size_t i = 0; i < threads.size(); ++i) {
    holding = holding && WaitForSingleObject(ready, 10000) == WAIT_OBJECT_0;
  }
  SetEvent(go);
  Sleep(200);  // until they wait for the other lock

  auto shared = MakeSharedLayout();
  shared->header.last_heartbeat_qpc = 1;
  auto& sessionStart = shared->events[0];
  sessionStart.tid = GetThreadId(threads[0].native_handle());
  sessionStart.qpc = 2;
  sessionStart.type = static_cast<std::uint16_t>(skydiag::EventType::kSessionStart);
  sessionStart.seq = 0;  // ring index 0 committed (index * 2)
  shared->header.write_index = 1;

  auto proc = MakeSelfAttachedProcess(shared.get());
  HangDecision decision{};
  decision.isHang = true;
  decision.secondsSinceHeartbeat = 30.0;
  decision.thresholdSec = 10;
  std::wstring pendingViewer;
  HangCaptureState capture{};
  if (holding) {
    ExecuteConfirmedHangCapture(MakeTestConfig(), proc, outBase, decision, 0u, &pendingViewer, &capture);
  }
  for (auto& thread : threads) {
    QueueUserAPC(EndWait, thread.native_handle(), 0);
  }
  for (auto& thread : threads) {
    thread.join();
  }
  for (const HANDLE handle : { locks[0], locks[1], locks[2], ready, go }) {
    CloseHandle(handle);
  }
  ShutdownRetentionWorker();
  CloseAttachedProcess(&proc);
  Require(holding, "Every thread must take its lock");

  const auto dumpPath = FindSingleFileWithExt(outBase, L".dmp");
  Require(std::filesystem::exists(dumpPath), "Hang capture must write a dump");
  skydiag::dump_tool::AnalyzeOptions opt{};
  opt.language = skydiag::dump_tool::i18n::Language::kEnglish;
  opt.output_dir = outBase.wstring();
  skydiag::dump_tool::AnalysisResult result{};
  std::wstring err;
  Require(
    skydiag::dump_tool::AnalyzeDump(dumpPath.wstring(), outBase.wstring(), opt, result, &err),
    "AnalyzeDump failed on the deadlock hang dump");
  std::filesystem::remove_all(outBase);
  Require(result.freeze_analysis.state_id == "deadlock_likely",
    "The capture must show the deadlock, not " + result.freeze_analysis.state_id);
  using Place = skydiag::dump_tool::WaitCycleInfo::MainThread;
  Require(result.wait_cycle.main_thread == (inDeadlock ? Place::kInCycle
      : mainThread == MainThread::kWaitsBehind ? Place::kBehindCycle : Place::kNotLinked),
    "The analysis must tell where the main thread stood to the deadlock");
  return result;
}

int g_failures = 0;

// `named` empty: the answer names no mod, and the suspects say why the main
// thread's are none. Otherwise it is the mod of a deadlocked thread.
// `notNamed` is no mod to check: the summary may only say that it was on the
// call path.
void Check(const char* what, const skydiag::dump_tool::AnalysisResult& result, const std::wstring& named,
  const std::wstring& notNamed)
{
  const auto& answer = result.quick_answer;
  const auto& cycle = result.wait_cycle.cycles.front();
  const auto has = [](const std::wstring& text, const std::wstring& part) { return text.find(part) != std::wstring::npos; };
  const bool inDeadlock = result.wait_cycle.main_thread == skydiag::dump_tool::WaitCycleInfo::MainThread::kInCycle;
  const std::wstring why = inDeadlock ? L"main thread was waiting in" : L"the main thread was not one of them";
  const auto advice = std::ranges::find_if(
    result.recommendations, [](const auto& text) { return text.starts_with(L"[Deadlock] "); });
  const bool right = answer.suspect_file == named && advice != result.recommendations.end() &&
    (named.empty()
      ? answer.case_id == "deadlock" && std::ranges::all_of(result.suspects, [&](const auto& suspect) {
          return suspect.confidence_level == skydiag::dump_tool::i18n::ConfidenceLevel::kLow && has(suspect.reason, why);
        })
      : answer.likelihood != "high" && !answer.why_not_certain.empty() &&
          has(result.summary_sentence, named) && has(*advice, named) &&
          std::ranges::any_of(cycle, [&](const auto& thread) { return thread.module_filename == named; }) &&
          std::ranges::all_of(cycle, [&](const auto& thread) {  // another mod of the deadlock is named with it
            return thread.module_filename.empty() || thread.call_path_only || thread.module_filename == named ||
              has(answer.why_not_certain, thread.module_filename);
          })) &&
    (notNamed.empty() ||
      (std::ranges::none_of(result.recommendations, [&](const auto& text) { return has(text, notNamed); }) &&
        !has(answer.why_not_certain, notNamed) &&
        (!has(result.summary_sentence, notNamed) || has(result.summary_sentence, L"only on the call path: " + notNamed))));
  if (!right) {
    ++g_failures;
    std::fprintf(stderr, "%s: case %s names \"%s\"\n", what, answer.case_id.c_str(),
      skydiag::dump_tool::WideToUtf8(answer.suspect_file).c_str());
    for (const auto& text : { answer.headline, answer.why_not_certain, result.summary_sentence,
           advice != result.recommendations.end() ? *advice : std::wstring{} }) {
      std::fprintf(stderr, "  %s\n", skydiag::dump_tool::WideToUtf8(text).c_str());
    }
    for (const auto& text : result.recommendations) {
      if (!notNamed.empty() && has(text, notNamed)) {
        std::fprintf(stderr, "  advice: %s\n", skydiag::dump_tool::WideToUtf8(text).c_str());
      }
    }
  }
}

void TestTheDeadlockedThreadsLead(const std::filesystem::path& standIn)
{
  const auto modules = MakeTempDir(L"skydiag_deadlock_hang_modules");
  const std::wstring onMain = L"OnMainThread.dll";
  const std::wstring inLock = L"InDeadlock.dll";
  const RunPlan mainMod = LoadMod(standIn, modules / onMain);
  const RunPlan lockMod = LoadMod(standIn, modules / inLock);
  const std::wstring hooks = L"usvfs_x64.dll";
  const std::wstring onOther = L"OnLockOwner.dll";
  const RunPlan hook = LoadMod(standIn, modules / hooks);
  const RunPlan otherMod = LoadMod(standIn, modules / onOther);
  const RunPlan game = HoldOneWaitForOther;

  Check("the main thread is elsewhere",
    AnalyzeDeadlock(MainThread::kElsewhere, mainMod, game, lockMod), inLock, onMain);
  Check("the main thread waits behind the deadlock",
    AnalyzeDeadlock(MainThread::kWaitsBehind, mainMod, lockMod, game), inLock, onMain);
  Check("no mod is in the deadlock",
    AnalyzeDeadlock(MainThread::kElsewhere, mainMod, game, game), L"", onMain);
  // Four threads in the same mod make it a suspect of other freezes (ADR-0005).
  Check("no mod is in the deadlock, and many threads sleep in the main thread's mod",
    AnalyzeDeadlock(MainThread::kElsewhere, mainMod, game, game, { .idle = 4 }), L"", onMain);
  // That mod holds up the main thread, but it is not one of the deadlocked.
  Check("the main thread waits for a mod outside the deadlock",
    AnalyzeDeadlock(MainThread::kWaitsForOther, game, game, game, { .other = otherMod }), L"", onOther);
  // Every thread runs through MO2's hooks, so they say nothing about this one.
  Check("only MO2's hooks are in the deadlock",
    AnalyzeDeadlock(MainThread::kElsewhere, mainMod, hook, hook), L"", onMain);
  Check("a mod waits deep in MO2's hooks",
    AnalyzeDeadlock(MainThread::kElsewhere, game, game, lockMod, { .hook = hook }), inLock, hooks);
  Check("the main thread is in the deadlock with only MO2's hooks",
    AnalyzeDeadlock(MainThread::kInDeadlock, hook, nullptr, lockMod), inLock, hooks);
  // The freeze is the main thread's, so it leads when it is in the deadlock.
  Check("the main thread is in the deadlock",
    AnalyzeDeadlock(MainThread::kInDeadlock, mainMod, nullptr, lockMod), onMain, L"");
  // There the mod only called the game code that waits (ADR-0009).
  Check("the main thread is in the deadlock, waiting in the game's code",
    AnalyzeDeadlock(MainThread::kInDeadlockInGameCode, mainMod, nullptr, lockMod), inLock, onMain);
  Check("the main thread is in the deadlock, waiting in the game's code, and no other mod is",
    AnalyzeDeadlock(MainThread::kInDeadlockInGameCode, mainMod, nullptr, game), L"", onMain);
}

}  // namespace

int wmain(int argc, wchar_t** argv)
{
  try {
    Require(argc == 2, "Usage: SkyrimAE.exe <stand-in DLL>");
    TestTheDeadlockedThreadsLead(argv[1]);
    return g_failures == 0 ? 0 : 1;
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "%s\n", ex.what());
    return 1;
  }
}
