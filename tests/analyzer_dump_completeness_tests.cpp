#include <Windows.h>
#include <DbgHelp.h>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "Analyzer.h"
#include "EvidenceBuilder.h"
#include "HelperRuntimeTestUtils.h"
#include "OutputWriterPipeline.h"

namespace {

using namespace skydiag::dump_tool;

constexpr DWORD kCrashTid = 4242;

struct ExceptionFixture {
  DWORD tid = kCrashTid;
  DWORD code = EXCEPTION_ACCESS_VIOLATION;
};

void Require(bool condition, const char* message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void WriteDump(
  const std::filesystem::path& path,
  const std::vector<DWORD>& tids,
  std::optional<ExceptionFixture> exceptionRecord = ExceptionFixture{})
{
  const ULONG32 streamCount = exceptionRecord ? 2u : 1u;
  const auto threadListRva = static_cast<RVA>(sizeof(MINIDUMP_HEADER) + streamCount * sizeof(MINIDUMP_DIRECTORY));
  const auto threadListSize = static_cast<ULONG32>(
    offsetof(MINIDUMP_THREAD_LIST, Threads) + tids.size() * sizeof(MINIDUMP_THREAD));
  MINIDUMP_HEADER header{};
  header.Signature = MINIDUMP_SIGNATURE;
  header.Version = MINIDUMP_VERSION;
  header.NumberOfStreams = streamCount;
  header.StreamDirectoryRva = sizeof(MINIDUMP_HEADER);
  const MINIDUMP_DIRECTORY threadList{ThreadListStream, {threadListSize, threadListRva}};
  const MINIDUMP_DIRECTORY exception{
    ExceptionStream, {sizeof(MINIDUMP_EXCEPTION_STREAM), threadListRva + threadListSize}};

  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  const auto write = [&out](const auto& item) {
    out.write(reinterpret_cast<const char*>(&item), sizeof(item));
  };
  write(header);
  write(threadList);
  if (exceptionRecord) {
    write(exception);
  }
  write(static_cast<ULONG32>(tids.size()));
  for (const auto tid : tids) {
    MINIDUMP_THREAD thread{};
    thread.ThreadId = tid;
    write(thread);
  }
  if (exceptionRecord) {
    MINIDUMP_EXCEPTION_STREAM stream{};
    stream.ThreadId = exceptionRecord->tid;
    stream.ExceptionRecord.ExceptionCode = exceptionRecord->code;
    stream.ExceptionRecord.ExceptionAddress = 0x10000;
    write(stream);
  }
  out.close();
  Require(out.good(), "Write minidump fixture");
}

void WriteManifest(const std::filesystem::path& path, std::string_view dumpName, bool exited, std::string_view kind = "crash")
{
  const nlohmann::json data = {
    {"capture_kind", kind},
    {"artifacts", {{"dump", dumpName}}},
    {"dump_diagnostics", {{"process_exited_during_dump", exited}}},
  };
  std::ofstream manifest(path, std::ios::trunc);
  manifest << data;
  manifest.close();
  Require(manifest.good(), "Write incident manifest fixture");
}

AnalysisResult CheckDump(
  const std::filesystem::path& dump,
  i18n::Language language,
  bool expectMissing,
  std::uint32_t expectedThreadCount,
  std::optional<bool> expectedExit = std::nullopt)
{
  const auto dir = dump.parent_path();
  AnalyzeOptions options{};
  options.language = language;
  options.use_crash_logger = false;
  AnalysisResult result{};
  std::wstring error;
  if (!AnalyzeDump(dump.wstring(), dir.wstring(), options, result, &error)) {
    std::wcerr << error << L'\n';
    throw std::runtime_error("AnalyzeDump");
  }
  Require(result.dump_missing_exception_thread == expectMissing, "Exception thread completeness flag");
  Require(result.dump_thread_count == expectedThreadCount, "Number of captured threads");
  Require(result.incident_process_exited_during_dump == expectedExit, "Manifest exit observation belongs to this dump");

  const bool en = language == i18n::Language::kEnglish;
  const std::wstring_view title = en
    ? L"The dump does not contain the thread that raised the exception" : L"덤프에 예외를 낸 스레드가 없음";
  Require(std::count_if(result.evidence.begin(), result.evidence.end(),
    [&](const EvidenceItem& item) { return item.title == title; }) == (expectMissing ? 1 : 0),
    "Exactly one completeness evidence item for a missing exception thread");
  if (expectMissing) {
    const auto evidence = std::ranges::find(result.evidence, title, &EvidenceItem::title);
    Require(evidence->confidence_level == i18n::ConfidenceLevel::kMedium, "Completeness evidence confidence");
    Require(evidence->details.find(L"tid " + std::to_wstring(kCrashTid)) != std::wstring::npos,
      "Evidence names the missing tid");
    std::wstring_view exitDetail = en
      ? L"The game may have exited while the dump was being written, or that thread may have ended before it."
      : L"게임이 덤프를 쓰는 도중 끝났거나, 그 스레드가 덤프 전에 끝났을 수 있습니다.";
    if (expectedExit == true) {
      exitDetail = en ? L"Helper recorded that the game had already exited when the dump write finished"
                      : L"덤프 쓰기가 끝났을 때 게임이 이미 끝나 있었다고 Helper가 기록했습니다";
    } else if (expectedExit == false) {
      exitDetail = en ? L"Helper recorded that the game was still running immediately after the dump write."
                      : L"Helper는 덤프 직후 게임이 아직 실행 중이었다고 기록했습니다.";
    }
    Require(evidence->details.find(exitDetail) != std::wstring::npos, "Evidence describes the capture-time exit");
    const std::wstring_view otherThreads = en
      ? L"There is also very little information about other threads." : L"다른 스레드 정보도 거의 없습니다.";
    Require((evidence->details.find(otherThreads) != std::wstring::npos) == (expectedThreadCount <= 1u),
      "Other-thread caveat only for at most one listed thread");
  }

  const auto summary = BuildSummaryJson(result, dir, dump.stem().wstring(), true);
  const auto& analysis = summary.at("analysis");
  const auto report = BuildReportText(result, summary, true);
  const std::string label = en ? "Dump completeness: the exception's thread is missing (" : "덤프 완전성: 예외 기록의 스레드 없음(";
  if (expectMissing) {
    Require(analysis.at("dump_missing_exception_thread") == true &&
      analysis.at("dump_thread_count") == expectedThreadCount, "Completeness summary keys");
    const auto count = std::to_string(expectedThreadCount);
    const auto expectedLine = label + (en ? count + " thread(s))" : "스레드 " + count + "개)") + "\n";
    const auto conclusion = report.find(en ? "\nSummary: " : "\n결론: ");
    Require(conclusion != std::string::npos, "Localized conclusion line");
    const auto conclusionEnd = report.find('\n', conclusion + 1);
    Require(conclusionEnd != std::string::npos && report.compare(conclusionEnd + 1, expectedLine.size(), expectedLine) == 0,
      "Localized completeness line immediately follows the conclusion");
  } else {
    Require(!analysis.contains("dump_missing_exception_thread") && !analysis.contains("dump_thread_count"),
      "Only incomplete crash dumps add the summary keys");
    Require(report.find(label) == std::string::npos, "Complete and exception-free dumps have no warning");
  }
  return result;
}

}  // namespace

int main()
{
  const auto dir = skydiag::tests::runtime::MakeTempDir(L"dump_completeness");
  try {
    using i18n::Language;
    const auto dump = dir / L"SkyrimDiag_Crash_20260101_120000_000.dmp";
    const auto manifest = dir / L"SkyrimDiag_Incident_Crash_20260101_120000_000.json";
    WriteDump(dump, {100});
    auto forced = CheckDump(dump, Language::kEnglish, true, 1);
    forced.forced_close.detected = true;
    forced.forced_close.kind = "alt_f4";
    BuildEvidenceAndSummary(forced, Language::kEnglish);
    Require(forced.evidence.size() >= 2 &&
      forced.evidence.front().title == L"Error during a forced close (not a CTD)" &&
      forced.evidence[1].title == L"The dump does not contain the thread that raised the exception",
      "Forced-close evidence precedes the completeness warning");

    WriteManifest(manifest, "SKYRIMDIAG_CRASH_20260101_120000_000.DMP", true);
    CheckDump(dump, Language::kKorean, true, 1, true);
    WriteDump(dump, {});
    CheckDump(dump, Language::kKorean, true, 0, true);
    WriteManifest(manifest, dump.filename().string(), false);
    WriteDump(dump, {100, 200});
    CheckDump(dump, Language::kEnglish, true, 2, false);
    WriteManifest(manifest, "SkyrimDiag_Crash_20260101_120000_999.dmp", true);
    CheckDump(dump, Language::kKorean, true, 2);
    std::filesystem::remove(manifest);

    WriteDump(dump, {100}, ExceptionFixture{0, EXCEPTION_ACCESS_VIOLATION});
    CheckDump(dump, Language::kEnglish, false, 0);
    WriteDump(dump, {100}, ExceptionFixture{kCrashTid, 0});
    CheckDump(dump, Language::kEnglish, false, 0);
    WriteDump(dump, {kCrashTid});
    CheckDump(dump, Language::kKorean, false, 1);
    WriteDump(dump, {100, kCrashTid, 200});
    CheckDump(dump, Language::kEnglish, false, 3);

    WriteDump(dump, {100});
    WriteManifest(manifest, dump.filename().string(), false, "crash_recapture");
    // A conflicting recapture kind cannot hide the original dump's
    // missing exception thread, even when the artifact basename matches.
    CheckDump(dump, Language::kEnglish, true, 1);
    std::filesystem::remove(manifest);
    for (const auto suffix : {L"_Richer.dmp", L"_Full.dmp"}) {
      const auto recapture = dir / (dump.stem().wstring() + suffix);
      WriteDump(recapture, {100});
      CheckDump(recapture, Language::kEnglish, false, 0);
      const auto ownManifest = dir / L"SkyrimDiag_Incident_CrashRecapture_20260101_120000_000.json";
      WriteManifest(ownManifest, recapture.filename().string(), false, "crash_recapture");
      CheckDump(recapture, Language::kEnglish, false, 0, false);
      std::filesystem::remove(ownManifest);
    }
    const auto manual = dir / L"SkyrimDiag_Manual_20260101_120001_000.dmp";
    WriteDump(manual, {100}, std::nullopt);
    CheckDump(manual, Language::kEnglish, false, 0);
    std::filesystem::remove_all(dir);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    std::wcerr << L"Test directory: " << dir.wstring() << L'\n';
    return 1;
  }
}
