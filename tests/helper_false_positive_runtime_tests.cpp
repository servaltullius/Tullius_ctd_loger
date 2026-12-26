#include <Windows.h>

#include <DbgHelp.h>
#include <wct.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "CaptureCommon.h"
#include "CrashCapture.h"
#include "DumpToolLaunch.h"
#include "HelperLog.h"
#include "HelperCommon.h"
#include "HelperMainInternal.h"
#include "HelperRunLog.h"
#include "HelperRuntimeTestUtils.h"
#include "EtwCapture.h"
#include "IncidentManifest.h"
#include "PendingCrashAnalysisInternal.h"
#include "ProcessUtil.h"
#include "RetentionWorker.h"
#include "SkyrimDiagHandle.h"
#include "SkyrimDiagLongPath.h"
#include "SkyrimDiagProtocol.h"
#include "WerExitEvent.h"

using skydiag::helper::HelperConfig;
using skydiag::helper::internal::ClearLog;
using skydiag::helper::internal::CleanupCrashArtifactsAfterZeroExit;
using skydiag::helper::internal::CleanExitDumpState;
using skydiag::helper::internal::CrashCaptureState;
using skydiag::helper::internal::HandleCrashEventTick;
using skydiag::helper::internal::HandleProcessExitTick;
using skydiag::helper::internal::LaunchDeferredViewersAfterExit;
using skydiag::helper::internal::MaybeStopPendingCrashEtwCapture;
using skydiag::helper::internal::NoteCrashLoggerThreadDumpHotkeyPressed;
using skydiag::helper::internal::PendingCrashEtwCapture;
using skydiag::helper::internal::QuoteArg;
using skydiag::helper::internal::ShutdownRetentionWorker;
using skydiag::helper::internal::StopEtwCaptureToPath;
using skydiag::helper::internal::CrashSummaryInfo;
using skydiag::helper::internal::TryLoadCrashSummaryInfo;
using skydiag::helper::internal::TryWriteCleanExitEvidenceRecord;
using skydiag::helper::internal::TryUpdateIncidentManifestEtw;
using skydiag::helper::internal::UpdateCrashBucketStats;
using skydiag::helper::internal::WerFallbackReason;
using skydiag::helper::internal::WriteTextFileUtf8;
using skydiag::helper::internal::WriteWerFallbackHint;
using skydiag::tests::runtime::AssertContains;
using skydiag::tests::runtime::ChildProcess;
using skydiag::tests::runtime::CurrentExecutablePath;
using skydiag::tests::runtime::FileExists;
using skydiag::tests::runtime::FindSingleFileByPrefix;
using skydiag::tests::runtime::LaunchSleepingChildProcess;
using skydiag::tests::runtime::MakeAttachedProcessForChild;
using skydiag::tests::runtime::MakeSharedLayout;
using skydiag::tests::runtime::MakeTempDir;
using skydiag::tests::runtime::MakeTestConfig;
using skydiag::tests::runtime::ParkedGame;
using skydiag::tests::runtime::ReadAllTextUtf8;
using skydiag::tests::runtime::RecordAltF4;
using skydiag::tests::runtime::RemoteParkedThread;
using skydiag::tests::runtime::Require;
using skydiag::tests::runtime::TerminateChildProcess;
using skydiag::tests::runtime::TryRunParkedGame;
using skydiag::tests::runtime::WriteAllTextUtf8;

namespace {

HANDLE LaunchDelayedArtifactWriter(const std::filesystem::path& artifactPath)
{
  std::vector<wchar_t> exePath(32768, L'\0');
  const DWORD length = GetModuleFileNameW(nullptr, exePath.data(), static_cast<DWORD>(exePath.size()));
  Require(length > 0 && length < exePath.size(), "GetModuleFileNameW failed");

  std::wstring command = QuoteArg(std::wstring(exePath.data(), length));
  command += L" --delayed-artifact-writer ";
  command += QuoteArg(artifactPath.wstring());

  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  Require(
    CreateProcessW(
      exePath.data(),
      command.data(),
      nullptr,
      nullptr,
      FALSE,
      CREATE_NO_WINDOW,
      nullptr,
      nullptr,
      &startup,
      &process) != FALSE,
    "CreateProcessW for delayed artifact writer failed");
  CloseHandle(process.hThread);
  return process.hProcess;
}

void TestCleanExitEvidenceWriteFailureDoesNotClaimSuccess()
{
  const auto tempRoot = MakeTempDir(L"skydiag_clean_exit_write_failure");
  const auto blockedOutputBase = tempRoot / L"not_a_directory";
  WriteAllTextUtf8(blockedOutputBase, "blocks child file creation");

  HelperConfig cfg = MakeTestConfig();
  cfg.enableCleanExitEvidenceQuarantine = true;

  CrashCaptureState crashState{};
  crashState.capturedInfo = skydiag::helper::internal::BuildCrashEventInfo(
    0xC0000005u,
    0x12345678u,
    42u,
    skydiag::kState_Frozen);
  crashState.capturedInfo.crashSeq = 2u;

  Require(
    !TryWriteCleanExitEvidenceRecord(
      cfg,
      blockedOutputBase,
      &crashState,
      L"write_failure_test",
      {},
      CleanExitDumpState::kNotCaptured),
    "A failed metadata write must be reported to the caller");
  Require(
    !crashState.cleanExitEvidenceWritten,
    "A failed metadata write must not mark clean-exit evidence as available");

  std::filesystem::remove_all(tempRoot);
}

void TestAtomicTextWriteFailurePreservesExistingFile()
{
  const auto outBase = MakeTempDir(L"skydiag_atomic_text_write");
  const auto target = outBase / "state.json";
  WriteAllTextUtf8(target, "{\"state\":\"old\"}");

  HANDLE locked = CreateFileW(
    target.c_str(),
    GENERIC_READ,
    FILE_SHARE_READ,
    nullptr,
    OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL,
    nullptr);
  Require(locked != INVALID_HANDLE_VALUE, "Failed to lock state file against replacement");
  Require(
    !WriteTextFileUtf8(target, "{\"state\":\"new\"}"),
    "Atomic state write must report replace failure");
  CloseHandle(locked);

  Require(
    ReadAllTextUtf8(target) == "{\"state\":\"old\"}",
    "Failed atomic replacement must preserve the complete prior file");
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(outBase, ec)) {
    Require(!ec, "Failed to enumerate atomic write output");
    Require(
      entry.path().filename().wstring().find(L".tmp.") == std::wstring::npos,
      "Failed atomic replacement must clean its temporary file");
  }
  std::filesystem::remove_all(outBase);
}

void TestCorruptCrashBucketStatsAreQuarantinedBeforeRecovery()
{
  const auto outBase = MakeTempDir(L"skydiag_corrupt_bucket_stats");
  const auto statsPath = outBase / "SkyrimDiag_CrashBucketStats.json";
  WriteAllTextUtf8(statsPath, "{ definitely not valid json");
  // Last written days ago: the copy must still count as new for retention.
  std::filesystem::last_write_time(statsPath, std::filesystem::file_time_type::clock::now() - std::chrono::hours(72));

  CrashSummaryInfo info{};
  info.bucketKey = "test-bucket";
  info.unknownFaultModule = true;
  std::uint32_t unknownStreak = 0;
  std::uint32_t seenCount = 0;
  std::wstring err;
  Require(
    UpdateCrashBucketStats(outBase, info, &unknownStreak, &seenCount, &err),
    "Corrupt crash bucket stats should be quarantined and rebuilt");
  Require(unknownStreak == 1u && seenCount == 1u, "Rebuilt crash bucket counters must start at one");
  AssertContains(
    ReadAllTextUtf8(statsPath),
    "\"test-bucket\"",
    "Recovered crash bucket stats must contain the new bucket");

  bool foundQuarantine = false;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(outBase, ec)) {
    Require(!ec, "Failed to enumerate crash bucket quarantine output");
    const auto name = entry.path().filename().wstring();
    if (name.rfind(L"SkyrimDiag_CrashBucketStats.json.corrupt.", 0) == 0) {
      foundQuarantine = true;
      Require(
        ReadAllTextUtf8(entry.path()) == "{ definitely not valid json",
        "Quarantine must preserve the exact corrupt bytes");
      Require(
        std::filesystem::file_time_type::clock::now() - std::filesystem::last_write_time(entry.path()) <
          std::chrono::hours(1),
        "The copy is dated now, so retention keeps it for a day");
    }
  }
  Require(foundQuarantine, "Corrupt crash bucket stats must be retained under a quarantine name");
  std::filesystem::remove_all(outBase);
}

// Values of the wrong type (a hand edit, another version) read as missing:
// nlohmann's value() would throw, and nothing above the helper loop catches.
void TestWrongTypesInCrashBucketStatsAndSummaryAreDefaults()
{
  const auto outBase = MakeTempDir(L"skydiag_wrong_type_bucket_stats");
  const auto statsPath = outBase / "SkyrimDiag_CrashBucketStats.json";
  WriteAllTextUtf8(statsPath,
    "{\"version\":1,\"buckets\":{\"test-bucket\":{\"seen_total\":null,\"unknown_total\":\"3\",\"unknown_streak\":-1}}}");

  CrashSummaryInfo info{};
  info.bucketKey = "test-bucket";
  info.unknownFaultModule = true;
  std::uint32_t unknownStreak = 0;
  std::uint32_t seenCount = 0;
  std::wstring err;
  Require(UpdateCrashBucketStats(outBase, info, &unknownStreak, &seenCount, &err),
    "Wrong-typed bucket counters must not throw");
  Require(unknownStreak == 1u && seenCount == 1u, "Wrong-typed bucket counters restart at zero");

  const auto summaryPath = outBase / "SkyrimDiag_Crash_20260101_000000_000_SkyrimDiagSummary.json";
  WriteAllTextUtf8(summaryPath,
    "{\"schema\":{\"version\":\"2\"},\"crash_bucket_key\":7,\"exception\":{\"module_plus_offset\":null},"
    "\"actionable_candidates\":[{\"status_id\":3}],\"first_chance_context\":{\"repeated_signature_count\":\"x\"}}");
  CrashSummaryInfo loaded{};
  Require(TryLoadCrashSummaryInfo(summaryPath, &loaded, &err), "Wrong-typed summary fields must not throw");
  Require(loaded.schemaVersion == 1u, "A non-numeric schema version reads as the default");
  Require(loaded.bucketKey.empty(), "A non-string bucket key reads as none");
  std::filesystem::remove_all(outBase);
}

std::size_t CountOccurrences(const std::string& text, std::string_view needle)
{
  std::size_t count = 0;
  for (auto pos = text.find(needle); pos != std::string::npos; pos = text.find(needle, pos + needle.size())) {
    ++count;
  }
  return count;
}

// Past 200 buckets the least recently updated go (one without a time first,
// and one dated in the future, by a clock that was wrong, as if it had none);
// the bucket just updated never goes.
void TestCrashBucketStatsKeepTheMostRecentBuckets()
{
  const auto outBase = MakeTempDir(L"skydiag_bucket_stats_cap");
  const auto statsPath = outBase / "SkyrimDiag_CrashBucketStats.json";
  // count buckets <prefix>-NNN dated firstEpoch + i * step, then `extra` as is.
  const auto writeBuckets = [&](const char* prefix, std::int64_t firstEpoch, int step, int count, const char* extra) {
    std::string json = "{\"version\":1,\"buckets\":{";
    json += extra;
    for (int i = 0; i < count; ++i) {
      char key[32]{};
      std::snprintf(key, sizeof(key), "%s-%03d", prefix, i);
      json += std::string(i == 0 && *extra == '\0' ? "" : ",") + "\"" + key +
        "\":{\"seen_total\":1,\"updated_at_epoch\":" + std::to_string(firstEpoch + static_cast<std::int64_t>(i) * step) +
        "}";
    }
    json += "}}";
    WriteAllTextUtf8(statsPath, json);
  };
  const auto now = static_cast<std::int64_t>(std::time(nullptr));

  CrashSummaryInfo info{};
  info.bucketKey = "new-bucket";
  std::uint32_t unknownStreak = 0;
  std::uint32_t seenCount = 0;
  std::wstring err;
  writeBuckets("old", 1000, 1, 204, "\"untimed\":{\"seen_total\":1}");
  Require(UpdateCrashBucketStats(outBase, info, &unknownStreak, &seenCount, &err), "Bucket stats update failed");
  auto text = ReadAllTextUtf8(statsPath);
  Require(CountOccurrences(text, "\"seen_total\"") == 200u, "Bucket stats must stop at 200 buckets");
  Require(text.find("\"untimed\"") == std::string::npos, "A bucket without a time must go first");
  Require(text.find("\"old-004\"") == std::string::npos, "The least recently updated buckets must go");
  Require(text.find("\"old-005\"") != std::string::npos, "Only the buckets past the cap may go");
  Require(text.find("\"old-203\"") != std::string::npos, "The most recent buckets must stay");
  Require(text.find("\"new-bucket\"") != std::string::npos, "The updated bucket must stay");

  // A future time counts as none: it goes before a real, older one.
  writeBuckets("recent", now - 1000, 1, 199, "\"future\":{\"seen_total\":1,\"updated_at_epoch\":4102444800}");
  info.bucketKey = "new-bucket";
  Require(UpdateCrashBucketStats(outBase, info, &unknownStreak, &seenCount, &err), "Bucket stats update failed");
  text = ReadAllTextUtf8(statsPath);
  Require(CountOccurrences(text, "\"seen_total\"") == 200u, "Bucket stats must stop at 200 buckets");
  Require(text.find("\"future\"") == std::string::npos, "A bucket dated in the future must go first");
  Require(text.find("\"recent-000\"") != std::string::npos, "The oldest real bucket stays");

  // All dated now (the same second, mostly): the updated bucket sorts first
  // by its key, and never goes.
  writeBuckets("same", now, 0, 200, "");
  info.bucketKey = "0-now";
  Require(UpdateCrashBucketStats(outBase, info, &unknownStreak, &seenCount, &err), "Bucket stats update failed");
  text = ReadAllTextUtf8(statsPath);
  Require(CountOccurrences(text, "\"seen_total\"") == 200u, "Bucket stats must stop at 200 buckets");
  Require(text.find("\"0-now\"") != std::string::npos, "The updated bucket must never go");
  Require(text.find("\"same-000\"") == std::string::npos, "The next oldest bucket goes in its place");
  Require(text.find("\"same-001\"") != std::string::npos, "Only one bucket was past the cap");
  std::filesystem::remove_all(outBase);
}

void TestIncidentManifestUpdatePropagatesAtomicReplaceFailure()
{
  using namespace skydiag::helper::internal;
  const auto outBase = MakeTempDir(L"skydiag_manifest_replace_failure");
  const auto manifestPath = outBase / "SkyrimDiag_Incident_Crash_test.json";
  const std::string original = "{\"artifacts\":{\"etw_status\":\"recording\"}}";
  WriteAllTextUtf8(manifestPath, original);

  HANDLE locked = CreateFileW(
    manifestPath.c_str(),
    GENERIC_READ,
    FILE_SHARE_READ,
    nullptr,
    OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL,
    nullptr);
  Require(locked != INVALID_HANDLE_VALUE, "Failed to lock manifest against replacement");
  std::wstring err;
  Require(
    !TryUpdateIncidentManifestEtw(
      manifestPath,
      outBase / "capture.etl",
      "written",
      &err),
    "Manifest updater must return failure when atomic replacement fails");
  Require(
    err.find(L"atomic write failed") != std::wstring::npos,
    "Manifest updater must explain its atomic write failure");
  Require(!WriteIncidentManifest(outBase, manifestPath, nlohmann::json::object()),
    "Creating a new manifest at the locked name must fail too");
  CloseHandle(locked);

  Require(
    ReadAllTextUtf8(manifestPath) == original,
    "Failed manifest update must preserve the complete prior document");
  // Once the lock is gone a later recapture decision must not update a
  // stale file simply because it has the expected name.
  PendingCrashAnalysis task{};
  task.dumpPath = (outBase / L"SkyrimDiag_Crash_test.dmp").wstring();
  WriteAllTextUtf8(SummaryPathForDump(task.dumpPath, outBase), R"({"crash_bucket_key":"test"})");
  const auto cfg = MakeTestConfig();
  PendingCrashRecaptureContext context{};
  Require(TryEvaluateCrashRecapture(cfg, task, outBase, &context, &err), "Evaluate the recapture decision");
  ApplyCrashRecaptureDecision(cfg, {}, outBase, task, context);
  Require(ReadAllTextUtf8(manifestPath) == original, "The failed capture cannot update the older manifest");
  Require(WriteIncidentManifest(outBase, manifestPath, nlohmann::json::object()), "Publish the new manifest");
  task.manifestPath = manifestPath;
  ApplyCrashRecaptureDecision(cfg, {}, outBase, task, context);
  Require(nlohmann::json::parse(ReadAllTextUtf8(manifestPath)).contains("recapture_evaluation"),
    "A successfully published manifest receives the recapture evaluation");
  std::filesystem::remove_all(outBase);
}

void TestCleanupCrashArtifactsAfterZeroExit_RemovesHandledAccessViolationArtifacts()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_false_positive_cleanup");
  ClearLog(outBase);

  const auto dumpPath = outBase / "SkyrimDiag_Crash_20260315_130000_001.dmp";
  const auto stem = dumpPath.stem().wstring();
  const auto etwPath = outBase / (stem + L".etl");
  const auto reportPath = outBase / (stem + L"_SkyrimDiagReport.txt");
  const auto summaryPath = outBase / (stem + L"_SkyrimDiagSummary.json");
  const auto blackboxPath = outBase / (stem + L"_SkyrimDiagBlackbox.jsonl");
  const auto pluginScanPath = outBase / (stem + L"_PluginScan.json");
  const auto manifestPath = outBase / "SkyrimDiag_Incident_Crash_20260315_130000_001.json";

  WriteAllTextUtf8(dumpPath, "dump");
  WriteAllTextUtf8(etwPath, "etl");
  WriteAllTextUtf8(reportPath, "report");
  WriteAllTextUtf8(summaryPath, "summary");
  WriteAllTextUtf8(blackboxPath, "blackbox");
  WriteAllTextUtf8(pluginScanPath, "plugin scan");
  WriteAllTextUtf8(manifestPath, "manifest");

  HelperConfig cfg = MakeTestConfig();
  skydiag::helper::AttachedProcess proc{};
  skydiag::helper::internal::HelperLoopState state{};
  state.crashCaptured.latched = true;
  state.capturedCrashDumpPath = dumpPath.wstring();
  state.pendingCrashViewerDumpPath = dumpPath.wstring();
  state.pendingCrashEtw.etwPath = etwPath;
  state.pendingCrashAnalysis.active = true;

  CleanupCrashArtifactsAfterZeroExit(cfg, proc, outBase, &state);

  Require(!FileExists(dumpPath), "Handled AV with exit_code=0 must delete dump");
  Require(!FileExists(etwPath), "Handled AV with exit_code=0 must delete ETW sidecar");
  Require(!FileExists(reportPath), "Handled AV with exit_code=0 must delete report");
  Require(!FileExists(summaryPath), "Handled AV with exit_code=0 must delete summary");
  Require(!FileExists(blackboxPath), "Handled AV with exit_code=0 must delete blackbox");
  Require(!FileExists(pluginScanPath), "Handled AV with exit_code=0 must delete plugin scan");
  Require(!FileExists(manifestPath), "Handled AV with exit_code=0 must delete incident manifest");
  Require(!state.crashCaptured.latched, "Handled AV with exit_code=0 must clear crashCaptured state");
  Require(!state.pendingCrashAnalysis.active, "Handled AV with exit_code=0 must cancel pending analysis");
  Require(state.capturedCrashDumpPath.empty(), "Handled AV with exit_code=0 must clear captured dump path");
  Require(state.pendingCrashViewerDumpPath.empty(), "Handled AV with exit_code=0 must clear deferred viewer path");

  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(log, "removed", "Handled AV zero-exit cleanup must log artifact removal");

  std::filesystem::remove_all(outBase);
}

// EnableAutoRecaptureOnUnknownCrash wrote a full dump of the same crash; it
// is a handled exception too once the game exits with code 0.
void TestCleanupCrashArtifactsAfterZeroExit_RemovesItsRecapture()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_false_positive_recapture");
  ClearLog(outBase);

  const auto dumpPath = outBase / "SkyrimDiag_Crash_20260315_130000_001.dmp";
  const auto recapturePath = outBase / "SkyrimDiag_Crash_20260315_130030_002_Full.dmp";
  const auto recaptureReport = outBase / "SkyrimDiag_Crash_20260315_130030_002_Full_SkyrimDiagReport.txt";
  const auto recaptureManifest = outBase / "SkyrimDiag_Incident_CrashRecapture_20260315_130030_002.json";
  WriteAllTextUtf8(dumpPath, "dump");
  WriteAllTextUtf8(recapturePath, "full dump");
  WriteAllTextUtf8(recaptureReport, "report");
  WriteAllTextUtf8(recaptureManifest, "manifest");

  HelperConfig cfg = MakeTestConfig();
  skydiag::helper::AttachedProcess proc{};
  skydiag::helper::internal::HelperLoopState state{};
  state.crashCaptured.latched = true;
  state.capturedCrashDumpPath = dumpPath.wstring();
  state.crashRecapture.dump = recapturePath;
  state.crashRecapture.manifest = recaptureManifest;

  CleanupCrashArtifactsAfterZeroExit(cfg, proc, outBase, &state);

  Require(!FileExists(dumpPath), "the captured dump is removed");
  Require(!FileExists(recapturePath), "its recapture is removed");
  Require(!FileExists(recaptureReport), "the recapture's report is removed");
  Require(!FileExists(recaptureManifest), "the recapture manifest is removed");
  Require(state.crashRecapture.dump.empty(), "the recapture is forgotten");
  AssertContains(ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log"), "removed recapture dump",
    "the removal is logged");

  // A session without a captured exception has nothing to classify as handled.
  ClearLog(outBase);
  skydiag::helper::internal::AppendExitClassificationLog(outBase, /*hadCapturedCrash=*/false);
  Require(!FileExists(outBase / "SkyrimDiagHelper.log") ||
            ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log").find("first-chance") == std::string::npos,
    "no handled-exception line without a capture");

  std::filesystem::remove_all(outBase);
}

void TestCleanupCrashArtifactsAfterZeroExit_StopsDelayedAnalyzerWriter()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_false_positive_delayed_writer");
  ClearLog(outBase);

  const auto dumpPath = outBase / "SkyrimDiag_Crash_20260315_131500_001.dmp";
  const auto summaryPath = outBase / "SkyrimDiag_Crash_20260315_131500_001_SkyrimDiagSummary.json";
  WriteAllTextUtf8(dumpPath, "dump");

  HelperConfig cfg = MakeTestConfig();
  skydiag::helper::AttachedProcess proc{};
  skydiag::helper::internal::HelperLoopState state{};
  state.crashCaptured.latched = true;
  state.capturedCrashDumpPath = dumpPath.wstring();
  state.pendingCrashAnalysis.active = true;
  state.pendingCrashAnalysis.dumpPath = dumpPath.wstring();
  state.pendingCrashAnalysis.process = LaunchDelayedArtifactWriter(summaryPath);

  CleanupCrashArtifactsAfterZeroExit(cfg, proc, outBase, &state);
  Sleep(750);

  Require(!FileExists(dumpPath), "Zero-exit cleanup must remove the captured dump");
  Require(!FileExists(summaryPath), "Stopped analyzer must not recreate summary after zero-exit cleanup");
  Require(!state.pendingCrashAnalysis.active, "Zero-exit cleanup must clear tracked analyzer state");

  std::filesystem::remove_all(outBase);
}

void TestLaunchDeferredViewersAfterExit_SuppressesOnNormalExit()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_false_positive_viewer");
  ClearLog(outBase);

  HelperConfig cfg = MakeTestConfig();
  cfg.autoOpenViewerOnCrash = true;

  skydiag::helper::internal::HelperLoopState state{};
  state.pendingCrashViewerDumpPath = L"C:\\Temp\\SyntheticCrash.dmp";

  LaunchDeferredViewersAfterExit(
    cfg,
    outBase,
    /*exitCode=*/0,
    /*crashOutlivesZeroExit=*/false,
    &state);

  Require(state.pendingCrashViewerDumpPath.empty(), "Normal exit must suppress deferred crash viewer");

  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(
    log,
    "Suppressed deferred crash viewer launch on normal process exit",
    "Normal exit must log deferred crash viewer suppression");

  std::filesystem::remove_all(outBase);
}

void TestHandleProcessExitTick_TreatsStrongSharedMemoryExceptionAsHandledOnZeroExit()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_false_positive_exit_tick");
  ClearLog(outBase);

  const auto dumpPath = outBase / "SkyrimDiag_Crash_20260315_133000_001.dmp";
  const auto reportPath = outBase / "SkyrimDiag_Crash_20260315_133000_001_SkyrimDiagReport.txt";
  WriteAllTextUtf8(dumpPath, "dump");
  WriteAllTextUtf8(reportPath, "report");

  auto shared = MakeSharedLayout();
  shared->header.crash_seq = 2u;
  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.state_flags = skydiag::kState_Frozen | skydiag::kState_InMenu;

  auto child = LaunchSleepingChildProcess();
  auto proc = MakeAttachedProcessForChild(child, shared.get());

  HelperConfig cfg = MakeTestConfig();
  cfg.autoOpenViewerOnCrash = true;
  cfg.enableWerDumpFallbackHint = true;

  skydiag::helper::internal::HelperLoopState state{};
  state.crashCaptured.latched = true;
  state.crashCaptured.capturedInfo =
    skydiag::helper::internal::BuildCrashEventInfo(
      0xC0000005u,
      0x12345678u,
      child.pi.dwThreadId,
      skydiag::kState_Frozen | skydiag::kState_InMenu);
  state.crashCaptured.capturedInfo.crashSeq = 2u;
  state.capturedCrashDumpPath = dumpPath.wstring();
  state.pendingCrashViewerDumpPath = dumpPath.wstring();

  Require(TerminateProcess(child.pi.hProcess, 0) != FALSE, "TerminateProcess(exit_code=0) failed");
  Require(WaitForSingleObject(child.pi.hProcess, 5000) == WAIT_OBJECT_0, "Zero-exit child did not terminate");

  Require(
    HandleProcessExitTick(cfg, proc, outBase, &state),
    "Process exit tick must handle a signaled zero-exit process");
  Require(!FileExists(dumpPath), "Strong shared-memory exception with exit_code=0 must delete dump");
  Require(!FileExists(reportPath), "Strong shared-memory exception with exit_code=0 must delete report");
  Require(!state.crashCaptured.latched, "Strong shared-memory exception with exit_code=0 must clear capture state");
  Require(state.pendingCrashViewerDumpPath.empty(), "Strong shared-memory exception with exit_code=0 must suppress viewer");
  Require(
    !FileExists(outBase / "SkyrimDiag_WER_LocalDumps_Hint.txt"),
    "Zero exit must not emit abnormal-exit WER guidance");

  const auto evidencePath = FindSingleFileByPrefix(
    outBase,
    L"SkyrimDiag_CleanExitEvidence_",
    L".json");
  const auto evidence = ReadAllTextUtf8(evidencePath);
  AssertContains(
    evidence,
    "strong_fault_published_but_process_exited_zero_dump_discarded",
    "Late zero-exit cleanup must preserve metadata for the captured strong fault");
  AssertContains(evidence, "\"dump_preserved\": false", "Discarded dump state must be explicit");
  AssertContains(evidence, "\"filter_context\": \"process_exit\"", "Late exit context must be explicit");
  AssertContains(evidence, "\"exception_addr\": 305419896", "Evidence must use the capture-time snapshot");

  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(
    log,
    "Process exited normally (exit_code=0)",
    "Strong shared-memory exception with zero exit must be classified as normal termination");
  Require(
    log.find("Deferred crash viewer launched") == std::string::npos,
    "Strong shared-memory exception with zero exit must not launch a deferred viewer");

  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

void TestHandleProcessExitTick_DrainsLateZeroExitFaultMetadataWithoutDumpAttempt()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_late_zero_exit_drain");
  ClearLog(outBase);

  auto shared = MakeSharedLayout();
  shared->header.crash_seq = 2u;
  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.crash.exception_addr = 0xDEADBEEFu;
  shared->header.state_flags = skydiag::kState_Frozen;

  auto child = LaunchSleepingChildProcess();
  shared->header.crash.faulting_tid = child.pi.dwProcessId;
  auto proc = MakeAttachedProcessForChild(child, shared.get());
  proc.crashEvent = CreateEventW(nullptr, TRUE, TRUE, nullptr);
  Require(proc.crashEvent != nullptr, "CreateEventW for late zero-exit drain failed");

  HelperConfig cfg = MakeTestConfig();
  cfg.enableCleanExitEvidenceQuarantine = true;
  cfg.enableWerDumpFallbackHint = true;
  skydiag::helper::internal::HelperLoopState state{};

  Require(TerminateProcess(child.pi.hProcess, 0) != FALSE, "TerminateProcess(exit_code=0) failed");
  Require(
    WaitForSingleObject(child.pi.hProcess, 5000) == WAIT_OBJECT_0,
    "Late zero-exit child did not terminate");

  Require(
    HandleProcessExitTick(cfg, proc, outBase, &state),
    "Process exit tick must drain a late committed crash generation");
  Require(!state.crashCaptured.latched, "Metadata-only zero-exit drain must finish cleanup");

  const auto evidencePath = FindSingleFileByPrefix(
    outBase,
    L"SkyrimDiag_CleanExitEvidence_",
    L".json");
  const auto evidence = ReadAllTextUtf8(evidencePath);
  AssertContains(
    evidence,
    "\"dump_state\": \"not_captured\"",
    "Late zero-exit race must explicitly record that no dump could be captured");
  AssertContains(
    evidence,
    "strong_fault_published_after_final_event_poll_dump_not_captured",
    "Late zero-exit race must retain its causal reason");
  AssertContains(
    evidence,
    "\"exception_addr\": 3735928559",
    "Metadata-only drain must preserve immutable committed crash fields");
  Require(
    !FileExists(outBase / "SkyrimDiag_WER_LocalDumps_Hint.txt"),
    "Zero exit must not emit abnormal-exit WER guidance");

  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(outBase, ec)) {
    Require(!ec, "Failed to enumerate late zero-exit output");
    Require(entry.path().extension() != L".dmp", "Metadata-only drain must not attempt a dead-process dump");
  }
  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(
    log,
    "dump capture was not attempted",
    "Late zero-exit drain must explain the dead-process capture boundary");

  CloseHandle(proc.crashEvent);
  proc.crashEvent = nullptr;
  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

void TestHandleProcessExitTick_PreservesPendingEvidenceAfterFinalizationFailure()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_pending_evidence_drain");
  ClearLog(outBase);

  const auto pendingEvidencePath =
    outBase / L"SkyrimDiag_CleanExitEvidence_existing_pending.json";
  constexpr const char* kPendingEvidence =
    "{\n"
    "  \"schema\": \"skydiag.clean_exit_evidence.v1\",\n"
    "  \"dump_state\": \"pending_delete\",\n"
    "  \"crash_seq\": 2\n"
    "}\n";
  WriteAllTextUtf8(pendingEvidencePath, kPendingEvidence);
  HANDLE lockedEvidence = CreateFileW(
    pendingEvidencePath.c_str(),
    GENERIC_READ,
    FILE_SHARE_READ,
    nullptr,
    OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL,
    nullptr);
  Require(
    lockedEvidence != INVALID_HANDLE_VALUE,
    "Failed to lock pending evidence against final atomic replacement");

  auto shared = MakeSharedLayout();
  shared->header.crash_seq = 2u;
  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.crash.exception_addr = 0xAABBCCDDu;
  shared->header.state_flags = skydiag::kState_Frozen;

  auto child = LaunchSleepingChildProcess();
  shared->header.crash.faulting_tid = child.pi.dwThreadId;
  auto proc = MakeAttachedProcessForChild(child, shared.get());

  HelperConfig cfg = MakeTestConfig();
  cfg.enableCleanExitEvidenceQuarantine = true;
  skydiag::helper::internal::HelperLoopState state{};
  state.crashCaptured.capturedInfo =
    skydiag::helper::internal::BuildCrashEventInfo(
      0xC0000005u,
      0xAABBCCDDu,
      child.pi.dwThreadId,
      skydiag::kState_Frozen);
  state.crashCaptured.capturedInfo.crashSeq = 2u;
  // This is the durable state left when pending_delete was committed but the
  // final atomic replacement failed after the dump cleanup attempt.
  state.crashCaptured.cleanExitEvidenceWritten = true;
  state.crashCaptured.cleanExitEvidenceFinalized = false;
  state.crashCaptured.cleanExitEvidencePath = pendingEvidencePath;

  Require(
    TerminateProcess(child.pi.hProcess, 0) != FALSE,
    "TerminateProcess(exit_code=0) failed");
  Require(
    WaitForSingleObject(child.pi.hProcess, 5000) == WAIT_OBJECT_0,
    "Pending-evidence child did not terminate");
  Require(
    HandleProcessExitTick(cfg, proc, outBase, &state),
    "Process exit tick must handle the pending-evidence state");

  CloseHandle(lockedEvidence);
  Require(
    state.crashCaptured.cleanExitEvidencePath == pendingEvidencePath,
    "Post-exit drain must retain the authoritative pending evidence path");
  Require(
    ReadAllTextUtf8(pendingEvidencePath) == kPendingEvidence,
    "Post-exit drain must not overwrite pending_delete with not_captured");

  std::size_t evidenceCount = 0;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(outBase, ec)) {
    Require(!ec, "Failed to enumerate pending evidence output");
    const auto filename = entry.path().filename().wstring();
    if (filename.rfind(L"SkyrimDiag_CleanExitEvidence_", 0) == 0 &&
        entry.path().extension() == L".json") {
      ++evidenceCount;
    }
  }
  Require(
    evidenceCount == 1u,
    "Post-exit drain must not create a second not_captured sidecar for the same crash sequence");
  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(
    log,
    "post-exit drain will not relabel it as not_captured",
    "The helper must explain why pending evidence remains authoritative");

  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

std::uint64_t QpcNow()
{
  LARGE_INTEGER now{};
  QueryPerformanceCounter(&now);
  return static_cast<std::uint64_t>(now.QuadPart);
}

std::uint64_t QpcFrequency()
{
  LARGE_INTEGER freq{};
  QueryPerformanceFrequency(&freq);
  return static_cast<std::uint64_t>(freq.QuadPart);
}

bool HasFileWithPrefix(const std::filesystem::path& dir, std::wstring_view prefix)
{
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (entry.path().filename().wstring().rfind(prefix, 0) == 0) {
      return true;
    }
  }
  return false;
}

bool HasDumpFile(const std::filesystem::path& dir)
{
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (entry.path().extension() == L".dmp") {
      return true;
    }
  }
  return false;
}

void TerminateWithExitCode(const ChildProcess& child, DWORD exitCode)
{
  Require(TerminateProcess(child.pi.hProcess, exitCode) != FALSE, "TerminateProcess failed");
  Require(WaitForSingleObject(child.pi.hProcess, 5000) == WAIT_OBJECT_0, "Child did not terminate");
}

bool HandleCrashEventTickForState(
  const HelperConfig& cfg,
  const skydiag::helper::AttachedProcess& proc,
  const std::filesystem::path& outBase,
  skydiag::helper::internal::HelperLoopState* state)
{
  return HandleCrashEventTick(
    cfg,
    proc,
    outBase,
    /*waitMs=*/0,
    &state->crashCaptured,
    &state->pendingCrashEtw,
    &state->pendingCrashAnalysis,
    &state->capturedCrashDumpPath,
    &state->pendingHangViewerDumpPath,
    &state->pendingCrashViewerDumpPath);
}

// v0.2.68-rc3 field case (2026-10-18): Crash Logger's thread dump on the
// manual-capture hotkey published a caught C++ exception, and the early check
// released it without a dump because the game kept running. The game then
// froze (hang captured) and was closed with exit code 1. The exit path read
// the still committed record again and wrote PostExitCrashEvidence for it, and
// a WER hint saying the game was probably ended on purpose.
void TestHandleProcessExitTick_DoesNotReReportAReleasedThreadDumpFault()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_released_exit");
  ClearLog(outBase);

  auto shared = MakeSharedLayout();
  shared->header.qpc_freq = QpcFrequency();
  shared->header.last_heartbeat_qpc = QpcNow();
  shared->header.state_flags = skydiag::kState_Frozen;
  shared->header.crash.exception_code = 0xE06D7363u;
  shared->header.crash.faulting_tid = 53376u;
  shared->header.crash_seq = 2u;

  auto child = LaunchSleepingChildProcess();
  auto proc = MakeAttachedProcessForChild(child, shared.get());
  proc.crashEvent = CreateEventW(nullptr, TRUE, TRUE, nullptr);
  Require(proc.crashEvent != nullptr, "CreateEventW failed");

  HelperConfig cfg = MakeTestConfig();
  cfg.enableWerDumpFallbackHint = true;
  skydiag::helper::internal::HelperLoopState state{};

  std::atomic_bool stop{ false };
  std::thread game([&] {
    while (!stop.load()) {
      shared->header.last_heartbeat_qpc = QpcNow();
      Sleep(100);
    }
  });
  NoteCrashLoggerThreadDumpHotkeyPressed(GetTickCount64());
  const bool handled = HandleCrashEventTickForState(cfg, proc, outBase, &state);
  stop.store(true);
  game.join();
  NoteCrashLoggerThreadDumpHotkeyPressed(0);
  Require(handled && !state.crashCaptured.latched, "The thread-dump fault is released without a capture");
  Require(state.crashCaptured.releasedCrashSeq == 2u, "The released generation is recorded");
  // The release rests on a few seconds of heartbeat, like one after a dump;
  // the exit below is not reported only because the game froze after it.
  Require(state.crashCaptured.releasedOnBriefHeartbeat, "The early thread-dump release is a brief-heartbeat release");
  Require(!HasDumpFile(outBase), "No dump is written for the released fault");

  // The game then froze, a hang was captured, and the user closed it.
  state.hangState.hangCapturedThisEpisode = true;
  TerminateWithExitCode(child, 1u);
  Require(HandleProcessExitTick(cfg, proc, outBase, &state), "Process exit tick must handle the exit");

  Require(
    !HasFileWithPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_"),
    "A released exception must not be reported again at process exit");
  Require(
    !FileExists(outBase / "SkyrimDiag_WER_LocalDumps_Hint.txt"),
    "A frozen game that was closed gets no WER LocalDumps hint");
  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(log, "already released as a handled exception", "The skipped re-report is logged");
  AssertContains(log, "stopped responding since", "The skipped re-report says the game froze after the release");
  // Exit code 1 is also how Crash Logger ends a crash, so the log does not
  // claim the game was closed.
  AssertContains(log, "stopped responding and then exited", "The exit after the freeze is explained");
  AssertContains(log, "crash-*.log", "The log points at Crash Logger's crash log");
  Require(
    log.find("closed while not responding") == std::string::npos,
    "Only Windows' not-responding exit code is called a close");
  Require(
    log.find("no crash dump was attempted") == std::string::npos,
    "A hang was captured, so the log must not claim that no crash dump was attempted");

  CloseHandle(proc.crashEvent);
  proc.crashEvent = nullptr;
  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

// A real unhandled C++ exception on a worker thread within a minute of Crash
// Logger's thread dump hotkey reaches the record the same way as a thread
// dump probe, and the main thread keeps ticking while Crash Logger writes its
// log, so the early check releases it without a dump. Crash Logger then ends
// the live game with exit code 1, after writing its crash-*.log: the released
// fault is recorded after all, and no hint claims that no exception was
// recorded.
void TestHandleProcessExitTick_ReportsAnEarlyReleasedFaultEndedByCrashLogger()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_early_release_crash");
  ClearLog(outBase);
  const auto crashLogDir = outBase / L"SKSE";
  std::filesystem::create_directories(crashLogDir);

  auto shared = MakeSharedLayout();
  shared->header.qpc_freq = QpcFrequency();
  shared->header.last_heartbeat_qpc = QpcNow();
  shared->header.state_flags = skydiag::kState_Frozen;
  shared->header.crash.exception_code = 0xE06D7363u;
  shared->header.crash.faulting_tid = 36508u;
  shared->header.crash_seq = 2u;

  auto child = LaunchSleepingChildProcess();
  auto proc = MakeAttachedProcessForChild(child, shared.get());
  proc.crashEvent = CreateEventW(nullptr, TRUE, TRUE, nullptr);
  Require(proc.crashEvent != nullptr, "CreateEventW failed");

  HelperConfig cfg = MakeTestConfig();
  cfg.enableWerDumpFallbackHint = true;
  skydiag::helper::internal::HelperLoopState state{};
  state.crashLoggerLogDirs = { outBase / L"missing", crashLogDir };

  std::atomic_bool stop{ false };
  std::thread game([&] {
    while (!stop.load()) {
      shared->header.last_heartbeat_qpc = QpcNow();
      Sleep(100);
    }
  });
  NoteCrashLoggerThreadDumpHotkeyPressed(GetTickCount64());
  const bool handled = HandleCrashEventTickForState(cfg, proc, outBase, &state);
  stop.store(true);
  game.join();
  NoteCrashLoggerThreadDumpHotkeyPressed(0);
  Require(handled && !state.crashCaptured.latched, "The fault is released without a capture");
  Require(
    state.crashCaptured.releasedCrashSeq == 2u && state.crashCaptured.releasedOnBriefHeartbeat,
    "The early release rests on a few seconds of heartbeat");
  Require(
    state.crashCaptured.releasedInThreadDumpWindow && state.crashCaptured.releasedCrashEventFileTimeUtc != 0u,
    "The early release is marked as one in Crash Logger's thread dump window");
  Require(!HasDumpFile(outBase), "No dump is written for the released fault");

  // The heartbeat is still fresh: Crash Logger, not a freeze, ends the game,
  // once it has written its crash log.
  WriteAllTextUtf8(crashLogDir / L"crash-2026-10-18-12-00-00.log", "Skyrim SSE crash log\n");
  shared->header.last_heartbeat_qpc = QpcNow();
  TerminateWithExitCode(child, 1u);
  Require(HandleProcessExitTick(cfg, proc, outBase, &state), "Process exit tick must handle the exit");

  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  if (!HasFileWithPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_")) {
    std::fprintf(stderr, "%s\n", log.c_str());
  }
  const auto evidence = ReadAllTextUtf8(
    FindSingleFileByPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_", L".json"));
  AssertContains(
    evidence,
    "\"reason\": \"released_fault_followed_by_abnormal_exit\"",
    "The released fault is recorded as followed by an abnormal exit");
  AssertContains(evidence, "\"crash_seq\": 2", "The released generation is the one recorded");
  AssertContains(log, "recording it after all", "Recording the released fault is logged");
  AssertContains(log, "Crash Logger wrote crash-2026-10-18-12-00-00.log", "The crash log it rests on is named");
  Require(
    !FileExists(outBase / "SkyrimDiag_WER_LocalDumps_Hint.txt"),
    "No hint claims the exit came without a recorded exception");
  AssertContains(log, "with a crash on record as post-exit metadata", "Skipping the hint is logged");

  CloseHandle(proc.crashEvent);
  proc.crashEvent = nullptr;
  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

// The twin without a crash: the user takes Crash Logger's thread dump of a
// soft-locked game (its main loop, and so the heartbeat, still running), one
// of its probes publishes a caught C++ exception, and the early check releases
// it. The user then ends the game in Task Manager, also with exit code 1, and
// Crash Logger wrote only its threaddump-*.log. That is no crash: no
// PostExitCrashEvidence is written for the probe's exception.
void TestHandleProcessExitTick_DoesNotReportAnEarlyReleasedFaultWithoutACrashLog()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_early_release_soft_lock");
  ClearLog(outBase);
  const auto crashLogDir = outBase / L"SKSE";
  std::filesystem::create_directories(crashLogDir);
  // A crash log from an earlier session does not count.
  const auto oldCrashLog = crashLogDir / L"crash-2026-10-17-09-00-00.log";
  WriteAllTextUtf8(oldCrashLog, "Skyrim SSE crash log\n");
  std::filesystem::last_write_time(
    oldCrashLog, std::filesystem::file_time_type::clock::now() - std::chrono::hours(20));

  auto shared = MakeSharedLayout();
  shared->header.qpc_freq = QpcFrequency();
  shared->header.last_heartbeat_qpc = QpcNow();
  shared->header.state_flags = skydiag::kState_Frozen;
  shared->header.crash.exception_code = 0xE06D7363u;
  shared->header.crash.faulting_tid = 53376u;
  shared->header.crash_seq = 2u;

  auto child = LaunchSleepingChildProcess();
  auto proc = MakeAttachedProcessForChild(child, shared.get());
  proc.crashEvent = CreateEventW(nullptr, TRUE, TRUE, nullptr);
  Require(proc.crashEvent != nullptr, "CreateEventW failed");

  HelperConfig cfg = MakeTestConfig();
  cfg.enableWerDumpFallbackHint = true;
  skydiag::helper::internal::HelperLoopState state{};
  state.crashLoggerLogDirs = { crashLogDir };

  std::atomic_bool stop{ false };
  std::thread game([&] {
    while (!stop.load()) {
      shared->header.last_heartbeat_qpc = QpcNow();
      Sleep(100);
    }
  });
  NoteCrashLoggerThreadDumpHotkeyPressed(GetTickCount64());
  const bool handled = HandleCrashEventTickForState(cfg, proc, outBase, &state);
  stop.store(true);
  game.join();
  NoteCrashLoggerThreadDumpHotkeyPressed(0);
  Require(handled && !state.crashCaptured.latched, "The probe's exception is released without a capture");
  Require(
    state.crashCaptured.releasedOnBriefHeartbeat && state.crashCaptured.releasedInThreadDumpWindow,
    "The early release is a brief-heartbeat release in the thread dump window");

  // The game never froze: the heartbeat is fresh when it is ended.
  WriteAllTextUtf8(crashLogDir / L"threaddump-2026-10-18-12-00-00.log", "Skyrim SSE thread dump\n");
  shared->header.last_heartbeat_qpc = QpcNow();
  TerminateWithExitCode(child, 1u);
  Require(HandleProcessExitTick(cfg, proc, outBase, &state), "Process exit tick must handle the exit");

  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  if (HasFileWithPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_")) {
    std::fprintf(stderr, "%s\n", log.c_str());
  }
  Require(
    !HasFileWithPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_"),
    "A thread dump probe's exception must not be recorded as a crash without Crash Logger's crash log");
  AssertContains(log, "no Crash Logger crash log (crash-*.log) written since was found", "The skipped record is logged");
  Require(log.find("recording it after all") == std::string::npos, "The released fault is not recorded");

  CloseHandle(proc.crashEvent);
  proc.crashEvent = nullptr;
  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

// A newer crash arriving while the early thread-dump-window recovery check is
// running supersedes the probe: no dump is written for the superseded fault and
// crashEvent stays signaled so the helper immediately handles the newer crash.
void TestHandleCrashEventTick_ThreadDumpWindowSupersededByNewerCrashSkipsDump()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_thread_dump_superseded");
  ClearLog(outBase);

  auto shared = MakeSharedLayout();
  shared->header.qpc_freq = QpcFrequency();
  shared->header.last_heartbeat_qpc = QpcNow();
  shared->header.state_flags = skydiag::kState_Frozen;
  shared->header.crash.exception_code = 0xE06D7363u;
  shared->header.crash.faulting_tid = 53376u;
  shared->header.crash_seq = 2u;

  auto child = LaunchSleepingChildProcess();
  auto proc = MakeAttachedProcessForChild(child, shared.get());
  proc.crashEvent = CreateEventW(nullptr, TRUE, TRUE, nullptr);
  Require(proc.crashEvent != nullptr, "CreateEventW failed");

  HelperConfig cfg = MakeTestConfig();
  skydiag::helper::internal::HelperLoopState state{};

  std::thread superseder([&] {
    Sleep(150);
    shared->header.crash.exception_code = 0xC0000005u;
    shared->header.crash_seq = 4u;
    SetEvent(proc.crashEvent);
  });
  NoteCrashLoggerThreadDumpHotkeyPressed(GetTickCount64());
  const bool handled = HandleCrashEventTickForState(cfg, proc, outBase, &state);
  superseder.join();
  NoteCrashLoggerThreadDumpHotkeyPressed(0);

  Require(handled && !state.crashCaptured.latched, "Superseded thread-dump-window fault must not latch a dump");
  Require(!HasFileWithPrefix(outBase, L"SkyrimDiag_Crash_"), "Superseded fault must not write a crash dump");
  Require(
    WaitForSingleObject(proc.crashEvent, 0) == WAIT_OBJECT_0,
    "crashEvent must remain signaled to immediately retry the newer crash");
  AssertContains(
    ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log"),
    "No dump written for the superseded thread-dump-window exception",
    "Superseded thread-dump-window skip must be logged");

  CloseHandle(proc.crashEvent);
  proc.crashEvent = nullptr;
  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

// The exit path's check for an early release in Crash Logger's thread dump
// window: a non-zero exit within a minute records it with Crash Logger's
// crash-*.log written since its crash event, or with the exception's own exit
// code, and not with a thread dump log or an older crash log alone.
void TestHandleProcessExitTick_ThreadDumpWindowReleaseNeedsACrashLog()
{
  enum class CrashLog
  {
    kNone,
    kThreadDumpOnly,
    kOlderThanTheEvent,
    kWrittenSince,
  };
  struct Case
  {
    const char* name;
    DWORD exitCode;
    CrashLog crashLog;
    bool expectEvidence;
    bool hangCaptured = false;
  };
  const Case cases[] = {
    { "exit 1, no Crash Logger log: not recorded", 1u, CrashLog::kNone, false },
    { "exit 1, thread dump log only: not recorded", 1u, CrashLog::kThreadDumpOnly, false },
    { "exit 1, crash log older than the event: not recorded", 1u, CrashLog::kOlderThanTheEvent, false },
    { "exit 1, crash log written since: recorded", 1u, CrashLog::kWrittenSince, true },
    { "its own exit code, no crash log: recorded", 0xE06D7363u, CrashLog::kNone, true },
    { "exit 1, crash log written since, hang captured: not recorded", 1u, CrashLog::kWrittenSince, false, true },
  };

  for (const auto& c : cases) {
    const auto outBase = MakeTempDir(L"skydiag_helper_thread_dump_window_exit");
    ClearLog(outBase);
    const auto crashLogDir = outBase / L"SKSE";
    std::filesystem::create_directories(crashLogDir);

    auto shared = MakeSharedLayout();
    shared->header.crash_seq = 2u;
    shared->header.crash.exception_code = 0xE06D7363u;
    shared->header.crash.faulting_tid = 4242u;
    shared->header.state_flags = 0u;  // thawed when it was released
    shared->header.qpc_freq = QpcFrequency();
    shared->header.last_heartbeat_qpc = QpcNow();

    auto child = LaunchSleepingChildProcess();
    auto proc = MakeAttachedProcessForChild(child, shared.get());
    HelperConfig cfg = MakeTestConfig();
    cfg.enableWerDumpFallbackHint = true;

    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    const std::uint64_t nowFileTime = (static_cast<std::uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
    skydiag::helper::internal::HelperLoopState state{};
    state.crashLoggerLogDirs = { crashLogDir };
    state.crashCaptured.releasedCrashSeq = 2u;
    state.crashCaptured.releasedOnBriefHeartbeat = true;
    state.crashCaptured.releasedInThreadDumpWindow = true;
    state.crashCaptured.releasedCrashTick64 = GetTickCount64() - 5'000u;
    state.crashCaptured.releasedCrashEventFileTimeUtc = nowFileTime - 10ull * 10'000'000ull;  // 10 s ago
    state.hangState.hangCapturedThisEpisode = c.hangCaptured;

    switch (c.crashLog) {
      case CrashLog::kNone:
        break;
      case CrashLog::kThreadDumpOnly:
        WriteAllTextUtf8(crashLogDir / L"threaddump-2026-10-18-12-00-00.log", "Skyrim SSE thread dump\n");
        break;
      case CrashLog::kOlderThanTheEvent: {
        const auto older = crashLogDir / L"crash-2026-10-18-11-00-00.log";
        WriteAllTextUtf8(older, "Skyrim SSE crash log\n");
        std::filesystem::last_write_time(
          older, std::filesystem::file_time_type::clock::now() - std::chrono::minutes(2));
        break;
      }
      case CrashLog::kWrittenSince:
        WriteAllTextUtf8(crashLogDir / L"crash-2026-10-18-12-00-00.log", "Skyrim SSE crash log\n");
        break;
    }

    TerminateWithExitCode(child, c.exitCode);
    Require(HandleProcessExitTick(cfg, proc, outBase, &state), c.name);

    const bool evidence = HasFileWithPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_");
    const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
    if (evidence != c.expectEvidence) {
      std::fprintf(stderr, "case: %s\n%s\n", c.name, log.c_str());
    }
    Require(evidence == c.expectEvidence, c.name);
    if (c.expectEvidence) {
      const auto record = ReadAllTextUtf8(
        FindSingleFileByPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_", L".json"));
      AssertContains(record, "\"reason\": \"released_fault_followed_by_abnormal_exit\"", c.name);
      AssertContains(log, "recording it after all", c.name);
    } else if (c.hangCaptured) {
      AssertContains(log, "already released as a handled exception", c.name);
    } else {
      AssertContains(log, "no Crash Logger crash log (crash-*.log) written since was found", c.name);
    }

    TerminateChildProcess(&child);
    std::filesystem::remove_all(outBase);
  }
}

// The zero-exit twin: a strong fault released as handled came back at a
// clean exit as not_captured clean-exit evidence.
void TestHandleProcessExitTick_ZeroExitDoesNotReportAReleasedStrongFault()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_released_zero_exit");
  ClearLog(outBase);

  auto shared = MakeSharedLayout();
  shared->header.crash_seq = 2u;
  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.crash.exception_addr = 0x12345678u;
  shared->header.state_flags = 0u;  // thawed when it was released

  auto child = LaunchSleepingChildProcess();
  auto proc = MakeAttachedProcessForChild(child, shared.get());
  HelperConfig cfg = MakeTestConfig();
  cfg.enableCleanExitEvidenceQuarantine = true;
  cfg.enableWerDumpFallbackHint = true;

  skydiag::helper::internal::HelperLoopState state{};
  state.crashCaptured.capturedInfo =
    skydiag::helper::internal::BuildCrashEventInfo(0xC0000005u, 0x12345678u, 77u, skydiag::kState_Frozen);
  state.crashCaptured.capturedInfo.crashSeq = 2u;
  state.crashCaptured.releasedCrashSeq = 2u;

  TerminateWithExitCode(child, 0u);
  Require(HandleProcessExitTick(cfg, proc, outBase, &state), "Process exit tick must handle the exit");

  Require(!state.crashCaptured.latched, "A released fault is not latched at exit");
  Require(
    !HasFileWithPrefix(outBase, L"SkyrimDiag_CleanExitEvidence_"),
    "A released fault must not come back as not_captured clean-exit evidence");
  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(log, "already released as a handled exception", "The skipped re-report is logged");
  Require(
    log.find("dump capture was not attempted") == std::string::npos,
    "A released fault is not drained as a late fault");

  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

// Only the released generation is skipped: a newer committed fault at a
// non-zero exit is still recorded as post-exit metadata.
void TestHandleProcessExitTick_ReportsAFaultNewerThanTheReleasedOne()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_newer_than_released");
  ClearLog(outBase);

  auto shared = MakeSharedLayout();
  shared->header.crash_seq = 4u;
  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.crash.exception_addr = 0xDEADBEEFu;
  shared->header.state_flags = skydiag::kState_Frozen;

  auto child = LaunchSleepingChildProcess();
  auto proc = MakeAttachedProcessForChild(child, shared.get());
  HelperConfig cfg = MakeTestConfig();
  cfg.enableWerDumpFallbackHint = true;
  skydiag::helper::internal::HelperLoopState state{};
  state.crashCaptured.releasedCrashSeq = 2u;

  TerminateWithExitCode(child, 1u);
  Require(HandleProcessExitTick(cfg, proc, outBase, &state), "Process exit tick must handle the exit");

  const auto evidence = ReadAllTextUtf8(
    FindSingleFileByPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_", L".json"));
  AssertContains(
    evidence,
    "\"reason\": \"committed_fault_published_after_final_live_process_poll\"",
    "A fault the helper never captured keeps its reason");
  AssertContains(evidence, "\"crash_seq\": 4", "The newer generation is the one reported");
  AssertContains(evidence, "\"exit_code\": 1", "The exit code is recorded");
  AssertContains(evidence, "\"exception_addr\": 3735928559", "The committed fault fields are recorded");
  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  Require(log.find("already released") == std::string::npos, "A newer fault is not treated as released");
  // The heartbeat is long stale here, but a crash is on record.
  Require(
    log.find("closed while not responding") == std::string::npos &&
      log.find("stopped responding and then exited") == std::string::npos,
    "An exit with a recorded crash is not explained as closing a frozen game");
  Require(
    !FileExists(outBase / "SkyrimDiag_WER_LocalDumps_Hint.txt"),
    "An exit with a recorded crash gets no hint claiming no exception was recorded");

  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

// The plugin's watchdog restarts a helper that died, and the new one starts
// with no released generation. A committed generation whose freeze an earlier
// helper cleared was already acknowledged and must not come back at exit; one
// still frozen was never handled and stays reportable.
void TestInitializeLoopState_SkipsAGenerationAnEarlierHelperAcknowledged()
{
  using skydiag::helper::internal::InitializeLoopState;

  {
    auto shared = MakeSharedLayout();
    skydiag::helper::AttachedProcess proc{};
    proc.shm = shared.get();
    skydiag::helper::internal::HelperLoopState state{};
    InitializeLoopState(proc, {}, &state);
    Require(state.crashCaptured.releasedCrashSeq == 0u, "No crash yet: nothing is acknowledged");
  }

  struct Case
  {
    const char* name;
    std::uint32_t exceptionCode;
    std::uint32_t stateFlags;
    DWORD exitCode;
    bool expectAcknowledged;
  };
  const Case cases[] = {
    { "acknowledged C++ exception, exit 1: not reported", 0xE06D7363u, 0u, 1u, true },
    { "acknowledged strong fault, exit 0: no clean-exit evidence", 0xC0000005u, 0u, 0u, true },
    { "still frozen, exit 1: reported", 0xC0000005u, skydiag::kState_Frozen, 1u, false },
  };
  for (const auto& c : cases) {
    const auto outBase = MakeTempDir(L"skydiag_helper_restarted");
    ClearLog(outBase);

    auto shared = MakeSharedLayout();
    shared->header.qpc_freq = QpcFrequency();
    shared->header.last_heartbeat_qpc = QpcNow();
    shared->header.crash_seq = 2u;
    shared->header.crash.exception_code = c.exceptionCode;
    shared->header.state_flags = c.stateFlags;

    auto child = LaunchSleepingChildProcess();
    auto proc = MakeAttachedProcessForChild(child, shared.get());
    HelperConfig cfg = MakeTestConfig();
    cfg.enableCleanExitEvidenceQuarantine = true;
    cfg.enableWerDumpFallbackHint = true;

    skydiag::helper::internal::HelperLoopState state{};
    InitializeLoopState(proc, outBase, &state);
    Require((state.crashCaptured.releasedCrashSeq == 2u) == c.expectAcknowledged, c.name);
    Require(!state.crashCaptured.releasedOnBriefHeartbeat, c.name);

    TerminateWithExitCode(child, c.exitCode);
    Require(HandleProcessExitTick(cfg, proc, outBase, &state), c.name);

    const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
    if (c.expectAcknowledged) {
      Require(!HasFileWithPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_"), c.name);
      Require(!HasFileWithPrefix(outBase, L"SkyrimDiag_CleanExitEvidence_"), c.name);
      AssertContains(log, "already released as a handled exception", c.name);
    } else {
      const auto evidence = ReadAllTextUtf8(
        FindSingleFileByPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_", L".json"));
      AssertContains(evidence, "\"crash_seq\": 2", c.name);
      Require(log.find("already released") == std::string::npos, c.name);
    }

    TerminateChildProcess(&child);
    std::filesystem::remove_all(outBase);
  }
}

// A strong fault released after its dump because the heartbeat advanced for a
// few seconds may still be the fatal one: a worker's crash handler can run
// that long while the main thread ticks, and the filter deleted the dump. A
// non-zero exit soon after the release, or with the fault's own exit code,
// records it after all; a later exit, a zero exit, or an exit after the game
// froze (a hang captured, a stalled heartbeat, Windows' not-responding close)
// does not, unless it carries the fault's own code.
void TestHandleProcessExitTick_ReportsAReleasedCrashFollowedByAnAbnormalExit()
{
  struct Case
  {
    const char* name;
    DWORD exitCode;
    bool releasedOnBriefHeartbeat;
    std::uint64_t releasedAgoMs;
    bool expectEvidence;
    bool hangCaptured = false;
    double heartbeatAgeSec = 0.5;
  };
  const Case cases[] = {
    { "post-dump release 5 s before exit 1: recorded", 1u, true, 5'000u, true },
    { "post-dump release 90 s before exit 1: not recorded", 1u, true, 90'000u, false },
    { "post-dump release 5 s before exit 0: not recorded", 0u, true, 5'000u, false },
    { "late recovery 5 s before exit 1: not recorded", 1u, false, 5'000u, false },
    { "late recovery 90 s before its own exit code: recorded", 0xC0000005u, false, 90'000u, true },
    { "post-dump release, hang captured, exit 1: not recorded", 1u, true, 5'000u, false, true },
    { "post-dump release, heartbeat stalled 20 s, exit 1: not recorded", 1u, true, 5'000u, false, false, 20.0 },
    { "post-dump release, closed as not responding: not recorded", 0xCFFFFFFFu, true, 5'000u, false },
    { "post-dump release, hang captured, its own exit code: recorded", 0xC0000005u, true, 5'000u, true, true },
  };

  for (const auto& c : cases) {
    const auto outBase = MakeTempDir(L"skydiag_helper_released_then_abnormal_exit");
    ClearLog(outBase);

    auto shared = MakeSharedLayout();
    shared->header.crash_seq = 2u;
    shared->header.crash.exception_code = 0xC0000005u;
    shared->header.crash.exception_addr = 0x12345678u;
    shared->header.crash.faulting_tid = 4242u;
    shared->header.state_flags = 0u;  // thawed when it was released
    shared->header.qpc_freq = QpcFrequency();

    auto child = LaunchSleepingChildProcess();
    auto proc = MakeAttachedProcessForChild(child, shared.get());
    HelperConfig cfg = MakeTestConfig();
    cfg.enableCleanExitEvidenceQuarantine = true;
    cfg.enableWerDumpFallbackHint = true;

    skydiag::helper::internal::HelperLoopState state{};
    state.crashCaptured.capturedInfo =
      skydiag::helper::internal::BuildCrashEventInfo(0xC0000005u, 0x12345678u, 4242u, skydiag::kState_Frozen);
    state.crashCaptured.capturedInfo.crashSeq = 2u;
    state.crashCaptured.releasedCrashSeq = 2u;
    state.crashCaptured.releasedOnBriefHeartbeat = c.releasedOnBriefHeartbeat;
    state.crashCaptured.releasedCrashTick64 = GetTickCount64() - c.releasedAgoMs;
    state.hangState.hangCapturedThisEpisode = c.hangCaptured;

    shared->header.last_heartbeat_qpc =
      QpcNow() - static_cast<std::uint64_t>(c.heartbeatAgeSec * static_cast<double>(shared->header.qpc_freq));
    TerminateWithExitCode(child, c.exitCode);
    Require(HandleProcessExitTick(cfg, proc, outBase, &state), c.name);

    const bool evidence = HasFileWithPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_");
    const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
    if (evidence != c.expectEvidence) {
      std::fprintf(stderr, "case: %s\n%s\n", c.name, log.c_str());
    }
    Require(evidence == c.expectEvidence, c.name);
    Require(!HasFileWithPrefix(outBase, L"SkyrimDiag_CleanExitEvidence_"), c.name);
    if (c.expectEvidence) {
      const auto record = ReadAllTextUtf8(
        FindSingleFileByPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_", L".json"));
      AssertContains(record, "\"reason\": \"released_fault_followed_by_abnormal_exit\"", c.name);
      AssertContains(record, "\"crash_seq\": 2", c.name);
      AssertContains(record, "\"faulting_tid\": 4242", c.name);
      AssertContains(log, "recording it after all", c.name);
      // A crash is on record, so no hint claims there was none.
      Require(!FileExists(outBase / "SkyrimDiag_WER_LocalDumps_Hint.txt"), c.name);
    } else {
      AssertContains(log, "already released as a handled exception", c.name);
    }

    TerminateChildProcess(&child);
    std::filesystem::remove_all(outBase);
  }
}

// After the game stopped responding, a non-zero exit with no crash on record
// is a frozen game being closed: the abnormal-exit WER hint (a plugin's error
// dialog, WER LocalDumps) does not apply. It still does after a dialog at the
// hang capture, for an NTSTATUS exit code, while the heartbeat is fresh, and
// when the hang capture was held back because the window still answered.
void TestHandleProcessExitTick_AbnormalExitHintOnlyForAResponsiveGame()
{
  enum class Suppressed
  {
    kNone,
    kNotForeground,
    kForegroundGrace,
    kForegroundResponsive,
  };
  struct Case
  {
    const char* name;
    DWORD exitCode;
    bool hangCaptured;
    bool dialogSeen;
    std::uint32_t stateFlags;
    double heartbeatAgeSec;
    bool expectHint;
    Suppressed suppressed = Suppressed::kNone;
  };
  const Case cases[] = {
    { "hang captured, exit 1: no hint", 1u, true, false, 0u, 0.5, false },
    { "responsive, exit 1: hint", 1u, false, false, 0u, 0.5, true },
    { "dialog at the hang capture, exit 3: hint", 3u, true, true, 0u, 30.0, true },
    { "fail-fast exit code after a hang: hint", 0xC0000409u, true, false, 0u, 30.0, true },
    { "heartbeat stalled 20 s, exit 1: no hint", 1u, false, false, 0u, 20.0, false },
    { "loading, heartbeat 20 s old, exit 1: hint", 1u, false, false, skydiag::kState_Loading, 20.0, true },
    // A plugin's error dialog keeps the window answering while the heartbeat
    // stops; with the game in the background the hang capture is held back,
    // so the dialog is never seen.
    { "capture held back in the background, heartbeat stalled 60 s, exit 1: hint",
      1u, false, false, 0u, 60.0, true, Suppressed::kNotForeground },
    { "capture held back in the foreground grace, heartbeat stalled 60 s, exit 1: hint",
      1u, false, false, 0u, 60.0, true, Suppressed::kForegroundGrace },
    { "capture held back for an answering window, heartbeat stalled 60 s, exit 1: hint",
      1u, false, false, 0u, 60.0, true, Suppressed::kForegroundResponsive },
    { "hang captured after a held-back capture, exit 1: no hint",
      1u, true, false, 0u, 60.0, false, Suppressed::kNotForeground },
    // Windows' "not responding" close ends the program with 0xCFFFFFFF.
    { "closed as not responding after a hang capture: no hint", 0xCFFFFFFFu, true, false, 0u, 30.0, false },
    { "closed as not responding before the hang threshold: no hint", 0xCFFFFFFFu, false, false, 0u, 6.0, false },
    { "closed as not responding with a dialog at the hang capture: hint", 0xCFFFFFFFu, true, true, 0u, 30.0, true },
  };

  for (const auto& c : cases) {
    const auto outBase = MakeTempDir(L"skydiag_helper_abnormal_exit_hint");
    ClearLog(outBase);

    auto shared = MakeSharedLayout();
    shared->header.qpc_freq = QpcFrequency();
    shared->header.state_flags = c.stateFlags;
    auto child = LaunchSleepingChildProcess();
    auto proc = MakeAttachedProcessForChild(child, shared.get());
    HelperConfig cfg = MakeTestConfig();
    cfg.enableWerDumpFallbackHint = true;
    skydiag::helper::internal::HelperLoopState state{};
    state.hangState.hangCapturedThisEpisode = c.hangCaptured;
    state.hangState.modalDialogSeenThisEpisode = c.dialogSeen;
    state.hangState.hangSuppressedNotForegroundThisEpisode = c.suppressed == Suppressed::kNotForeground;
    state.hangState.hangSuppressedForegroundGraceThisEpisode = c.suppressed == Suppressed::kForegroundGrace;
    state.hangState.hangSuppressedForegroundResponsiveThisEpisode = c.suppressed == Suppressed::kForegroundResponsive;

    shared->header.last_heartbeat_qpc =
      QpcNow() - static_cast<std::uint64_t>(c.heartbeatAgeSec * static_cast<double>(shared->header.qpc_freq));
    TerminateWithExitCode(child, c.exitCode);
    Require(HandleProcessExitTick(cfg, proc, outBase, &state), c.name);

    const auto hintPath = outBase / "SkyrimDiag_WER_LocalDumps_Hint.txt";
    const bool hint = FileExists(hintPath);
    const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
    if (hint != c.expectHint) {
      std::fprintf(stderr, "case: %s\n%s\n", c.name, log.c_str());
    }
    Require(hint == c.expectHint, c.name);
    if (c.expectHint) {
      AssertContains(ReadAllTextUtf8(hintPath), "This is not a failed capture.", c.name);
      Require(log.find("closed while not responding") == std::string::npos, c.name);
      Require(log.find("stopped responding and then exited") == std::string::npos, c.name);
    } else {
      Require(log.find("no crash dump was attempted") == std::string::npos, c.name);
      if (c.exitCode == 0xCFFFFFFFu) {
        AssertContains(log, "closed while not responding", c.name);
        AssertContains(log, "closed by Windows as not responding", c.name);
      } else {
        // Crash Logger also ends a crash with exit code 1: not called a close.
        Require(log.find("closed while not responding") == std::string::npos, c.name);
        AssertContains(log, "stopped responding and then exited", c.name);
        AssertContains(log, "crash-*.log", c.name);
      }
    }

    TerminateChildProcess(&child);
    std::filesystem::remove_all(outBase);
  }
}

// A crash whose dump could not be written leaves the dump-failure WER hint.
// The exit path overwrote it with the abnormal-exit hint ("This is not a
// failed capture") and reported the fault as published after the last poll.
void TestHandleProcessExitTick_KeepsTheDumpFailureHint()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_dump_failure_hint");
  ClearLog(outBase);

  auto shared = MakeSharedLayout();
  shared->header.crash_seq = 2u;
  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.state_flags = 0u;

  auto child = LaunchSleepingChildProcess();
  auto proc = MakeAttachedProcessForChild(child, shared.get());
  HelperConfig cfg = MakeTestConfig();
  cfg.enableWerDumpFallbackHint = true;
  WriteWerFallbackHint(outBase, WerFallbackReason::kDumpWriteFailed, 0u);

  skydiag::helper::internal::HelperLoopState state{};
  state.crashCaptured.capturedInfo.crashSeq = 2u;
  state.crashCaptured.dumpWriteFailedCrashSeq = 2u;
  state.crashCaptured.dumpWriteFailedProcessExited = false;

  TerminateWithExitCode(child, 1u);
  Require(HandleProcessExitTick(cfg, proc, outBase, &state), "Process exit tick must handle the exit");

  const auto hint = ReadAllTextUtf8(outBase / "SkyrimDiag_WER_LocalDumps_Hint.txt");
  AssertContains(hint, "could not write its dump", "The dump-failure hint stays");
  Require(hint.find("This is not a failed capture.") == std::string::npos, "It is not replaced by the abnormal-exit hint");
  const auto evidence = ReadAllTextUtf8(
    FindSingleFileByPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_", L".json"));
  AssertContains(
    evidence,
    "\"reason\": \"committed_fault_dump_write_failed\"",
    "The post-exit record says the dump write failed");
  AssertContains(
    ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log"),
    "keeping its WER LocalDumps hint",
    "Keeping the hint is logged");

  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

// End to end: the game exits (code 1) while the early thread-dump check runs.
// Its address space is gone, so no dump is attempted; the crash is recorded as
// a failed dump, and the exit keeps that hint and says why in its metadata.
void TestThreadDumpFaultOfAnExitedGame_IsRecordedAsADumpFailure()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_exited_before_dump");
  ClearLog(outBase);

  auto shared = MakeSharedLayout();
  shared->header.qpc_freq = QpcFrequency();
  shared->header.last_heartbeat_qpc = QpcNow();
  shared->header.state_flags = skydiag::kState_Frozen;
  shared->header.crash.exception_code = 0xE06D7363u;
  shared->header.crash_seq = 2u;

  auto child = LaunchSleepingChildProcess();
  auto proc = MakeAttachedProcessForChild(child, shared.get());
  proc.crashEvent = CreateEventW(nullptr, TRUE, TRUE, nullptr);
  Require(proc.crashEvent != nullptr, "CreateEventW failed");

  HelperConfig cfg = MakeTestConfig();
  cfg.enableWerDumpFallbackHint = true;
  skydiag::helper::internal::HelperLoopState state{};

  TerminateWithExitCode(child, 1u);
  NoteCrashLoggerThreadDumpHotkeyPressed(GetTickCount64());
  const bool handled = HandleCrashEventTickForState(cfg, proc, outBase, &state);
  NoteCrashLoggerThreadDumpHotkeyPressed(0);
  Require(handled && !state.crashCaptured.latched, "The event is consumed without a capture");
  Require(
    state.crashCaptured.dumpWriteFailedCrashSeq == 2u && state.crashCaptured.dumpWriteFailedProcessExited,
    "The crash is recorded as a dump that could not be written after the game exited");
  Require(state.crashCaptured.releasedCrashSeq == 0u, "A crash of an exited game is not released as handled");

  Require(HandleProcessExitTick(cfg, proc, outBase, &state), "Process exit tick must handle the exit");

  Require(!HasDumpFile(outBase), "No dump file is left behind");
  AssertContains(
    ReadAllTextUtf8(outBase / "SkyrimDiag_WER_LocalDumps_Hint.txt"),
    "could not write its dump",
    "The exit keeps the dump-failure hint");
  const auto evidence = ReadAllTextUtf8(
    FindSingleFileByPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_", L".json"));
  AssertContains(
    evidence,
    "\"reason\": \"committed_fault_dump_write_failed_process_exited\"",
    "The post-exit record says the game exited before its dump");
  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(log, "before a crash dump could be written", "Skipping the dead-process dump is logged");
  // An attempted write on the dead process fails the same way (empty file,
  // deleted), so only the attempt's own log line tells the two paths apart.
  Require(log.find("Crash dump attempt") == std::string::npos, "No dump write is attempted");
  AssertContains(
    log, "Crash dump failed: the game process had already exited", "The skipped write gives the exit as its reason");

  CloseHandle(proc.crashEvent);
  proc.crashEvent = nullptr;
  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

// ADR-0022: one blackbox event of the plugin.
void PutEvent(skydiag::SharedLayout* shared, skydiag::EventType type, double secondsAfterStart, std::uint64_t a)
{
  const std::uint32_t index = shared->header.write_index++;
  auto& e = shared->events[index % shared->header.capacity];
  e.seq = index * 2u;
  e.type = static_cast<std::uint16_t>(type);
  e.qpc = shared->header.start_qpc + static_cast<std::uint64_t>(secondsAfterStart * shared->header.qpc_freq);
  e.payload.a = a;
}

// The close request the newest crash came after, from the snapshot the helper
// takes when the crash event comes.
void TestFindForcedCloseInSnapshot()
{
  using skydiag::helper::internal::FindForcedCloseInSnapshot;
  constexpr auto kAltF4 = static_cast<std::uint64_t>(skydiag::CloseRequestKind::kAltF4);
  {
    auto shared = MakeSharedLayout();
    PutEvent(shared.get(), skydiag::EventType::kHeartbeat, 1.0, 0u);
    PutEvent(shared.get(), skydiag::EventType::kCloseRequest, 120.0, kAltF4);
    PutEvent(shared.get(), skydiag::EventType::kCrash, 120.8, 0xC0000005u);
    const auto match = FindForcedCloseInSnapshot(shared.get(), sizeof(skydiag::SharedLayout));
    Require(match.kind == skydiag::CloseRequestKind::kAltF4, "Alt+F4 0.8 s before the crash");
    Require(match.msBeforeCrash > 799.0 && match.msBeforeCrash < 801.0, "0.8 s");
  }
  {
    auto shared = MakeSharedLayout();
    PutEvent(shared.get(), skydiag::EventType::kCloseRequest, 100.0, kAltF4);
    PutEvent(shared.get(), skydiag::EventType::kCrash, 111.0, 0xC0000005u);
    Require(!FindForcedCloseInSnapshot(shared.get(), sizeof(skydiag::SharedLayout)).matched(), "11 s is too long");
  }
  {
    // ADR-0022 (2026-11-17): after qqq the shutdown under MO2's usvfs took
    // over two minutes; a crash in it is still a forced-close error, and the
    // WM_CLOSEs the game sends itself meanwhile do not push the flag out.
    auto shared = MakeSharedLayout();
    PutEvent(shared.get(), skydiag::EventType::kCloseRequest, 100.0,
      static_cast<std::uint64_t>(skydiag::CloseRequestKind::kGameQuit));
    for (int i = 0; i < 20; ++i) {
      PutEvent(shared.get(), skydiag::EventType::kCloseRequest, 101.0 + i,
        static_cast<std::uint64_t>(skydiag::CloseRequestKind::kCloseMessage));
    }
    PutEvent(shared.get(), skydiag::EventType::kCrash, 230.0, 0xC0000005u);
    const auto match = FindForcedCloseInSnapshot(shared.get(), sizeof(skydiag::SharedLayout));
    Require(match.kind == skydiag::CloseRequestKind::kGameQuit, "qqq 130 s before the crash");
    Require(match.msBeforeCrash > 129999.0 && match.msBeforeCrash < 130001.0, "130 s");
    Require(skydiag::helper::internal::DescribeForcedCloseForLog(match) ==
              L"crash followed a close request (quit from the game's menu) 130.0 s earlier",
      "the helper log line");
  }
  {
    // An entry the snapshot could not copy stably (odd seq) is skipped.
    auto shared = MakeSharedLayout();
    PutEvent(shared.get(), skydiag::EventType::kCloseRequest, 100.0, kAltF4);
    shared->events[0].seq = 1u;
    PutEvent(shared.get(), skydiag::EventType::kCrash, 100.5, 0xC0000005u);
    Require(!FindForcedCloseInSnapshot(shared.get(), sizeof(skydiag::SharedLayout)).matched(), "unstable entry");
  }
  {
    auto shared = MakeSharedLayout();
    PutEvent(shared.get(), skydiag::EventType::kCloseRequest, 100.0, kAltF4);
    PutEvent(shared.get(), skydiag::EventType::kCrash, 100.5, 0xC0000005u);
    shared->header.magic = 0u;
    Require(!FindForcedCloseInSnapshot(shared.get(), sizeof(skydiag::SharedLayout)).matched(), "not a blackbox");
    Require(!FindForcedCloseInSnapshot(nullptr, 0u).matched(), "no snapshot");
  }
}

// ADR-0045: the plugin marks a fault on one of Crash Logger's own threads by
// pushing kCrashOnCrashLoggerThread just before that fault's kCrash event.
void TestIsCrashOnCrashLoggerThreadInSnapshot()
{
  using skydiag::helper::internal::CrashEventInfo;
  using skydiag::helper::internal::IsCrashOnCrashLoggerThreadInSnapshot;
  constexpr std::uint32_t kTid = 25280u;
  constexpr std::uint32_t kCode = 0xC0000005u;
  constexpr std::uint64_t kAddress = 0x7FFC87FD8195u;
  const auto put = [](skydiag::SharedLayout* shared, skydiag::EventType type, std::uint32_t tid,
                      std::uint64_t code, std::uint64_t address) {
    const std::uint32_t index = shared->header.write_index++;
    auto& e = shared->events[index % shared->header.capacity];
    e.seq = index * 2u;
    e.type = static_cast<std::uint16_t>(type);
    e.tid = tid;
    e.payload.a = code;
    e.payload.b = address;
  };
  CrashEventInfo info{};
  info.exceptionCode = kCode;
  info.exceptionAddr = kAddress;
  info.faultingTid = kTid;
  const auto marked = [&](skydiag::SharedLayout* shared) {
    return IsCrashOnCrashLoggerThreadInSnapshot(shared, sizeof(skydiag::SharedLayout), info);
  };
  {
    auto shared = MakeSharedLayout();
    put(shared.get(), skydiag::EventType::kCrashOnCrashLoggerThread, kTid, kCode, kAddress);
    put(shared.get(), skydiag::EventType::kHeartbeat, 1u, 0u, 0u);
    put(shared.get(), skydiag::EventType::kCrash, kTid, kCode, kAddress);
    put(shared.get(), skydiag::EventType::kHeartbeat, 1u, 0u, 0u);
    Require(marked(shared.get()), "the marker just before the crash's event");
  }
  {
    auto shared = MakeSharedLayout();
    put(shared.get(), skydiag::EventType::kCrash, kTid, kCode, kAddress);
    Require(!marked(shared.get()), "a crash without the marker");
  }
  {
    // A snapshot taken after the publish and the marker, before the Crash
    // event was pushed.
    auto shared = MakeSharedLayout();
    put(shared.get(), skydiag::EventType::kCrash, kTid, kCode, kAddress);
    put(shared.get(), skydiag::EventType::kCrashOnCrashLoggerThread, kTid, kCode, kAddress);
    Require(marked(shared.get()), "the marker before its Crash event is pushed");
  }
  {
    // A marker for an earlier fault at the same place does not mark this one.
    auto shared = MakeSharedLayout();
    put(shared.get(), skydiag::EventType::kCrashOnCrashLoggerThread, kTid, kCode, kAddress);
    put(shared.get(), skydiag::EventType::kCrash, kTid, kCode, kAddress);
    put(shared.get(), skydiag::EventType::kCrash, kTid, kCode, kAddress);
    Require(!marked(shared.get()), "an earlier fault's marker");
  }
  {
    auto shared = MakeSharedLayout();
    put(shared.get(), skydiag::EventType::kCrashOnCrashLoggerThread, kTid + 1u, kCode, kAddress);
    put(shared.get(), skydiag::EventType::kCrashOnCrashLoggerThread, kTid, kCode, kAddress + 8u);
    put(shared.get(), skydiag::EventType::kCrash, kTid, kCode, kAddress);
    Require(!marked(shared.get()), "a marker of another thread or address");
  }
  {
    auto shared = MakeSharedLayout();
    put(shared.get(), skydiag::EventType::kCrashOnCrashLoggerThread, kTid, kCode, kAddress);
    put(shared.get(), skydiag::EventType::kCrash, kTid, kCode, kAddress);
    shared->events[0].seq = 1u;
    Require(!marked(shared.get()), "an entry the snapshot could not copy stably");
    shared->events[0].seq = 0u;
    Require(marked(shared.get()), "the same entry copied stably");
    shared->header.magic = 0u;
    Require(!marked(shared.get()), "not a blackbox");
    Require(!IsCrashOnCrashLoggerThreadInSnapshot(nullptr, 0u, info), "no snapshot");
  }
}

// End to end: a close request, and requestSeconds + crashAfterSeconds an
// access violation while the game still runs. The dump is written and kept
// as a crash, but no viewer is opened or queued for the game's exit.
void ExpectForcedCloseCrashSkipsTheViewer(
  skydiag::CloseRequestKind kind,
  double requestSeconds,
  double crashAfterSeconds,
  std::string_view skipLine)
{
  const auto outBase = MakeTempDir(L"skydiag_helper_forced_close");
  ClearLog(outBase);

  auto shared = MakeSharedLayout();
  shared->header.state_flags = skydiag::kState_Frozen;
  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.crash.exception_addr = 0x7FF7055F0000ull;
  shared->header.crash_seq = 2u;
  PutEvent(shared.get(), skydiag::EventType::kCloseRequest, requestSeconds, static_cast<std::uint64_t>(kind));
  PutEvent(shared.get(), skydiag::EventType::kCrash, requestSeconds + crashAfterSeconds, 0xC0000005u);

  auto child = LaunchSleepingChildProcess();
  shared->header.crash.faulting_tid = child.pi.dwThreadId;
  // The faulting thread's real registers, as the plugin hands them over. An
  // all-zero context for a thread that exists makes Windows Server 2022's
  // dbghelp fail the dump with 0x800706F8 on AMX hosts (CI only; see the
  // v0.2.60-rc3 XSTATE fix), which no real crash produces.
  CONTEXT faultContext{};
  faultContext.ContextFlags = CONTEXT_FULL;
  const HANDLE faultThread =
    OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, child.pi.dwThreadId);
  Require(faultThread != nullptr, "OpenThread failed");
  Require(SuspendThread(faultThread) != static_cast<DWORD>(-1), "SuspendThread failed");
  const bool gotContext = GetThreadContext(faultThread, &faultContext) != FALSE;
  Require(ResumeThread(faultThread) != static_cast<DWORD>(-1), "ResumeThread failed");
  CloseHandle(faultThread);
  Require(gotContext, "GetThreadContext failed");
  shared->header.crash.context = faultContext;
  shared->header.crash.exception_record.ExceptionCode = 0xC0000005u;
  shared->header.crash.exception_record.ExceptionAddress = reinterpret_cast<PVOID>(0x7FF7055F0000ull);
  auto proc = MakeAttachedProcessForChild(child, shared.get());
  proc.crashEvent = CreateEventW(nullptr, TRUE, TRUE, nullptr);
  Require(proc.crashEvent != nullptr, "CreateEventW failed");

  HelperConfig cfg = MakeTestConfig();
  cfg.autoOpenViewerOnCrash = true;
  cfg.autoOpenCrashOnlyIfProcessExited = true;
  skydiag::helper::internal::HelperLoopState state{};

  Require(HandleCrashEventTickForState(cfg, proc, outBase, &state), "The crash event is handled");
  Require(state.crashCaptured.latched, "The crash is kept");
  Require(state.crashCaptured.forcedClose.kind == kind, "It followed the close request");
  Require(HasDumpFile(outBase), "Its dump is written");
  Require(state.pendingCrashViewerDumpPath.empty(), "No viewer is queued for the exit");
  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(log, std::string(skipLine), "The skip is logged");
  Require(log.find("deferring viewer") == std::string::npos, "No viewer deferred");
  Require(log.find("Auto-opened DumpTool viewer") == std::string::npos, "No viewer opened");
  // Retention counts these apart from the real crashes, by this mark.
  const auto manifestText = ReadAllTextUtf8(FindSingleFileByPrefix(outBase, L"SkyrimDiag_Incident_Crash_", L".json"));
  AssertContains(manifestText, "\"forced_close\": true", "The manifest says it was an error of a game being closed");
  Require(skydiag::helper::IsForcedCloseCrashManifest(manifestText), "as retention reads it");
  // ADR-0029: the display drivers' errors since the game started, beside the dump.
  const auto dumpFile = FindSingleFileByPrefix(outBase, L"SkyrimDiag_Crash_", L".dmp");
  const auto driverEvents = nlohmann::json::parse(
    ReadAllTextUtf8(dumpFile.parent_path() / (dumpFile.stem().wstring() + L"_GpuDriverEvents.json")));
  Require(driverEvents["version"] == 1 && driverEvents["events"].is_array() && driverEvents["since_unix"] > 0,
    "The driver events of the game's session are written beside the crash dump");
  AssertContains(log, "Graphics driver events since the game started:", "and logged");

  CloseHandle(proc.crashEvent);
  proc.crashEvent = nullptr;
  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

void TestForcedCloseCrash_SkipsTheViewer()
{
  // The 2026-10-26 case: Alt+F4 and 0.8 s later the access violation.
  ExpectForcedCloseCrashSkipsTheViewer(skydiag::CloseRequestKind::kAltF4, 120.0, 0.8,
    "Skipped viewer auto-open: crash followed a close request (Alt+F4) 0.8 s earlier.");
  // ADR-0022 (2026-11-17): qqq, and the crash 130 s into a slow shutdown.
  ExpectForcedCloseCrashSkipsTheViewer(skydiag::CloseRequestKind::kGameQuit, 100.0, 130.0,
    "Skipped viewer auto-open: crash followed a close request (quit from the game's menu) 130.0 s earlier.");
}

void TestPreservedFilteredDump_DoesNotKeepCaptureLatch()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_false_positive_preserve_no_latch");
  ClearLog(outBase);

  const auto dumpPath = outBase / "SkyrimDiag_Crash_20260315_140000_001.dmp";
  const auto reportPath = outBase / "SkyrimDiag_Crash_20260315_140000_001_SkyrimDiagReport.txt";
  const auto pluginScanPath = outBase / "SkyrimDiag_Crash_20260315_140000_001_PluginScan.json";
  WriteAllTextUtf8(dumpPath, "filtered dump");
  WriteAllTextUtf8(reportPath, "filtered report");
  WriteAllTextUtf8(pluginScanPath, "filtered plugin scan");

  HelperConfig cfg = MakeTestConfig();
  cfg.preserveFilteredCrashDumps = true;
  skydiag::helper::AttachedProcess proc{};
  skydiag::helper::internal::HelperLoopState state{};
  state.crashCaptured.latched = true;
  state.crashCaptured.capturedInfo =
    skydiag::helper::internal::BuildCrashEventInfo(
      0xC0000005u,
      0x87654321u,
      77u,
      skydiag::kState_Frozen);
  state.crashCaptured.capturedInfo.crashSeq = 2u;
  state.capturedCrashDumpPath = dumpPath.wstring();
  state.pendingCrashViewerDumpPath = dumpPath.wstring();

  CleanupCrashArtifactsAfterZeroExit(cfg, proc, outBase, &state);

  Require(FileExists(dumpPath), "PreserveFilteredCrashDumps must keep the filtered dump file");
  Require(!FileExists(reportPath), "PreserveFilteredCrashDumps must remove derived reports");
  Require(!FileExists(pluginScanPath), "PreserveFilteredCrashDumps must remove plugin-scan sidecars");
  Require(!state.crashCaptured.latched, "Preserved filtered dump must not block a later real CTD capture");
  Require(state.capturedCrashDumpPath.empty(), "Preserved filtered dump must detach from active crash state");
  Require(state.pendingCrashViewerDumpPath.empty(), "Preserved filtered dump must not auto-open as a real CTD");

  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(log, "without keeping the crashCaptured latch", "Preserve behavior must be explicit in helper log");

  const auto evidencePath = FindSingleFileByPrefix(
    outBase,
    L"SkyrimDiag_CleanExitEvidence_",
    L".json");
  const auto evidence = ReadAllTextUtf8(evidencePath);
  AssertContains(
    evidence,
    "strong_fault_published_but_process_exited_zero_dump_preserved",
    "Preserved filtered dump must have a preservation-specific reason");
  AssertContains(evidence, "\"dump_preserved\": true", "Preserved dump state must be explicit");
  Require(
    evidence.find("Set PreserveFilteredCrashDumps=1") == std::string::npos,
    "Evidence must not tell the user to enable an option that is already active");

  // Cleanup is idempotent after the latch clears and must not create another
  // metadata record for the same captured generation.
  CleanupCrashArtifactsAfterZeroExit(cfg, proc, outBase, &state);
  Require(
    FindSingleFileByPrefix(outBase, L"SkyrimDiag_CleanExitEvidence_", L".json") == evidencePath,
    "Repeated cleanup must not duplicate clean-exit evidence");

  std::filesystem::remove_all(outBase);
}

// Without a durable pending_delete record the filtered dump is the fail-safe
// and is kept (ShouldPreserveFilteredDump): here no record can be written,
// as the output folder is a file.
void TestCleanExitDumpIsKeptWhenThePendingRecordFails()
{
  const auto root = MakeTempDir(L"skydiag_clean_exit_pending_failure");
  const auto blockedOutBase = root / L"not_a_directory";
  WriteAllTextUtf8(blockedOutBase, "blocks the evidence record");
  const auto dumpPath = root / L"dumps" / L"SkyrimDiag_Crash_20260315_150000_002.dmp";
  std::filesystem::create_directories(dumpPath.parent_path());
  WriteAllTextUtf8(dumpPath, "filtered dump");

  HelperConfig cfg = MakeTestConfig();
  cfg.enableCleanExitEvidenceQuarantine = true;
  skydiag::helper::AttachedProcess proc{};
  skydiag::helper::internal::HelperLoopState state{};
  state.crashCaptured.latched = true;
  state.crashCaptured.capturedInfo =
    skydiag::helper::internal::BuildCrashEventInfo(0xC0000005u, 0xABCDEF01u, 88u, skydiag::kState_Frozen);
  state.crashCaptured.capturedInfo.crashSeq = 2u;
  state.capturedCrashDumpPath = dumpPath.wstring();

  CleanupCrashArtifactsAfterZeroExit(cfg, proc, blockedOutBase, &state);
  Require(FileExists(dumpPath), "Without a durable pending record the filtered dump must be kept");
  std::filesystem::remove_all(root);
}

void TestCleanExitDumpDeletionFailureIsRecordedAsPreserved()
{
  const auto outBase = MakeTempDir(L"skydiag_clean_exit_delete_failure");
  ClearLog(outBase);
  const auto dumpPath = outBase / "SkyrimDiag_Crash_20260315_150000_001.dmp";
  WriteAllTextUtf8(dumpPath, "locked filtered dump");

  HANDLE lockedDump = CreateFileW(
    dumpPath.c_str(),
    GENERIC_READ,
    FILE_SHARE_READ,
    nullptr,
    OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL,
    nullptr);
  Require(lockedDump != INVALID_HANDLE_VALUE, "Failed to lock filtered dump against deletion");

  HelperConfig cfg = MakeTestConfig();
  cfg.enableCleanExitEvidenceQuarantine = true;
  skydiag::helper::AttachedProcess proc{};
  skydiag::helper::internal::HelperLoopState state{};
  state.crashCaptured.latched = true;
  state.crashCaptured.capturedInfo =
    skydiag::helper::internal::BuildCrashEventInfo(
      0xC0000005u,
      0xABCDEF01u,
      88u,
      skydiag::kState_Frozen);
  state.crashCaptured.capturedInfo.crashSeq = 2u;
  state.capturedCrashDumpPath = dumpPath.wstring();

  CleanupCrashArtifactsAfterZeroExit(cfg, proc, outBase, &state);
  Require(FileExists(dumpPath), "A dump whose deletion failed must remain on disk");
  Require(!state.crashCaptured.latched, "Deletion failure must not keep the active capture latch");

  const auto evidencePath = FindSingleFileByPrefix(
    outBase,
    L"SkyrimDiag_CleanExitEvidence_",
    L".json");
  const auto evidence = ReadAllTextUtf8(evidencePath);
  AssertContains(
    evidence,
    "\"dump_state\": \"delete_failed\"",
    "Evidence must report the observed deletion failure");
  AssertContains(
    evidence,
    "\"dump_preserved\": true",
    "Deletion failure must never claim that the dump was discarded");
  AssertContains(
    evidence,
    "\"dump_filename\": \"SkyrimDiag_Crash_20260315_150000_001.dmp\"",
    "Evidence must identify the retained dump without exposing an absolute path");

  CloseHandle(lockedDump);
  std::filesystem::remove_all(outBase);
}

void TestEtwStopFailureRetriesThenConfirmsCancellation()
{
  const auto outBase = MakeTempDir(L"skydiag_etw_cleanup_retry");
  ClearLog(outBase);

  HelperConfig cfg = MakeTestConfig();
  cfg.etwWprExe = CurrentExecutablePath().wstring();
  cfg.enableIncidentManifest = false;

  PendingCrashEtwCapture pending{};
  pending.active = true;
  pending.etwPath = outBase / "synthetic.etl";
  pending.startedAtTick64 = 0;
  pending.captureSeconds = 1u;
  skydiag::helper::AttachedProcess proc{};

  MaybeStopPendingCrashEtwCapture(
    cfg,
    proc,
    outBase,
    /*force=*/true,
    &pending);
  Require(!pending.active, "Confirmed wpr -cancel must clear the active crash ETW state");
  Require(!pending.cleanupPending, "Confirmed wpr -cancel must clear cleanup-pending state");
  Require(pending.stopAttempts == 3u, "Crash ETW cleanup must exhaust its bounded stop retries");

  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(
    log,
    "WPR cancellation was confirmed",
    "Crash ETW cleanup must log confirmed cancellation instead of forgetting the session");
  ShutdownRetentionWorker();
  std::filesystem::remove_all(outBase);
}

// wpr -stop and -cancel both fail (here: there is no wpr). The main loop must
// not call wpr again on every tick; a forced cleanup still tries once.
void TestEtwCleanupThatCannotSucceedStopsRetrying()
{
  const auto outBase = MakeTempDir(L"skydiag_etw_cleanup_fails");
  ClearLog(outBase);

  HelperConfig cfg = MakeTestConfig();
  cfg.etwWprExe = (outBase / L"no-such-wpr.exe").wstring();
  cfg.enableIncidentManifest = false;

  PendingCrashEtwCapture pending{};
  pending.active = true;
  pending.etwPath = outBase / "synthetic.etl";
  pending.startedAtTick64 = 0;
  pending.captureSeconds = 1u;
  skydiag::helper::AttachedProcess proc{};
  const auto tick = [&](bool force) {
    pending.nextCleanupAttemptTick64 = 0;  // the retry delay is over
    MaybeStopPendingCrashEtwCapture(cfg, proc, outBase, force, &pending);
  };
  const auto cancels = [&] {
    const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
    std::size_t count = 0;
    for (auto at = log.find("cleanup remains unconfirmed"); at != std::string::npos;
         at = log.find("cleanup remains unconfirmed", at + 1)) {
      ++count;
    }
    return count;
  };

  for (int i = 0; i < 10; ++i) {
    tick(/*force=*/false);
  }
  Require(pending.stopAttempts == 3u, "the stop is retried a bounded number of times");
  Require(cancels() == 1u, "wpr -cancel runs once while the game runs, not on every tick");
  tick(/*force=*/true);
  Require(cancels() == 2u, "a forced cleanup tries once more");
  ShutdownRetentionWorker();
  std::filesystem::remove_all(outBase);
}

void TestEtwStopExitZeroRequiresNonEmptyArtifact()
{
  const auto outBase = MakeTempDir(L"skydiag_etw_artifact_readback");
  HelperConfig cfg = MakeTestConfig();
  cfg.etwWprExe = CurrentExecutablePath().wstring();

  std::wstring err;
  const auto missingPath = outBase / L"exit0-no-file.etl";
  Require(
    !StopEtwCaptureToPath(cfg, outBase, missingPath, &err),
    "wpr exit 0 without an ETL file must not be reported as written");
  Require(
    err.find(L"did not create the ETL file") != std::wstring::npos,
    "Missing ETL readback failure must explain that no artifact was created");

  const auto emptyPath = outBase / L"exit0-empty.etl";
  Require(
    !StopEtwCaptureToPath(cfg, outBase, emptyPath, &err),
    "wpr exit 0 with an empty ETL file must not be reported as written");
  Require(
    err.find(L"empty or unreadable") != std::wstring::npos,
    "Empty ETL readback failure must identify the unusable artifact");

  const auto validPath = outBase / L"exit0-valid.etl";
  Require(
    StopEtwCaptureToPath(cfg, outBase, validPath, &err),
    "wpr exit 0 with a non-empty ETL file must be accepted");
  Require(err.empty(), "Successful ETL readback must clear the prior failure");
  Require(
    std::filesystem::file_size(validPath) > 0u,
    "Accepted ETL artifact must be non-empty");

  const auto stalePath = outBase / L"exit0-stale.etl";
  constexpr const char* kStalePayload = "stale etl from a prior capture";
  WriteAllTextUtf8(stalePath, kStalePayload);
  Require(
    !StopEtwCaptureToPath(cfg, outBase, stalePath, &err),
    "wpr exit 0 without changing a pre-existing ETL must not report a fresh artifact");
  Require(
    err.find(L"pre-existing ETL file was unchanged") != std::wstring::npos,
    "Stale ETL rejection must explain that freshness could not be confirmed");
  Require(
    ReadAllTextUtf8(stalePath) == kStalePayload,
    "Stale ETL freshness validation must not destroy the prior artifact");

  std::filesystem::remove_all(outBase);
}

}  // namespace

// The decision alone: alive for a minute after the crash was kept and the
// heartbeat advancing in six consecutive five-second windows.
void TestLateRecoveryNeedsAMinuteOfAdvancingHeartbeat()
{
  using skydiag::helper::internal::AdvanceLateRecovery;
  using skydiag::helper::internal::LateRecoveryState;
  using skydiag::helper::internal::StartLateRecovery;

  LateRecoveryState s{};
  Require(!AdvanceLateRecovery(&s, 100'000, 1), "Not started: never releases");

  StartLateRecovery(&s, 1'000, 100);
  std::uint64_t now = 1'000;
  std::uint64_t hb = 100;
  for (int i = 0; i < 6; ++i) {
    now += 5'000;
    hb += 50;
    Require(!AdvanceLateRecovery(&s, now, hb), "30 s of heartbeat is not enough before a minute alive");
  }
  {
    LateRecoveryState ready{};
    StartLateRecovery(&ready, 1'000, 100);
    ready.lastSampleTick64 = 70'000;
    ready.lastHeartbeatQpc = 500;
    ready.advancingWindows = 5;
    Require(!AdvanceLateRecovery(&ready, 71'000, 600), "Samples come no faster than every five seconds");
    Require(ready.advancingWindows == 5u, "A too-early call does not count a window");
    Require(AdvanceLateRecovery(&ready, 75'000, 600), "The next window completes the count");
  }
  for (int i = 0; i < 5; ++i) {
    now += 5'000;
    hb += 50;
    (void)AdvanceLateRecovery(&s, now, hb);
  }
  now += 5'000;
  hb += 50;
  Require(now - 1'000 >= 60'000, "test clock reached a minute");
  Require(AdvanceLateRecovery(&s, now, hb), "A minute alive and 30 s of advancing heartbeat releases");

  // A window without heartbeat (paused, minimized, stalled) restarts the count.
  StartLateRecovery(&s, 1'000, 100);
  now = 1'000;
  hb = 100;
  bool releasedBeforeStall = false;
  for (int i = 0; i < 20; ++i) {
    now += 5'000;
    if (i != 15) {
      hb += 50;
    }
    const bool released = AdvanceLateRecovery(&s, now, hb);
    releasedBeforeStall = releasedBeforeStall || (i < 15 && released);
    Require(!(i >= 15 && released), "A stalled window restarts the 30 s count");
  }
  Require(releasedBeforeStall, "Before the stall the release condition was met");
}

// A first-chance exception kept as a crash because the main thread was busy
// during the filter window, after which the game kept running: the capture is
// released like a zero exit, and the freeze is thawed for a later real CTD.
void TestHandleLateRecoveryTick_ReleasesACrashTheGameOutlived()
{
  using skydiag::helper::internal::HandleLateRecoveryTick;

  const auto outBase = MakeTempDir(L"skydiag_helper_late_recovery");
  ClearLog(outBase);
  const auto dumpPath = outBase / "SkyrimDiag_Crash_20261015_120000_001.dmp";
  const auto reportPath = outBase / "SkyrimDiag_Crash_20261015_120000_001_SkyrimDiagReport.txt";
  WriteAllTextUtf8(dumpPath, "dump");
  WriteAllTextUtf8(reportPath, "report");

  auto shared = MakeSharedLayout();
  shared->header.crash_seq = 2u;
  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.state_flags = skydiag::kState_Frozen;
  shared->header.last_heartbeat_qpc = 100u;

  auto child = LaunchSleepingChildProcess();
  auto proc = MakeAttachedProcessForChild(child, shared.get());
  HelperConfig cfg = MakeTestConfig();

  skydiag::helper::internal::HelperLoopState state{};
  state.crashCaptured.latched = true;
  state.crashCaptured.capturedInfo =
    skydiag::helper::internal::BuildCrashEventInfo(0xC0000005u, 0x12345678u, child.pi.dwThreadId, skydiag::kState_Frozen);
  state.crashCaptured.capturedInfo.crashSeq = 2u;
  state.capturedCrashDumpPath = dumpPath.wstring();
  state.pendingCrashViewerDumpPath = dumpPath.wstring();

  // Six advancing windows but only 30 s since the crash was kept: too early.
  const auto now = GetTickCount64();
  auto& late = state.crashCaptured.lateRecovery;
  skydiag::helper::internal::StartLateRecovery(&late, now - 30'000, 100u);
  late.lastSampleTick64 = now - 6'000;
  late.advancingWindows = 5u;
  shared->header.last_heartbeat_qpc = 200u;
  Require(!HandleLateRecoveryTick(cfg, proc, outBase, &state), "Too early: the capture is kept");
  Require(state.crashCaptured.latched && FileExists(dumpPath), "Too early: dump and latch stay");

  // Two minutes after the crash was kept, five advancing windows already seen.
  late.latchedTick64 = now - 120'000;
  late.lastSampleTick64 = now - 6'000;
  late.lastHeartbeatQpc = 200u;
  late.advancingWindows = 5u;
  shared->header.last_heartbeat_qpc = 300u;
  Require(HandleLateRecoveryTick(cfg, proc, outBase, &state), "The game outlived the crash: released");
  Require(!state.crashCaptured.latched, "Latch cleared");
  // The heartbeat does not prove the faulting thread recovered, so the dump
  // is kept for review; its derived crash artifacts go.
  Require(FileExists(dumpPath), "The dump is kept");
  Require(!FileExists(reportPath), "Derived crash artifacts are removed");
  Require(state.crashCaptured.releasedCrashSeq == 2u, "A later exit does not re-report this exception");
  Require(
    !state.crashCaptured.releasedOnBriefHeartbeat && state.crashCaptured.releasedCrashTick64 != 0u,
    "Late recovery is not a brief-heartbeat release");
  Require(state.pendingCrashViewerDumpPath.empty(), "Deferred viewer cancelled");
  Require((shared->header.state_flags & skydiag::kState_Frozen) == 0u, "Freeze thawed for a later CTD");

  const auto evidence = ReadAllTextUtf8(FindSingleFileByPrefix(outBase, L"SkyrimDiag_CleanExitEvidence_", L".json"));
  AssertContains(evidence, "strong_fault_published_but_game_kept_running_dump_preserved", "Evidence says the game kept running");
  AssertContains(evidence, "kept running for over a minute", "The note does not claim an exit code");
  AssertContains(evidence, "\"filter_context\": \"late_recovery\"", "Late-recovery context is explicit");
  Require(evidence.find("unhandled_signal_left_set") == std::string::npos, "No report of the plugin was involved");
  Require(
    !skydiag::helper::internal::IsSignalLeftSetFault(state.crashCaptured.signalLeftSetFaults, 0xC0000005u, 0x12345678u),
    "A plain late recovery does not drop the signal for its exception");
  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(log, "Game kept running", "Log explains the release");
  AssertContains(log, "thawed", "Log confirms the thaw");

  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

// ADR-0032: the plugin reported the exception as not handled and no filter has
// resumed it. The heartbeat is the main thread's; the faulting thread is still
// in a crash handler, so the capture stays a crash until the signal is taken
// back. An exit with code 0 after that keeps the dump the recovery would have
// kept.
void TestHandleLateRecoveryTick_KeepsACrashThePluginReportedUnhandled()
{
  using skydiag::helper::internal::HandleLateRecoveryTick;

  const auto outBase = MakeTempDir(L"skydiag_helper_late_recovery_unhandled");
  ClearLog(outBase);
  const auto dumpPath = outBase / "SkyrimDiag_Crash_20261113_120000_001.dmp";
  const auto reportPath = outBase / "SkyrimDiag_Crash_20261113_120000_001_SkyrimDiagReport.txt";
  WriteAllTextUtf8(dumpPath, "dump");
  WriteAllTextUtf8(reportPath, "report");

  auto shared = MakeSharedLayout();
  shared->header.crash_seq = 2u;
  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.state_flags = skydiag::kState_Frozen;
  shared->header.last_heartbeat_qpc = 100u;

  auto child = LaunchSleepingChildProcess();
  auto proc = MakeAttachedProcessForChild(child, shared.get());
  proc.unhandledEvent = CreateEventW(nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/TRUE, nullptr);
  Require(proc.unhandledEvent != nullptr, "CreateEventW failed");
  HelperConfig cfg = MakeTestConfig();

  skydiag::helper::internal::HelperLoopState state{};
  state.crashCaptured.latched = true;
  state.crashCaptured.capturedInfo =
    skydiag::helper::internal::BuildCrashEventInfo(0xC0000005u, 0x12345678u, child.pi.dwThreadId, skydiag::kState_Frozen);
  state.crashCaptured.capturedInfo.crashSeq = 2u;
  state.capturedCrashDumpPath = dumpPath.wstring();
  state.pendingCrashViewerDumpPath = dumpPath.wstring();

  // Two minutes alive and six advancing windows, twice: a release without the signal.
  auto& late = state.crashCaptured.lateRecovery;
  for (std::uint64_t heartbeat : { 300u, 400u }) {
    const auto now = GetTickCount64();
    late.latchedTick64 = now - 120'000;
    late.lastSampleTick64 = now - 6'000;
    late.lastHeartbeatQpc = heartbeat - 100u;
    late.advancingWindows = 5u;
    shared->header.last_heartbeat_qpc = heartbeat;
    Require(!HandleLateRecoveryTick(cfg, proc, outBase, &state), "Reported unhandled: not released");
  }
  Require(state.crashCaptured.latched, "The crash stays captured");
  Require(FileExists(dumpPath) && FileExists(reportPath), "Its dump and report stay");
  Require(state.pendingCrashViewerDumpPath == dumpPath.wstring(), "The exit's viewer stays queued");
  Require((shared->header.state_flags & skydiag::kState_Frozen) != 0u, "Still frozen");
  Require(state.crashCaptured.lateRecoveryWithheldCrashSeq == 2u, "The held-back recovery is noted");
  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  const auto firstLine = log.find("Keeping it as a crash");
  Require(firstLine != std::string::npos, "The log says why the crash is kept");
  Require(log.find("Keeping it as a crash", firstLine + 1) == std::string::npos, "It says so once");
  Require(log.find("Game kept running") == std::string::npos, "It is not called handled");

  // The game then ends with code 0: the crash actions go as for any zero
  // exit, but the dump is kept (the exit tick's side of it is in
  // TestHandleProcessExitTick_KeepsACrashReportedUnhandledAtZeroExit).
  {
    skydiag::helper::internal::HelperLoopState exitState = state;
    CleanupCrashArtifactsAfterZeroExit(cfg, proc, outBase, &exitState);
    Require(!exitState.crashCaptured.latched, "A zero exit still releases the capture");
    Require(FileExists(dumpPath), "The dump of a crash reported as unhandled is kept at a zero exit");
    Require(!FileExists(reportPath), "Derived crash artifacts are removed");
    WriteAllTextUtf8(reportPath, "report");
  }

  // A filter under the plugin's resumed the thread: the plugin took the
  // signal back, and the game is then judged by its heartbeat as before.
  ResetEvent(proc.unhandledEvent);
  {
    const auto now = GetTickCount64();
    late.latchedTick64 = now - 120'000;
    late.lastSampleTick64 = now - 6'000;
    late.lastHeartbeatQpc = 400u;
    late.advancingWindows = 5u;
    shared->header.last_heartbeat_qpc = 500u;
  }
  Require(HandleLateRecoveryTick(cfg, proc, outBase, &state), "Signal taken back: released on the heartbeat");
  Require(!state.crashCaptured.latched && FileExists(dumpPath), "Released with the dump kept");

  CloseHandle(proc.unhandledEvent);
  proc.unhandledEvent = nullptr;
  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

// ADR-0032: the plugin's signal holds a late recovery back only for
// kLateRecoveryWithheldMaxMs. A crash handler ends the game long before that;
// a game still running then, its heartbeat advancing, was left the signal by
// code that handled the exception itself. The capture is released, and the
// signal with it, so that a later exception is recorded.
void TestHandleLateRecoveryTick_ReleasesAWithheldCrashAtTheCap()
{
  using skydiag::helper::internal::HandleLateRecoveryTick;
  using skydiag::helper::internal::kLateRecoveryWithheldMaxMs;

  const auto outBase = MakeTempDir(L"skydiag_helper_late_recovery_withheld_cap");
  ClearLog(outBase);
  const auto dumpPath = outBase / "SkyrimDiag_Crash_20261113_130000_001.dmp";
  const auto reportPath = outBase / "SkyrimDiag_Crash_20261113_130000_001_SkyrimDiagReport.txt";
  WriteAllTextUtf8(dumpPath, "dump");
  WriteAllTextUtf8(reportPath, "report");

  auto shared = MakeSharedLayout();
  shared->header.crash_seq = 2u;
  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.crash.exception_addr = 0x12345678u;
  shared->header.state_flags = skydiag::kState_Frozen;
  shared->header.last_heartbeat_qpc = 100u;

  auto child = LaunchSleepingChildProcess();
  auto proc = MakeAttachedProcessForChild(child, shared.get());
  proc.unhandledEvent = CreateEventW(nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/TRUE, nullptr);
  Require(proc.unhandledEvent != nullptr, "CreateEventW failed");
  HelperConfig cfg = MakeTestConfig();

  skydiag::helper::internal::HelperLoopState state{};
  state.crashCaptured.latched = true;
  state.crashCaptured.capturedInfo =
    skydiag::helper::internal::BuildCrashEventInfo(0xC0000005u, 0x12345678u, child.pi.dwThreadId, skydiag::kState_Frozen);
  state.crashCaptured.capturedInfo.crashSeq = 2u;
  state.capturedCrashDumpPath = dumpPath.wstring();
  state.pendingCrashViewerDumpPath = dumpPath.wstring();

  // The crash was kept `keptForMs` ago; five advancing windows were seen, and
  // the sixth is due with the heartbeat at `heartbeatNow`.
  auto& late = state.crashCaptured.lateRecovery;
  const auto arm = [&](std::uint64_t keptForMs, std::uint64_t heartbeatBefore, std::uint64_t heartbeatNow) {
    const auto now = GetTickCount64();
    late.latchedTick64 = now - keptForMs;
    late.lastSampleTick64 = now - 6'000;
    late.lastHeartbeatQpc = heartbeatBefore;
    late.advancingWindows = 5u;
    shared->header.last_heartbeat_qpc = heartbeatNow;
  };
  const auto signalSet = [&] { return WaitForSingleObject(proc.unhandledEvent, 0) == WAIT_OBJECT_0; };

  // Short of the cap: held back, as a crash handler may still be at work.
  arm(kLateRecoveryWithheldMaxMs - 20'000, 200u, 300u);
  Require(!HandleLateRecoveryTick(cfg, proc, outBase, &state), "Short of the cap: not released");
  Require(state.crashCaptured.latched && FileExists(dumpPath) && FileExists(reportPath), "Short of the cap: the crash stays");
  Require(state.crashCaptured.lateRecoveryWithheldCrashSeq == 2u, "Short of the cap: the held-back recovery is noted");
  Require(signalSet() && (shared->header.state_flags & skydiag::kState_Frozen) != 0u, "Short of the cap: signal and freeze stay");

  // Past the cap, but the heartbeat stopped: the game is not running on.
  arm(kLateRecoveryWithheldMaxMs + 60'000, 300u, 300u);
  Require(!HandleLateRecoveryTick(cfg, proc, outBase, &state), "Past the cap without heartbeat progress: not released");
  Require(state.crashCaptured.latched && FileExists(reportPath) && signalSet(), "Without heartbeat progress the crash stays");

  // Past the cap with the heartbeat advancing: released as a late recovery.
  arm(kLateRecoveryWithheldMaxMs + 60'000, 300u, 400u);
  Require(HandleLateRecoveryTick(cfg, proc, outBase, &state), "Past the cap: released");
  Require(!state.crashCaptured.latched, "Latch cleared");
  Require(FileExists(dumpPath), "The dump is kept");
  Require(!FileExists(reportPath), "Derived crash artifacts are removed");
  Require(state.pendingCrashViewerDumpPath.empty(), "The exit's viewer is cancelled");
  Require(state.crashCaptured.releasedCrashSeq == 2u, "A later exit does not re-report this exception");
  Require(!state.crashCaptured.releasedOnBriefHeartbeat, "Not a brief-heartbeat release");
  Require((shared->header.state_flags & skydiag::kState_Frozen) == 0u, "Freeze thawed for a later exception");
  Require(!signalSet(), "The signal is let go with the incident");

  const auto evidence = ReadAllTextUtf8(FindSingleFileByPrefix(outBase, L"SkyrimDiag_CleanExitEvidence_", L".json"));
  AssertContains(evidence, "\"filter_context\": \"late_recovery\"", "Recorded as a late recovery");
  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(log, "was never taken back", "The log says the signal was still set");
  AssertContains(log, "Releasing the capture", "The log says the capture is released");
  Require(log.find("the exception was handled (crash_seq=") == std::string::npos, "It is not logged as a plain recovery");
  AssertContains(evidence, "\"unhandled_signal_left_set\": true", "The evidence says the report was never taken back");
  AssertContains(log, "not using it for this exception again", "The log says the report is dropped for this exception");

  // The code that handled this exception itself sets the signal each time.
  // It is not used for that exception again, so its next occurrence is judged
  // as any handled exception, and this release counts as the first one
  // (ADR-0031). Another exception's signal is believed as before.
  using skydiag::helper::internal::ClassifyExitCodeVerdictWithContext;
  using skydiag::helper::internal::FilterVerdict;
  using skydiag::helper::internal::IsRepeatedRecoveredFault;
  using skydiag::helper::internal::UnhandledEventFor;
  auto& crash = state.crashCaptured;
  SetEvent(proc.unhandledEvent);
  const auto sameFault = crash.capturedInfo;
  auto otherFault = crash.capturedInfo;
  otherFault.exceptionAddr = 0x87654321u;
  Require(UnhandledEventFor(proc, sameFault, &crash) == nullptr, "The signal is not used for this exception again");
  Require(UnhandledEventFor(proc, otherFault, &crash) == proc.unhandledEvent, "Another exception's signal is used");
  Require(
    ClassifyExitCodeVerdictWithContext(
      cfg, 0u, UnhandledEventFor(proc, sameFault, &crash), sameFault, outBase, L"test", -1, &crash) ==
      FilterVerdict::kDeleteBenign,
    "The same exception with the signal set again: an exit with code 0 is a normal exit");
  Require(
    ClassifyExitCodeVerdictWithContext(
      cfg, 0u, UnhandledEventFor(proc, otherFault, &crash), otherFault, outBase, L"test", -1, &crash) ==
      FilterVerdict::kKeepDump,
    "Another exception reported as not handled is still kept");
  Require(
    !IsRepeatedRecoveredFault(crash.recoveredFaults, sameFault.exceptionCode, sameFault.exceptionAddr),
    "One handled occurrence so far: the next one still writes its dump first");
  auto counted = crash.recoveredFaults;
  skydiag::helper::internal::NoteRecoveredFault(&counted, sameFault.exceptionCode, sameFault.exceptionAddr);
  Require(
    IsRepeatedRecoveredFault(counted, sameFault.exceptionCode, sameFault.exceptionAddr),
    "The release at the cap counted as the first handled occurrence");

  // The game then ends normally, the signal set once more: the released
  // exception is not reported after all, and the dump kept for review stays.
  TerminateWithExitCode(child, 0u);
  Require(HandleProcessExitTick(cfg, proc, outBase, &state), "The exit is handled");
  Require(!crash.latched && FileExists(dumpPath), "Nothing is captured at the exit, and the kept dump stays");
  Require(!HasFileWithPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_"), "The exit records no crash");
  const auto exitLog = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(exitLog, "already released as a handled exception", "The exit says why it reports nothing");
  Require(
    exitLog.find("the plugin then reported it as not handled") == std::string::npos,
    "The signal left set again is not read as a report");

  CloseHandle(proc.unhandledEvent);
  proc.unhandledEvent = nullptr;
  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

// ADR-0032: the log says whether the plugin's "not handled" signal is in use
// and why not, and a failed open is tried again, unless the plugin has no such
// event at all.
void TestUnhandledSignalAttach_SaysWhyAndRetries()
{
  using skydiag::helper::internal::DescribeUnhandledSignalState;
  using skydiag::helper::internal::RetryUnhandledSignalAttachTick;

  const auto outBase = MakeTempDir(L"skydiag_helper_unhandled_signal_attach");
  ClearLog(outBase);

  // The game is this test process: nothing named for it exists yet.
  skydiag::helper::AttachedProcess proc{};
  proc.pid = GetCurrentProcessId();
  proc.crashEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  Require(proc.crashEvent != nullptr, "CreateEventW failed");

  // An older plugin: the event does not exist. Said once, never retried.
  Require(!skydiag::helper::TryAttachUnhandledSignal(proc), "No plugin event: not attached");
  Require(proc.unhandledEventOpenError == ERROR_FILE_NOT_FOUND, "The reason is kept");
  Require(!skydiag::helper::ShouldRetryUnhandledSignalAttach(proc), "A plugin without the event is not retried");
  AssertContains(
    skydiag::helper::internal::WideToUtf8(DescribeUnhandledSignalState(proc)),
    "older than this helper",
    "The log names the older plugin");
  skydiag::helper::internal::HelperLoopState state{};
  RetryUnhandledSignalAttachTick(proc, outBase, &state);
  Require(
    state.unhandledSignalRetriesLeft == skydiag::helper::internal::kUnhandledSignalRetryCount,
    "No retry is spent on a plugin without the event");

  // The open failed for another reason (as when handles ran out): retried,
  // and the plugin's event is there this time.
  proc.unhandledEventOpenError = ERROR_NOT_ENOUGH_MEMORY;
  Require(skydiag::helper::ShouldRetryUnhandledSignalAttach(proc), "A failed open is retried");
  AssertContains(
    skydiag::helper::internal::WideToUtf8(DescribeUnhandledSignalState(proc)),
    "could not be opened, err=8",
    "The log gives the error");
  const std::wstring unhandledName = std::wstring(skydiag::protocol::kKernelObjectPrefix)
    + std::to_wstring(proc.pid) + skydiag::protocol::kKernelObjectSuffix_UnhandledEvent;
  HANDLE pluginEvent = CreateEventW(nullptr, TRUE, FALSE, unhandledName.c_str());
  Require(pluginEvent != nullptr, "CreateEventW failed for the plugin's event");
  RetryUnhandledSignalAttachTick(proc, outBase, &state);
  Require(proc.unhandledEvent != nullptr && proc.dumpSettledEvent != nullptr, "The retry attached both events");
  Require(!skydiag::helper::ShouldRetryUnhandledSignalAttach(proc), "Nothing left to retry");
  AssertContains(
    ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log"),
    "Unhandled-exception signal from the plugin: on",
    "The log says the signal is on after the retry");

  // Retries are bounded: a failure that stays is given up on, and said so.
  skydiag::helper::AttachedProcess stuck{};
  stuck.pid = GetCurrentProcessId();
  stuck.crashEvent = proc.crashEvent;
  stuck.unhandledEvent = proc.unhandledEvent;  // open, but the helper's event is missing
  stuck.dumpSettledEventCreateError = ERROR_NOT_ENOUGH_MEMORY;
  skydiag::helper::internal::HelperLoopState stuckState{};
  stuckState.unhandledSignalRetriesLeft = 0u;
  ClearLog(outBase);
  RetryUnhandledSignalAttachTick(stuck, outBase, &stuckState);
  Require(stuck.dumpSettledEvent == nullptr, "No retries left: nothing is tried");

  CloseHandle(pluginEvent);
  CloseHandle(proc.dumpSettledEvent);
  CloseHandle(proc.unhandledEvent);
  CloseHandle(proc.crashEvent);
  std::filesystem::remove_all(outBase);
}

void TestUnhandledHoldAttachRetriesAndObservesInstallation()
{
  using namespace skydiag::helper;
  AttachedProcess proc{};
  proc.pid = GetCurrentProcessId();
  proc.crashEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  const auto signalName = skydiag::protocol::MakeKernelName(proc.pid, skydiag::protocol::kKernelObjectSuffix_UnhandledEvent);
  const auto holdName = skydiag::protocol::MakeKernelName(proc.pid, skydiag::protocol::kKernelObjectSuffix_UnhandledHold);
  HANDLE signal = CreateEventW(nullptr, TRUE, FALSE, signalName.c_str());
  HANDLE collision = CreateMutexW(nullptr, FALSE, holdName.c_str());
  Require(proc.crashEvent && signal && collision, "Named attachment fixtures exist");
  Require(TryAttachUnhandledSignal(proc) && !proc.unhandledHold && ShouldRetryUnhandledSignalAttach(proc),
    "A hold open error keeps the ordinary signal available and schedules a retry");
  CloseHandle(collision);
  HANDLE hold = CreateEventW(nullptr, TRUE, FALSE, holdName.c_str());
  Require(hold && TryAttachUnhandledSignal(proc) && proc.unhandledHold && !ShouldRetryUnhandledSignalAttach(proc),
    "Retry opens the plugin's hold event");
  Require(WaitForSingleObject(proc.unhandledHold, 0) == WAIT_TIMEOUT, "An open handle alone is not ready");
  SetEvent(hold);
  Require(WaitForSingleObject(proc.unhandledHold, 0) == WAIT_OBJECT_0, "Filter installation reaches the attached helper");
  Detach(proc);
  Require(!proc.unhandledHold, "Detach clears the hold handle");
  CloseHandle(hold);
  CloseHandle(signal);
}

// Without heartbeat progress (the game is stuck, or a real crash is still
// being reported) the capture is never released, however long it waits.
void TestHandleLateRecoveryTick_KeepsACrashWithoutHeartbeat()
{
  using skydiag::helper::internal::HandleLateRecoveryTick;

  const auto outBase = MakeTempDir(L"skydiag_helper_late_recovery_stuck");
  ClearLog(outBase);
  const auto dumpPath = outBase / "SkyrimDiag_Crash_20261015_120500_001.dmp";
  WriteAllTextUtf8(dumpPath, "dump");

  auto shared = MakeSharedLayout();
  shared->header.crash_seq = 2u;
  shared->header.state_flags = skydiag::kState_Frozen;
  shared->header.last_heartbeat_qpc = 500u;
  auto child = LaunchSleepingChildProcess();
  auto proc = MakeAttachedProcessForChild(child, shared.get());
  HelperConfig cfg = MakeTestConfig();

  skydiag::helper::internal::HelperLoopState state{};
  state.crashCaptured.latched = true;
  state.crashCaptured.capturedInfo.crashSeq = 2u;
  state.capturedCrashDumpPath = dumpPath.wstring();
  auto& late = state.crashCaptured.lateRecovery;
  const auto now = GetTickCount64();
  late.latchedTick64 = now - 600'000;
  late.lastSampleTick64 = now - 6'000;
  late.lastHeartbeatQpc = 500u;
  late.advancingWindows = 5u;
  Require(!HandleLateRecoveryTick(cfg, proc, outBase, &state), "No heartbeat progress: kept");
  Require(state.crashCaptured.latched && FileExists(dumpPath), "Dump and latch stay");
  Require((shared->header.state_flags & skydiag::kState_Frozen) != 0u, "Still frozen");

  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

// OutputDir is relative to the helper exe folder (SkyrimDiagHelper.ini). It
// must reach the dump tool absolute: the tool runs with the output folder as
// its working directory, so "MyLogs" used to become MyLogs\MyLogs\x.dmp.
void TestOutputDirResolvesAgainstTheHelperFolder()
{
  using skydiag::helper::ResolveOutputDirAgainstExeDir;
  const std::filesystem::path exeDir = L"C:\\Game\\Data\\SKSE\\Plugins";
  Require(ResolveOutputDirAgainstExeDir(L"", exeDir, L"Tullius Ctd Logs") ==
            std::filesystem::path(L"C:\\Game\\Data\\SKSE\\Plugins\\Tullius Ctd Logs"),
    "Blank OutputDir is the default subfolder");
  Require(ResolveOutputDirAgainstExeDir(L"MyLogs", exeDir, L"Tullius Ctd Logs") ==
            std::filesystem::path(L"C:\\Game\\Data\\SKSE\\Plugins\\MyLogs"),
    "A relative OutputDir is under the helper folder");
  Require(ResolveOutputDirAgainstExeDir(L"..\\..\\..\\Logs", exeDir, L"Tullius Ctd Logs") ==
            std::filesystem::path(L"C:\\Game\\Logs"),
    "Parent references are normalized");
  Require(ResolveOutputDirAgainstExeDir(L"D:\\SkyrimDiag", exeDir, L"Tullius Ctd Logs") ==
            std::filesystem::path(L"D:\\SkyrimDiag"),
    "An absolute OutputDir is kept");
  Require(ResolveOutputDirAgainstExeDir(L"D:\\Logs\\", exeDir, L"Tullius Ctd Logs") ==
            std::filesystem::path(L"D:\\Logs"),
    "A trailing separator is dropped (it would escape the closing quote on the command line)");
  Require(ResolveOutputDirAgainstExeDir(L"D:\\", exeDir, L"Tullius Ctd Logs") ==
            std::filesystem::path(L"D:\\"),
    "A drive root keeps its separator");
}

HANDLE DuplicateProcessHandle(HANDLE process)
{
  HANDLE copy = nullptr;
  Require(DuplicateHandle(GetCurrentProcess(), process, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS) != FALSE,
    "DuplicateHandle failed");
  return copy;
}

// The stand-in starts with its current directory set to the temporary
// output folder. Only the tests wait before removing that directory.
void WaitForStandInViewers()
{
  const auto deadline = GetTickCount64() + 10000u;
  while (skydiag::helper::internal::PollDumpToolProcesses()) {
    Require(GetTickCount64() < deadline, "The stand-in viewer did not exit");
    Sleep(10);
  }
}

// Launching a viewer says nothing about whether the CLI published a report.
void TestShutdownLeavesTheAnalyzerRunningWithOrWithoutAViewer()
{
  using skydiag::helper::internal::ReleasePendingCrashAnalysisAtShutdown;
  const auto outBase = MakeTempDir(L"skydiag_helper_shutdown_analysis");
  ClearLog(outBase);

  {
    auto analyzer = LaunchSleepingChildProcess();
    skydiag::helper::internal::HelperLoopState state{};
    state.pendingCrashAnalysis.active = true;
    state.pendingCrashAnalysis.process = DuplicateProcessHandle(analyzer.pi.hProcess);
    state.pendingCrashAnalysis.startedAtTick64 = GetTickCount64();
    ReleasePendingCrashAnalysisAtShutdown(outBase, &state);
    Require(!state.pendingCrashAnalysis.active, "No longer tracked");
    Require(WaitForSingleObject(analyzer.pi.hProcess, 0) == WAIT_TIMEOUT, "The analyzer keeps running to write the report");
    AssertContains(ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log"), "leaving it to finish", "Log says it was left running");
    TerminateChildProcess(&analyzer);
  }
  {
    auto analyzer = LaunchSleepingChildProcess();
    skydiag::helper::internal::HelperLoopState state{};
    state.pendingCrashAnalysis.active = true;
    state.pendingCrashAnalysis.process = DuplicateProcessHandle(analyzer.pi.hProcess);
    state.pendingCrashAnalysis.startedAtTick64 = GetTickCount64();
    state.pendingCrashAnalysis.dumpPath = (outBase / L"SkyrimDiag_Crash_test.dmp").wstring();
    state.pendingCrashViewerDumpPath = state.pendingCrashAnalysis.dumpPath;
    auto cfg = MakeTestConfig();
    cfg.autoOpenViewerOnCrash = true;
    cfg.dumpToolExe = CurrentExecutablePath().wstring();
    LaunchDeferredViewersAfterExit(cfg, outBase, 1u, false, &state);
    ReleasePendingCrashAnalysisAtShutdown(outBase, &state);
    Require(WaitForSingleObject(analyzer.pi.hProcess, 0) == WAIT_TIMEOUT,
      "The analyzer continues even after a viewer process was created");
    WaitForStandInViewers();
    TerminateChildProcess(&analyzer);
  }
  std::filesystem::remove_all(outBase);
}

// The analysis timeout exists for the recapture decision, but the analysis
// also writes the crash report: a slow one (a large dump) is left to finish
// instead of being killed, and with recapture on its late result decides no
// recapture.
void TestAnalysisTimeoutLeavesTheReportToFinish()
{
  using skydiag::helper::internal::FinalizePendingCrashAnalysisIfReady;
  const auto outBase = MakeTempDir(L"skydiag_helper_analysis_timeout");
  ClearLog(outBase);
  skydiag::helper::AttachedProcess proc{};

  for (const bool recapture : { false, true }) {
    HelperConfig cfg = MakeTestConfig();
    cfg.enableAutoRecaptureOnUnknownCrash = recapture;
    auto analyzer = LaunchSleepingChildProcess();
    skydiag::helper::internal::PendingCrashAnalysis task{};
    task.active = true;
    task.process = DuplicateProcessHandle(analyzer.pi.hProcess);
    task.startedAtTick64 = GetTickCount64() - 60'000;
    task.timeoutMs = 20'000;
    FinalizePendingCrashAnalysisIfReady(cfg, proc, outBase, &task);
    Require(WaitForSingleObject(analyzer.pi.hProcess, 0) == WAIT_TIMEOUT, "The analysis is left to finish the report");
    Require(task.active && task.process && task.timeoutMs == 0u,
      "Still tracked without a timeout, so a filtered-crash cleanup can stop it");
    Require(task.recaptureExpired == recapture, "With recapture on, its window is marked as passed");
    if (recapture) {
      // It finishes late: no recapture decision, the handle is released.
      Require(TerminateProcess(analyzer.pi.hProcess, 0u) != FALSE, "TerminateProcess failed");
      Require(WaitForSingleObject(analyzer.pi.hProcess, 5000) == WAIT_OBJECT_0, "the analyzer did not end");
      FinalizePendingCrashAnalysisIfReady(cfg, proc, outBase, &task);
      Require(!task.active, "No longer tracked once it finished");
      AssertContains(ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log"), "recapture skipped", "The skipped recapture is logged");
    } else {
      skydiag::helper::internal::ClearPendingCrashAnalysis(&task);
      Require(WaitForSingleObject(analyzer.pi.hProcess, 5000) == WAIT_OBJECT_0, "The cleanup can still stop it");
    }
    TerminateChildProcess(&analyzer);
  }
  std::filesystem::remove_all(outBase);
}

// A helper the plugin's watchdog started after the one handling a crash died
// finds that generation still Frozen while the game runs. Nothing else would
// signal it again, and while it stays Frozen the plugin records no later
// crash, so the new helper signals its event and handles it.
void TestInitializeLoopState_RearmsAFrozenCrashNoHelperHandles()
{
  using skydiag::helper::internal::InitializeLoopState;
  struct Case
  {
    const char* name;
    std::uint32_t stateFlags;
    bool gameRunning;
    bool expectRearmed;
  };
  const Case cases[] = {
    { "still frozen, game running: signaled again", skydiag::kState_Frozen, true, true },
    { "acknowledged (thawed): not signaled", 0u, true, false },
    { "still frozen, game exited: left to the exit drain", skydiag::kState_Frozen, false, false },
  };
  for (const auto& c : cases) {
    const auto outBase = MakeTempDir(L"skydiag_helper_rearm");
    ClearLog(outBase);
    auto shared = MakeSharedLayout();
    shared->header.crash_seq = 2u;
    shared->header.crash.exception_code = 0xC0000005u;
    shared->header.state_flags = c.stateFlags;
    auto child = LaunchSleepingChildProcess();
    auto proc = MakeAttachedProcessForChild(child, shared.get());
    proc.crashEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    Require(proc.crashEvent != nullptr, "CreateEventW failed");
    if (!c.gameRunning) {
      TerminateWithExitCode(child, 1u);
    }

    skydiag::helper::internal::HelperLoopState state{};
    InitializeLoopState(proc, outBase, &state);
    const bool signaled = WaitForSingleObject(proc.crashEvent, 0) == WAIT_OBJECT_0;
    Require(signaled == c.expectRearmed, c.name);
    Require(state.rearmedFrozenCrashSeq == (c.expectRearmed ? 2u : 0u), c.name);
    Require(HasFileWithPrefix(outBase, L"SkyrimDiag_CrashRearm_") == c.expectRearmed, c.name);

    CloseHandle(proc.crashEvent);
    TerminateChildProcess(&child);
    std::filesystem::remove_all(outBase);
  }
}

// A helper that dies on a crash every time (an antivirus killing it while it
// writes the dump) is restarted by the plugin's watchdog. Each one finding
// the generation still Frozen must not signal it again forever, the game
// stuttering at every dump attempt: it is signaled again once, then thawed
// so a later crash is recorded again. The marker goes when the game exits.
void TestRearmFrozenCrash_SignalsAGenerationAgainOnlyOnce()
{
  using skydiag::helper::internal::InitializeLoopState;
  using skydiag::helper::internal::RearmFrozenCrashFromEarlierHelper;
  const auto outBase = MakeTempDir(L"skydiag_helper_rearm_once");
  ClearLog(outBase);
  auto shared = MakeSharedLayout();
  shared->header.crash_seq = 2u;
  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.state_flags = skydiag::kState_Frozen;
  auto child = LaunchSleepingChildProcess();
  auto proc = MakeAttachedProcessForChild(child, shared.get());
  proc.crashEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  Require(proc.crashEvent != nullptr, "CreateEventW failed");

  // The first restarted helper signals it again; it dies before handling it.
  Require(RearmFrozenCrashFromEarlierHelper(proc, outBase) == 2u, "signaled again the first time");
  Require(WaitForSingleObject(proc.crashEvent, 0) == WAIT_OBJECT_0, "its crash event is set");
  Require(ResetEvent(proc.crashEvent) != FALSE, "ResetEvent failed");

  // The next one finds it still Frozen.
  skydiag::helper::internal::HelperLoopState state{};
  InitializeLoopState(proc, outBase, &state);
  Require(state.rearmedFrozenCrashSeq == 0u, "not signaled a second time");
  Require(WaitForSingleObject(proc.crashEvent, 0) == WAIT_TIMEOUT, "its crash event stays clear");
  Require((shared->header.state_flags & skydiag::kState_Frozen) == 0u, "thawed so a later crash is recorded");
  Require(
    state.crashCaptured.releasedCrashSeq == 2u && !state.crashCaptured.releasedOnBriefHeartbeat,
    "abandoned frozen crash must be recorded as released so exit drain does not report it");
  AssertContains(
    ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log"), "not signaling it again. Thawed capture", "the give-up is logged");

  // Another game process with the same crash_seq is not affected by it.
  auto other = LaunchSleepingChildProcess();
  auto otherProc = MakeAttachedProcessForChild(other, shared.get());
  otherProc.crashEvent = proc.crashEvent;
  shared->header.state_flags = skydiag::kState_Frozen;
  Require(RearmFrozenCrashFromEarlierHelper(otherProc, outBase) == 2u, "another game's generation is its own");
  Require(ResetEvent(proc.crashEvent) != FALSE, "ResetEvent failed");

  // The game exits: the helper's shutdown deletes its markers, not another game's.
  TerminateWithExitCode(child, 1u);
  skydiag::helper::internal::ShutdownLoopState(MakeTestConfig(), proc, outBase, &state);
  Require(HasFileWithPrefix(outBase, skydiag::helper::internal::FrozenCrashRearmMarkerPrefix(otherProc)),
    "another game's marker stays");
  Require(!HasFileWithPrefix(outBase, skydiag::helper::internal::FrozenCrashRearmMarkerPrefix(proc)),
    "the exited game's marker is deleted");

  CloseHandle(proc.crashEvent);
  TerminateChildProcess(&other);
  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

void TestHandleProcessExitTick_ReportsAbandonedRearmOnlyOnAbnormalExit()
{
  using skydiag::helper::internal::InitializeLoopState;
  using skydiag::helper::internal::RearmFrozenCrashFromEarlierHelper;
  for (const DWORD exitCode : { 0u, 1u }) {
    const auto outBase = MakeTempDir(L"skydiag_helper_abandoned_rearm_exit");
    ClearLog(outBase);
    auto shared = MakeSharedLayout();
    shared->header.crash_seq = 2u;
    shared->header.crash.exception_code = 0xC0000005u;
    shared->header.crash.exception_addr = 0x12345678u;
    shared->header.state_flags = skydiag::kState_Frozen;
    auto child = LaunchSleepingChildProcess();
    auto proc = MakeAttachedProcessForChild(child, shared.get());
    proc.crashEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    Require(proc.crashEvent != nullptr, "CreateEventW failed");

    Require(RearmFrozenCrashFromEarlierHelper(proc, outBase) == 2u, "The first helper restart rearms the fault");
    Require(ResetEvent(proc.crashEvent) != FALSE, "ResetEvent failed");
    skydiag::helper::internal::HelperLoopState state{};
    InitializeLoopState(proc, outBase, &state);
    Require(state.rearmedFrozenCrashSeq == 0u, "The second helper restart abandons rearm");
    Require(state.crashCaptured.releasedCrashSeq == 2u, "The abandoned generation is released");
    Require((shared->header.state_flags & skydiag::kState_Frozen) == 0u, "The abandoned generation is thawed");

    HelperConfig cfg = MakeTestConfig();
    cfg.enableCleanExitEvidenceQuarantine = true;
    shared->header.qpc_freq = QpcFrequency();
    shared->header.last_heartbeat_qpc = QpcNow();
    TerminateWithExitCode(child, exitCode);
    Require(HandleProcessExitTick(cfg, proc, outBase, &state), "Process exit tick must handle the exit");

    Require(
      !HasFileWithPrefix(outBase, L"SkyrimDiag_CleanExitEvidence_"),
      "An abandoned rearm must not be recorded as clean-exit evidence");
    if (exitCode == 0u) {
      Require(
        !HasFileWithPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_"),
        "A zero exit after an abandoned rearm must not produce crash evidence");
    } else {
      Require(
        HasFileWithPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_"),
        "Exit code 1 after an abandoned rearm must produce crash evidence without a Crash Logger log");
      const auto evidence = ReadAllTextUtf8(
        FindSingleFileByPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_", L".json"));
      AssertContains(evidence, "\"reason\": \"released_fault_followed_by_abnormal_exit\"", "Abnormal release reason");
      AssertContains(evidence, "\"crash_seq\": 2", "The abandoned generation is recorded");
      AssertContains(evidence, "\"exit_code\": 1", "The abnormal exit code is recorded");
    }

    CloseHandle(proc.crashEvent);
    TerminateChildProcess(&child);
    std::filesystem::remove_all(outBase);
  }
}

// A crash released on a few seconds of heartbeat keeps its dump until the
// release is settled. When the exit then reports the fault after all, that
// dump becomes its crash dump instead of a metadata-only record, under its
// crash name again; when the exit does not report it, the dump is deleted.
void TestHandleProcessExitTick_SettlesTheHeldDumpOfAReleasedCrash()
{
  struct Case
  {
    const char* name;
    DWORD exitCode;
    std::uint64_t releasedAgoMs;
    bool expectReported;
  };
  const Case cases[] = {
    { "exit 1 five seconds after the release: reported with its dump", 1u, 5'000u, true },
    { "a normal exit: dump deleted", 0u, 5'000u, false },
    { "exit 1 long after the release: dump deleted", 1u, 90'000u, false },
  };
  for (const auto& c : cases) {
    const auto outBase = MakeTempDir(L"skydiag_helper_released_held_dump");
    ClearLog(outBase);
    const auto heldDump = outBase / L"SkyrimDiag_Released_20261019_120000_001.dmp";
    const auto crashDump = outBase / L"SkyrimDiag_Crash_20261019_120000_001.dmp";
    WriteAllTextUtf8(heldDump, "dump");

    auto shared = MakeSharedLayout();
    shared->header.crash_seq = 2u;
    shared->header.crash.exception_code = 0xC0000005u;
    shared->header.crash.exception_addr = 0x12345678u;
    shared->header.crash.faulting_tid = 4242u;
    shared->header.qpc_freq = QpcFrequency();
    shared->header.last_heartbeat_qpc = QpcNow();
    auto child = LaunchSleepingChildProcess();
    auto proc = MakeAttachedProcessForChild(child, shared.get());
    HelperConfig cfg = MakeTestConfig();

    skydiag::helper::internal::HelperLoopState state{};
    state.crashCaptured.releasedCrashSeq = 2u;
    state.crashCaptured.releasedOnBriefHeartbeat = true;
    state.crashCaptured.releasedCrashTick64 = GetTickCount64() - c.releasedAgoMs;
    state.crashCaptured.releasedDumpPath = heldDump.wstring();

    TerminateWithExitCode(child, c.exitCode);
    Require(HandleProcessExitTick(cfg, proc, outBase, &state), c.name);

    const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
    Require(state.crashCaptured.releasedDumpPath.empty(), c.name);
    if (c.expectReported) {
      if (!FileExists(crashDump)) {
        std::fprintf(stderr, "%s\n", log.c_str());
      }
      Require(FileExists(crashDump) && !FileExists(heldDump), c.name);
      Require(state.crashCaptured.latched && state.capturedCrashDumpPath == crashDump.wstring(), c.name);
      Require(!HasFileWithPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_"), c.name);
      AssertContains(log, "reporting it as the crash dump", c.name);
    } else {
      Require(!FileExists(heldDump), c.name);
      Require(!state.crashCaptured.latched, c.name);
      AssertContains(log, "Released crash dump deleted", c.name);
    }
    TerminateChildProcess(&child);
    std::filesystem::remove_all(outBase);
  }
}

// A newer crash whose dump could not be written (the game was already gone)
// leaves the held dump of the exception released moments before as the only
// dump of that dying game: the exit reports it instead of deleting it. Its
// plugin scan, whose inputs were read at the release, is written beside it.
void TestHeldDumpIsReportedWhenTheNewerCrashHasNoDump()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_held_dump_for_failed_newer");
  ClearLog(outBase);
  const auto heldDump = outBase / L"SkyrimDiag_Released_20261110_120000_001.dmp";
  const auto crashDump = outBase / L"SkyrimDiag_Crash_20261110_120000_001.dmp";
  constexpr ULONG32 heldTid = 31337u;
  constexpr ULONG32 newerTid = 4242u;
  MINIDUMP_HEADER header{};
  header.Signature = MINIDUMP_SIGNATURE;
  header.Version = MINIDUMP_VERSION;
  header.NumberOfStreams = 1u;
  header.StreamDirectoryRva = sizeof(header);
  const MINIDUMP_DIRECTORY directory{ThreadListStream, {
    offsetof(MINIDUMP_THREAD_LIST, Threads) + sizeof(MINIDUMP_THREAD), sizeof(header) + sizeof(MINIDUMP_DIRECTORY)}};
  constexpr ULONG32 threadCount = 1u;
  MINIDUMP_THREAD thread{};
  thread.ThreadId = heldTid;
  std::string dumpBytes;
  const auto append = [&dumpBytes](const auto& value) {
    dumpBytes.append(reinterpret_cast<const char*>(&value), sizeof(value));
  };
  append(header);
  append(directory);
  append(threadCount);
  append(thread);
  WriteAllTextUtf8(heldDump, dumpBytes);

  auto shared = MakeSharedLayout();
  shared->header.crash_seq = 4u;  // the newer exception
  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.crash.exception_addr = 0x12345678u;
  shared->header.crash.faulting_tid = newerTid;
  shared->header.qpc_freq = QpcFrequency();
  shared->header.last_heartbeat_qpc = QpcNow();
  auto child = LaunchSleepingChildProcess();
  auto proc = MakeAttachedProcessForChild(child, shared.get());
  HelperConfig cfg = MakeTestConfig();

  skydiag::helper::internal::HelperLoopState state{};
  state.crashCaptured.releasedCrashSeq = 2u;
  state.crashCaptured.releasedOnBriefHeartbeat = true;
  state.crashCaptured.releasedCrashTick64 = GetTickCount64() - 5'000u;
  state.crashCaptured.releasedDumpPath = heldDump.wstring();
  {
    skydiag::helper::internal::ReleasedDumpContext context{};
    context.timestamp = L"20261110_120000_001";
    context.pid = proc.pid;
    context.stateFlags = skydiag::kState_Frozen;
    context.faultingTid = heldTid;
    context.writtenProfile.includeProcessThreadData = true;
    state.crashCaptured.releasedDumpContext =
      std::make_shared<const skydiag::helper::internal::ReleasedDumpContext>(std::move(context));
  }
  state.crashCaptured.dumpWriteFailedCrashSeq = 4u;
  state.crashCaptured.dumpWriteFailedProcessExited = true;
  state.crashCaptured.dumpWriteFailedTick64 = GetTickCount64();

  TerminateWithExitCode(child, 1u);
  Require(HandleProcessExitTick(cfg, proc, outBase, &state), "the exit tick handles the exit");

  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  if (!FileExists(crashDump)) {
    std::fprintf(stderr, "%s\n", log.c_str());
  }
  Require(FileExists(crashDump) && !FileExists(heldDump), "the held dump is the crash dump now");
  Require(state.crashCaptured.latched && state.capturedCrashDumpPath == crashDump.wstring(), "and is on record");
  Require(state.crashCaptured.releasedDumpPath.empty(), "nothing is held any more");
  AssertContains(log, "reporting the dump kept from the exception released", "why it is reported is logged");
  Require(HasFileWithPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_"), "the newer exception's record is written too");
  // The analyzer finds the manifest by the dump's timestamp and reads the
  // capture profile from it.
  const auto manifestPath = outBase / L"SkyrimDiag_Incident_Crash_20261110_120000_001.json";
  Require(FileExists(manifestPath), "the promoted dump gets its incident manifest");
  const auto manifest = ReadAllTextUtf8(manifestPath);
  AssertContains(manifest, "\"dump\": \"SkyrimDiag_Crash_20261110_120000_001.dmp\"", "under its crash name");
  AssertContains(manifest, "\"reason\": \"released_exception_reported_at_exit\"", "with why it is one");
  AssertContains(manifest, "\"capture_profile\"", "and the profile it was written with");
  Require(!skydiag::helper::IsForcedCloseCrashManifest(manifest), "a crash, not an error of a game being closed");
  const auto diagnostics = nlohmann::json::parse(manifest).at("dump_diagnostics");
  Require(diagnostics.at("dump_thread_count") == threadCount &&
            diagnostics.at("checked_thread_id") == heldTid &&
            diagnostics.at("dump_has_crash_thread") == true,
          "The substitute dump is checked for its original tid even when the newer crash has a different tid");

  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

// A dump that could not be written while the game was alive, and a game that
// then ran on for more than a minute: it handled that exception, and an exit
// long after is not its crash (the stale record used to be reported at any
// later abnormal exit).
void TestHandleProcessExitTick_AnOldDumpFailureIsNotThisExitsCrash()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_old_dump_failure");
  ClearLog(outBase);

  auto shared = MakeSharedLayout();
  shared->header.crash_seq = 2u;
  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.state_flags = 0u;

  auto child = LaunchSleepingChildProcess();
  auto proc = MakeAttachedProcessForChild(child, shared.get());
  HelperConfig cfg = MakeTestConfig();
  cfg.enableWerDumpFallbackHint = true;

  skydiag::helper::internal::HelperLoopState state{};
  state.crashCaptured.capturedInfo.crashSeq = 2u;
  state.crashCaptured.dumpWriteFailedCrashSeq = 2u;
  state.crashCaptured.dumpWriteFailedProcessExited = false;
  state.crashCaptured.dumpWriteFailedTick64 = GetTickCount64() - 120'000u;

  TerminateWithExitCode(child, 1u);
  Require(HandleProcessExitTick(cfg, proc, outBase, &state), "the exit tick handles the exit");

  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(log, "the game kept running after it; not reporting it at process exit", "the stale failure is told");
  Require(!HasFileWithPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_"), "no record of it as this exit's crash");
  Require(log.find("keeping its WER LocalDumps hint") == std::string::npos, "the exit is not tied to it");
  Require(state.crashCaptured.dumpWriteFailedCrashSeq == 0u, "and it is forgotten");

  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

// The held dump goes once the game has outlived its exception (a minute
// alive, 30 s of advancing heartbeat), not before.
void TestExpireReleasedCrashDumpIfOutlived()
{
  using skydiag::helper::internal::ExpireReleasedCrashDumpIfOutlived;
  const auto outBase = MakeTempDir(L"skydiag_helper_released_dump_expiry");
  ClearLog(outBase);
  const auto heldDump = outBase / L"SkyrimDiag_Crash_20261019_120500_001.dmp";
  WriteAllTextUtf8(heldDump, "dump");
  auto shared = MakeSharedLayout();
  auto child = LaunchSleepingChildProcess();
  auto proc = MakeAttachedProcessForChild(child, shared.get());

  skydiag::helper::internal::HelperLoopState state{};
  state.crashCaptured.releasedDumpPath = heldDump.wstring();
  auto& recovery = state.crashCaptured.releasedDumpRecovery;
  const auto now = GetTickCount64();
  skydiag::helper::internal::StartLateRecovery(&recovery, now - 30'000, 100u);
  recovery.lastSampleTick64 = now - 6'000;
  recovery.advancingWindows = 5u;
  shared->header.last_heartbeat_qpc = 200u;
  ExpireReleasedCrashDumpIfOutlived(proc, outBase, &state);
  Require(FileExists(heldDump) && !state.crashCaptured.releasedDumpPath.empty(), "Too early: the dump is held");

  recovery.latchedTick64 = now - 120'000;
  recovery.lastSampleTick64 = now - 6'000;
  recovery.lastHeartbeatQpc = 200u;
  recovery.advancingWindows = 5u;
  shared->header.last_heartbeat_qpc = 300u;
  ExpireReleasedCrashDumpIfOutlived(proc, outBase, &state);
  Require(!FileExists(heldDump) && state.crashCaptured.releasedDumpPath.empty(), "Outlived: the dump is deleted");
  AssertContains(ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log"), "kept running for over a minute", "Logged");

  TerminateChildProcess(&child);
  std::filesystem::remove_all(outBase);
}

// A hang still open when the game exits with code 0 is a slow shutdown (a
// large load order quitting): the dump stays, but no freeze viewer opens
// after the game closed normally.
void TestLaunchDeferredViewersAfterExit_SkipsTheHangViewerForASlowShutdown()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_slow_shutdown_hang");
  ClearLog(outBase);
  HelperConfig cfg = MakeTestConfig();
  cfg.autoOpenViewerOnHang = true;
  cfg.autoOpenHangAfterProcessExit = true;
  cfg.autoOpenHangDelayMs = 0u;

  skydiag::helper::internal::HelperLoopState state{};
  state.pendingHangViewerDumpPath = L"C:\\Temp\\SyntheticHang.dmp";
  state.hangState.hangCapturedThisEpisode = true;
  state.slowShutdownAtExit = true;  // the exit tick's IsSlowShutdownAtExit
  LaunchDeferredViewersAfterExit(cfg, outBase, /*exitCode=*/0, /*crashOutlivesZeroExit=*/false, &state);

  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(log, "Suppressed hang viewer launch", "the skipped viewer is logged");
  Require(log.find("Hang viewer auto-open attempt failed") == std::string::npos, "no viewer launch was tried");
  Require(log.find("Auto-opened DumpTool viewer") == std::string::npos, "no viewer launch was tried");
  std::filesystem::remove_all(outBase);
}

// A hang capture's ETW trace records for its window after the hang dump
// (it starts after the dump) and is then stopped from the helper loop, one
// wpr call per tick, so a crash is still noticed in between; the old
// synchronous finalize could block for minutes. The fake wpr here (this test
// exe) fails every -stop of this file and confirms -cancel.
void TestPendingHangEtwStopRunsOneWprCallPerTick()
{
  using skydiag::helper::internal::HangEtwCaptureSeconds;
  using skydiag::helper::internal::MaybeFinalizePendingHangEtwCapture;
  using skydiag::helper::internal::PendingHangEtwCapture;
  static_assert(HangEtwCaptureSeconds(20u) == 10u, "EtwMaxDurationSec=20 (default): a 10 s window");
  static_assert(HangEtwCaptureSeconds(4u) == 4u, "a shorter EtwMaxDurationSec is kept");
  const auto outBase = MakeTempDir(L"skydiag_hang_etw_pending");
  ClearLog(outBase);
  HelperConfig cfg = MakeTestConfig();
  cfg.etwWprExe = CurrentExecutablePath().wstring();
  const auto manifestPath = outBase / L"SkyrimDiag_Incident_Hang_20261019_120000_001.json";
  WriteAllTextUtf8(manifestPath, "{}");

  PendingHangEtwCapture pending{};
  pending.active = true;
  pending.etwPath = outBase / L"synthetic-hang.etl";
  pending.manifestPath = manifestPath;
  pending.startedAtTick64 = GetTickCount64();
  pending.captureSeconds = HangEtwCaptureSeconds(cfg.etwMaxDurationSec);
  MaybeFinalizePendingHangEtwCapture(cfg, outBase, /*force=*/false, &pending);
  Require(pending.active && pending.stopAttempts == 0u, "just started: the trace keeps recording");
  Require(!FileExists(outBase / "SkyrimDiagHelper.log") ||
            ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log").find("ETW hang capture") == std::string::npos,
    "no wpr call yet");

  pending.startedAtTick64 = GetTickCount64() - (static_cast<std::uint64_t>(pending.captureSeconds) * 1000u + 1u);
  MaybeFinalizePendingHangEtwCapture(cfg, outBase, /*force=*/false, &pending);
  Require(pending.active && pending.stopAttempts == 1u, "one wpr -stop on the first tick after the window");
  MaybeFinalizePendingHangEtwCapture(cfg, outBase, /*force=*/false, &pending);
  Require(pending.active && pending.stopAttempts == 2u, "one more on the next");
  MaybeFinalizePendingHangEtwCapture(cfg, outBase, /*force=*/false, &pending);
  Require(!pending.active, "after the last stop attempt, wpr -cancel settles it");

  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(log, "attempt 3 of 3", "each stop attempt is logged");
  AssertContains(log, "WPR cancellation was confirmed", "the cancel is logged");
  AssertContains(
    ReadAllTextUtf8(manifestPath), "\"etw_status\": \"cancelled_after_stop_failure\"", "the manifest gets the ETW outcome");

  // At helper shutdown (after the game exited) every remaining step runs at
  // once, within the window too.
  PendingHangEtwCapture atShutdown{};
  atShutdown.active = true;
  atShutdown.etwPath = outBase / L"synthetic-hang-2.etl";
  atShutdown.startedAtTick64 = GetTickCount64();
  atShutdown.captureSeconds = 10u;
  MaybeFinalizePendingHangEtwCapture(cfg, outBase, /*force=*/true, &atShutdown);
  Require(!atShutdown.active, "forced: settled in one call");
  std::filesystem::remove_all(outBase);
}

CONTEXT CaptureLiveThreadContext(DWORD tid)
{
  CONTEXT ctx{};
  ctx.ContextFlags = CONTEXT_FULL;
  const HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, tid);
  Require(thread != nullptr, "OpenThread failed");
  Require(SuspendThread(thread) != static_cast<DWORD>(-1), "SuspendThread failed");
  const bool ok = GetThreadContext(thread, &ctx) != FALSE;
  Require(ResumeThread(thread) != static_cast<DWORD>(-1), "ResumeThread failed");
  CloseHandle(thread);
  Require(ok, "GetThreadContext failed");
  return ctx;
}

void NameMainThreadInSharedHeartbeat(skydiag::SharedLayout* shared, std::uint32_t mainTid)
{
  const std::uint32_t index = shared->header.write_index++;
  auto& event = shared->events[index % shared->header.capacity];
  event.tid = 40000u;
  event.qpc = shared->header.last_heartbeat_qpc;
  event.type = static_cast<std::uint16_t>(skydiag::EventType::kHeartbeat);
  event.size = static_cast<std::uint16_t>(sizeof(event.payload));
  event.payload.b = mainTid;
  event.seq = index * 2u;
}

// ADR-0031: first two occurrences of a handled fault still write a dump first
// (held as SkyrimDiag_Released_*.dmp); from the third occurrence in the same
// session (including on the main thread), recovery is checked first so no dump
// is written when the game keeps running. If the game then exits abnormally
// within a minute, post-exit exception metadata is recorded without needing a
// Crash Logger crash log.
void TestRepeatedHandledFault_FirstTwoWriteDumpsThenThirdSkipsDumpAndReportsAbnormalExit()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_repeated_fault_progression");
  ClearLog(outBase);

  auto shared = MakeSharedLayout();
  shared->header.qpc_freq = QpcFrequency();
  shared->header.last_heartbeat_qpc = QpcNow();

  auto child = LaunchSleepingChildProcess();
  const CONTEXT faultContext = CaptureLiveThreadContext(child.pi.dwThreadId);
  constexpr std::uint64_t kFaultAddr = 0x7FF7055F1234ull;
  NameMainThreadInSharedHeartbeat(shared.get(), child.pi.dwThreadId);

  auto proc = MakeAttachedProcessForChild(child, shared.get());
  proc.crashEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  Require(proc.crashEvent != nullptr, "CreateEventW failed");

  std::atomic_bool stopHeartbeat{ false };
  std::thread heartbeatThread([&] {
    while (!stopHeartbeat.load()) {
      shared->header.last_heartbeat_qpc += 1'000'000ull;
      Sleep(100);
    }
  });

  auto publishFault = [&](std::uint32_t seq) {
    shared->header.state_flags = skydiag::kState_Frozen;
    shared->header.crash.exception_code = 0xC0000005u;
    shared->header.crash.exception_addr = kFaultAddr;
    shared->header.crash.faulting_tid = child.pi.dwThreadId;
    shared->header.crash.context = faultContext;
    shared->header.crash.exception_record.ExceptionCode = 0xC0000005u;
    shared->header.crash.exception_record.ExceptionAddress = reinterpret_cast<PVOID>(kFaultAddr);
    shared->header.crash_seq = seq;
    Require(SetEvent(proc.crashEvent) != FALSE, "SetEvent failed");
  };

  HelperConfig cfg = MakeTestConfig();
  skydiag::helper::internal::HelperLoopState state{};

  // 1st occurrence: writes a dump first and holds it on recovery.
  publishFault(2u);
  Require(HandleCrashEventTickForState(cfg, proc, outBase, &state), "1st fault handled");
  const std::wstring firstHeldDump = state.crashCaptured.releasedDumpPath;
  Require(!firstHeldDump.empty() && FileExists(firstHeldDump), "1st handled fault writes and holds a dump");
  Require((shared->header.state_flags & skydiag::kState_Frozen) == 0u, "1st handled fault thaws capture");
  Require(
    !skydiag::helper::internal::IsRepeatedRecoveredFault(state.crashCaptured.recoveredFaults, 0xC0000005u, kFaultAddr),
    "seen once is not yet repeated");

  // 2nd occurrence: still writes a dump first, replacing the first held dump.
  publishFault(4u);
  Require(HandleCrashEventTickForState(cfg, proc, outBase, &state), "2nd fault handled");
  const std::wstring secondHeldDump = state.crashCaptured.releasedDumpPath;
  Require(!secondHeldDump.empty() && FileExists(secondHeldDump), "2nd handled fault writes and holds a dump");
  Require(!FileExists(firstHeldDump), "1st held dump is discarded once the 2nd dump is written");
  Require((shared->header.state_flags & skydiag::kState_Frozen) == 0u, "2nd handled fault thaws capture");
  Require(
    skydiag::helper::internal::IsRepeatedRecoveredFault(state.crashCaptured.recoveredFaults, 0xC0000005u, kFaultAddr),
    "seen twice marks the fault as repeated for the session");

  // 3rd occurrence (on the main thread): checks recovery first and writes no dump at all.
  publishFault(6u);
  Require(HandleCrashEventTickForState(cfg, proc, outBase, &state), "3rd fault handled");
  stopHeartbeat.store(true);
  heartbeatThread.join();

  Require(!FileExists(secondHeldDump), "2nd held dump is settled when the 3rd event is released without a dump");
  Require(!HasDumpFile(outBase), "3rd recovered fault leaves no dump file on disk");
  Require(state.crashCaptured.releasedDumpPath.empty(), "no held dump remains after 3rd release");
  Require((shared->header.state_flags & skydiag::kState_Frozen) == 0u, "3rd handled fault thaws capture");
  Require(state.crashCaptured.releasedCrashSeq == 6u, "3rd generation is marked released");
  Require(state.crashCaptured.releasedOnBriefHeartbeat, "3rd release is marked brief-heartbeat");
  Require(!state.crashCaptured.releasedInThreadDumpWindow, "releasedInThreadDumpWindow must stay false");
  Require(state.crashCaptured.recoveredFaults.entries[0].count == 3u, "release without dump still increments count");

  // Abnormal exit within 60 s of the 3rd release records exception metadata even with no held dump and no Crash Logger log.
  shared->header.last_heartbeat_qpc = QpcNow();
  TerminateWithExitCode(child, 1u);
  Require(HandleProcessExitTick(cfg, proc, outBase, &state), "Process exit tick handles abnormal exit");
  Require(!HasDumpFile(outBase), "Abnormal exit after dump-less release creates no dump file");
  const auto evidence = ReadAllTextUtf8(
    FindSingleFileByPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_", L".json"));
  AssertContains(
    evidence,
    "\"reason\": \"released_fault_followed_by_abnormal_exit\"",
    "Post-exit metadata records the released fault after abnormal exit");
  AssertContains(evidence, "\"crash_seq\": 6", "Post-exit metadata records the 3rd crash sequence");

  CloseHandle(proc.crashEvent);
  proc.crashEvent = nullptr;
  TerminateChildProcess(&child);
  ShutdownRetentionWorker();
  std::filesystem::remove_all(outBase);
}

// ADR-0031: when a repeated fault does not recover while the game process stays
// alive, the helper writes the crash dump at the configured size after the check.
void TestRepeatedHandledFault_WritesDumpWhenGameDoesNotRecover()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_repeated_fault_unrecovered");
  ClearLog(outBase);

  auto shared = MakeSharedLayout();
  shared->header.qpc_freq = QpcFrequency();
  shared->header.last_heartbeat_qpc = QpcNow();
  shared->header.state_flags = skydiag::kState_Frozen;

  auto child = LaunchSleepingChildProcess();
  const CONTEXT faultContext = CaptureLiveThreadContext(child.pi.dwThreadId);
  constexpr std::uint64_t kFaultAddr = 0x7FF7055F5678ull;
  NameMainThreadInSharedHeartbeat(shared.get(), child.pi.dwThreadId);

  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.crash.exception_addr = kFaultAddr;
  shared->header.crash.faulting_tid = child.pi.dwThreadId;
  shared->header.crash.context = faultContext;
  shared->header.crash.exception_record.ExceptionCode = 0xC0000005u;
  shared->header.crash.exception_record.ExceptionAddress = reinterpret_cast<PVOID>(kFaultAddr);
  shared->header.crash_seq = 6u;

  auto proc = MakeAttachedProcessForChild(child, shared.get());
  proc.crashEvent = CreateEventW(nullptr, TRUE, TRUE, nullptr);
  Require(proc.crashEvent != nullptr, "CreateEventW failed");

  HelperConfig cfg = MakeTestConfig();
  skydiag::helper::internal::HelperLoopState state{};
  skydiag::helper::internal::NoteRecoveredFault(&state.crashCaptured.recoveredFaults, 0xC0000005u, kFaultAddr);
  skydiag::helper::internal::NoteRecoveredFault(&state.crashCaptured.recoveredFaults, 0xC0000005u, kFaultAddr);

  Require(HandleCrashEventTickForState(cfg, proc, outBase, &state), "Unrecovered repeated fault is handled");
  Require(state.crashCaptured.latched, "Unrecovered repeated fault is latched as a crash");
  Require(HasDumpFile(outBase) && FileExists(state.capturedCrashDumpPath), "Crash dump is written once stall is confirmed");
  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(
    log,
    "The game did not recover from this repeated exception; writing the crash dump now.",
    "Log explains writing the dump after the failed recovery check");

  CloseHandle(proc.crashEvent);
  proc.crashEvent = nullptr;
  TerminateChildProcess(&child);
  ShutdownRetentionWorker();
  std::filesystem::remove_all(outBase);
}

// ADR-0031: when a repeated fault kills the game before the pre-dump check can
// write a dump, only post-exit exception metadata is recorded (an earlier held
// dump from the same repeated handled fault is discarded rather than promoted,
// while a held dump from a different recent fault is still rescued per ADR-0028).
void TestRepeatedHandledFault_ExitedGameRecordsMetadataOnly()
{
  constexpr std::uint64_t kRepeatedAddr = 0x7FF7055F9999ull;
  for (const bool heldFromSameFault : { true, false }) {
    const auto outBase = MakeTempDir(L"skydiag_helper_repeated_fault_exited");
    ClearLog(outBase);

    const auto heldDump = outBase / L"SkyrimDiag_Released_20261111_120000_001.dmp";
    const auto promotedDump = outBase / L"SkyrimDiag_Crash_20261111_120000_001.dmp";
    WriteAllTextUtf8(heldDump, "earlier released dump");

    auto shared = MakeSharedLayout();
    shared->header.qpc_freq = QpcFrequency();
    shared->header.last_heartbeat_qpc = QpcNow();
    shared->header.state_flags = skydiag::kState_Frozen;
    shared->header.crash.exception_code = 0xC0000005u;
    shared->header.crash.exception_addr = kRepeatedAddr;
    shared->header.crash.faulting_tid = 4242u;
    shared->header.crash_seq = 6u;

    auto child = LaunchSleepingChildProcess();
    auto proc = MakeAttachedProcessForChild(child, shared.get());
    proc.crashEvent = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    Require(proc.crashEvent != nullptr, "CreateEventW failed");

    HelperConfig cfg = MakeTestConfig();
    cfg.enableWerDumpFallbackHint = true;
    skydiag::helper::internal::HelperLoopState state{};
    skydiag::helper::internal::NoteRecoveredFault(&state.crashCaptured.recoveredFaults, 0xC0000005u, kRepeatedAddr);
    skydiag::helper::internal::NoteRecoveredFault(&state.crashCaptured.recoveredFaults, 0xC0000005u, kRepeatedAddr);
    state.crashCaptured.releasedCrashSeq = 4u;
    state.crashCaptured.releasedOnBriefHeartbeat = true;
    state.crashCaptured.releasedCrashTick64 = GetTickCount64() - 5'000u;
    state.crashCaptured.releasedDumpPath = heldDump.wstring();
    state.crashCaptured.releasedDumpExceptionCode = 0xC0000005u;
    state.crashCaptured.releasedDumpExceptionAddr = heldFromSameFault ? kRepeatedAddr : 0x7FF7055F0001ull;

    TerminateWithExitCode(child, 1u);
    Require(HandleCrashEventTickForState(cfg, proc, outBase, &state), "Crash tick consumes exited repeated fault");
    Require(
      state.crashCaptured.dumpWriteFailedCrashSeq == 6u && state.crashCaptured.dumpWriteFailedProcessExited,
      "Recorded as exited before dump");
    Require(HandleProcessExitTick(cfg, proc, outBase, &state), "Process exit tick handles exit");

    const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
    Require(log.find("Crash dump attempt") == std::string::npos, "No MiniDumpWriteDump attempt on dead process");
    const auto evidence = ReadAllTextUtf8(
      FindSingleFileByPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_", L".json"));
    AssertContains(
      evidence,
      "\"reason\": \"committed_fault_dump_write_failed_process_exited\"",
      "Post-exit metadata records that the game exited before a dump could be written");

    if (heldFromSameFault) {
      Require(!HasDumpFile(outBase), "Same repeated fault's earlier handled dump is discarded, leaving metadata only");
      Require(!state.crashCaptured.latched, "Metadata-only exit does not latch a dump");
    } else {
      Require(FileExists(promotedDump), "A different fault's recent held dump is still rescued per ADR-0028");
      Require(state.crashCaptured.latched, "Rescued dump from another fault is latched");
    }

    CloseHandle(proc.crashEvent);
    proc.crashEvent = nullptr;
    TerminateChildProcess(&child);
    ShutdownRetentionWorker();
    std::filesystem::remove_all(outBase);
  }
}

// ADR-0032. A manual-reset event as the plugin or the helper makes it.
HANDLE MakeSignalEvent(bool signaled)
{
  const HANDLE event = CreateEventW(nullptr, TRUE, signaled ? TRUE : FALSE, nullptr);
  Require(event != nullptr, "CreateEventW failed");
  return event;
}

bool IsSignaled(HANDLE event)
{
  return WaitForSingleObject(event, 0) == WAIT_OBJECT_0;
}

std::size_t CountOccurrences(std::string_view text, std::string_view needle)
{
  std::size_t count = 0;
  for (std::size_t at = text.find(needle); at != std::string_view::npos; at = text.find(needle, at + needle.size())) {
    ++count;
  }
  return count;
}

// ADR-0032: a fault at an address that was handled twice goes to the recovery
// check first (ADR-0031). When the plugin says it was not handled, the helper
// writes the dump at once instead of watching the heartbeat for 6 s, even
// while the heartbeat keeps advancing (a crash on a thread the game loop does
// not wait for), and tells the plugin when the dump is written.
void TestUnhandledSignal_RepeatedFaultIsDumpedAtOnce()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_unhandled_repeated");
  ClearLog(outBase);

  auto shared = MakeSharedLayout();
  shared->header.qpc_freq = QpcFrequency();
  shared->header.last_heartbeat_qpc = QpcNow();
  shared->header.state_flags = skydiag::kState_Frozen;

  auto child = LaunchSleepingChildProcess();
  const CONTEXT faultContext = CaptureLiveThreadContext(child.pi.dwThreadId);
  constexpr std::uint64_t kFaultAddr = 0x7FF7055F7777ull;
  NameMainThreadInSharedHeartbeat(shared.get(), child.pi.dwThreadId);

  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.crash.exception_addr = kFaultAddr;
  shared->header.crash.faulting_tid = child.pi.dwThreadId;
  shared->header.crash.context = faultContext;
  shared->header.crash.exception_record.ExceptionCode = 0xC0000005u;
  shared->header.crash.exception_record.ExceptionAddress = reinterpret_cast<PVOID>(kFaultAddr);
  shared->header.crash_seq = 6u;

  auto proc = MakeAttachedProcessForChild(child, shared.get());
  proc.crashEvent = MakeSignalEvent(true);
  proc.unhandledEvent = MakeSignalEvent(true);
  proc.dumpSettledEvent = MakeSignalEvent(false);

  HelperConfig cfg = MakeTestConfig();
  skydiag::helper::internal::HelperLoopState state{};
  skydiag::helper::internal::NoteRecoveredFault(&state.crashCaptured.recoveredFaults, 0xC0000005u, kFaultAddr);
  skydiag::helper::internal::NoteRecoveredFault(&state.crashCaptured.recoveredFaults, 0xC0000005u, kFaultAddr);

  std::atomic_bool stopHeartbeat{ false };
  std::thread heartbeatThread([&] {
    while (!stopHeartbeat.load()) {
      shared->header.last_heartbeat_qpc += 1'000'000ull;
      Sleep(100);
    }
  });
  const bool handled = HandleCrashEventTickForState(cfg, proc, outBase, &state);
  stopHeartbeat.store(true);
  heartbeatThread.join();

  Require(handled, "The unhandled repeated fault is handled");
  Require(state.crashCaptured.latched, "It is latched as a crash although the heartbeat kept advancing");
  Require(HasDumpFile(outBase) && FileExists(state.capturedCrashDumpPath), "The crash dump is written");
  Require(IsSignaled(proc.dumpSettledEvent), "The plugin is told that the dump is written");
  Require(state.crashCaptured.unhandledSignalCrashSeq == 6u, "The signal is noted for this crash generation");
  Require((shared->header.state_flags & skydiag::kState_Frozen) != 0u, "A kept crash stays frozen");
  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  const std::regex attemptStarted(
    R"(Crash dump attempt 1 started at [0-9:.]+ \(([0-9]+) ms after the crash event\)\.)");
  std::smatch attemptTiming;
  Require(std::regex_search(log, attemptTiming, attemptStarted), "The start of the first dump attempt is logged");
  Require(std::stoull(attemptTiming[1].str()) < 4000u, "The dump is not preceded by the 6 s recovery check");
  AssertContains(
    log,
    "checking whether the game recovers before writing a crash dump",
    "The repeated fault still starts with the recovery check");
  AssertContains(
    log,
    "it reached the process's top-level exception filter",
    "The log says why the check ended");
  AssertContains(
    log,
    "The game did not handle this repeated exception; writing the crash dump now.",
    "The log says the dump follows the signal");
  const auto manifest = ReadAllTextUtf8(FindSingleFileByPrefix(outBase, L"SkyrimDiag_Incident_Crash_", L".json"));
  AssertContains(manifest, "\"unhandled_exception_signal\": true", "The incident manifest records the signal");

  CloseHandle(proc.crashEvent);
  CloseHandle(proc.unhandledEvent);
  CloseHandle(proc.dumpSettledEvent);
  proc.crashEvent = nullptr;
  TerminateChildProcess(&child);
  ShutdownRetentionWorker();
  std::filesystem::remove_all(outBase);
}

// ADR-0032: an exception whose capture was released at the cap of the
// held-back late recovery sets the plugin's signal again each time its code
// handles it. The signal is not used for it: the plugin's hold is ended at
// once, and the repeated exception is released on the heartbeat without a
// dump, as any repeated handled exception (the same setup is dumped at once
// in TestUnhandledSignal_RepeatedFaultIsDumpedAtOnce).
void TestSignalLeftSetFault_IsJudgedByTheHeartbeat()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_signal_left_set");
  ClearLog(outBase);

  auto shared = MakeSharedLayout();
  shared->header.qpc_freq = QpcFrequency();
  shared->header.last_heartbeat_qpc = QpcNow();
  shared->header.state_flags = skydiag::kState_Frozen;

  auto child = LaunchSleepingChildProcess();
  const CONTEXT faultContext = CaptureLiveThreadContext(child.pi.dwThreadId);
  constexpr std::uint64_t kFaultAddr = 0x7FF7055F8888ull;
  NameMainThreadInSharedHeartbeat(shared.get(), child.pi.dwThreadId);

  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.crash.exception_addr = kFaultAddr;
  shared->header.crash.faulting_tid = child.pi.dwThreadId;
  shared->header.crash.context = faultContext;
  shared->header.crash.exception_record.ExceptionCode = 0xC0000005u;
  shared->header.crash.exception_record.ExceptionAddress = reinterpret_cast<PVOID>(kFaultAddr);
  shared->header.crash_seq = 8u;

  auto proc = MakeAttachedProcessForChild(child, shared.get());
  proc.crashEvent = MakeSignalEvent(true);
  proc.unhandledEvent = MakeSignalEvent(true);
  proc.dumpSettledEvent = MakeSignalEvent(false);

  HelperConfig cfg = MakeTestConfig();
  skydiag::helper::internal::HelperLoopState state{};
  auto& crash = state.crashCaptured;
  skydiag::helper::internal::NoteRecoveredFault(&crash.recoveredFaults, 0xC0000005u, kFaultAddr);
  skydiag::helper::internal::NoteRecoveredFault(&crash.recoveredFaults, 0xC0000005u, kFaultAddr);
  skydiag::helper::internal::NoteRecoveredFault(&crash.signalLeftSetFaults, 0xC0000005u, kFaultAddr);

  std::atomic_bool stopHeartbeat{ false };
  std::thread heartbeatThread([&] {
    while (!stopHeartbeat.load()) {
      shared->header.last_heartbeat_qpc += 1'000'000ull;
      Sleep(100);
    }
  });
  // The release lets go of both events again, so when the hold ended is
  // watched from the side.
  // On this path no dump is written, so nothing else would set the event.
  std::atomic_bool settled{ false };
  std::thread settleWatcher([&] {
    settled.store(WaitForSingleObject(proc.dumpSettledEvent, 3000) == WAIT_OBJECT_0);
  });
  const bool handled = HandleCrashEventTickForState(cfg, proc, outBase, &state);
  settleWatcher.join();
  stopHeartbeat.store(true);
  heartbeatThread.join();

  Require(handled, "The exception is handled");
  Require(!crash.latched, "It is released on the heartbeat although the signal is set");
  Require(!HasDumpFile(outBase), "No dump is written");
  Require(settled.load(), "The plugin's hold is ended although no dump is written");
  Require(crash.unhandledSignalCrashSeq != 8u, "The signal is not noted as this incident's");
  Require(crash.releasedCrashSeq == 8u, "A later exit does not re-report it");
  Require((shared->header.state_flags & skydiag::kState_Frozen) == 0u, "Thawed for a later exception");
  Require(
    !IsSignaled(proc.unhandledEvent) && !IsSignaled(proc.dumpSettledEvent),
    "Both events are let go with the incident");
  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(log, "that report is not used for it", "The log says the report is not used");
  AssertContains(
    log,
    "No dump written: this repeated exception was handled again and the game kept running",
    "The log says it was released without a dump");
  Require(
    log.find("it reached the process's top-level exception filter") == std::string::npos,
    "It is not called unhandled");

  CloseHandle(proc.crashEvent);
  CloseHandle(proc.unhandledEvent);
  CloseHandle(proc.dumpSettledEvent);
  proc.crashEvent = nullptr;
  TerminateChildProcess(&child);
  ShutdownRetentionWorker();
  std::filesystem::remove_all(outBase);
}

// ADR-0032: the helper's "dump settled" event is cleared when an incident is
// let go. One that a newer crash record superseded is never let go, so a new
// incident starts by clearing it: left set, it would end the plugin's hold of
// the new crash before its dump is written.
void TestCrashEventTick_ClearsADumpSettledLeftFromAnEarlierIncident()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_stale_dump_settled");
  ClearLog(outBase);

  auto shared = MakeSharedLayout();
  shared->header.qpc_freq = QpcFrequency();
  shared->header.last_heartbeat_qpc = QpcNow();
  shared->header.state_flags = skydiag::kState_Frozen;

  auto child = LaunchSleepingChildProcess();
  const CONTEXT faultContext = CaptureLiveThreadContext(child.pi.dwThreadId);
  constexpr std::uint64_t kFaultAddr = 0x7FF7055F9999ull;
  NameMainThreadInSharedHeartbeat(shared.get(), child.pi.dwThreadId);

  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.crash.exception_addr = kFaultAddr;
  shared->header.crash.faulting_tid = child.pi.dwThreadId;
  shared->header.crash.context = faultContext;
  shared->header.crash.exception_record.ExceptionCode = 0xC0000005u;
  shared->header.crash.exception_record.ExceptionAddress = reinterpret_cast<PVOID>(kFaultAddr);
  shared->header.crash_seq = 10u;

  auto proc = MakeAttachedProcessForChild(child, shared.get());
  proc.crashEvent = MakeSignalEvent(true);
  proc.unhandledEvent = MakeSignalEvent(false);
  proc.dumpSettledEvent = MakeSignalEvent(true);  // left from the superseded incident

  // A repeated handled exception: recovery is checked for seconds before any
  // dump, which is when the stale event would let the game end.
  HelperConfig cfg = MakeTestConfig();
  skydiag::helper::internal::HelperLoopState state{};
  skydiag::helper::internal::NoteRecoveredFault(&state.crashCaptured.recoveredFaults, 0xC0000005u, kFaultAddr);
  skydiag::helper::internal::NoteRecoveredFault(&state.crashCaptured.recoveredFaults, 0xC0000005u, kFaultAddr);

  std::atomic_bool stopHeartbeat{ false };
  std::thread heartbeatThread([&] {
    while (!stopHeartbeat.load()) {
      shared->header.last_heartbeat_qpc += 1'000'000ull;
      Sleep(100);
    }
  });
  // The release clears the event too, but only after the recovery check
  // (two heartbeat windows of 2 s): it has to be seen cleared before that.
  std::atomic_bool clearedDuringTheCheck{ false };
  std::thread settleWatcher([&] {
    const ULONGLONG until = GetTickCount64() + 3000u;
    while (GetTickCount64() < until) {
      if (!IsSignaled(proc.dumpSettledEvent)) {
        clearedDuringTheCheck.store(true);
        return;
      }
      Sleep(20);
    }
  });
  const bool handled = HandleCrashEventTickForState(cfg, proc, outBase, &state);
  settleWatcher.join();
  stopHeartbeat.store(true);
  heartbeatThread.join();

  Require(handled, "The exception is handled");
  Require(clearedDuringTheCheck.load(), "The event of an earlier incident is cleared when a new one starts");
  Require(!state.crashCaptured.latched && !HasDumpFile(outBase), "The repeated exception is released without a dump");

  CloseHandle(proc.crashEvent);
  CloseHandle(proc.unhandledEvent);
  CloseHandle(proc.dumpSettledEvent);
  proc.crashEvent = nullptr;
  TerminateChildProcess(&child);
  ShutdownRetentionWorker();
  std::filesystem::remove_all(outBase);
}

// ADR-0032: on the ordinary path the dump is written first. With the plugin's
// signal the helper keeps it as the crash without the 3 s exit wait and the
// heartbeat checks, and does not release it although the heartbeat advances.
void TestUnhandledSignal_FirstFaultIsKeptWithoutWaitingForTheHeartbeat()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_unhandled_first");
  ClearLog(outBase);

  auto shared = MakeSharedLayout();
  shared->header.qpc_freq = QpcFrequency();
  shared->header.last_heartbeat_qpc = QpcNow();
  shared->header.state_flags = skydiag::kState_Frozen;

  auto child = LaunchSleepingChildProcess();
  const CONTEXT faultContext = CaptureLiveThreadContext(child.pi.dwThreadId);
  constexpr std::uint64_t kFaultAddr = 0x7FF7055F8888ull;
  NameMainThreadInSharedHeartbeat(shared.get(), child.pi.dwThreadId);

  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.crash.exception_addr = kFaultAddr;
  shared->header.crash.faulting_tid = child.pi.dwThreadId;
  shared->header.crash.context = faultContext;
  shared->header.crash.exception_record.ExceptionCode = 0xC0000005u;
  shared->header.crash.exception_record.ExceptionAddress = reinterpret_cast<PVOID>(kFaultAddr);
  shared->header.crash_seq = 2u;

  auto proc = MakeAttachedProcessForChild(child, shared.get());
  proc.crashEvent = MakeSignalEvent(true);
  proc.unhandledEvent = MakeSignalEvent(true);
  proc.dumpSettledEvent = MakeSignalEvent(false);

  HelperConfig cfg = MakeTestConfig();
  skydiag::helper::internal::HelperLoopState state{};

  std::atomic_bool stopHeartbeat{ false };
  std::thread heartbeatThread([&] {
    while (!stopHeartbeat.load()) {
      shared->header.last_heartbeat_qpc += 1'000'000ull;
      Sleep(100);
    }
  });
  const ULONGLONG startTick = GetTickCount64();
  const bool handled = HandleCrashEventTickForState(cfg, proc, outBase, &state);
  const ULONGLONG elapsedMs = GetTickCount64() - startTick;
  stopHeartbeat.store(true);
  heartbeatThread.join();

  Require(handled, "The unhandled fault is handled");
  Require(state.crashCaptured.latched, "It is kept as a crash although the heartbeat kept advancing");
  Require(state.crashCaptured.releasedDumpPath.empty(), "Its dump is not held as a released one");
  Require(FileExists(state.capturedCrashDumpPath), "The crash dump is kept");
  Require(elapsedMs < 2500u, "Neither the 3 s exit wait nor the heartbeat checks are waited for");
  Require(IsSignaled(proc.dumpSettledEvent), "The plugin is told that the dump is written");
  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  Require(
    CountOccurrences(log, "it reached the process's top-level exception filter") == 1u,
    "The signal is logged once for the incident, by whichever filter sees it first");
  Require(
    log.find("likely a handled first-chance exception") == std::string::npos,
    "The heartbeat must not release an exception the plugin reported as unhandled");

  CloseHandle(proc.crashEvent);
  CloseHandle(proc.unhandledEvent);
  CloseHandle(proc.dumpSettledEvent);
  proc.crashEvent = nullptr;
  TerminateChildProcess(&child);
  ShutdownRetentionWorker();
  std::filesystem::remove_all(outBase);
}

// ADR-0032: without the signal a handled fault is released as before, and the
// release clears the incident's signals, so the next crash does not find a
// "dump settled" left from this one and go on before its dump is written.
void TestUnhandledSignal_ReleaseClearsTheIncidentsSignals()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_unhandled_release");
  ClearLog(outBase);

  auto shared = MakeSharedLayout();
  shared->header.qpc_freq = QpcFrequency();
  shared->header.last_heartbeat_qpc = QpcNow();
  shared->header.state_flags = skydiag::kState_Frozen;

  auto child = LaunchSleepingChildProcess();
  const CONTEXT faultContext = CaptureLiveThreadContext(child.pi.dwThreadId);
  constexpr std::uint64_t kFaultAddr = 0x7FF7055F6666ull;
  NameMainThreadInSharedHeartbeat(shared.get(), child.pi.dwThreadId);

  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.crash.exception_addr = kFaultAddr;
  shared->header.crash.faulting_tid = child.pi.dwThreadId;
  shared->header.crash.context = faultContext;
  shared->header.crash.exception_record.ExceptionCode = 0xC0000005u;
  shared->header.crash.exception_record.ExceptionAddress = reinterpret_cast<PVOID>(kFaultAddr);
  shared->header.crash_seq = 2u;

  auto proc = MakeAttachedProcessForChild(child, shared.get());
  proc.crashEvent = MakeSignalEvent(true);
  proc.unhandledEvent = MakeSignalEvent(false);
  proc.dumpSettledEvent = MakeSignalEvent(false);

  HelperConfig cfg = MakeTestConfig();
  skydiag::helper::internal::HelperLoopState state{};

  std::atomic_bool stopHeartbeat{ false };
  std::thread heartbeatThread([&] {
    while (!stopHeartbeat.load()) {
      shared->header.last_heartbeat_qpc += 1'000'000ull;
      Sleep(100);
    }
  });
  const bool handled = HandleCrashEventTickForState(cfg, proc, outBase, &state);
  stopHeartbeat.store(true);
  heartbeatThread.join();

  Require(handled && !state.crashCaptured.latched, "A handled fault is released as before");
  Require(state.crashCaptured.unhandledSignalCrashSeq == 0u, "No signal was noted");
  Require((shared->header.state_flags & skydiag::kState_Frozen) == 0u, "The release thaws capture");
  Require(!IsSignaled(proc.dumpSettledEvent), "The release clears the dump-settled signal of this incident");
  Require(!IsSignaled(proc.unhandledEvent), "The unhandled signal stays clear");
  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  AssertContains(log, "likely a handled first-chance exception", "The heartbeat still releases a handled fault");

  CloseHandle(proc.crashEvent);
  CloseHandle(proc.unhandledEvent);
  CloseHandle(proc.dumpSettledEvent);
  proc.crashEvent = nullptr;
  TerminateChildProcess(&child);
  ShutdownRetentionWorker();
  std::filesystem::remove_all(outBase);
}

// The verdict of an exit code. ADR-0032: the plugin's signal comes first, in
// the one function every reader of an exit code goes through.
void TestClassifyExitCodeVerdict_LooksAtThePluginsSignalFirst()
{
  using skydiag::helper::internal::ClassifyExitCodeVerdictWithContext;
  using skydiag::helper::internal::FilterVerdict;

  const auto outBase = MakeTempDir(L"skydiag_helper_classify_exit");
  ClearLog(outBase);
  const HelperConfig cfg = MakeTestConfig();
  auto info = skydiag::helper::internal::BuildCrashEventInfo(0xC0000005u, 0x12345678u, 1u, 0u);
  info.crashSeq = 4u;
  const HANDLE set = MakeSignalEvent(true);
  const HANDLE clear = MakeSignalEvent(false);

  CrashCaptureState crashState{};
  Require(
    ClassifyExitCodeVerdictWithContext(cfg, 0u, set, info, outBase, L"test", -1, &crashState) == FilterVerdict::kKeepDump,
    "Reported as not handled: kept although the process ended with code 0");
  Require(crashState.unhandledSignalCrashSeq == 4u, "The signal is noted for the incident");
  Require(
    ClassifyExitCodeVerdictWithContext(cfg, 1u, set, info, outBase, L"test", -1, &crashState) == FilterVerdict::kKeepDump,
    "Reported as not handled: kept with any other code too");
  Require(
    ClassifyExitCodeVerdictWithContext(cfg, 0u, clear, info, outBase, L"test", -1, &crashState) ==
      FilterVerdict::kDeleteBenign,
    "Without the signal, code 0 releases the exception as handled");
  Require(
    ClassifyExitCodeVerdictWithContext(cfg, 0u, nullptr, info, outBase, L"test", -1, &crashState) ==
      FilterVerdict::kDeleteBenign,
    "An older plugin has no signal: code 0 releases the exception as handled");
  Require(
    ClassifyExitCodeVerdictWithContext(cfg, 1u, clear, info, outBase, L"test", -1, &crashState) == FilterVerdict::kKeepDump,
    "A non-zero code keeps the dump as before");

  const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
  Require(
    CountOccurrences(log, "it reached the process's top-level exception filter") == 1u,
    "The signal is logged once for the incident");
  Require(
    CountOccurrences(log, "process exited normally (context=test, exit_code=0)") == 2u,
    "Only the two exits without the signal are called normal");

  CloseHandle(set);
  CloseHandle(clear);
  std::filesystem::remove_all(outBase);
}

// ADR-0032: the pure rules of an exit with code 0.
static_assert(skydiag::helper::internal::DoesCapturedCrashOutliveZeroExit(true, true, false));
static_assert(!skydiag::helper::internal::DoesCapturedCrashOutliveZeroExit(false, true, false), "nothing captured");
static_assert(!skydiag::helper::internal::DoesCapturedCrashOutliveZeroExit(true, false, false), "signal taken back");
static_assert(
  !skydiag::helper::internal::DoesCapturedCrashOutliveZeroExit(true, true, true),
  "the game ran on for minutes: the signal may be one left set by code that handled the exception");
static_assert(skydiag::helper::internal::IsLateRecoveryWithheld(2u, 2u));
static_assert(
  skydiag::helper::internal::RecoveredFaultCount(skydiag::helper::internal::RecoveredFaultHistory{}, 0xC0000005u, 0x1000u) == 0u,
  "an empty history holds no fault");
static_assert(skydiag::helper::internal::ShouldWithholdLateRecovery(true, 1'000u, 121'000u));
static_assert(skydiag::helper::internal::ShouldWithholdLateRecovery(
  true, 1'000u, 1'000u + skydiag::helper::internal::kLateRecoveryWithheldMaxMs - 1u));
static_assert(
  !skydiag::helper::internal::ShouldWithholdLateRecovery(
    true, 1'000u, 1'000u + skydiag::helper::internal::kLateRecoveryWithheldMaxMs),
  "at the cap: no crash handler takes that long with the game running on");
static_assert(!skydiag::helper::internal::ShouldWithholdLateRecovery(false, 1'000u, 121'000u), "signal taken back");
static_assert(
  skydiag::helper::internal::kLateRecoveryWithheldMaxMs > skydiag::helper::internal::kLateRecoveryMinAliveMs,
  "the cap must leave room for the late recovery to be held back at all");
static_assert(!skydiag::helper::internal::IsLateRecoveryWithheld(0u, 0u), "none noted");
static_assert(!skydiag::helper::internal::IsLateRecoveryWithheld(2u, 4u), "an earlier capture's");
static_assert(skydiag::helper::internal::IsNormalExitForCapturedCrash(0u, /*crashOutlivesZeroExit=*/false));
static_assert(!skydiag::helper::internal::IsNormalExitForCapturedCrash(0u, /*crashOutlivesZeroExit=*/true));
static_assert(!skydiag::helper::internal::IsNormalExitForCapturedCrash(1u, /*crashOutlivesZeroExit=*/false));
static_assert(!skydiag::helper::internal::IsNormalExitForCapturedCrash(1u, /*crashOutlivesZeroExit=*/true));
static_assert(skydiag::helper::internal::ShouldReportReleasedCrashOnUnhandledSignal(true, 100'000u, 105'000u));
static_assert(
  !skydiag::helper::internal::ShouldReportReleasedCrashOnUnhandledSignal(false, 100'000u, 105'000u),
  "no signal");
static_assert(
  !skydiag::helper::internal::ShouldReportReleasedCrashOnUnhandledSignal(true, 100'000u, 190'000u),
  "a signal still set long after the release is not that exit's crash");
static_assert(
  !skydiag::helper::internal::ShouldReportReleasedCrashOnUnhandledSignal(true, 100'000u, 99'000u),
  "a tick count that went back");

// ADR-0032: the plugin reported the captured exception as not handled and no
// filter resumed it, and the process then ended with code 0 (a filter under
// the plugin's, or the game closing on another thread). That exit code does
// not undo the crash, and its viewer opens. With the signal taken back it
// does, as before. Once the late recovery was held back (the game ran on for
// minutes, so the signal may be one left set by code that handled the
// exception) only the dump is kept, as before.
void TestHandleProcessExitTick_KeepsACrashReportedUnhandledAtZeroExit()
{
  struct Case
  {
    const char* name;
    bool signalSet;
    bool lateRecoveryWithheld;
    bool expectCrashKept;
    bool expectDumpKept;
  };
  const Case cases[] = {
    { "reported as not handled: the crash is kept", true, false, true, true },
    { "signal taken back: a normal exit", false, false, false, false },
    { "reported as not handled, but the game ran on for minutes: only the dump is kept", true, true, false, true },
  };
  for (const auto& c : cases) {
    const auto outBase = MakeTempDir(L"skydiag_helper_exit_tick_unhandled_zero_exit");
    ClearLog(outBase);

    const auto dumpPath = outBase / "SkyrimDiag_Crash_20261113_170000_001.dmp";
    const auto reportPath = outBase / "SkyrimDiag_Crash_20261113_170000_001_SkyrimDiagReport.txt";
    WriteAllTextUtf8(dumpPath, "dump");
    WriteAllTextUtf8(reportPath, "report");

    auto shared = MakeSharedLayout();
    shared->header.crash_seq = 2u;
    shared->header.crash.exception_code = 0xC0000005u;
    shared->header.state_flags = skydiag::kState_Frozen;

    auto child = LaunchSleepingChildProcess();
    auto proc = MakeAttachedProcessForChild(child, shared.get());
    proc.unhandledEvent = MakeSignalEvent(c.signalSet);

    HelperConfig cfg = MakeTestConfig();
    cfg.enableWerDumpFallbackHint = true;
    cfg.autoOpenViewerOnCrash = true;
    cfg.dumpToolExe = CurrentExecutablePath().wstring();  // the stand-in viewer of wmain

    skydiag::helper::internal::HelperLoopState state{};
    state.crashCaptured.latched = true;
    state.crashCaptured.capturedInfo =
      skydiag::helper::internal::BuildCrashEventInfo(0xC0000005u, 0x12345678u, child.pi.dwThreadId, skydiag::kState_Frozen);
    state.crashCaptured.capturedInfo.crashSeq = 2u;
    state.crashCaptured.lateRecoveryWithheldCrashSeq = c.lateRecoveryWithheld ? 2u : 0u;
    state.capturedCrashDumpPath = dumpPath.wstring();
    state.pendingCrashViewerDumpPath = dumpPath.wstring();

    TerminateWithExitCode(child, 0u);
    Require(HandleProcessExitTick(cfg, proc, outBase, &state), c.name);

    const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
    Require(FileExists(dumpPath) == c.expectDumpKept, c.name);
    Require(FileExists(reportPath) == c.expectCrashKept, c.name);
    Require(state.crashCaptured.latched == c.expectCrashKept, c.name);
    Require(state.pendingCrashViewerDumpPath.empty(), c.name);
    Require(
      (log.find("DumpTool viewer launch succeeded (reason=crash_deferred_exit") != std::string::npos) == c.expectCrashKept,
      c.name);
    Require(
      (log.find("the plugin had reported the captured exception as not handled and no filter resumed it (crash_seq=2)") !=
       std::string::npos) == c.expectCrashKept,
      c.name);
    Require((log.find("Process exited normally (exit_code=0)") != std::string::npos) == !c.expectCrashKept, c.name);
    // A kept crash is no clean exit; a released strong fault is recorded as one.
    Require(HasFileWithPrefix(outBase, L"SkyrimDiag_CleanExitEvidence_") == !c.expectCrashKept, c.name);
    Require(!FileExists(outBase / "SkyrimDiag_WER_LocalDumps_Hint.txt"), c.name);

    WaitForStandInViewers();
    CloseHandle(proc.unhandledEvent);
    TerminateChildProcess(&child);
    std::filesystem::remove_all(outBase);
  }
}

// ADR-0032: the game ends with code 0 while the helper waits to open the
// viewer of a crash it has just kept on the plugin's signal. The viewer opens
// as for any other exit code, and the exit tick then keeps the crash.
void TestUnhandledSignal_ZeroExitInTheViewerWaitKeepsTheCrash()
{
  const auto outBase = MakeTempDir(L"skydiag_helper_unhandled_viewer_wait");
  ClearLog(outBase);

  auto shared = MakeSharedLayout();
  shared->header.qpc_freq = QpcFrequency();
  shared->header.last_heartbeat_qpc = QpcNow();
  shared->header.state_flags = skydiag::kState_Frozen;

  auto child = LaunchSleepingChildProcess();
  const CONTEXT faultContext = CaptureLiveThreadContext(child.pi.dwThreadId);
  constexpr std::uint64_t kFaultAddr = 0x7FF7055F9999ull;
  NameMainThreadInSharedHeartbeat(shared.get(), child.pi.dwThreadId);

  shared->header.crash.exception_code = 0xC0000005u;
  shared->header.crash.exception_addr = kFaultAddr;
  shared->header.crash.faulting_tid = child.pi.dwThreadId;
  shared->header.crash.context = faultContext;
  shared->header.crash.exception_record.ExceptionCode = 0xC0000005u;
  shared->header.crash.exception_record.ExceptionAddress = reinterpret_cast<PVOID>(kFaultAddr);
  shared->header.crash_seq = 2u;

  auto proc = MakeAttachedProcessForChild(child, shared.get());
  proc.crashEvent = MakeSignalEvent(true);
  proc.unhandledEvent = MakeSignalEvent(true);
  proc.dumpSettledEvent = MakeSignalEvent(false);

  HelperConfig cfg = MakeTestConfig();
  cfg.autoOpenViewerOnCrash = true;
  cfg.autoOpenCrashOnlyIfProcessExited = true;
  cfg.autoOpenCrashWaitForExitMs = 10'000u;
  cfg.dumpToolExe = CurrentExecutablePath().wstring();  // the stand-in viewer of wmain
  skydiag::helper::internal::HelperLoopState state{};

  // The game ends with code 0 as soon as its dump is written.
  std::thread exitThread([&] {
    if (WaitForSingleObject(proc.dumpSettledEvent, 30'000) == WAIT_OBJECT_0) {
      TerminateProcess(child.pi.hProcess, 0);
    }
  });
  const bool handled = HandleCrashEventTickForState(cfg, proc, outBase, &state);
  exitThread.join();

  Require(handled, "The crash event is handled");
  Require(WaitForSingleObject(child.pi.hProcess, 5000) == WAIT_OBJECT_0, "The game has ended");
  Require(state.crashCaptured.latched, "The crash is kept although the game ended with code 0");
  Require(FileExists(state.capturedCrashDumpPath), "Its dump is kept");
  const std::wstring dumpPath = state.capturedCrashDumpPath;
  {
    const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
    AssertContains(
      log,
      "DumpTool viewer launch succeeded (reason=crash_exit",
      "The viewer of a crash reported as not handled opens although the game ended with code 0");
    Require(
      log.find("suppressing deferred crash viewer") == std::string::npos,
      "The exit with code 0 must not be taken for a handled exception");
    Require(
      log.find("treating it as a handled first-chance or shutdown exception") == std::string::npos,
      "No filter may release an exception the plugin reported as not handled");
  }

  Require(HandleProcessExitTick(cfg, proc, outBase, &state), "The exit tick handles the exit");
  Require(state.crashCaptured.latched, "The exit tick keeps the crash");
  Require(FileExists(dumpPath), "The exit tick keeps its dump");
  {
    const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
    AssertContains(log, "Keeping it as a crash", "The exit tick says why the crash is kept");
    Require(
      log.find("Process exited normally (exit_code=0)") == std::string::npos,
      "The exit is not called a normal one");
    Require(
      CountOccurrences(log, "DumpTool viewer launch succeeded") == 1u,
      "The viewer is opened once");
  }

  WaitForStandInViewers();
  CloseHandle(proc.crashEvent);
  CloseHandle(proc.unhandledEvent);
  CloseHandle(proc.dumpSettledEvent);
  proc.crashEvent = nullptr;
  TerminateChildProcess(&child);
  ShutdownRetentionWorker();
  std::filesystem::remove_all(outBase);
}

// ADR-0032: a crash released as handled whose exception the plugin reported as
// not handled afterwards. The exit records it whatever its exit code is while
// the release is young: with the dump held since the release (which the exit
// tick must then not delete for the exit code of 0, and whose viewer opens),
// or as metadata. A release in Crash Logger's thread dump window needs no
// crash log then: a thread dump's probes never reach the top-level filter.
void TestHandleProcessExitTick_ReportsAReleasedCrashThePluginThenReportedUnhandled()
{
  struct Case
  {
    const char* name;
    bool signalSet;
    std::uint64_t releasedAgoMs;
    bool heldDump;
    bool threadDumpWindow;
    bool viewerOn;
    bool expectReported;
  };
  const Case cases[] = {
    { "reported five seconds after the release: recorded with its dump", true, 5'000u, true, false, false, true },
    { "the same with the viewer on: its viewer opens", true, 5'000u, true, false, true, true },
    { "reported five seconds after the release, no dump held: recorded as metadata", true, 5'000u, false, false, false,
      true },
    { "released in the thread dump window, no crash log: recorded on the report", true, 5'000u, true, true, false,
      true },
    { "no report: a normal exit", false, 5'000u, true, false, true, false },
    { "no report, released in the thread dump window: a normal exit", false, 5'000u, true, true, false, false },
    { "a signal still set long after the release: a normal exit", true, 90'000u, true, false, true, false },
  };
  for (const auto& c : cases) {
    const auto outBase = MakeTempDir(L"skydiag_helper_released_then_unhandled");
    ClearLog(outBase);
    const auto heldDump = outBase / L"SkyrimDiag_Released_20261113_180000_001.dmp";
    const auto crashDump = outBase / L"SkyrimDiag_Crash_20261113_180000_001.dmp";
    if (c.heldDump) {
      WriteAllTextUtf8(heldDump, "dump");
    }

    auto shared = MakeSharedLayout();
    shared->header.crash_seq = 2u;
    shared->header.crash.exception_code = 0xC0000005u;
    shared->header.crash.exception_addr = 0x12345678u;
    shared->header.crash.faulting_tid = 4242u;
    shared->header.qpc_freq = QpcFrequency();
    shared->header.last_heartbeat_qpc = QpcNow();
    auto child = LaunchSleepingChildProcess();
    auto proc = MakeAttachedProcessForChild(child, shared.get());
    proc.unhandledEvent = MakeSignalEvent(c.signalSet);
    HelperConfig cfg = MakeTestConfig();
    cfg.autoOpenViewerOnCrash = c.viewerOn;
    cfg.dumpToolExe = CurrentExecutablePath().wstring();  // the stand-in viewer of wmain

    skydiag::helper::internal::HelperLoopState state{};
    state.crashCaptured.releasedCrashSeq = 2u;
    state.crashCaptured.releasedOnBriefHeartbeat = true;
    state.crashCaptured.releasedCrashTick64 = GetTickCount64() - c.releasedAgoMs;
    if (c.threadDumpWindow) {
      // No folder of Crash Logger's is known (state.crashLoggerLogDirs), so
      // there is no crash log to find.
      FILETIME eventTime{};
      GetSystemTimeAsFileTime(&eventTime);
      state.crashCaptured.releasedInThreadDumpWindow = true;
      state.crashCaptured.releasedCrashEventFileTimeUtc =
        (static_cast<std::uint64_t>(eventTime.dwHighDateTime) << 32) | eventTime.dwLowDateTime;
    }
    if (c.heldDump) {
      state.crashCaptured.releasedDumpPath = heldDump.wstring();
    }

    TerminateWithExitCode(child, 0u);
    Require(HandleProcessExitTick(cfg, proc, outBase, &state), c.name);

    const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
    Require(state.crashCaptured.releasedDumpPath.empty(), c.name);
    Require(!FileExists(heldDump), c.name);
    if (c.expectReported && c.heldDump) {
      Require(FileExists(crashDump), c.name);
      Require(state.crashCaptured.latched && state.capturedCrashDumpPath == crashDump.wstring(), c.name);
      Require(!HasFileWithPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_"), c.name);
      AssertContains(log, "the plugin then reported it as not handled and the game exited (exit_code=0", c.name);
      AssertContains(log, "reporting it as the crash dump", c.name);
      Require(log.find("Process exited normally (exit_code=0)") == std::string::npos, c.name);
      Require(
        (log.find("DumpTool viewer launch succeeded (reason=crash_deferred_exit") != std::string::npos) == c.viewerOn,
        c.name);
      Require(log.find("Suppressed deferred crash viewer launch") == std::string::npos, c.name);
    } else if (c.expectReported) {
      Require(!state.crashCaptured.latched, c.name);
      const auto record =
        ReadAllTextUtf8(FindSingleFileByPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_", L".json"));
      AssertContains(record, "\"reason\": \"released_fault_reported_unhandled\"", c.name);
      AssertContains(record, "\"exit_code\": 0", c.name);
    } else {
      Require(!FileExists(crashDump), c.name);
      Require(!state.crashCaptured.latched, c.name);
      Require(!HasFileWithPrefix(outBase, L"SkyrimDiag_PostExitCrashEvidence_"), c.name);
      AssertContains(log, "already released as a handled exception", c.name);
      Require(log.find("DumpTool viewer launch succeeded") == std::string::npos, c.name);
    }

    WaitForStandInViewers();
    CloseHandle(proc.unhandledEvent);
    TerminateChildProcess(&child);
    std::filesystem::remove_all(outBase);
  }
}

namespace {

namespace second = skydiag::second_fault;

struct SecondFaultHarness
{
  static constexpr std::uint32_t kSequence = 2;
  static constexpr std::uint32_t kCodeA = EXCEPTION_ACCESS_VIOLATION;
  static constexpr std::uint32_t kCodeB = EXCEPTION_ILLEGAL_INSTRUCTION;
  static constexpr std::uint64_t kAddressA = 0x7FF7055F1234ull;
  static constexpr std::uint64_t kAddressB = 0x7FF7055F5678ull;
  static constexpr std::uint64_t kRegisterA = 0x1234567812345678ull;
  static constexpr std::uint64_t kRegisterB = 0x8765432187654321ull;
  static constexpr std::wstring_view kSecondPrefix = L"SkyrimDiag_SecondFault_";

  const std::filesystem::path outBase = MakeTempDir(L"sdf");
  const std::unique_ptr<skydiag::SharedLayout> shared = MakeSharedLayout();
  // The game is a child process, as in production. A dump of this process
  // suspends its other threads, and dbghelp then needs the heap and the loader:
  // a thread suspended while holding either stalled the dump for good.
  const ParkedGame game;
  const std::uint64_t addressA = game.ids.handledFaultAddress ? game.ids.handledFaultAddress : kAddressA;
  const RemoteParkedThread faultA{game.ids.faultA};
  const RemoteParkedThread faultB{game.ids.faultB};
  skydiag::helper::AttachedProcess proc = MakeAttachedProcessForChild(game.child, shared.get());
  const std::unique_ptr<second::Slot> slotStorage = std::make_unique<second::Slot>();
  second::Slot& slot = *slotStorage;
  HelperConfig cfg = MakeTestConfig();
  skydiag::helper::internal::HelperLoopState state{};

  explicit SecondFaultHarness(ParkedGame::Fault gameFaultA = ParkedGame::Fault::kParked) : game{gameFaultA}
  {
    proc.crashEvent = MakeSignalEvent(true);
    proc.dumpSettledEvent = MakeSignalEvent(false);
    proc.unhandledEvent = MakeSignalEvent(false);
    proc.secondFaultPosted = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    proc.secondFaultSettled = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    Require(proc.secondFaultPosted && proc.secondFaultSettled, "CreateEventW failed for second faults");
    proc.secondFault = &slot;
    proc.secondFaultOutputBase = outBase;
    shared->header.pid = proc.pid;
    shared->header.qpc_freq = QpcFrequency();
    shared->header.last_heartbeat_qpc = QpcNow();
    shared->header.crash_seq = kSequence;
    shared->header.state_flags = skydiag::kState_Frozen;
    auto& first = shared->header.crash;
    first.exception_code = kCodeA;
    first.exception_addr = addressA;
    first.faulting_tid = faultA.tid();
    first.context = faultA.Context();
    first.context.Rax = kRegisterA;
    first.exception_record.ExceptionCode = kCodeA;
    first.exception_record.ExceptionAddress = reinterpret_cast<PVOID>(addressA);
    slot.tid = faultB.tid();
    slot.code = kCodeB;
    slot.address = kAddressB;
    slot.context = faultB.Context();
    slot.context.Rax = kRegisterB;
    slot.exception_record.ExceptionCode = kCodeB;
    slot.exception_record.ExceptionAddress = reinterpret_cast<PVOID>(kAddressB);
    cfg.dumpMode = skydiag::helper::DumpMode::kMini;
    cfg.autoOpenViewerOnCrash = true;
    cfg.autoOpenCrashOnlyIfProcessExited = true;
    cfg.autoOpenCrashWaitForExitMs = 0;
  }

  SecondFaultHarness(const SecondFaultHarness&) = delete;
  SecondFaultHarness& operator=(const SecondFaultHarness&) = delete;

  ~SecondFaultHarness()
  {
    if (proc.secondFaultSettled) {
      CloseHandle(proc.secondFaultSettled);
    }
    if (proc.secondFaultPosted) {
      CloseHandle(proc.secondFaultPosted);
    }
    if (proc.unhandledHold) {
      CloseHandle(proc.unhandledHold);
    }
    if (proc.unhandledEvent) {
      CloseHandle(proc.unhandledEvent);
    }
    if (proc.dumpSettledEvent) {
      CloseHandle(proc.dumpSettledEvent);
    }
    // The process handle belongs to the parked game.
    CloseHandle(proc.crashEvent);
    try {
      ShutdownRetentionWorker();
      std::error_code ec;
      std::filesystem::remove_all(outBase, ec);
    } catch (...) {  // NOLINT(bugprone-empty-catch): a leftover temporary folder is not a test failure
    }
  }

  void Publish(std::uint32_t owner = kSequence, bool expired = false)
  {
    Require(InterlockedCompareExchange(&slot.state, second::kWriting, second::kEmpty) == second::kEmpty,
      "Fake plugin claims the empty slot");
    second::SetOwner(slot, owner);
    FinishPublication(expired);
  }

  void FinishPublication(bool expired = false)
  {
    slot.qpc = QpcNow();
    slot.hold_until_qpc = expired ? slot.qpc : slot.qpc + 15u * shared->header.qpc_freq;
    InterlockedExchange(&slot.state, second::kPosted);
    SetEvent(proc.secondFaultPosted);
  }

  void WaitForSecondFault(DWORD timeoutMs = 10000) const
  {
    Require(WaitForSingleObject(proc.secondFaultSettled, timeoutMs) == WAIT_OBJECT_0,
      "The helper acknowledges ADR-0036 independently of A");
    Require(second::ReadState(slot) == second::kSettled, "A wake confirms the settled state");
  }

  nlohmann::json ReadRecord() const
  {
    return nlohmann::json::parse(ReadAllTextUtf8(FindSingleFileByPrefix(outBase, kSecondPrefix, L".json")));
  }

  nlohmann::json ReadManifest() const
  {
    return nlohmann::json::parse(
      ReadAllTextUtf8(FindSingleFileByPrefix(outBase, L"SkyrimDiag_Incident_Crash_", L".json")));
  }

  void ExpectNoSecondDump() const
  {
    for (const auto& entry : std::filesystem::directory_iterator(outBase)) {
      Require(!entry.path().filename().wstring().starts_with(kSecondPrefix) ||
          entry.path().extension() == L".json", "Only the second fault JSON may exist");
    }
  }
};

using skydiag::helper::internal::CrashFilterWait;
using skydiag::helper::internal::SetCrashFilterWaitObserverForTests;

template <class Observer>
class ScopedCrashFilterWaitObserver
{
public:
  explicit ScopedCrashFilterWaitObserver(Observer observer, DWORD publicationWaitMs = 0) : observer_(observer)
  {
    SetCrashFilterWaitObserverForTests([](CrashFilterWait wait, void* context) noexcept {
      auto& self = *static_cast<ScopedCrashFilterWaitObserver*>(context);
      try {
        self.observer_(wait);
      } catch (...) {
        self.failed_ = true;
      }
    }, this, publicationWaitMs);
  }

  ScopedCrashFilterWaitObserver(const ScopedCrashFilterWaitObserver&) = delete;
  ScopedCrashFilterWaitObserver& operator=(const ScopedCrashFilterWaitObserver&) = delete;

  ~ScopedCrashFilterWaitObserver() { SetCrashFilterWaitObserverForTests(nullptr, nullptr); }

  bool Failed() const noexcept { return failed_; }

private:
  Observer observer_;
  bool failed_ = false;
};

void TestCrashSidecarFailuresKeepTheDump()
{
  SecondFaultHarness harness;
  harness.cfg.checkRecoveryBeforeCrashDump = false;
  std::filesystem::path manifest;
  std::filesystem::path scan;
  // The first shutdown wait follows the dump write and precedes the
  // sidecars. Block their exact names without guessing a timestamp.
  ScopedCrashFilterWaitObserver observer([&](CrashFilterWait wait) {
    if (wait != CrashFilterWait::kShutdown) {
      return;
    }
    const auto stem = std::filesystem::path(harness.state.capturedCrashDumpPath).stem().wstring();
    const auto ts = stem.substr(skydiag::helper::kCrashDumpPrefix.size());
    manifest = harness.outBase / (L"SkyrimDiag_Incident_Crash_" + ts + L".json");
    scan = harness.outBase / (stem + L"_PluginScan.json");
    Require(std::filesystem::create_directory(manifest) && std::filesystem::create_directory(scan),
      "Block the new crash manifest and plugin scan");
    Require(SetEvent(harness.proc.unhandledEvent) != FALSE, "Confirm the crash");
  });
  Require(HandleCrashEventTickForState(harness.cfg, harness.proc, harness.outBase, &harness.state),
    "The crash is handled");
  Require(!observer.Failed() && !manifest.empty(), "Both paths were blocked before the writes");
  Require(harness.state.crashCaptured.latched && std::filesystem::is_regular_file(harness.state.capturedCrashDumpPath),
    "The dump is kept despite both failures");
  Require(harness.state.pendingCrashViewerDumpPath == harness.state.capturedCrashDumpPath,
    "The dump is still queued for the viewer");
  const auto log = ReadAllTextUtf8(harness.outBase / "SkyrimDiagHelper.log");
  AssertContains(log, "Incident manifest write failed: " + skydiag::helper::internal::WideToUtf8(manifest.wstring()),
    "The failure names the incident file");
  AssertContains(log, "Plugin scan sidecar write failed: " + skydiag::helper::internal::WideToUtf8(scan.wstring()),
    "The failure names the plugin scan");
  Require(log.find("Incident manifest written:") == std::string::npos &&
          log.find("Plugin scan sidecar written:") == std::string::npos,
    "Neither failed sidecar is reported as written");
}

void CheckSecondFaultDump(
  const std::filesystem::path& path,
  const SecondFaultHarness& harness,
  bool supplemental)
{
  const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  Require(file != INVALID_HANDLE_VALUE, "Crash dump must open");
  const HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
  Require(mapping != nullptr, "Crash dump mapping must open");
  void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
  Require(view != nullptr, "Crash dump view must open");

  PMINIDUMP_DIRECTORY directory = nullptr;
  void* bytes = nullptr;
  ULONG size = 0;
  Require(MiniDumpReadDumpStream(view, ExceptionStream, &directory, &bytes, &size) &&
      size == sizeof(MINIDUMP_EXCEPTION_STREAM), "Exception stream must be present");
  MINIDUMP_EXCEPTION_STREAM exception{};
  std::memcpy(&exception, bytes, sizeof(exception));
  Require(exception.ThreadId == (supplemental ? harness.slot.tid : harness.faultA.tid()),
    "The exception thread is the selected fault's thread");
  Require(exception.ExceptionRecord.ExceptionCode == (supplemental ? harness.kCodeB : harness.kCodeA) &&
      exception.ExceptionRecord.ExceptionAddress == (supplemental ? harness.kAddressB : harness.addressA),
    "The exception record belongs to the selected fault");
  CONTEXT context{};
  Require(exception.ThreadContext.DataSize >= sizeof(context), "The saved CONTEXT must be present");
  std::memcpy(&context, static_cast<const std::byte*>(view) + exception.ThreadContext.Rva, sizeof(context));
  Require(context.Rax == (supplemental ? harness.kRegisterB : harness.kRegisterA),
    "The exception CONTEXT is the selected fault's context");

  const bool hasMarker = MiniDumpReadDumpStream(view, second::kStreamType, &directory, &bytes, &size) != FALSE;
  Require(hasMarker == supplemental, "Only the supplemental dump carries the second-fault stream");
  if (supplemental) {
    Require(size == sizeof(second::Stream), "Second fault stream has its fixed size");
    second::Stream stream{};
    std::memcpy(&stream, bytes, sizeof(stream));
    Require(stream.version == second::kVersion && stream.size == sizeof(stream) &&
        stream.a_crash_seq == harness.kSequence && stream.a_tid == harness.faultA.tid() &&
        stream.a_code == harness.kCodeA && stream.a_address == harness.addressA &&
        stream.tid == harness.slot.tid && stream.code == harness.kCodeB &&
        stream.address == harness.kAddressB && stream.qpc == harness.slot.qpc,
      "The second fault stream describes both A and B");
  }
  Require(MiniDumpReadDumpStream(view, skydiag::protocol::kMinidumpUserStream_Blackbox, &directory, &bytes, &size) &&
      size == sizeof(skydiag::SharedLayout), "A blackbox snapshot is available");
  skydiag::SharedHeader header{};
  std::memcpy(&header, bytes, sizeof(header));
  Require(header.crash_seq == harness.kSequence && header.crash.exception_addr == harness.addressA,
    "The blackbox header still describes the first fault");

  UnmapViewOfFile(view);
  CloseHandle(mapping);
  CloseHandle(file);
}

// The supplemental dump's name: SkyrimDiag_SecondFault_<Timestamp()>.dmp.
void CheckSecondFaultFileName(const std::filesystem::path& path)
{
  const auto stem = path.stem().string();
  Require(stem.size() == std::string_view("SkyrimDiag_SecondFault_YYYYMMDD_HHMMSS_mmm").size() &&
            skydiag::helper::TryExtractTimestampToken(stem) == stem.substr(std::strlen(second::kFilePrefix)),
          "The supplemental dump is named by the capture timestamp alone");
}

// A and B are dumped while other helper threads keep taking the heap lock.
// With the game in this process the dump hung on the first attempt.
void TestSecondFaultDumpsWhileHelperHeapIsBusy()
{
  SecondFaultHarness harness;
  const HANDLE heap = GetProcessHeap();
  std::atomic<unsigned> workersReady{0};
  std::vector<std::jthread> heapWorkers;
  for (int i = 0; i < 4; ++i) {
    heapWorkers.emplace_back([&](const std::stop_token& stop) {
      void* block = HeapAlloc(heap, 0, SIZE_T{64} * 1024);
      Require(block != nullptr, "The heap worker can allocate a block");
      workersReady.fetch_add(1);
      do {
        HeapFree(heap, 0, block);
        block = HeapAlloc(heap, 0, SIZE_T{64} * 1024);
        Require(block != nullptr, "The heap worker can allocate a block");
      } while (!stop.stop_requested());
      HeapFree(heap, 0, block);
    });
  }
  const auto readyDeadline = GetTickCount64() + 5000;
  while (workersReady.load() != heapWorkers.size()) {
    Require(GetTickCount64() < readyDeadline, "All heap workers started");
    Sleep(1);
  }

  std::thread plugin([&] {
    Require(WaitForSingleObject(harness.proc.dumpSettledEvent, 10000) == WAIT_OBJECT_0, "A is dumped first");
    harness.Publish();
    harness.WaitForSecondFault();
    SetEvent(harness.proc.unhandledEvent);
  });
  Require(HandleCrashEventTickForState(harness.cfg, harness.proc, harness.outBase, &harness.state),
    "The helper handles A while its heap is busy");
  plugin.join();
  for (auto& worker : heapWorkers) {
    worker.request_stop();
  }
  heapWorkers.clear();

  CheckSecondFaultDump(harness.state.capturedCrashDumpPath, harness, false);
  CheckSecondFaultDump(FindSingleFileByPrefix(harness.outBase, harness.kSecondPrefix, L".dmp"), harness, true);
}

void TestSecondFaultDuringPostDumpFiltering()
{
  for (const bool withSecondFault : {false, true}) {
    SecondFaultHarness harness;
    std::thread plugin([&] {
      Require(WaitForSingleObject(harness.proc.dumpSettledEvent, 10000) == WAIT_OBJECT_0, "A is dumped first");
      if (withSecondFault) {
        // A's dump is settled: a B now waits for the filters, which dump it.
        harness.Publish();
        harness.WaitForSecondFault();
        second::MarkResumed(harness.slot, harness.kSequence);
        second::CountDropped(harness.slot, harness.kSequence);
      }
      SetEvent(harness.proc.unhandledEvent);
    });
    Require(HandleCrashEventTickForState(harness.cfg, harness.proc, harness.outBase, &harness.state),
      "The helper handles A");
    plugin.join();
    Require(harness.state.crashCaptured.latched, "A's own unhandled signal determines its verdict");
    Require(harness.state.pendingCrashViewerDumpPath == harness.state.capturedCrashDumpPath,
      "Only A's dump is queued for the viewer");
    CheckSecondFaultDump(harness.state.capturedCrashDumpPath, harness, false);
    const auto manifest = harness.ReadManifest();
    Require(manifest.at("context").contains("second_fault") == withSecondFault,
      "A's incident gains B evidence only when B was published");
    if (withSecondFault) {
      const auto dump = FindSingleFileByPrefix(harness.outBase, harness.kSecondPrefix, L".dmp");
      CheckSecondFaultDump(dump, harness, true);
      CheckSecondFaultFileName(dump);
      const auto& evidence = manifest.at("context").at("second_fault");
      Require(evidence.at("dump_filename") == dump.filename().string() && evidence.at("resumed") == true,
        "A's first incident manifest names B's complete dump and samples resumed again");
      Require(second::ReadState(harness.slot) == second::kSettled, "B stays in the slot while A is frozen");
      Require(skydiag::helper::internal::ThawCrashCapture(harness.proc, harness.kSequence), "A can be released");
      Require(second::ReadState(harness.slot) == second::kEmpty, "Releasing A empties B's slot");
      const auto record = harness.ReadRecord();
      Require(record.at("dump_filename") == dump.filename().string() && record.at("resumed") == true &&
          record.at("dropped") == 1, "The standalone record preserves the final observed counters");
      Require(record.at("a").at("exception_code") == harness.kCodeA && record.at("a").at("faulting_tid") == harness.faultA.tid(),
        "The record names A");
    }
  }
}

// Item 1: A and B both posted before the helper takes A. A's dump comes
// first; B, still held, is dumped by the filter after it.
void TestSecondFaultPostedBeforeADumpWaitsForIt()
{
  SecondFaultHarness harness;
  harness.Publish();
  bool bothDumpsReady = false;
  std::thread plugin([&] {
    bothDumpsReady = WaitForSingleObject(harness.proc.dumpSettledEvent, 10000) == WAIT_OBJECT_0 &&
      second::ReadState(harness.slot) == second::kSettled &&
      !FindSingleFileByPrefix(harness.outBase, harness.kSecondPrefix, L".dmp").empty() &&
      HasFileWithPrefix(harness.outBase, L"SkyrimDiag_Crash_");
    SetEvent(harness.proc.unhandledEvent);
  });
  Require(HandleCrashEventTickForState(harness.cfg, harness.proc, harness.outBase, &harness.state),
    "The helper handles A");
  plugin.join();
  Require(bothDumpsReady, "A's hold ends after both A and the already posted B have dumps");
  Require(harness.state.crashCaptured.latched &&
            harness.state.pendingCrashViewerDumpPath == harness.state.capturedCrashDumpPath,
          "A's verdict and viewer are as without B");
  CheckSecondFaultDump(harness.state.capturedCrashDumpPath, harness, false);
  const auto dump = FindSingleFileByPrefix(harness.outBase, harness.kSecondPrefix, L".dmp");
  CheckSecondFaultDump(dump, harness, true);
  Require(harness.ReadManifest().at("context").at("second_fault").at("dump_filename") == dump.filename().string(),
    "A's incident names B's dump");
}

bool WaitForRecoveryCheck(const SecondFaultHarness& harness, std::string_view marker)
{
  const auto deadline = GetTickCount64() + 10000u;
  do {
    std::string log;
    if (skydiag::helper::internal::ReadTextFileUtf8(harness.outBase / "SkyrimDiagHelper.log", &log) &&
        log.find(marker) != std::string::npos) {
      return true;
    }
    Sleep(10);
  } while (GetTickCount64() < deadline);
  return false;
}

void TestRecoveryCheckInterruptedByUnhandledFault()
{
  enum class Signal { kUnhandled, kSecondFault, kRepeatedSecondFault, kBoth };
  for (const auto signal : {Signal::kUnhandled, Signal::kSecondFault, Signal::kRepeatedSecondFault, Signal::kBoth}) {
    SecondFaultHarness harness;
    const bool repeated = signal == Signal::kRepeatedSecondFault;
    if (repeated) {
      auto& history = harness.state.crashCaptured.recoveredFaults;
      skydiag::helper::internal::NoteRecoveredFault(&history, harness.kCodeA, harness.kAddressA);
      skydiag::helper::internal::NoteRecoveredFault(&history, harness.kCodeA, harness.kAddressA);
    } else {
      harness.proc.unhandledHold = MakeSignalEvent(true);
    }
    if (signal == Signal::kBoth) {
      harness.Publish();
      SetEvent(harness.proc.unhandledEvent);
    }
    bool waitingWithoutDump = false;
    std::thread plugin([&] {
      if (signal == Signal::kBoth) {
        return;
      }
      waitingWithoutDump = WaitForRecoveryCheck(harness, repeated
        ? "checking whether the game recovers" : "unhandled-exception signal and hold ready") &&
        !HasDumpFile(harness.outBase) && WaitForSingleObject(harness.proc.dumpSettledEvent, 0) == WAIT_TIMEOUT;
      if (signal == Signal::kUnhandled) {
        SetEvent(harness.proc.unhandledEvent);
      } else {
        harness.Publish();
      }
    });
    const bool handled = HandleCrashEventTickForState(harness.cfg, harness.proc, harness.outBase, &harness.state);
    plugin.join();
    Require((waitingWithoutDump || signal == Signal::kBoth) && handled && harness.state.crashCaptured.latched,
      "The signal confirms the live check");
    Require(WaitForSingleObject(harness.proc.dumpSettledEvent, 0) == WAIT_OBJECT_0, "A's dump is settled");
    Require(harness.state.pendingCrashViewerDumpPath == harness.state.capturedCrashDumpPath,
      "The confirmed crash follows normal viewer handling");
    CheckSecondFaultDump(harness.state.capturedCrashDumpPath, harness, false);
    const auto manifest = harness.ReadManifest();
    Require(manifest.at("config_snapshot").at("check_recovery_before_crash_dump") == true,
      "The incident records the recovery setting");
    if (signal == Signal::kUnhandled || signal == Signal::kBoth) {
      Require(manifest.at("context").at("unhandled_exception_signal") == true, "A's confirmation is recorded");
    }
    if (signal != Signal::kUnhandled) {
      Require(second::ReadState(harness.slot) == second::kSettled, "B's hold is settled");
      const auto dump = FindSingleFileByPrefix(harness.outBase, harness.kSecondPrefix, L".dmp");
      CheckSecondFaultDump(dump, harness, true);
      Require(harness.ReadRecord().at("dump_filename") == dump.filename().string() &&
                manifest.at("context").at("second_fault").at("dump_filename") == dump.filename().string(),
              "B's evidence and A's incident identify the supplemental dump");
    }
  }
}

void TestFirstOccurrenceRecoveryAndFallbacks()
{
  enum class Case { kReady, kNoSignal, kNoSettled, kHoldOff, kOptOut, kPreserve, kExcluded, kLeftSet,
                    kNoncontinuable, kNoSlot, kNoSecondPosted, kNoSecondSettled, kOldWriting, kOldSettled };
  for (const auto which : {Case::kReady, Case::kNoSignal, Case::kNoSettled, Case::kHoldOff,
                           Case::kOptOut, Case::kPreserve, Case::kExcluded, Case::kLeftSet, Case::kNoncontinuable,
                           Case::kNoSlot, Case::kNoSecondPosted, Case::kNoSecondSettled, Case::kOldWriting, Case::kOldSettled}) {
    SecondFaultHarness harness;
    auto& proc = harness.proc;
    auto& crash = harness.state.crashCaptured;
    proc.unhandledHold = MakeSignalEvent(which != Case::kHoldOff);
    if (which == Case::kNoSignal) {
      CloseHandle(proc.unhandledEvent);
      proc.unhandledEvent = nullptr;
    }
    if (which == Case::kNoSettled) {
      CloseHandle(proc.dumpSettledEvent);
      proc.dumpSettledEvent = nullptr;
    }
    harness.cfg.checkRecoveryBeforeCrashDump = which != Case::kOptOut;
    harness.cfg.preserveFilteredCrashDumps = which == Case::kPreserve;
    auto& header = harness.shared->header;
    if (which == Case::kOldWriting || which == Case::kOldSettled) {
      header.crash_seq = harness.kSequence + 2u;
      second::SetOwner(harness.slot, harness.kSequence);
      InterlockedExchange(&harness.slot.state, which == Case::kOldWriting ? second::kWriting : second::kSettled);
    }
    if (which == Case::kNoncontinuable) {
      header.crash.exception_record.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
    }
    if (which == Case::kNoSlot) {
      proc.secondFault = nullptr;
    }
    if (which == Case::kNoSecondPosted) {
      CloseHandle(proc.secondFaultPosted);
      proc.secondFaultPosted = nullptr;
    }
    if (which == Case::kNoSecondSettled) {
      CloseHandle(proc.secondFaultSettled);
      proc.secondFaultSettled = nullptr;
    }
    if (which == Case::kExcluded) {
      header.crash.exception_code = 0xC0000374u;
      header.crash.exception_record.ExceptionCode = header.crash.exception_code;
    }
    if (which == Case::kLeftSet) {
      skydiag::helper::internal::NoteRecoveredFault(&crash.signalLeftSetFaults, harness.kCodeA, harness.kAddressA);
      SetEvent(proc.unhandledEvent);
    }
    std::jthread heartbeat([&](const std::stop_token& stop) {
      while (!stop.stop_requested()) {
        header.last_heartbeat_qpc = QpcNow();
        Sleep(25);
      }
    });
    Require(HandleCrashEventTickForState(harness.cfg, proc, harness.outBase, &harness.state), "Fault handled");
    Require(!crash.latched && crash.releasedCrashSeq == header.crash_seq && crash.releasedOnBriefHeartbeat &&
              (header.state_flags & skydiag::kState_Frozen) == 0, "The first handled fault releases the capture");
    Require(crash.recoveredFaults.entries[0].count == 1, "Recovery counted once");
    Require(HasDumpFile(harness.outBase) == (which != Case::kReady),
      "Only a first occurrence with all prerequisites skips the dump");
    if (which == Case::kReady) {
      AssertContains(ReadAllTextUtf8(harness.outBase / "SkyrimDiagHelper.log"),
        "No dump written: the game handled this exception and kept running", "The first release explains the skipped dump");
    }
  }
}

void TestRepeatedNoncontinuableChecksRecoveryBeforeDump()
{
  for (const bool enabled : {true, false}) {
    SecondFaultHarness harness;
    harness.cfg.checkRecoveryBeforeCrashDump = enabled;
    harness.proc.unhandledHold = MakeSignalEvent(true);
    auto& crash = harness.state.crashCaptured;
    auto& header = harness.shared->header;
    header.crash.exception_record.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
    for (unsigned i = 0; i < skydiag::helper::internal::kRepeatedRecoveredFaultMinCount; ++i) {
      skydiag::helper::internal::NoteRecoveredFault(&crash.recoveredFaults, harness.kCodeA, harness.kAddressA);
    }
    std::jthread heartbeat([&](const std::stop_token& stop) {
      while (!stop.stop_requested()) {
        header.last_heartbeat_qpc = QpcNow();
        Sleep(25);
      }
    });
    Require(HandleCrashEventTickForState(harness.cfg, harness.proc, harness.outBase, &harness.state),
      "The repeated noncontinuable fault was handled");
    Require(!HasDumpFile(harness.outBase) && crash.releasedOnBriefHeartbeat &&
        crash.releasedCrashSeq == harness.kSequence && (header.state_flags & skydiag::kState_Frozen) == 0,
      "ADR-0031 releases a repeated noncontinuable fault without writing a dump");
    AssertContains(ReadAllTextUtf8(harness.outBase / "SkyrimDiagHelper.log"), "checking whether the game recovers",
      "A noncontinuable record falls through to the repeat check with either setting");
  }
}

void TestSecondFaultAtRecoveryRelease()
{
  enum class Case { kResumed, kWriting, kOptOutRepeat };
  enum class PublicationStage { kBeforeWait, kAboutToWait, kHelperReturned };
  for (const auto which : {Case::kResumed, Case::kWriting, Case::kOptOutRepeat}) {
    SecondFaultHarness harness;
    harness.proc.unhandledHold = MakeSignalEvent(true);
    harness.cfg.checkRecoveryBeforeCrashDump = which != Case::kOptOutRepeat;
    if (which == Case::kOptOutRepeat) {
      auto& history = harness.state.crashCaptured.recoveredFaults;
      skydiag::helper::internal::NoteRecoveredFault(&history, harness.kCodeA, harness.kAddressA);
      skydiag::helper::internal::NoteRecoveredFault(&history, harness.kCodeA, harness.kAddressA);
    }
    std::jthread heartbeat([&](const std::stop_token& stop) {
      while (!stop.stop_requested()) {
        harness.shared->header.last_heartbeat_qpc = QpcNow();
        Sleep(25);
      }
    });
    bool observed = false;
    bool claimedSlot = false;
    bool sawPublicationWait = false;
    bool publicationWaitSignaled = false;
    const DWORD helperThreadId = GetCurrentThreadId();
    const std::unique_ptr<void, decltype(&CloseThreadWaitChainSession)> waitChain(
      which == Case::kWriting ? OpenThreadWaitChainSession(0, nullptr) : nullptr, CloseThreadWaitChainSession);
    Require(which != Case::kWriting || waitChain, "Open a wait-chain session for publication");
    std::atomic<PublicationStage> publicationStage{PublicationStage::kBeforeWait};
    auto observeWait = [&](CrashFilterWait wait) {
      if (wait == CrashFilterWait::kHeartbeatCheck && !claimedSlot) {
        // Claim the slot after the recovery check has accepted the channel.
        InterlockedExchange(&harness.slot.state, second::kWriting);
        claimedSlot = true;
      }
      if (wait == CrashFilterWait::kSecondFaultPublication) {
        observed = !HasDumpFile(harness.outBase);
        publicationStage.store(PublicationStage::kAboutToWait);
        publicationStage.notify_one();
      }
      if (wait == CrashFilterWait::kSecondFaultPublicationSignaled) {
        publicationWaitSignaled = true;
      }
    };
    std::optional<ScopedCrashFilterWaitObserver<decltype(observeWait)>> observer;
    if (which == Case::kWriting) {
      observer.emplace(observeWait, 10'000u);
    }
    std::thread plugin([&] {
      if (which == Case::kWriting) {
        publicationStage.wait(PublicationStage::kBeforeWait);
        // The observer runs before WaitForSingleObject. WCT reports the
        // thread as blocked even though it cannot describe the event itself.
        while (publicationStage.load() == PublicationStage::kAboutToWait) {
          WAITCHAIN_NODE_INFO node{};
          DWORD nodeCount = 1;
          BOOL cycle = FALSE;
          if (!GetThreadWaitChain(waitChain.get(), 0, 0, helperThreadId, &nodeCount, &node, &cycle)) {
            return;
          }
          if (nodeCount == 1 && node.ObjectType == WctThreadType && node.ObjectStatus == WctStatusBlocked) {
            sawPublicationWait = true;
            second::SetOwner(harness.slot, harness.kSequence);
            harness.FinishPublication();
            break;
          }
          SwitchToThread();
        }
        if (!sawPublicationWait) {
          return;
        }
      } else {
        const char* marker = which == Case::kOptOutRepeat ?
          "checking whether the game recovers" : "unhandled-exception signal and hold ready";
        observed = WaitForRecoveryCheck(harness, marker) && !HasDumpFile(harness.outBase);
        harness.Publish();
      }
      if (WaitForSingleObject(harness.proc.secondFaultSettled, 60000) == WAIT_OBJECT_0) {
        second::MarkResumed(harness.slot, harness.kSequence);
      }
    });
    const bool handled = HandleCrashEventTickForState(harness.cfg, harness.proc, harness.outBase, &harness.state);
    publicationStage.store(PublicationStage::kHelperReturned);
    publicationStage.notify_one();
    plugin.join();
    Require(!observer || !observer->Failed(), "The recovery-release wait observer completed");
    Require(which != Case::kWriting || sawPublicationWait, "The helper blocks before the second fault is published");
    Require(which != Case::kWriting || publicationWaitSignaled, "The Win32 publication wait returns WAIT_OBJECT_0");
    const auto& crash = harness.state.crashCaptured;
    Require(observed && handled && !crash.latched && crash.releasedOnBriefHeartbeat,
      "Recovered A is released after the lower filter resumes B");
    if (which == Case::kOptOutRepeat) {
      Require(!HasDumpFile(harness.outBase) && harness.ReadRecord().at("reason") == "a_checked_first",
        "With the option off, B is only recorded while a repeated A is checked");
    } else {
      Require(!crash.releasedDumpPath.empty(),
        "A was dumped and its hold was released after B resumed");
      CheckSecondFaultDump(crash.releasedDumpPath, harness, false);
      CheckSecondFaultDump(FindSingleFileByPrefix(harness.outBase, harness.kSecondPrefix, L".dmp"), harness, true);
    }
  }
}

void TestRecoveryCheckProcessExit()
{
  enum class Case { kClean, kQuarantineOff, kRepeatedClean, kAbnormal };
  for (const auto which : {Case::kClean, Case::kQuarantineOff, Case::kRepeatedClean, Case::kAbnormal}) {
    SecondFaultHarness harness;
    auto& proc = harness.proc;
    proc.unhandledHold = MakeSignalEvent(true);
    harness.cfg.autoOpenViewerOnCrash = false;
    harness.cfg.enableCleanExitEvidenceQuarantine = which != Case::kQuarantineOff;
    if (which == Case::kRepeatedClean) {
      auto& history = harness.state.crashCaptured.recoveredFaults;
      skydiag::helper::internal::NoteRecoveredFault(&history, harness.kCodeA, harness.kAddressA);
      skydiag::helper::internal::NoteRecoveredFault(&history, harness.kCodeA, harness.kAddressA);
    }
    auto child = LaunchSleepingChildProcess();
    const HANDLE gameProcess = proc.process;
    const DWORD gamePid = proc.pid;
    proc.process = child.pi.hProcess;
    proc.pid = child.pi.dwProcessId;
    harness.shared->header.crash.faulting_tid = child.pi.dwThreadId;
    harness.slot.tid = child.pi.dwThreadId;
    bool observed = false;
    std::thread plugin([&] {
      observed = WaitForRecoveryCheck(harness, which == Case::kRepeatedClean ?
        "checking whether the game recovers" : "unhandled-exception signal and hold ready") && !HasDumpFile(harness.outBase);
      TerminateWithExitCode(child, which == Case::kAbnormal ? harness.kCodeA : 0u);
    });
    const bool handled = HandleCrashEventTickForState(harness.cfg, proc, harness.outBase, &harness.state);
    plugin.join();
    const bool exited = HandleProcessExitTick(harness.cfg, proc, harness.outBase, &harness.state);
    proc.process = gameProcess;
    proc.pid = gamePid;
    TerminateChildProcess(&child);
    Require(observed && handled && exited, "A and the subsequent child exit were observed");
    Require(!HasDumpFile(harness.outBase), "The process exited during the recovery check before any dump");
    Require(HasFileWithPrefix(harness.outBase, L"SkyrimDiag_CleanExitEvidence_") == (which == Case::kClean),
      "Only the eligible first-occurrence exit with quarantine enabled leaves clean exit evidence");
    Require(HasFileWithPrefix(harness.outBase, L"SkyrimDiag_PostExitCrashEvidence_") == (which == Case::kAbnormal),
      "The unsignaled abnormal exit has metadata evidence");
    if (which == Case::kClean) {
      const auto evidence = nlohmann::json::parse(ReadAllTextUtf8(
        FindSingleFileByPrefix(harness.outBase, L"SkyrimDiag_CleanExitEvidence_", L".json")));
      Require(evidence.at("dump_state") == "not_written_before_exit" && evidence.at("dump_filename").is_null() &&
        evidence.at("dump_preserved") == false, "The evidence reports that no dump was written");
    }
  }
}

void TestSecondFaultZeroExitKeepsOnlySupplementalDump()
{
  for (const bool recoveryFirst : {true, false}) {
    SecondFaultHarness harness;
    harness.proc.unhandledHold = MakeSignalEvent(true);
    harness.cfg.checkRecoveryBeforeCrashDump = recoveryFirst;
    harness.cfg.dumpToolExe = CurrentExecutablePath().wstring();
    auto child = LaunchSleepingChildProcess();
    auto& proc = harness.proc;
    const HANDLE gameProcess = proc.process;
    const DWORD gamePid = proc.pid;
    proc.process = child.pi.hProcess;
    proc.pid = child.pi.dwProcessId;
    harness.shared->header.crash.faulting_tid = child.pi.dwThreadId;
    harness.slot.tid = child.pi.dwThreadId;
    harness.Publish();
    bool bothDumped = false;
    std::thread plugin([&] {
      bothDumped = WaitForSingleObject(proc.dumpSettledEvent, 10000) == WAIT_OBJECT_0 &&
        second::ReadState(harness.slot) == second::kSettled && HasFileWithPrefix(harness.outBase, L"SkyrimDiag_Crash_") &&
        !FindSingleFileByPrefix(harness.outBase, harness.kSecondPrefix, L".dmp").empty();
      TerminateWithExitCode(child, 0);
    });
    const bool handled = HandleCrashEventTickForState(harness.cfg, proc, harness.outBase, &harness.state);
    plugin.join();
    const bool exited = HandleProcessExitTick(harness.cfg, proc, harness.outBase, &harness.state);
    proc.process = gameProcess;
    proc.pid = gamePid;
    TerminateChildProcess(&child);
    Require(bothDumped && handled && exited && !harness.state.crashCaptured.latched, "A and B were dumped before exit zero");
    Require(!HasFileWithPrefix(harness.outBase, L"SkyrimDiag_Crash_") &&
        !HasFileWithPrefix(harness.outBase, L"SkyrimDiag_Incident_Crash_"), "Exit zero cleans up A with either setting");
    const auto supplemental = FindSingleFileByPrefix(harness.outBase, harness.kSecondPrefix, L".dmp");
    Require(FileExists(supplemental) && harness.ReadRecord().at("dump_filename") == supplemental.filename().string(),
      "The second fault dump and its own record survive the cleanup of A");
  }
}

void TestInterruptedDumpFailureDiscardsOnlyMatchingProbe()
{
  for (const bool sameAddress : {true, false}) {
    SecondFaultHarness harness;
    harness.proc.unhandledHold = MakeSignalEvent(true);
    auto& crash = harness.state.crashCaptured;
    const auto held = harness.outBase / L"SkyrimDiag_Released_20261206_120000_001.dmp";
    WriteAllTextUtf8(held, "earlier handled probe");
    crash.releasedDumpPath = held.wstring();
    crash.releasedDumpExceptionCode = harness.kCodeA;
    crash.releasedDumpExceptionAddr = sameAddress ? harness.kAddressA : harness.kAddressB;
    const auto blockedOutput = harness.outBase / L"not_a_directory";
    WriteAllTextUtf8(blockedOutput, "blocks writing the new dump");
    harness.Publish();
    const bool handled = HandleCrashEventTickForState(harness.cfg, harness.proc, blockedOutput, &harness.state);
    Require(handled && crash.dumpWriteFailedCrashSeq == harness.kSequence &&
        WaitForSingleObject(harness.proc.secondFaultSettled, 0) == WAIT_OBJECT_0,
      "A failed to dump after B interrupted the check");
    Require(FileExists(held) == !sameAddress && crash.releasedDumpPath.empty() == sameAddress,
      "Only the earlier handled probe at the same code and address is discarded");
  }
}

void TestStalledFirstOccurrence()
{
  SecondFaultHarness harness;
  harness.proc.unhandledHold = MakeSignalEvent(true);
  const auto start = GetTickCount64();
  Require(HandleCrashEventTickForState(harness.cfg, harness.proc, harness.outBase, &harness.state),
    "The stalled fault is handled");
  Require(GetTickCount64() - start >= 5900 && harness.state.crashCaptured.latched,
    "Three heartbeat checks precede the crash dump");
  AssertContains(ReadAllTextUtf8(harness.outBase / "SkyrimDiagHelper.log"), "did not recover during the check",
    "No signal was used to confirm the stalled fault");
  CheckSecondFaultDump(harness.state.capturedCrashDumpPath, harness, false);
}

void TestSecondFaultRecordOnly()
{
  struct Case
  {
    const char* reason;
    bool expired;
    bool disabled;
    bool mismatch;
    bool unfrozen;
  };
  const Case cases[] = {
    {"hold_expired", true, false, false, false},
    {"second_fault_dumps_disabled", false, true, false, false},
    {"a_mismatch", false, false, true, false},
    // Frozen and crash_seq are read again right before B's dump.
    {"a_mismatch", false, false, false, true},
  };
  for (const auto& c : cases) {
    SecondFaultHarness harness;
    if (c.disabled) {
      harness.cfg.maxSecondFaultDumps = 0;
    }
    std::thread plugin([&] {
      Require(WaitForSingleObject(harness.proc.dumpSettledEvent, 10000) == WAIT_OBJECT_0, "A is dumped first");
      if (c.unfrozen) {
        InterlockedAnd(reinterpret_cast<volatile LONG*>(&harness.shared->header.state_flags),
          ~static_cast<LONG>(skydiag::kState_Frozen));
      }
      harness.Publish(c.mismatch ? harness.kSequence + 2u : harness.kSequence, c.expired);
      harness.WaitForSecondFault();
      SetEvent(harness.proc.unhandledEvent);
    });
    Require(HandleCrashEventTickForState(harness.cfg, harness.proc, harness.outBase, &harness.state),
      "A is still handled normally in record-only cases");
    plugin.join();
    Require(harness.state.crashCaptured.latched, "A's unhandled result stays a crash");
    harness.ExpectNoSecondDump();
    const auto record = harness.ReadRecord();
    Require(record.at("reason") == c.reason, c.reason);
    Require(c.mismatch ? record.at("a").at("exception_code").is_null()
                       : record.at("a").at("exception_code") == harness.kCodeA,
            "The record names A when it is A's");
    const auto manifest = harness.ReadManifest();
    const auto& context = manifest.at("context");
    Require(context.contains("second_fault") != c.mismatch, "A only cites B when the generation matches");
    if (!c.mismatch) {
      Require(context.at("second_fault").at("reason") == c.reason, "A records why no supplemental dump was written");
    }
  }
}

// ADR-0055: Streamline's handler around Present writes its own dump inside the
// game. The frames after each fault still move the heartbeat, until one of
// those dumps never ends (2026-12-23). `beats` says for each check whether the
// heartbeat moves during it.
void CheckFaultInHandler(
  std::string_view beats, const std::function<void(const SecondFaultHarness&, std::size_t check)>& duringCheck,
  bool dumpExpected, bool dumpFirst = false)
{
  SecondFaultHarness harness(ParkedGame::Fault::kInHandler);
  harness.proc.unhandledHold = MakeSignalEvent(true);
  harness.cfg.checkRecoveryBeforeCrashDump = !dumpFirst;
  auto& header = harness.shared->header;
  std::size_t check = 0;
  ScopedCrashFilterWaitObserver observer([&](CrashFilterWait wait) {
    if (wait != CrashFilterWait::kHeartbeatCheck) {
      return;
    }
    Require(check < beats.size(), "No more checks than expected");
    if (duringCheck) {
      duringCheck(harness, check);
    }
    if (beats[check++] == 'A') {
      header.last_heartbeat_qpc = QpcNow();
    }
  });
  Require(HandleCrashEventTickForState(harness.cfg, harness.proc, harness.outBase, &harness.state), "Fault handled");
  Require(!observer.Failed() && check == beats.size(), "Every check was made");
  const auto& crash = harness.state.crashCaptured;
  Require(crash.latched == dumpExpected, dumpExpected
    ? "A game that stopped inside the handler is captured" : "A game that runs on is released");
  if (dumpExpected) {
    CheckSecondFaultDump(harness.state.capturedCrashDumpPath, harness, false);
    const auto context = harness.ReadManifest().at("context");
    const bool unhandled = WaitForSingleObject(harness.proc.unhandledEvent, 0) == WAIT_OBJECT_0;
    Require(context.value("unhandled_exception_signal", false) == unhandled &&
        context.value("stopped_in_handler", false) == !unhandled,
      "The incident says whether the game stopped in the handler or nothing handled the exception");
  } else {
    Require(!HasDumpFile(harness.outBase) && (header.state_flags & skydiag::kState_Frozen) == 0,
      "The release writes no dump and lets the plugin record the next fault");
  }
}

void TestFreezeInsideTheHandler()
{
  const auto leaveAt = [](std::size_t at) {
    return [at](const SecondFaultHarness& harness, std::size_t check) {
      if (check == at) {
        harness.game.LeaveHandler();
      }
    };
  };
  CheckFaultInHandler("AASS", nullptr, /*dumpExpected=*/true);
  CheckFaultInHandler("AASS", nullptr, /*dumpExpected=*/true, /*dumpFirst=*/true);
  // A crash: the top-level filter runs inside the dispatch as well.
  CheckFaultInHandler("S", [](const SecondFaultHarness& harness, std::size_t) {
    SetEvent(harness.proc.unhandledEvent);
  }, /*dumpExpected=*/true);
  // The handler ended: its dispatch is still in memory, but not in use.
  CheckFaultInHandler("AA", leaveAt(0), /*dumpExpected=*/false);
  CheckFaultInHandler("AAS", leaveAt(2), /*dumpExpected=*/false);
  // A handler that takes long beside a game that runs on.
  CheckFaultInHandler("AAAA", nullptr, /*dumpExpected=*/false);
}

// The player closes a game that has stood still in a handler. It ends with code
// 0 as after any close request, which does not say that the exception was
// handled: the dump of the freeze stays, and its viewer opens.
void TestGameClosedAfterItStoppedInTheHandler()
{
  SecondFaultHarness harness(ParkedGame::Fault::kInHandler);
  harness.proc.unhandledHold = MakeSignalEvent(true);
  harness.cfg.autoOpenCrashWaitForExitMs = 10'000u;
  harness.cfg.dumpToolExe = CurrentExecutablePath().wstring();  // the stand-in viewer of wmain
  const auto& header = harness.shared->header;
  std::jthread player([&](const std::stop_token& stop) {
    while (!HasFileWithPrefix(harness.outBase, L"SkyrimDiag_Incident_Crash_")) {
      if (stop.stop_requested()) {
        return;
      }
      Sleep(20);
    }
    RecordAltF4(harness.shared.get(), header.last_heartbeat_qpc + 11u * header.qpc_freq);
    TerminateProcess(harness.game.child.pi.hProcess, 0);
  });
  Require(HandleCrashEventTickForState(harness.cfg, harness.proc, harness.outBase, &harness.state), "Fault handled");
  const auto dump = std::filesystem::path(harness.state.capturedCrashDumpPath);
  Require(harness.state.crashCaptured.latched && FileExists(dump), "The freeze is captured");
  Require(harness.ReadManifest().at("context").value("stopped_in_handler", false), "as a stop in the handler");
  Require(WaitForSingleObject(harness.proc.process, 5000) == WAIT_OBJECT_0, "The player closed the game");
  Require(HandleProcessExitTick(harness.cfg, harness.proc, harness.outBase, &harness.state), "The exit is handled");
  WaitForStandInViewers();
  Require(harness.state.crashCaptured.latched && FileExists(dump), "The exit with code 0 keeps the dump");
  const auto log = ReadAllTextUtf8(harness.outBase / "SkyrimDiagHelper.log");
  AssertContains(log, "DumpTool viewer launch succeeded (reason=crash_exit", "The viewer opens after the exit");
  AssertContains(log, "Keeping the dump of that freeze", "The log says why the dump stays");
  Require(log.find("suppressing deferred crash viewer") == std::string::npos &&
      log.find("Process exited normally") == std::string::npos, "The exit is not taken for a handled exception");
}

// The same at an exit after the viewer's wait, and what does not count as the
// player closing a frozen game.
void TestExitCodeZeroAfterAStopInTheHandler()
{
  struct Case
  {
    std::string_view name;
    std::uint64_t closedAfterSec;  // 0: no close request
    bool stopped = true;
    bool movedOn = false;
    bool kept = false;
  };
  for (const auto& c : {
         Case{.name = "closed after the hang threshold", .closedAfterSec = 11, .kept = true},
         Case{.name = "closed before it", .closedAfterSec = 9},
         Case{.name = "not closed by the player", .closedAfterSec = 0},
         Case{.name = "a crash that did not stop in a handler", .closedAfterSec = 11, .stopped = false},
         Case{.name = "a game that moved on before it was closed", .closedAfterSec = 11, .movedOn = true},
       }) {
    const auto outBase = MakeTempDir(L"skydiag_handler_stop_exit");
    ClearLog(outBase);
    auto shared = MakeSharedLayout();
    auto& header = shared->header;
    header.qpc_freq = QpcFrequency();
    header.last_heartbeat_qpc = QpcNow();
    auto child = LaunchSleepingChildProcess();
    auto proc = MakeAttachedProcessForChild(child, shared.get());
    auto cfg = MakeTestConfig();
    cfg.autoOpenViewerOnCrash = true;
    cfg.dumpToolExe = CurrentExecutablePath().wstring();
    const auto dump = outBase / "SkyrimDiag_Crash_20261226_120000_001.dmp";
    WriteAllTextUtf8(dump, "dump");
    skydiag::helper::internal::HelperLoopState state{};
    state.crashCaptured.latched = true;
    state.crashCaptured.capturedInfo =
      skydiag::helper::internal::BuildCrashEventInfo(EXCEPTION_ACCESS_VIOLATION, 0x1234u, child.pi.dwThreadId, 0u);
    state.crashCaptured.stoppedInHandlerQpc = c.stopped ? header.last_heartbeat_qpc : 0u;
    state.capturedCrashDumpPath = state.pendingCrashViewerDumpPath = dump.wstring();
    if (c.closedAfterSec != 0u) {
      RecordAltF4(shared.get(), header.last_heartbeat_qpc + c.closedAfterSec * header.qpc_freq);
    }
    if (c.movedOn) {
      ++header.last_heartbeat_qpc;
    }
    Require(TerminateProcess(child.pi.hProcess, 0) && WaitForSingleObject(child.pi.hProcess, 5000) == WAIT_OBJECT_0,
      "The game ends with code 0");
    Require(HandleProcessExitTick(cfg, proc, outBase, &state), "The exit is handled");
    WaitForStandInViewers();
    const auto log = ReadAllTextUtf8(outBase / "SkyrimDiagHelper.log");
    Require(FileExists(dump) == c.kept && state.crashCaptured.latched == c.kept, c.name);
    Require((log.find("DumpTool viewer launch succeeded") != std::string::npos) == c.kept, c.name);
    ShutdownRetentionWorker();
    TerminateChildProcess(&child);
    std::filesystem::remove_all(outBase);
  }
}

// A second fault does not hide the stop: whether that one was resumed can be
// settled after this capture, and the analyzer judges the two together.
void TestStopInTheHandlerBesideASecondFault()
{
  SecondFaultHarness harness(ParkedGame::Fault::kInHandler);
  harness.proc.unhandledHold = MakeSignalEvent(true);
  std::jthread plugin([&](const std::stop_token& stop) {
    while (!stop.stop_requested() && !WaitForRecoveryCheck(harness, "unhandled-exception signal and hold ready")) {
    }
    harness.Publish();
    if (WaitForSingleObject(harness.proc.secondFaultSettled, 60000) == WAIT_OBJECT_0) {
      second::MarkResumed(harness.slot, harness.kSequence);
    }
  });
  Require(HandleCrashEventTickForState(harness.cfg, harness.proc, harness.outBase, &harness.state), "Fault handled");
  plugin.join();
  const auto context = harness.ReadManifest().at("context");
  Require(context.contains("second_fault") && context.value("stopped_in_handler", false),
    "The incident records the stop and the second fault");
}

// A recapture is another dump of the same incident: its record says what the
// first one says of the exception, and nothing else of it.
void TestRecaptureKeepsWhatWasSeenOfTheException()
{
  SecondFaultHarness harness;
  ResetEvent(harness.proc.crashEvent);  // the first dump settled it
  skydiag::helper::internal::PendingCrashAnalysis task{};
  task.dumpPath = (harness.outBase / L"SkyrimDiag_Crash_20261226_120000_001.dmp").wstring();
  task.manifestPath = harness.outBase / L"SkyrimDiag_Incident_Crash_20261226_120000_001.json";
  skydiag::helper::internal::PendingCrashRecaptureContext recapture{};
  recapture.recaptureDecision.shouldRecapture = true;
  recapture.recaptureDecision.targetProfile = skydiag::helper::RecaptureTargetProfile::kCrashRicher;
  const auto recaptured = [&](const nlohmann::json& incident) {
    WriteAllTextUtf8(task.manifestPath, incident.dump());
    const auto written = skydiag::helper::internal::ApplyCrashRecaptureDecision(
      harness.cfg, harness.proc, harness.outBase, task, recapture);
    Require(!written.manifest.empty(), "The recapture is written");
    auto context = nlohmann::json::parse(ReadAllTextUtf8(written.manifest)).at("context");
    std::filesystem::remove(written.manifest);
    std::filesystem::remove(written.dump);
    Require(context.at("reason") == "auto_recapture" && context.contains("source_dump"), "It says what it is");
    return context;
  };
  const nlohmann::json seen = {{"stopped_in_handler", true}, {"second_fault", {{"resumed", true}}}, {"in_menu", true}};
  const auto freeze = recaptured({{"context", seen}});
  Require(freeze.value("stopped_in_handler", false) && freeze.at("second_fault") == seen.at("second_fault") &&
      !freeze.contains("in_menu") && !freeze.contains("unhandled_exception_signal"), "A stop in the handler stays one");
  const auto crash = recaptured({{"context", {{"unhandled_exception_signal", true}}}});
  Require(crash.value("unhandled_exception_signal", false) && !crash.contains("stopped_in_handler"), "A crash stays one");
  Require(!recaptured(nlohmann::json::object()).contains("stopped_in_handler"), "Nothing is made up");
}

// C6: B's dump that cannot be written settles B with its reason; A is as
// without B.
void TestSecondFaultDumpFailure()
{
  SecondFaultHarness harness;
  std::thread plugin([&] {
    Require(WaitForSingleObject(harness.proc.dumpSettledEvent, 10000) == WAIT_OBJECT_0, "A is dumped first");
    // The blackbox cannot be read consistently for B's dump (a record being
    // written), so B's dump is not written.
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&harness.shared->header.crash_seq), harness.kSequence + 1);
    harness.Publish();
    harness.WaitForSecondFault();
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&harness.shared->header.crash_seq), harness.kSequence);
    SetEvent(harness.proc.unhandledEvent);
  });
  Require(HandleCrashEventTickForState(harness.cfg, harness.proc, harness.outBase, &harness.state),
    "The helper handles A");
  plugin.join();
  Require(harness.state.crashCaptured.latched &&
            harness.state.pendingCrashViewerDumpPath == harness.state.capturedCrashDumpPath,
          "A's verdict and viewer are as without B");
  CheckSecondFaultDump(harness.state.capturedCrashDumpPath, harness, false);
  harness.ExpectNoSecondDump();
  Require(harness.ReadRecord().at("reason") == "snapshot_unavailable", "B's record says why");
  Require(harness.ReadManifest().at("context").at("second_fault").at("reason") == "snapshot_unavailable",
    "A's incident says why");
}

// The game ends while the filters wait: B is recorded as such, and A is
// judged by the exit as without B.
void TestSecondFaultGameExitsDuringFiltering()
{
  SecondFaultHarness harness;
  harness.cfg.autoOpenViewerOnCrash = false;
  auto child = LaunchSleepingChildProcess();
  const HANDLE gameProcess = harness.proc.process;
  const DWORD gamePid = harness.proc.pid;
  harness.proc.process = child.pi.hProcess;
  harness.proc.pid = child.pi.dwProcessId;
  harness.shared->header.crash.faulting_tid = child.pi.dwThreadId;
  std::thread plugin([&] {
    Require(WaitForSingleObject(harness.proc.dumpSettledEvent, 10000) == WAIT_OBJECT_0, "A is dumped first");
    TerminateWithExitCode(child, harness.kCodeA);
    harness.Publish();
  });
  const bool handled = HandleCrashEventTickForState(harness.cfg, harness.proc, harness.outBase, &harness.state);
  plugin.join();
  // As the loop does after each tick: a B posted after the tick's last look.
  skydiag::helper::internal::DrainSecondFault(harness.cfg, harness.proc, harness.outBase, harness.state.crashCaptured);
  Require(second::ReadState(harness.slot) == second::kEmpty, "B is settled and its slot emptied once the game is gone");
  harness.proc.process = gameProcess;
  harness.proc.pid = gamePid;
  TerminateChildProcess(&child);
  Require(handled && harness.state.crashCaptured.latched, "A's exit with its own code keeps it a crash");
  harness.ExpectNoSecondDump();
  Require(harness.ReadRecord().at("reason") == "process_exited", "B is recorded without a dump once the game is gone");
}

// Item 3: a B posted in the viewer's exit wait is recorded at once, and the
// wait goes on to the same result.
void TestSecondFaultDuringViewerWait()
{
  SecondFaultHarness harness;
  harness.cfg.autoOpenCrashWaitForExitMs = 3000;
  ULONGLONG settledAfterMs = ~0ull;
  std::thread plugin([&] {
    Require(WaitForSingleObject(harness.proc.dumpSettledEvent, 10000) == WAIT_OBJECT_0, "A is dumped first");
    SetEvent(harness.proc.unhandledEvent);
    const auto deadline = GetTickCount64() + 10000u;
    while (!HasFileWithPrefix(harness.outBase, L"SkyrimDiag_Incident_Crash_")) {
      Require(GetTickCount64() < deadline, "A's manifest is written");
      Sleep(5);
    }
    const auto posted = GetTickCount64();
    harness.Publish();
    harness.WaitForSecondFault(2000);
    settledAfterMs = GetTickCount64() - posted;
  });
  const auto start = GetTickCount64();
  Require(HandleCrashEventTickForState(harness.cfg, harness.proc, harness.outBase, &harness.state),
    "The helper handles A");
  const auto elapsed = GetTickCount64() - start;
  plugin.join();
  Require(settledAfterMs < 1000u, "B is not held through the exit wait");
  Require(elapsed >= 2900u, "The exit wait still lasts its full time");
  Require(harness.state.crashCaptured.latched &&
            harness.state.pendingCrashViewerDumpPath == harness.state.capturedCrashDumpPath,
          "The game still running defers A's viewer as without B");
  harness.ExpectNoSecondDump();
  Require(harness.ReadRecord().at("reason") == "a_already_captured", "B came after A was kept");
  Require(!harness.ReadManifest().at("context").contains("second_fault"), "A's manifest was written before B");
}

void TestSecondFaultDuringAnalysisAndExit()
{
  for (const bool exited : {false, true}) {
    SecondFaultHarness harness;
    harness.state.crashCaptured.latched = true;
    harness.state.crashCaptured.capturedInfo =
      skydiag::helper::internal::ExtractCrashInfo(&harness.shared->header);
    harness.Publish();
    if (exited) {
      auto child = LaunchSleepingChildProcess();
      Require(TerminateProcess(child.pi.hProcess, EXCEPTION_ACCESS_VIOLATION), "End the target before drainage");
      Require(WaitForSingleObject(child.pi.hProcess, 10000) == WAIT_OBJECT_0, "Target exited");
      const HANDLE gameProcess = harness.proc.process;
      harness.proc.process = child.pi.hProcess;
      Require(HandleProcessExitTick(harness.cfg, harness.proc, harness.outBase, &harness.state),
        "The process exit path drains the second fault");
      harness.proc.process = gameProcess;
      TerminateChildProcess(&child);
    } else {
      skydiag::helper::internal::DrainSecondFault(
        harness.cfg, harness.proc, harness.outBase, harness.state.crashCaptured);
    }
    Require(WaitForSingleObject(harness.proc.secondFaultSettled, 0) == WAIT_OBJECT_0,
      "A late B settles without a dump or a wait");
    Require(second::ReadState(harness.slot) == (exited ? second::kEmpty : second::kSettled),
      "The slot is held during analysis, then cleared at exit");
    harness.ExpectNoSecondDump();
    Require(harness.ReadRecord().at("reason") == (exited ? "process_exited" : "a_already_captured"),
      "Late B has the reason for record-only handling");
  }
}

// Item 11: a tick leaves B to A's pending crash event, but not past B's hold.
void TestSecondFaultDrainWaitsForPendingA()
{
  SecondFaultHarness harness;
  harness.Publish();
  skydiag::helper::internal::DrainSecondFault(harness.cfg, harness.proc, harness.outBase, harness.state.crashCaptured);
  Require(second::ReadState(harness.slot) == second::kPosted, "B waits while A's crash event is still to be handled");
  harness.slot.hold_until_qpc = QpcNow();
  skydiag::helper::internal::DrainSecondFault(harness.cfg, harness.proc, harness.outBase, harness.state.crashCaptured);
  Require(second::ReadState(harness.slot) == second::kSettled, "An expired hold is settled at once");
  Require(harness.ReadRecord().at("reason") == "no_a_dump_yet", "B came before A's dump");
}

// Item 11: the helper's last drain settles any B, and the helper stops
// answering for the feature before the game is detached.
void TestSecondFaultHelperStopping()
{
  SecondFaultHarness harness;
  harness.Publish();
  skydiag::helper::internal::ShutdownLoopState(harness.cfg, harness.proc, harness.outBase, &harness.state);
  Require(harness.proc.secondFaultSettled == nullptr, "The settled event is closed when the helper stops");
  Require(second::ReadState(harness.slot) == second::kEmpty, "The stopping helper settles and empties the slot");
  Require(harness.ReadRecord().at("reason") == "helper_stopped", "B says the helper stopped");
}

// Item 7: the slot is emptied before Frozen is lowered, so the next A's
// first B finds it free.
void TestSecondFaultSlotIsFreeWhenAIsReleased()
{
  SecondFaultHarness harness;
  harness.state.crashCaptured.latched = true;
  harness.state.crashCaptured.capturedInfo = skydiag::helper::internal::ExtractCrashInfo(&harness.shared->header);
  harness.Publish();
  skydiag::helper::internal::DrainSecondFault(harness.cfg, harness.proc, harness.outBase, harness.state.crashCaptured);
  Require(second::ReadState(harness.slot) == second::kSettled, "B of A1 is settled and kept");
  // The record is rewritten when A1 is let go.
  second::MarkResumed(harness.slot, harness.kSequence);

  std::atomic<bool> watching{false};
  LONG claimedWhenThawed = -1;
  std::thread nextB([&] {
    watching.store(true, std::memory_order_release);
    auto* const flags = reinterpret_cast<volatile LONG*>(&harness.shared->header.state_flags);
    const auto deadline = GetTickCount64() + 10000u;
    while ((InterlockedCompareExchange(flags, 0, 0) & static_cast<LONG>(skydiag::kState_Frozen)) != 0) {
      Require(GetTickCount64() < deadline, "A1 is released");
      YieldProcessor();
    }
    // A2's first B tries the slot the moment A1's Frozen is gone.
    claimedWhenThawed = InterlockedCompareExchange(&harness.slot.state, second::kWriting, second::kEmpty);
  });
  while (!watching.load(std::memory_order_acquire)) {
    YieldProcessor();
  }
  Require(skydiag::helper::internal::ThawCrashCapture(harness.proc, harness.kSequence), "A1 is released");
  nextB.join();
  Require(claimedWhenThawed == second::kEmpty, "A2's first B gets the slot right after A1 is released");
  Require(harness.ReadRecord().at("resumed") == true, "A1's record got its last counters before the slot was reused");
}

// Item 7: a slot the plugin left settled after A was let go between its
// checks carries no exception; a tick empties it once A is not frozen.
void TestSecondFaultSlotSettledByThePluginIsEmptied()
{
  SecondFaultHarness harness;
  Require(second::ClaimSlot(harness.slot, harness.kSequence, [] { return false; }) == second::SlotClaim::kGenerationEnded,
    "The plugin leaves a settled slot when A was let go");
  skydiag::helper::internal::DrainSecondFault(harness.cfg, harness.proc, harness.outBase, harness.state.crashCaptured);
  Require(second::ReadState(harness.slot) == second::kSettled, "A still frozen keeps its slot");
  harness.shared->header.state_flags = 0;
  skydiag::helper::internal::DrainSecondFault(harness.cfg, harness.proc, harness.outBase, harness.state.crashCaptured);
  Require(second::ReadState(harness.slot) == second::kEmpty, "Once A is not frozen the slot is emptied");
  Require(!HasFileWithPrefix(harness.outBase, L"SkyrimDiag_SecondFault_"), "No record is written for it");
}

// Item 2: an A released on its heartbeat and promoted at the exit still
// names its B.
void TestSecondFaultSurvivesReleaseAndPromotion()
{
  SecondFaultHarness harness;
  harness.cfg.autoOpenViewerOnCrash = false;
  {
    int heartbeatChecks = 0;
    ScopedCrashFilterWaitObserver observer([&](CrashFilterWait wait) {
      if (wait == CrashFilterWait::kShutdown) {
        harness.Publish();
      }
      if (wait == CrashFilterWait::kHeartbeatCheck && ++heartbeatChecks <= 2) {
        harness.shared->header.last_heartbeat_qpc = QpcNow();
      }
    });
    // Counted from before A's dump: only a bound for a helper that never settles B.
    std::jthread plugin([&] { harness.WaitForSecondFault(60000); });
    const bool handled = HandleCrashEventTickForState(harness.cfg, harness.proc, harness.outBase, &harness.state);
    Require(!observer.Failed(), "The release-and-promotion wait observer completed");
    Require(handled, "A is handled after filtering");
    plugin.join();
  }
  const auto& crash = harness.state.crashCaptured;
  Require(!crash.latched && !crash.releasedDumpPath.empty() && crash.releasedDumpContext &&
            crash.releasedDumpContext->secondFault.is_object(),
          "A was released on its heartbeat and kept its B");
  const auto completeness = crash.releasedDumpContext->dumpCompleteness;
  Require(completeness.process.exited == false && !completeness.process.exitCode &&
            !completeness.process.error && !completeness.threads,
          "The released A keeps the process observation and defers checking the file");
  const auto dump = FindSingleFileByPrefix(harness.outBase, harness.kSecondPrefix, L".dmp");

  auto child = LaunchSleepingChildProcess();
  TerminateWithExitCode(child, harness.kCodeA);
  const HANDLE gameProcess = harness.proc.process;
  harness.proc.process = child.pi.hProcess;
  Require(HandleProcessExitTick(harness.cfg, harness.proc, harness.outBase, &harness.state),
    "The exit with A's code is handled");
  harness.proc.process = gameProcess;
  TerminateChildProcess(&child);
  Require(harness.state.crashCaptured.latched, "The exit promotes the released A");
  const auto manifest = harness.ReadManifest();
  Require(manifest.at("context").at("reason") == "released_exception_reported_at_exit" &&
            manifest.at("context").at("second_fault").at("dump_filename") == dump.filename().string(),
          "The promoted A's incident names B's dump");
  const auto& diagnostics = manifest.at("dump_diagnostics");
  std::wstring threadError;
  const auto promoted = skydiag::helper::internal::CheckCrashDumpThreads(
    harness.state.capturedCrashDumpPath, harness.faultA.tid(), threadError);
  Require(promoted && promoted->count > 0 && promoted->hasCrashThread,
    "The promoted dump contains A's thread");
  const auto promotedThreads = promoted ? promoted->count : 0u;
  Require(diagnostics.at("process_exited_during_dump") == false &&
            !diagnostics.contains("exit_code_after_dump") &&
            diagnostics.at("dump_thread_count") == promotedThreads &&
            diagnostics.at("checked_thread_id") == harness.faultA.tid() &&
            diagnostics.at("dump_has_crash_thread") == true,
          "The promoted manifest combines the original process observation with the check of A's thread");
}

void TestSecondFaultShutdownDeadlineAndHeartbeatRestart()
{
  enum class Variant
  {
    kDuringShutdown,  // B dumped in the 3 s filter: its deadline is kept
    kDumpInCheck,     // B dumped in a heartbeat check: that check starts over
    kRecordInCheck,   // B recorded only in a heartbeat check: it goes on
  };
  for (const auto variant : {Variant::kDuringShutdown, Variant::kDumpInCheck, Variant::kRecordInCheck}) {
    SecondFaultHarness harness;
    int heartbeatChecks = 0;
    ULONGLONG firstCheck = 0;
    ScopedCrashFilterWaitObserver observer([&](CrashFilterWait wait) {
      if (wait == CrashFilterWait::kShutdown && variant == Variant::kDuringShutdown) {
        // The filter's deadline is already set: B comes late in its 3 s.
        Sleep(2500);
        harness.Publish();
      }
      if (wait != CrashFilterWait::kHeartbeatCheck) {
        return;
      }
      ++heartbeatChecks;
      if (heartbeatChecks == 1) {
        firstCheck = GetTickCount64();
      }
      if (heartbeatChecks <= 2) {
        harness.shared->header.last_heartbeat_qpc = QpcNow();
      }
      if (heartbeatChecks == 1 && variant != Variant::kDuringShutdown) {
        if (variant == Variant::kRecordInCheck) {
          // The check before the dump finds A let go: B is only recorded.
          InterlockedAnd(reinterpret_cast<volatile LONG*>(&harness.shared->header.state_flags),
            ~static_cast<LONG>(skydiag::kState_Frozen));
        }
        harness.Publish();
      }
    });
    ULONGLONG settled = 0;
    bool settledSlot = false;
    std::jthread plugin([&] {
      // Counted from before A's dump, so a bound only for a helper that never settles B.
      if (WaitForSingleObject(harness.proc.secondFaultSettled, 60000) == WAIT_OBJECT_0) {
        settled = GetTickCount64();
        settledSlot = second::ReadState(harness.slot) == second::kSettled;
      }
    });
    const bool handled = HandleCrashEventTickForState(harness.cfg, harness.proc, harness.outBase, &harness.state);
    plugin.join();
    Require(!observer.Failed(), "The shutdown and heartbeat wait observer completed");
    Require(handled, "A is handled after filtering");
    Require(settled != 0, "The helper acknowledges ADR-0036 independently of A");
    Require(settledSlot, "A wake confirms the settled state");
    // A deadline set again after B would add 3000 ms after B is settled.
    Require(harness.state.crashCaptured.latched == (variant == Variant::kDumpInCheck) &&
        (variant != Variant::kDuringShutdown || (firstCheck != 0 && firstCheck < settled + 2000)),
      variant == Variant::kDuringShutdown ? "A keeps the first filter's deadline and sees both advances"
      : variant == Variant::kDumpInCheck  ? "A discards the heartbeat sample B's dump interrupted"
                                          : "A keeps the heartbeat sample a record-only B did not interrupt");
    if (variant == Variant::kRecordInCheck) {
      harness.ExpectNoSecondDump();
      Require(harness.ReadRecord().at("reason") == "a_mismatch", "B was not dumped");
    } else {
      const auto dump = FindSingleFileByPrefix(harness.outBase, harness.kSecondPrefix, L".dmp");
      CheckSecondFaultDump(dump, harness, true);
    }
  }
}

void TestSecondFaultNeverOverwritesDumpFiles()
{
  SecondFaultHarness harness;
  harness.Publish();
  const auto dumpPath = harness.outBase / "supplemental.dmp";
  auto temporaryPath = dumpPath;
  temporaryPath += L".partial";
  const auto profile = skydiag::helper::ResolveDumpProfile(harness.cfg.dumpMode, skydiag::helper::CaptureKind::Crash);
  skydiag::helper::SecondFaultDumpInput input{harness.slot, {}};
  input.stream.tid = harness.slot.tid;
  std::wstring error;
  const auto writeDump = [&] {
    return skydiag::helper::WriteDumpWithStreams(
      harness.proc.process, harness.proc.pid, dumpPath.wstring(), harness.shared.get(), sizeof(skydiag::SharedLayout),
      {}, {}, true, profile, false, &error, nullptr, &input);
  };
  WriteAllTextUtf8(temporaryPath, "another in-progress dump");
  Require(!writeDump() && ReadAllTextUtf8(temporaryPath) == "another in-progress dump" && !input.dumpCalled,
    "An existing temporary name cannot be opened or removed");
  std::filesystem::remove(temporaryPath);
  WriteAllTextUtf8(dumpPath, "existing completed dump");
  Require(!writeDump() && ReadAllTextUtf8(dumpPath) == "existing completed dump" && input.dumpCalled,
    "A completed dump cannot be replaced at publication");
  Require(!FileExists(temporaryPath), "The failed publication cleans its own temporary dump");
}

// Items 12 and 16: names and records never replace a file already there, and
// a record retention deleted is not written again.
void TestSecondFaultFilesAreNeverReplaced()
{
  const auto outBase = MakeTempDir(L"sdf");
  const auto stem = [&](std::wstring_view name) { return outBase / name; };
  constexpr std::wstring_view ts = L"20261126_120000_123";
  Require(skydiag::helper::internal::NewSecondFaultStem(outBase, ts) == stem(L"SkyrimDiag_SecondFault_20261126_120000_123"),
    "A free timestamp is used as it is");
  WriteAllTextUtf8(outBase / L"SkyrimDiag_SecondFault_20261126_120000_123.json", "earlier record");
  Require(skydiag::helper::internal::NewSecondFaultStem(outBase, ts) == stem(L"SkyrimDiag_SecondFault_20261126_120000_123-2"),
    "A taken name gets a suffix retention still reads");
  WriteAllTextUtf8(outBase / L"SkyrimDiag_SecondFault_20261126_120000_123-2.dmp.partial", "dump in progress");
  Require(skydiag::helper::internal::NewSecondFaultStem(outBase, ts) == stem(L"SkyrimDiag_SecondFault_20261126_120000_123-3"),
    "A dump in progress also takes its name");
  Require(skydiag::helper::TryExtractTimestampToken("SkyrimDiag_SecondFault_20261126_120000_123-3") ==
            skydiag::helper::internal::WideToUtf8(ts),
    "The suffix keeps the timestamp readable");

  const auto record = outBase / L"record.json";
  WriteAllTextUtf8(record, "first");
  Require(!skydiag::helper::internal::CreateTextFileUtf8(record, "second") && ReadAllTextUtf8(record) == "first",
    "A new record does not replace a file there");
  Require(skydiag::helper::internal::ReplaceTextFileUtf8(record, "updated") && ReadAllTextUtf8(record) == "updated",
    "An update replaces the record while it is there");
  std::filesystem::remove(record);
  Require(!skydiag::helper::internal::ReplaceTextFileUtf8(record, "again") && !FileExists(record),
    "An update does not bring back a deleted record");
  std::error_code ec;
  std::filesystem::remove_all(outBase, ec);
}

void TestSecondFaultMappingMismatch()
{
  const auto outBase = MakeTempDir(L"sdf");
  const auto pid = GetCurrentProcessId();
  const std::wstring kernel = std::wstring(skydiag::protocol::kKernelObjectPrefix) + std::to_wstring(pid);
  const HANDLE primary = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
    sizeof(skydiag::SharedLayout), (kernel + skydiag::protocol::kKernelObjectSuffix_SharedMemory).c_str());
  const HANDLE mapping = CreateFileMappingW(
    INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(second::Slot), (kernel + second::kMappingSuffix).c_str());
  Require(primary && mapping, "Synthetic plugin creates both mappings");
  auto* slot = static_cast<second::Slot*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(second::Slot)));
  const HANDLE posted = CreateEventW(nullptr, FALSE, FALSE, (kernel + second::kPostedSuffix).c_str());
  Require(slot && posted, "Synthetic plugin creates the post event and maps B");

  slot->magic = second::kMagic;
  slot->size = sizeof(second::Slot);
  slot->version = second::kVersion + 1u;
  skydiag::helper::AttachedProcess proc{};
  Require(skydiag::helper::AttachByPid(pid, proc, nullptr), "A can attach independently");
  Require(proc.secondFaultAttachError == ERROR_REVISION_MISMATCH && proc.secondFault == nullptr,
    "An incompatible second fault mapping is rejected");
  Require(!skydiag::helper::StartSecondFaultSignal(proc, outBase), "An incompatible map must not advertise support");
  skydiag::helper::Detach(proc);

  slot->version = second::kVersion;
  Require(skydiag::helper::AttachByPid(pid, proc, nullptr), "A attaches with the corrected mapping as well");
  Require(proc.secondFault && proc.secondFaultPosted, "Both B objects are attached");
  Require(OpenEventW(SYNCHRONIZE, FALSE, (kernel + second::kSettledSuffix).c_str()) == nullptr,
    "Attaching does not advertise support before the capture loop");
  Require(skydiag::helper::StartSecondFaultSignal(proc, outBase), "The valid mapping enables the capture loop handshake");
  skydiag::helper::StopSecondFaultSignal(proc);
  Require(OpenEventW(SYNCHRONIZE, FALSE, (kernel + second::kSettledSuffix).c_str()) == nullptr,
    "A stopped helper no longer advertises support");
  skydiag::helper::Detach(proc);
  UnmapViewOfFile(slot);
  CloseHandle(posted);
  CloseHandle(mapping);
  CloseHandle(primary);
  std::filesystem::remove_all(outBase);
}

void TestRecapturePolicyAndPublication(const std::filesystem::path& dir)
{
  using namespace skydiag::helper;
  using namespace skydiag::helper::internal;
  const std::wstring ts = L"20261211_223311_099";
  PendingCrashAnalysis task{};
  task.dumpPath = (dir / (L"SkyrimDiag_Crash_" + ts + L".dmp")).wstring();
  task.manifestPath = dir / (L"SkyrimDiag_Incident_Crash_" + ts + L".json");
  auto cfg = MakeTestConfig();
  cfg.dumpToolExe = (dir / L"unavailable.exe").wstring();
  cfg.dumpMode = DumpMode::kMini;
  cfg.autoAnalyzeDump = true;
  const auto make = [&](std::string_view kind, const RecaptureDecision* decision) {
    return MakeIncidentManifestV1(kind, ts, 100u, task.dumpPath, std::nullopt, std::nullopt, "disabled",
      0, nlohmann::json::object(), nullptr, decision, cfg, false);
  };
  Require(make("crash", nullptr)["recapture_evaluation"]["status_reason"] == "disabled",
    "The default policy is disabled even without a configuration snapshot");
  cfg.enableAutoRecaptureOnUnknownCrash = true;
  for (const unsigned threshold : { 1u, 2u }) {
    cfg.autoRecaptureUnknownBucketThreshold = threshold;
    const auto decision = DecideFreezeRecapture(true, true, true, false, false, false, false, 1u, threshold);
    for (const auto* kind : { "manual", "hang" }) {
      const auto evaluation = make(kind, &decision).at("recapture_evaluation");
      Require(evaluation.at("policy_matched") == (threshold == 1u) && evaluation.at("bucket_threshold") == threshold &&
        evaluation.at("bucket_seen_count") == 1u && evaluation.at("supported") == false &&
        evaluation.at("requested") == false && evaluation.at("attempted") == false &&
        evaluation.at("written") == false && evaluation.at("triggered") == false &&
        evaluation.at("dump").get<std::string>().empty() && evaluation.at("status") == "skipped",
        "A freeze policy match never claims a second capture");
    }
  }

  const ParkedGame game;
  auto shared = MakeSharedLayout();
  auto proc = game.Attach(shared.get());
  const RemoteParkedThread faulting{ game.ids.faultA };
  auto& crash = shared->header.crash;
  shared->header.crash_seq = 2u;
  crash.exception_code = crash.exception_record.ExceptionCode = 0xC0000005u;
  crash.faulting_tid = faulting.tid();
  crash.context = faulting.Context();
  crash.exception_addr = crash.context.Rip;
  crash.exception_record.ExceptionAddress = reinterpret_cast<PVOID>(crash.context.Rip);
  PendingCrashRecaptureContext context{};
  context.bucketSeenCount = 2u;
  context.recaptureDecision = DecideCrashRecapture(
    true, true, true, 2u, 2u, 2u, false, false, false, false, false, cfg.dumpMode);
  const auto evaluate = [&] {
    Require(WriteIncidentManifest(dir, task.manifestPath, make("crash", nullptr)), "Create primary incident");
    return ApplyCrashRecaptureDecision(cfg, proc, dir, task, context);
  };
  auto result = [&] { return nlohmann::json::parse(ReadAllTextUtf8(task.manifestPath)).at("recapture_evaluation"); };
  const auto blocked = dir / (L"SkyrimDiag_Crash_" + ts + L"_Richer.dmp");
  Require(std::filesystem::create_directory(blocked), "Block the requested recapture");
  const auto failure = evaluate();
  const auto failed = result();
  Require(failure.dump.empty() && failed.at("requested") == true && failed.at("attempted") == true &&
    failed.at("written") == false && failed.at("dump").get<std::string>().empty() && failed.at("status") == "failed" &&
    failed.at("win32_error") != 0u, "Record a write error without announcing a nonexistent dump");
  Require(std::filesystem::remove(blocked), "Restore the temporary folder");
  const auto saved = evaluate();
  ShutdownRetentionWorker();
  const auto success = result();
  Require(FileExists(saved.dump) && FileExists(saved.manifest) &&
    success.at("written") == true && success.at("triggered") == true &&
    success.at("dump") == WideToUtf8(saved.dump.filename().wstring()),
    "A successful recapture points at the published dump");
  Require(TerminateProcess(game.child.pi.hProcess, 1u) != FALSE &&
    WaitForSingleObject(proc.process, 5000) == WAIT_OBJECT_0, "End the test target");
  evaluate();
  const auto skipped = result();
  Require(skipped.at("requested") == true && skipped.at("attempted") == false &&
    skipped.at("written") == false && skipped.at("status_reason") == "process_exited",
    "An exited target is never a write attempt");
  skydiag::tests::runtime::CloseAttachedProcess(&proc);
}

int StandInTool(int argc, wchar_t** argv)
{
  const std::filesystem::path dump(argv[1]);
  const auto stem = dump.stem().wstring();
  if (!stem.starts_with(L"tool_test_")) {
    return 0;
  }
  const auto dir = dump.parent_path();
  const auto ready = dir / (stem + L"_viewer.pid");
  bool headless = false;
  std::wstring helperRun;
  for (int i = 4; i < argc; ++i) {
    const std::wstring_view arg(argv[i]);
    if (arg == L"--headless") {
      headless = true;
    }
    if (arg == L"--wait-analysis-pid" && i + 1 < argc) {
      WriteAllTextUtf8(ready, skydiag::helper::internal::WideToUtf8(argv[i + 1]));
    }
    if (arg == L"--helper-run" && i + 1 < argc) {
      helperRun = argv[i + 1];
    }
  }
  if (!headless) {
    // What the launcher does when the viewer crashes while starting.
    if (stem == L"tool_test_immediate") {
      skydiag::dump_tool::AppendToHelperRun(dir, dump, L"1-1", "Another run", "exit_code=1");
      skydiag::dump_tool::AppendToHelperRun(dir, dump, helperRun, "Stand-in viewer crashed", "exit_code=11");
    }
    if (stem == L"tool_test_late") {
      Sleep(900);
    } else if (stem == L"tool_test_normal") {
      Sleep(1250);
      return 0;
    }
    return 11;
  }
  if (stem == L"tool_test_cli_exit") {
    return 17;
  }
  if (stem == L"tool_test_no_report") {
    return 0;
  }
  const auto until = GetTickCount64() + 6000u;
  while (!FileExists(ready) && GetTickCount64() < until) {
    Sleep(10);
  }
  if (!FileExists(ready)) {
    return 18;
  }
  Sleep(60);
  if (ReadAllTextUtf8(ready) != std::to_string(GetCurrentProcessId())) {
    return 19;
  }
  std::uint64_t size{}, time{};
  Require(skydiag::TryQueryFileSizeAndWriteTimeUtc100nsForIo(dump, &size, &time), "Read the stand-in dump identity");
  const nlohmann::json identity{
    { "schema", "skydiag.dump_identity.v1" }, { "sha256", std::string(64, 'a') },
    { "size_bytes", size }, { "last_write_time_utc_100ns", time }
  };
  WriteAllTextUtf8(dir / (stem + L"_SkyrimDiagReport.txt"), "report");
  WriteAllTextUtf8(dir / (stem + L"_SkyrimDiagSummary.json"), nlohmann::json{
    { "dump_identity", identity },
    { "artifact_hashes", { { "report_sha256", "845e91831319e89c4d656bdb80c278ac09a7230d61e5dfd2e1b1fbb436ac8917" } } }
  }.dump());
  return 0;
}

// Run from a temporary folder so the test does not start a CLI next to the
// real build, or depend on a viewer runtime installed on the test machine.
void RunIsolatedLaunchScenarios(const std::filesystem::path& dir)
{
  using namespace skydiag::helper::internal;
  const auto log = dir / L"SkyrimDiagHelper.log";
  const auto dump = dir / L"tool_test_missing.dmp";
  auto cfg = MakeTestConfig();
  cfg.dumpToolExe = (dir / L"missing.exe").wstring();
  StartDumpToolHeadlessIfConfigured(cfg, dump.wstring(), dir);
  Require(!FileExists(log), "Disabling automatic analysis is not a launch failure");
  cfg.autoAnalyzeDump = true;
  StartDumpToolHeadlessIfConfigured(cfg, dump.wstring(), dir, L"manual");
  AssertContains(ReadAllTextUtf8(log), "exe=missing.exe, win32_error=2", "Missing executable is logged");
  cfg.dumpToolExe = dir.wstring();
  StartDumpToolHeadlessIfConfigured(cfg, dump.wstring(), dir, L"hang");
  AssertContains(ReadAllTextUtf8(log), "win32_error=5", "Access denied is logged separately");
  Require(ReadAllTextUtf8(log).find(WideToUtf8(dir.wstring())) == std::string::npos,
    "Analysis launch errors do not expose personal paths");

  TestRecapturePolicyAndPublication(dir);
  std::filesystem::copy_file(CurrentExecutablePath(), dir / L"SkyrimDiagDumpToolCli.exe");
  cfg.dumpToolExe = CurrentExecutablePath().wstring();
  const auto test = [&](const std::wstring& label, bool viewer) {
    const auto path = dir / (L"tool_test_" + label + L".dmp");
    WriteAllTextUtf8(path, "test");
    StartDumpToolHeadlessIfConfigured(cfg, path.wstring(), dir, label);
    if (viewer) {
      StartDumpToolHeadlessIfConfigured(cfg, path.wstring(), dir, label);
      Require(StartDumpToolViewer(cfg, path.wstring(), dir, label) == DumpToolViewerLaunchResult::kLaunched,
        "Create the stand-in viewer");
    }
    const auto until = GetTickCount64() + 10000u;
    const auto name = WideToUtf8(path.filename().wstring());
    for (;;) {
      PollDumpToolProcesses();
      const auto text = ReadAllTextUtf8(log);
      const bool exited = !viewer || text.find("DumpTool viewer exited (stage=exit, dump=" + name) != std::string::npos;
      const bool verified = text.find("DumpTool headless report verified (stage=verify_outputs, dump=" + name) !=
        std::string::npos;
      const bool failed = text.find("DumpTool headless failed (stage=exit, dump=" + name) != std::string::npos ||
        text.find("DumpTool headless failed (stage=verify_outputs, dump=" + name) != std::string::npos;
      if (exited && (verified || failed)) {
        Require(verified == viewer, "Only the complete matching report pair is accepted");
        Require(CountOccurrences(text, "DumpTool headless started (stage=running, dump=" + name) == 1u,
          "Exactly one CLI per report");
        if (viewer) {
          Require(HasPublishedDumpAnalysis(path.wstring(), dir), "Report survived viewer startup or exit");
          const auto report = dir / (path.stem().wstring() + L"_SkyrimDiagReport.txt");
          WriteAllTextUtf8(report, "alter!");
          Require(!HasPublishedDumpAnalysis(path.wstring(), dir), "Reject a replaced same-size report");
          WriteAllTextUtf8(report, "report");
          Require(HasPublishedDumpAnalysis(path.wstring(), dir), "Recheck the exact report bytes");
          WriteAllTextUtf8(path, "different dump");
          Require(!HasPublishedDumpAnalysis(path.wstring(), dir), "Stale summary must not validate another dump");
        }
        break;
      }
      Require(GetTickCount64() < until, "The stand-in process did not exit");
      Sleep(10);
    }
  };
  test(L"cli_exit", false);
  test(L"no_report", false);
  test(L"immediate", true);
  test(L"late", true);
  test(L"normal", true);
  const auto text = ReadAllTextUtf8(log);
  AssertContains(text, "reason=cli_exit, retry=0, exit_code=17", "CLI startup failure retains its exit code");
  AssertContains(text, "reason=late, retry=0, exit_code=11", "An exit beyond 500 ms is still observed");
  AssertContains(text, "Stand-in viewer crashed (dump=tool_test_immediate.dmp, exit_code=11, run=" +
    std::to_string(GetCurrentProcessId()) + "-", "The viewer's launcher can add its result to this run's log");
  Require(text.find("Another run") == std::string::npos, "A tool of another run never writes to this log");
  const auto requested = text.find("DumpTool viewer requested (stage=launch, dump=tool_test_immediate.dmp");
  Require(requested != std::string::npos && text.find(", run=", requested) < text.find('\n', requested) &&
      requested < text.find("DumpTool viewer launch succeeded (reason=immediate"),
    "The run token is in the log before the launcher starts");
  AssertContains(text, "reason=normal, retry=0, exit_code=0", "Normal viewer exit is distinguishable");
  PollDumpToolProcesses(true);
}

void TestIsolatedAnalysisLaunches()
{
  const auto dir = MakeTempDir(L"skydiag_tool_verification");
  const auto exe = dir / L"standin.exe";
  std::filesystem::copy_file(CurrentExecutablePath(), exe);
  auto command = QuoteArg(exe.wstring()) + L" --launch-scenarios " + QuoteArg(dir.wstring());
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  Require(CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
    nullptr, dir.c_str(), &startup, &process) != FALSE, "Launch the isolated test process");
  CloseHandle(process.hThread);
  skydiag::UniqueHandle handle(process.hProcess);
  Require(WaitForSingleObject(handle.get(), 60000) == WAIT_OBJECT_0, "The isolated launch tests terminated");
  DWORD code{};
  Require(GetExitCodeProcess(handle.get(), &code) && code == 0, "Isolated analysis launch regressions");
  std::filesystem::remove_all(dir);
}

std::atomic<int> g_werExitLookupStubCalls{ 0 };

std::optional<std::wstring> StubWerExitLookupForRuntimeTests(HANDLE, std::uint32_t, std::uint32_t)
{
  g_werExitLookupStubCalls.fetch_add(1, std::memory_order_relaxed);
  return std::nullopt;
}

}  // namespace

int wmain(int argc, wchar_t** argv)
{
  try {
    if (const auto result = TryRunParkedGame(argc, argv)) {
      return *result;
    }
    if (argc == 3 && std::wstring_view(argv[1]) == L"--launch-scenarios") {
      RunIsolatedLaunchScenarios(argv[2]);
      return 0;
    }
    skydiag::helper::internal::SetWerExitEventLineLookupOverrideForTests(&StubWerExitLookupForRuntimeTests);
    if (argc == 2 && std::wstring_view(argv[1]) == L"--second-fault") {
      SKYDIAG_RUN_TEST(TestSecondFaultDumpsWhileHelperHeapIsBusy);
      SKYDIAG_RUN_TEST(TestSecondFaultDuringPostDumpFiltering);
      SKYDIAG_RUN_TEST(TestSecondFaultPostedBeforeADumpWaitsForIt);
      SKYDIAG_RUN_TEST(TestSecondFaultRecordOnly);
      SKYDIAG_RUN_TEST(TestRecoveryCheckInterruptedByUnhandledFault);
      SKYDIAG_RUN_TEST(TestFirstOccurrenceRecoveryAndFallbacks);
      SKYDIAG_RUN_TEST(TestRepeatedNoncontinuableChecksRecoveryBeforeDump);
      SKYDIAG_RUN_TEST(TestSecondFaultAtRecoveryRelease);
      SKYDIAG_RUN_TEST(TestRecoveryCheckProcessExit);
      SKYDIAG_RUN_TEST(TestSecondFaultZeroExitKeepsOnlySupplementalDump);
      SKYDIAG_RUN_TEST(TestInterruptedDumpFailureDiscardsOnlyMatchingProbe);
      SKYDIAG_RUN_TEST(TestStalledFirstOccurrence);
      SKYDIAG_RUN_TEST(TestSecondFaultDumpFailure);
      SKYDIAG_RUN_TEST(TestSecondFaultGameExitsDuringFiltering);
      SKYDIAG_RUN_TEST(TestSecondFaultDuringViewerWait);
      SKYDIAG_RUN_TEST(TestSecondFaultDuringAnalysisAndExit);
      SKYDIAG_RUN_TEST(TestSecondFaultDrainWaitsForPendingA);
      SKYDIAG_RUN_TEST(TestSecondFaultHelperStopping);
      SKYDIAG_RUN_TEST(TestSecondFaultSlotIsFreeWhenAIsReleased);
      SKYDIAG_RUN_TEST(TestSecondFaultSlotSettledByThePluginIsEmptied);
      SKYDIAG_RUN_TEST(TestSecondFaultSurvivesReleaseAndPromotion);
      SKYDIAG_RUN_TEST(TestSecondFaultShutdownDeadlineAndHeartbeatRestart);
      SKYDIAG_RUN_TEST(TestSecondFaultNeverOverwritesDumpFiles);
      SKYDIAG_RUN_TEST(TestSecondFaultFilesAreNeverReplaced);
      SKYDIAG_RUN_TEST(TestSecondFaultMappingMismatch);
      return 0;
    }
    if (argc == 2 && std::wstring_view(argv[1]) == L"--freeze-in-handler") {
      SKYDIAG_RUN_TEST(TestFreezeInsideTheHandler);
      SKYDIAG_RUN_TEST(TestGameClosedAfterItStoppedInTheHandler);
      SKYDIAG_RUN_TEST(TestExitCodeZeroAfterAStopInTheHandler);
      SKYDIAG_RUN_TEST(TestStopInTheHandlerBesideASecondFault);
      SKYDIAG_RUN_TEST(TestRecaptureKeepsWhatWasSeenOfTheException);
      return 0;
    }
    // The stand-in for the dump viewer (HelperConfig::dumpToolExe), started as
    // "<dump> --out-dir <dir> ...": it ends at once, so nothing is left running.
    if (argc >= 3 && std::wstring_view(argv[2]) == L"--out-dir") {
      return StandInTool(argc, argv);
    }
    if (argc >= 2 && std::wstring_view(argv[1]) == L"-stop") {
      if (argc >= 3) {
        const std::filesystem::path etlPath(argv[2]);
        const auto filename = etlPath.filename().wstring();
        if (filename == L"exit0-no-file.etl") {
          return 0;
        }
        if (filename == L"exit0-empty.etl") {
          WriteAllTextUtf8(etlPath, "");
          return 0;
        }
        if (filename == L"exit0-valid.etl") {
          WriteAllTextUtf8(etlPath, "synthetic etl payload");
          return 0;
        }
        if (filename == L"exit0-stale.etl") {
          return 0;
        }
      }
      return 7;
    }
    if (argc >= 2 && std::wstring_view(argv[1]) == L"-cancel") {
      return 0;
    }
    if (argc == 3 && std::wstring_view(argv[1]) == L"--delayed-artifact-writer") {
      Sleep(500);
      WriteAllTextUtf8(std::filesystem::path(argv[2]), "late summary");
      return 0;
    }

    TestCleanExitEvidenceWriteFailureDoesNotClaimSuccess();
    TestAtomicTextWriteFailurePreservesExistingFile();
    TestCorruptCrashBucketStatsAreQuarantinedBeforeRecovery();
    TestWrongTypesInCrashBucketStatsAndSummaryAreDefaults();
    TestCrashBucketStatsKeepTheMostRecentBuckets();
    TestIncidentManifestUpdatePropagatesAtomicReplaceFailure();
    SKYDIAG_RUN_TEST(TestCrashSidecarFailuresKeepTheDump);
    TestCleanupCrashArtifactsAfterZeroExit_RemovesHandledAccessViolationArtifacts();
    TestCleanupCrashArtifactsAfterZeroExit_RemovesItsRecapture();
    TestCleanupCrashArtifactsAfterZeroExit_StopsDelayedAnalyzerWriter();
    TestLaunchDeferredViewersAfterExit_SuppressesOnNormalExit();
    TestHandleProcessExitTick_TreatsStrongSharedMemoryExceptionAsHandledOnZeroExit();
    TestHandleProcessExitTick_DrainsLateZeroExitFaultMetadataWithoutDumpAttempt();
    TestHandleProcessExitTick_PreservesPendingEvidenceAfterFinalizationFailure();
    TestHandleProcessExitTick_DoesNotReReportAReleasedThreadDumpFault();
    TestHandleProcessExitTick_ReportsAnEarlyReleasedFaultEndedByCrashLogger();
    TestHandleProcessExitTick_DoesNotReportAnEarlyReleasedFaultWithoutACrashLog();
    TestHandleCrashEventTick_ThreadDumpWindowSupersededByNewerCrashSkipsDump();
    TestHandleProcessExitTick_ThreadDumpWindowReleaseNeedsACrashLog();
    TestHandleProcessExitTick_ZeroExitDoesNotReportAReleasedStrongFault();
    TestHandleProcessExitTick_ReportsAFaultNewerThanTheReleasedOne();
    TestInitializeLoopState_SkipsAGenerationAnEarlierHelperAcknowledged();
    TestHandleProcessExitTick_ReportsAReleasedCrashFollowedByAnAbnormalExit();
    TestHandleProcessExitTick_AbnormalExitHintOnlyForAResponsiveGame();
    TestHandleProcessExitTick_KeepsTheDumpFailureHint();
    TestHandleProcessExitTick_AnOldDumpFailureIsNotThisExitsCrash();
    TestHeldDumpIsReportedWhenTheNewerCrashHasNoDump();
    TestThreadDumpFaultOfAnExitedGame_IsRecordedAsADumpFailure();
    TestFindForcedCloseInSnapshot();
    TestIsCrashOnCrashLoggerThreadInSnapshot();
    TestForcedCloseCrash_SkipsTheViewer();
    TestPreservedFilteredDump_DoesNotKeepCaptureLatch();
    TestCleanExitDumpIsKeptWhenThePendingRecordFails();
    TestCleanExitDumpDeletionFailureIsRecordedAsPreserved();
    TestEtwStopFailureRetriesThenConfirmsCancellation();
    TestEtwCleanupThatCannotSucceedStopsRetrying();
    TestEtwStopExitZeroRequiresNonEmptyArtifact();
    TestLateRecoveryNeedsAMinuteOfAdvancingHeartbeat();
    TestHandleLateRecoveryTick_ReleasesACrashTheGameOutlived();
    TestHandleLateRecoveryTick_KeepsACrashThePluginReportedUnhandled();
    TestHandleLateRecoveryTick_ReleasesAWithheldCrashAtTheCap();
    TestUnhandledSignalAttach_SaysWhyAndRetries();
    TestUnhandledHoldAttachRetriesAndObservesInstallation();
    TestHandleLateRecoveryTick_KeepsACrashWithoutHeartbeat();
    TestOutputDirResolvesAgainstTheHelperFolder();
    TestShutdownLeavesTheAnalyzerRunningWithOrWithoutAViewer();
    SKYDIAG_RUN_TEST(TestIsolatedAnalysisLaunches);
    TestAnalysisTimeoutLeavesTheReportToFinish();
    TestInitializeLoopState_RearmsAFrozenCrashNoHelperHandles();
    TestRearmFrozenCrash_SignalsAGenerationAgainOnlyOnce();
    SKYDIAG_RUN_TEST(TestHandleProcessExitTick_ReportsAbandonedRearmOnlyOnAbnormalExit);
    TestHandleProcessExitTick_SettlesTheHeldDumpOfAReleasedCrash();
    TestExpireReleasedCrashDumpIfOutlived();
    TestLaunchDeferredViewersAfterExit_SkipsTheHangViewerForASlowShutdown();
    TestPendingHangEtwStopRunsOneWprCallPerTick();
    TestRepeatedHandledFault_FirstTwoWriteDumpsThenThirdSkipsDumpAndReportsAbnormalExit();
    TestRepeatedHandledFault_WritesDumpWhenGameDoesNotRecover();
    TestRepeatedHandledFault_ExitedGameRecordsMetadataOnly();
    TestUnhandledSignal_RepeatedFaultIsDumpedAtOnce();
    TestSignalLeftSetFault_IsJudgedByTheHeartbeat();
    TestCrashEventTick_ClearsADumpSettledLeftFromAnEarlierIncident();
    TestUnhandledSignal_FirstFaultIsKeptWithoutWaitingForTheHeartbeat();
    TestUnhandledSignal_ReleaseClearsTheIncidentsSignals();
    TestClassifyExitCodeVerdict_LooksAtThePluginsSignalFirst();
    TestHandleProcessExitTick_KeepsACrashReportedUnhandledAtZeroExit();
    TestUnhandledSignal_ZeroExitInTheViewerWaitKeepsTheCrash();
    TestHandleProcessExitTick_ReportsAReleasedCrashThePluginThenReportedUnhandled();
    return 0;
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "%s\n", ex.what());
    return 1;
  }
}
