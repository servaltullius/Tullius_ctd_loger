#include <Windows.h>

#include <algorithm>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <string>
#include <thread>

#include "Analyzer.h"
#include "HangCaptureInternal.h"
#include "HelperLog.h"
#include "HelperRuntimeTestUtils.h"
#include "RetentionWorker.h"

using skydiag::helper::HangDecision;
using skydiag::helper::internal::ClearLog;
using skydiag::helper::internal::ExecuteConfirmedHangCapture;
using skydiag::helper::internal::HangCaptureState;
using skydiag::helper::internal::ShutdownRetentionWorker;
using skydiag::tests::runtime::CloseAttachedProcess;
using skydiag::tests::runtime::FindSingleFileWithExt;
using skydiag::tests::runtime::MakeSelfAttachedProcess;
using skydiag::tests::runtime::MakeSharedLayout;
using skydiag::tests::runtime::MakeTempDir;
using skydiag::tests::runtime::MakeTestConfig;
using skydiag::tests::runtime::Require;

namespace {

using DriverRun = void (*)(int frames, volatile LONG* state);
using PluginDraw = void (*)(DriverRun driver, int frames, volatile LONG* state);

HMODULE LoadCopy(const std::filesystem::path& source, const std::filesystem::path& copy)
{
  std::filesystem::copy_file(source, copy);
  const HMODULE module = LoadLibraryW(copy.c_str());
  Require(module != nullptr, "The stand-in DLL must load");
  return module;
}

// Captures a real hang dump while the game main thread runs code under
// driverFrames frames of the graphics driver that BusyMod.dll called, then runs
// the production analyzer on it (ADR-0009).
skydiag::dump_tool::AnalysisResult AnalyzeDriverHang(DriverRun driver, PluginDraw draw, int driverFrames)
{
  const auto outBase = MakeTempDir(L"skydiag_graphics_driver_hang_e2e");
  ClearLog(outBase);

  volatile LONG state = 0;
  std::thread mainThread([&]() { draw(driver, driverFrames, &state); });
  const DWORD mainTid = GetThreadId(mainThread.native_handle());
  for (int attempt = 0; attempt < 500 && state != 1; ++attempt) {
    Sleep(10);
  }
  const bool running = state == 1;

  auto shared = MakeSharedLayout();
  shared->header.last_heartbeat_qpc = 1;
  auto& sessionStart = shared->events[0];
  sessionStart.tid = mainTid;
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
  if (running) {
    ExecuteConfirmedHangCapture(MakeTestConfig(), proc, outBase, decision, 0u, &pendingViewer, &capture);
  }
  InterlockedExchange(&state, 2);
  mainThread.join();
  ShutdownRetentionWorker();
  CloseAttachedProcess(&proc);
  Require(running, "The thread must reach the stand-in driver");

  const auto dumpPath = FindSingleFileWithExt(outBase, L".dmp");
  Require(std::filesystem::exists(dumpPath), "Hang capture must write a dump");
  skydiag::dump_tool::AnalyzeOptions opt{};
  opt.language = skydiag::dump_tool::i18n::Language::kEnglish;
  opt.output_dir = outBase.wstring();
  skydiag::dump_tool::AnalysisResult result{};
  std::wstring err;
  Require(
    skydiag::dump_tool::AnalyzeDump(dumpPath.wstring(), outBase.wstring(), opt, result, &err),
    "AnalyzeDump failed on the graphics driver hang dump");
  std::filesystem::remove_all(outBase);
  return result;
}

void RequireWait(const skydiag::dump_tool::AnalysisResult& result, int driverFrames, const std::string& kind, bool namesDriver)
{
  const auto& wait = result.main_thread_wait;
  const std::string seen = std::to_string(driverFrames) + " driver frames: kind " + wait.kind + ", quick answer " +
                           result.quick_answer.case_id;
  Require(wait.kind == kind, seen);
  Require(_wcsicmp(wait.waiting_module.c_str(), L"nvwgf2umx.dll") == 0, seen);
  Require((result.quick_answer.case_id == "gpu_driver") == namesDriver, seen);
}

void TestDriverHang(const std::filesystem::path& standIn)
{
  const auto modules = MakeTempDir(L"skydiag_graphics_driver_hang_modules");
  const HMODULE driverModule = LoadCopy(standIn, modules / L"nvwgf2umx.dll");
  const HMODULE pluginModule = LoadCopy(standIn, modules / L"BusyMod.dll");
  const auto driver = reinterpret_cast<DriverRun>(GetProcAddress(driverModule, "SkydiagFakeDriverRun"));
  const auto draw = reinterpret_cast<PluginDraw>(GetProcAddress(pluginModule, "SkydiagFakePluginDraw"));
  Require(driver && draw, "The stand-in DLL must export its functions");

  // The plugin made the call, however deep the driver's own frames go.
  for (const int frames : { 39, 40, 50 }) {
    const auto result = AnalyzeDriverHang(driver, draw, frames);
    RequireWait(result, frames, "running", false);
    const auto& path = result.main_thread_wait.path_modules;
    Require(!path.empty() && path.front() == L"BusyMod.dll", "The plugin that made the call must be on the path");
  }
  // The walk ends inside the driver: nobody is known to have made the call.
  RequireWait(AnalyzeDriverHang(driver, draw, 80), 80, "graphics_driver_running", true);

  FreeLibrary(pluginModule);
  FreeLibrary(driverModule);
  std::filesystem::remove_all(modules);
}

}  // namespace

int wmain(int argc, wchar_t** argv)
{
  try {
    Require(argc == 2, "Usage: skydiag_graphics_driver_hang_e2e_tests <stand-in DLL>");
    TestDriverHang(argv[1]);
    return 0;
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "%s\n", ex.what());
    return 1;
  }
}
