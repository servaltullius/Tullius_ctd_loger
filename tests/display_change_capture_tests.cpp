#include <Windows.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

#include "Analyzer.h"
#include "DisplayChangeWatcher.h"
#include "HangCaptureInternal.h"
#include "HelperRuntimeTestUtils.h"
#include "ManualCapture.h"
#include "RetentionWorker.h"
#include "SkyrimDiagHelper/LoadStats.h"

namespace {

using namespace std::chrono_literals;
using namespace skydiag::helper::internal;
using namespace skydiag::tests::runtime;
using nlohmann::json;

struct SamplerGate
{
  std::promise<void> entered;
  std::promise<void> release;
  std::shared_future<void> resume = release.get_future();
};

std::uint64_t QpcNow()
{
  LARGE_INTEGER now{};
  QueryPerformanceCounter(&now);
  return static_cast<std::uint64_t>(now.QuadPart);
}

void CheckCapture(
  const std::filesystem::path& path, std::string_view kind, const json& absolute, double heartbeatSec)
{
  const auto doc = json::parse(ReadAllTextUtf8(path));
  const auto& capture = doc.at("capture");
  Require(capture.at("kind").get<std::string>() == kind, "wrong WCT capture kind");
  Require(capture.contains("displayChanges"), "the capture must contain the display history");
  const auto& record = capture.at("displayChanges");
  const auto& change = record.at("changes").at(0);
  const auto& source = absolute.at("changes").at(0);
  const auto checkTime = [heartbeatSec](const json& actual, const json& absoluteTime) {
    Require(std::abs(actual.get<double>() - absoluteTime.get<double>() + heartbeatSec) < 0.001,
      "each sample time is relative to the decision's last heartbeat");
  };
  checkTime(record.at("sampledSinceSec"), absolute.at("sampledSinceSec"));
  checkTime(record.at("lastSampleSec"), absolute.at("lastSampleSec"));
  checkTime(change.at("afterSec"), source.at("afterSec"));
  checkTime(change.at("bySec"), source.at("bySec"));
  Require(record.at("total") == 1 && record.at("changes").size() == 1 &&
          change.at("before").at(0) == json{ { "width", 3840 }, { "height", 2160 }, { "hz", 120 }, { "primary", true } } &&
          change.at("after").at(0) == json{ { "width", 2560 }, { "height", 1440 }, { "hz", 60 }, { "primary", true } },
    "the WCT records both modes with only four fields per display");
}

void TestBlockedSamplerAndFreezeCaptures()
{
  auto gate = std::make_shared<SamplerGate>();
  auto entered = gate->entered.get_future();
  const auto sampleStart = QpcNow();
  auto& watcher = DisplayChanges();
  watcher.Start([gate, calls = 0]() mutable -> DisplayModes {
    switch (++calls) {
      case 1: return { { 3840, 2160, 120, true } };
      case 2: return { { 2560, 1440, 60, true } };
      default:
        gate->entered.set_value();
        Require(gate->resume.wait_for(45s) == std::future_status::ready, "capture or stop waited for the display sampler");
        return { { 1920, 1080, 60, true } };
    }
  }, 5ms);
  Require(entered.wait_for(5s) == std::future_status::ready, "display sampler did not reach the blocked call");
  const auto readStart = std::chrono::steady_clock::now();
  const auto absolute = watcher.TryCaptureJson(0.0);
  Require(std::chrono::steady_clock::now() - readStart < 1s && !absolute.is_null() && absolute.at("total") == 1,
    "history is available while the sampler is blocked");

  const auto outBase = MakeTempDir(L"dch");
  auto shared = MakeSharedLayout();
  LARGE_INTEGER frequency{};
  QueryPerformanceFrequency(&frequency);
  shared->header.qpc_freq = static_cast<std::uint64_t>(frequency.QuadPart);
  const auto heartbeat = sampleStart - 15 * shared->header.qpc_freq;
  shared->header.last_heartbeat_qpc = heartbeat;
  const ParkedGame parkedGame;
  auto proc = parkedGame.Attach(shared.get());
  const auto cfg = MakeTestConfig();
  auto decision = skydiag::helper::EvaluateHang(QpcNow(), heartbeat, shared->header.qpc_freq, 0, 10, 10);
  Require(decision.isHang, "the capture has an expired heartbeat");
  ExecuteConfirmedHangCapture(cfg, proc, outBase, decision, 0, nullptr, nullptr);

  const auto hangWct = FindSingleFileByPrefix(outBase, L"SkyrimDiag_WCT_", L".json");
  const auto hangDump = FindSingleFileByPrefix(outBase, L"SkyrimDiag_Hang_", L".dmp");
  Require(std::filesystem::exists(hangDump), "the hang dump completes while display sampling is blocked");
  CheckCapture(hangWct, "hang", absolute, static_cast<double>(heartbeat) / frequency.QuadPart);

  const auto manualHeartbeat = QpcNow();
  shared->header.last_heartbeat_qpc = manualHeartbeat;
  const skydiag::helper::LoadStats loadStats;
  DoManualCapture(cfg, proc, outBase, loadStats, 600u, L"display watcher test");
  const auto manualWct = FindSingleFileByPrefix(outBase, L"SkyrimDiag_WCT_Manual_", L".json");
  const auto manualDump = FindSingleFileByPrefix(outBase, L"SkyrimDiag_Manual_", L".dmp");
  Require(std::filesystem::exists(manualDump), "the manual dump completes while display sampling is blocked");
  CheckCapture(manualWct, "manual", absolute, static_cast<double>(manualHeartbeat) / frequency.QuadPart);

  const auto stopStart = std::chrono::steady_clock::now();
  watcher.Stop();
  Require(std::chrono::steady_clock::now() - stopStart < 1s && watcher.TryCaptureJson(0.0).is_null(),
    "stopping does not wait for the sampler");
  const std::weak_ptr<SamplerGate> workerOwnsGate = gate;
  gate->release.set_value();
  gate.reset();
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!workerOwnsGate.expired() && std::chrono::steady_clock::now() < deadline) {
    Sleep(1);
  }
  Require(workerOwnsGate.expired(), "the detached sampler can return and release its state");

  skydiag::dump_tool::AnalyzeOptions options;
  options.use_crash_logger = false;
  skydiag::dump_tool::AnalysisResult result;
  std::wstring error;
  for (const auto& [dump, wct] : { std::pair{ hangDump, hangWct }, std::pair{ manualDump, manualWct } }) {
    Require(skydiag::dump_tool::AnalyzeDump(dump.wstring(), outBase.wstring(), options, result, &error),
      "the captures can be analyzed");
    Require(result.wct_json_utf8 == ReadAllTextUtf8(wct) && result.display_changes && result.display_changes->total == 1,
      "the analyzer reads the same history from the dump stream");
  }

  ShutdownRetentionWorker();
  CloseAttachedProcess(&proc);
  std::filesystem::remove_all(outBase);
}

void TestNoSuccessfulSample()
{
  auto gate = std::make_shared<SamplerGate>();
  auto entered = gate->entered.get_future();
  DisplayChanges().Start([gate, first = true]() mutable -> DisplayModes {
    if (first) {
      first = false;
      return {};
    }
    gate->entered.set_value();
    Require(gate->resume.wait_for(30s) == std::future_status::ready, "capture waited for the empty sampler");
    return {};
  }, 5ms);
  Require(entered.wait_for(5s) == std::future_status::ready, "the unsuccessful sample was observed");

  const auto outBase = MakeTempDir(L"dc0");
  auto shared = MakeSharedLayout();
  LARGE_INTEGER frequency{};
  QueryPerformanceFrequency(&frequency);
  shared->header.qpc_freq = frequency.QuadPart;
  shared->header.last_heartbeat_qpc = QpcNow();
  const ParkedGame parkedGame;
  auto proc = parkedGame.Attach(shared.get());
  DoManualCapture(MakeTestConfig(), proc, outBase, {}, 600u, L"no display sample test");
  const auto wct = FindSingleFileByPrefix(outBase, L"SkyrimDiag_WCT_Manual_", L".json");
  Require(!json::parse(ReadAllTextUtf8(wct)).at("capture").contains("displayChanges"),
    "no successful sample means no displayChanges key");

  DisplayChanges().Stop();
  gate->release.set_value();
  ShutdownRetentionWorker();
  CloseAttachedProcess(&proc);
  std::filesystem::remove_all(outBase);
}

void TestReadDesktop()
{
  const auto modes = ReadDesktopDisplayModes();
  for (const auto& mode : modes) {
    // The rate can be 0 or 1 (unknown), as on a build machine's virtual display.
    Require(mode.width > 0 && mode.height > 0, "a display that is read has a size");
  }
  std::printf("Desktop displays read: %zu\n", modes.size());
}

}  // namespace

int wmain(int argc, wchar_t** argv)
{
  if (const auto result = TryRunParkedGame(argc, argv)) {
    return *result;
  }
  SKYDIAG_RUN_TEST(TestBlockedSamplerAndFreezeCaptures);
  SKYDIAG_RUN_TEST(TestNoSuccessfulSample);
  SKYDIAG_RUN_TEST(TestReadDesktop);
}
