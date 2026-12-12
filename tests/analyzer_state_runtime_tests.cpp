#include <Windows.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "Analyzer.h"
#include "CleanExitEvidence.h"
#include "DumpIdentity.h"
#include "MinidumpUtil.h"
#include "OutputWriter.h"
#include "OutputWriterInternals.h"
#include "SkyrimDiagLongPath.h"

namespace {

using skydiag::dump_tool::AnalysisResult;
using skydiag::dump_tool::ComputeDumpIdentity;
using skydiag::dump_tool::DumpIdentity;
using skydiag::dump_tool::TryConsumeCleanExitEvidence;
using skydiag::dump_tool::WriteOutputs;
using skydiag::dump_tool::internal::output_writer::DumpIdentityJson;
using skydiag::dump_tool::internal::output_writer::IdentityArtifactDirectory;
using skydiag::dump_tool::internal::output_writer::OutputFamilyLockPath;
using skydiag::dump_tool::internal::output_writer::WriteTextUtf8;
using skydiag::dump_tool::internal::output_writer::WriteTriageState;
using skydiag::dump_tool::minidump::MappedFile;

std::filesystem::path MakeTempDir(std::wstring_view suffix)
{
  const auto root = std::filesystem::temp_directory_path() /
    (L"skydiag_analyzer_state_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
     std::wstring(suffix));
  std::error_code ec;
  // A run that stopped in TestLongOutputDirPublishes leaves files past MAX_PATH.
  skydiag::RemoveAllForIo(skydiag::ExtendedLengthPath(root), ec);
  std::filesystem::create_directories(root, ec);
  assert(!ec);
  return root;
}

std::string ReadAllText(const std::filesystem::path& path)
{
  std::ifstream in(path, std::ios::binary);
  assert(in);
  std::ostringstream out;
  out << in.rdbuf();
  return out.str();
}

void WriteBytes(const std::filesystem::path& path, const std::vector<std::uint8_t>& bytes)
{
  std::error_code ec;
  skydiag::CreateDirectoriesForIo(path.parent_path(), ec);
  assert(!ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  assert(out);
  out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  out.close();
  assert(out);
}

void SetLastWriteTimeUtc100ns(
  const std::filesystem::path& path,
  std::uint64_t value)
{
  const HANDLE file = CreateFileW(
    path.c_str(),
    FILE_WRITE_ATTRIBUTES,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL,
    nullptr);
  assert(file != INVALID_HANDLE_VALUE);
  ULARGE_INTEGER ticks{};
  ticks.QuadPart = value;
  FILETIME modified{};
  modified.dwHighDateTime = ticks.HighPart;
  modified.dwLowDateTime = ticks.LowPart;
  assert(SetFileTime(file, nullptr, nullptr, &modified));
  CloseHandle(file);
}

DumpIdentity ComputeIdentity(
  const std::filesystem::path& path,
  const std::vector<std::uint8_t>& bytes)
{
  MappedFile mapped{};
  std::wstring err;
  assert(mapped.Open(path.wstring(), &err));
  assert(err.empty());
  assert(mapped.size == bytes.size());

  DumpIdentity identity{};
  assert(ComputeDumpIdentity(mapped.file.get(), mapped.view, mapped.size, &identity, &err));
  assert(err.empty());
  assert(identity.IsValid());
  return identity;
}

AnalysisResult MakeIdentityBoundResult(
  const std::filesystem::path& dumpPath,
  const std::filesystem::path& outDir,
  const DumpIdentity& identity,
  std::wstring label)
{
  AnalysisResult result{};
  result.dump_path = dumpPath.wstring();
  result.out_dir = outDir.wstring();
  result.dump_identity = identity;
  result.path_redaction_applied = true;
  result.summary_sentence = std::move(label);
  result.crash_bucket_key = L"SNAPSHOT";
  result.is_snapshot_like = true;
  return result;
}

nlohmann::json MakeCleanExitEvidence(
  const std::filesystem::path& dumpPath,
  const AnalysisResult& result,
  std::string state = "preserved",
  bool dumpPreserved = true)
{
  return {
    { "schema", "skydiag.clean_exit_evidence.v1" },
    { "dump_state", std::move(state) },
    { "dump_preserved", dumpPreserved },
    { "dump_filename", dumpPath.filename().string() },
    { "dump_size_bytes", result.dump_identity.size_bytes },
    { "dump_last_write_time_utc_100ns", result.dump_identity.last_write_time_utc_100ns },
    { "exception_code", result.exc_code },
    { "exception_addr", result.exc_addr },
    { "faulting_tid", result.exc_tid },
    { "state_flags", result.state_flags },
    { "crash_seq", result.blackbox_crash_seq },
  };
}

AnalysisResult MakeCleanExitResult(const DumpIdentity& identity)
{
  AnalysisResult result{};
  result.dump_identity = identity;
  result.exc_code = 0xC0000005u;
  result.exc_addr = 0x12345678u;
  result.exc_tid = 4242u;
  result.has_blackbox = true;
  result.state_flags = 0x00000001u;
  result.blackbox_crash_seq = 2u;
  result.blackbox_exception_code = result.exc_code;
  result.blackbox_exception_addr = result.exc_addr;
  result.blackbox_faulting_tid = result.exc_tid;
  return result;
}

void WriteEvidence(
  const std::filesystem::path& directory,
  std::wstring_view filename,
  const nlohmann::json& evidence)
{
  std::wstring err;
  assert(WriteTextUtf8(directory / filename, evidence.dump(2) + "\n", &err));
  assert(err.empty());
}

void TestAtomicWriterSurvivesLegacyStaleTempCollision()
{
  const auto root = MakeTempDir(L"atomic_stale_temp");
  const auto destination = root / L"state.json";
  auto staleTemp = destination;
  staleTemp += L".tmp." + std::to_wstring(GetCurrentProcessId()) + L".0";
  WriteBytes(staleTemp, { 's', 't', 'a', 'l', 'e' });

  std::wstring err;
  assert(WriteTextUtf8(destination, "fresh\n", &err));
  assert(err.empty());
  assert(ReadAllText(destination) == "fresh\n");
  assert(ReadAllText(staleTemp) == "stale");

  std::error_code ec;
  std::filesystem::remove_all(root, ec);
}

void TestDumpIdentityHashAndStorageKey()
{
  const auto root = MakeTempDir(L"identity");
  const auto dump = root / L"known.dmp";
  const std::vector<std::uint8_t> bytes{ 'a', 'b', 'c' };
  WriteBytes(dump, bytes);
  const auto identity = ComputeIdentity(dump, bytes);
  assert(identity.sha256 == "ba7816bf8f01cfea414140de5dae2223"
                            "b00361a396177a9cb410ff61f20015ad");
  assert(identity.StorageMetadataKey().size() == 33u);
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
}

void TestDumpIdentityStaysBoundToMappedHandleAcrossPathReplacement()
{
  const auto root = MakeTempDir(L"identity_path_replacement");
  const auto dump = root / L"race.dmp";
  const auto retained = root / L"mapped-original.dmp";
  const auto replacement = root / L"replacement.dmp";
  const std::vector<std::uint8_t> originalBytes{ 'a', 'b', 'c' };
  const std::vector<std::uint8_t> replacementBytes{ 'x', 'y', 'z' };
  WriteBytes(dump, originalBytes);
  WriteBytes(replacement, replacementBytes);
  constexpr std::uint64_t kOriginalSize = 3u;
  constexpr std::uint64_t kOriginalLastWriteTime = 132537600000000000ull;
  SetLastWriteTimeUtc100ns(dump, kOriginalLastWriteTime);
  SetLastWriteTimeUtc100ns(replacement, 133801632000000000ull);

  MappedFile mapped{};
  std::wstring err;
  assert(mapped.Open(dump.wstring(), &err));
  assert(err.empty());

  DumpIdentity originalIdentity{};
  assert(ComputeDumpIdentity(mapped.file.get(), mapped.view, mapped.size, &originalIdentity, &err));
  assert(err.empty());
  assert(originalIdentity.size_bytes == kOriginalSize);
  assert(originalIdentity.last_write_time_utc_100ns == kOriginalLastWriteTime);

  assert(MoveFileExW(
    dump.c_str(),
    retained.c_str(),
    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH));
  assert(MoveFileExW(
    replacement.c_str(),
    dump.c_str(),
    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH));

  DumpIdentity mappedIdentity{};
  assert(ComputeDumpIdentity(
    mapped.file.get(),
    mapped.view,
    mapped.size,
    &mappedIdentity,
    &err));
  assert(err.empty());
  assert(mappedIdentity.sha256 == "ba7816bf8f01cfea414140de5dae2223"
                                  "b00361a396177a9cb410ff61f20015ad");
  assert(mappedIdentity.size_bytes == kOriginalSize);
  assert(mappedIdentity.last_write_time_utc_100ns == kOriginalLastWriteTime);

  const auto replacementIdentity = ComputeIdentity(dump, replacementBytes);
  assert(replacementIdentity.sha256 == "3608bca1e44ea6c4d268eb6db0226026"
                                       "9892c0b42b86bbf1e77a6fa16c3c9282");
  assert(replacementIdentity.sha256 != mappedIdentity.sha256);
  assert(replacementIdentity.last_write_time_utc_100ns !=
         mappedIdentity.last_write_time_utc_100ns);

  mapped.Close();
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
}

void TestCleanExitEvidenceFailsClosedAndRequiresExactMatch()
{
  const auto root = MakeTempDir(L"clean_exit");
  const auto dump = root / L"SameStem.dmp";
  const std::vector<std::uint8_t> bytes(4096u, 0x41u);
  WriteBytes(dump, bytes);
  const auto identity = ComputeIdentity(dump, bytes);

  {
    auto result = MakeCleanExitResult(identity);
    WriteEvidence(
      root,
      L"SkyrimDiag_CleanExitEvidence_valid.json",
      MakeCleanExitEvidence(dump, result));
    assert(TryConsumeCleanExitEvidence(dump.wstring(), result));
    assert(result.is_filtered_clean_exit);
    assert(result.clean_exit_dump_state == "preserved");
  }

  std::error_code lateEc;
  std::filesystem::remove(root / L"SkyrimDiag_CleanExitEvidence_valid.json", lateEc);
  {
    // The helper released a crash the game outlived (late recovery); the
    // context tells the report the process did not exit.
    auto result = MakeCleanExitResult(identity);
    auto late = MakeCleanExitEvidence(dump, result);
    late["filter_context"] = "late_recovery";
    WriteEvidence(root, L"SkyrimDiag_CleanExitEvidence_valid.json", late);
    assert(TryConsumeCleanExitEvidence(dump.wstring(), result));
    assert(result.clean_exit_filter_context == "late_recovery");
    assert(!result.clean_exit_unhandled_signal_left_set);

    // ADR-0032: released with the plugin's "not handled" report still set.
    auto leftSet = MakeCleanExitResult(identity);
    late["unhandled_signal_left_set"] = true;
    WriteEvidence(root, L"SkyrimDiag_CleanExitEvidence_valid.json", late);
    assert(TryConsumeCleanExitEvidence(dump.wstring(), leftSet));
    assert(leftSet.clean_exit_unhandled_signal_left_set);
  }

  std::error_code ec;
  std::filesystem::remove(root / L"SkyrimDiag_CleanExitEvidence_valid.json", ec);
  {
    auto result = MakeCleanExitResult(identity);
    auto mismatch = MakeCleanExitEvidence(dump, result);
    mismatch["exception_addr"] = result.exc_addr + 1u;
    WriteEvidence(root, L"SkyrimDiag_CleanExitEvidence_mismatch.json", mismatch);
    assert(!TryConsumeCleanExitEvidence(dump.wstring(), result));
  }

  std::filesystem::remove(root / L"SkyrimDiag_CleanExitEvidence_mismatch.json", ec);
  {
    auto result = MakeCleanExitResult(identity);
    WriteEvidence(
      root,
      L"SkyrimDiag_CleanExitEvidence_pending.json",
      MakeCleanExitEvidence(dump, result, "pending_delete", true));
    assert(!TryConsumeCleanExitEvidence(dump.wstring(), result));
  }

  std::filesystem::remove(root / L"SkyrimDiag_CleanExitEvidence_pending.json", ec);
  {
    auto result = MakeCleanExitResult(identity);
    WriteEvidence(
      root,
      L"SkyrimDiag_CleanExitEvidence_delete_failed.json",
      MakeCleanExitEvidence(dump, result, "delete_failed", true));
    assert(TryConsumeCleanExitEvidence(dump.wstring(), result));
    assert(result.clean_exit_dump_state == "delete_failed");
  }

  std::filesystem::remove(root / L"SkyrimDiag_CleanExitEvidence_delete_failed.json", ec);
  {
    auto result = MakeCleanExitResult(identity);
    WriteEvidence(
      root,
      L"SkyrimDiag_CleanExitEvidence_one.json",
      MakeCleanExitEvidence(dump, result));
    WriteEvidence(
      root,
      L"SkyrimDiag_CleanExitEvidence_two.json",
      MakeCleanExitEvidence(dump, result));
    assert(!TryConsumeCleanExitEvidence(dump.wstring(), result));
  }

  std::filesystem::remove(root / L"SkyrimDiag_CleanExitEvidence_one.json", ec);
  std::filesystem::remove(root / L"SkyrimDiag_CleanExitEvidence_two.json", ec);
  {
    auto result = MakeCleanExitResult(identity);
    auto invalidSchemaType = MakeCleanExitEvidence(dump, result);
    invalidSchemaType["schema"] = 1;
    WriteEvidence(
      root,
      L"SkyrimDiag_CleanExitEvidence_invalid_schema_type.json",
      invalidSchemaType);
    assert(!TryConsumeCleanExitEvidence(dump.wstring(), result));
    assert(!result.is_filtered_clean_exit);
  }

  std::filesystem::remove(root / L"SkyrimDiag_CleanExitEvidence_invalid_schema_type.json", ec);
  {
    auto result = MakeCleanExitResult(identity);
    auto invalidStateType = MakeCleanExitEvidence(dump, result);
    invalidStateType["dump_state"] = nlohmann::json::array({ "preserved" });
    WriteEvidence(
      root,
      L"SkyrimDiag_CleanExitEvidence_invalid_state_type.json",
      invalidStateType);
    assert(!TryConsumeCleanExitEvidence(dump.wstring(), result));
    assert(!result.is_filtered_clean_exit);
  }

  std::filesystem::remove_all(root, ec);
}

void TestSameStemArtifactFamiliesAndTriageAreIsolated()
{
  const auto root = MakeTempDir(L"same_stem");
  const auto outDir = root / L"out";
  const auto dumpA = root / L"a" / L"SameStem.dmp";
  const auto dumpB = root / L"b" / L"SameStem.dmp";
  const std::vector<std::uint8_t> bytesA(4096u, 0x41u);
  const std::vector<std::uint8_t> bytesB(4096u, 0x42u);
  WriteBytes(dumpA, bytesA);
  WriteBytes(dumpB, bytesB);
  const auto identityA = ComputeIdentity(dumpA, bytesA);
  const auto identityB = ComputeIdentity(dumpB, bytesB);
  assert(identityA.sha256 != identityB.sha256);

  auto resultA = MakeIdentityBoundResult(dumpA, outDir, identityA, L"summary-a");
  auto resultB = MakeIdentityBoundResult(dumpB, outDir, identityB, L"summary-b");
  std::wstring err;
  assert(WriteOutputs(resultA, &err));
  assert(err.empty());

  const nlohmann::json triageA = {
    { "review_status", "confirmed" },
    { "reviewed", true },
    { "verdict", "a-verdict" },
    { "ground_truth_mod", "A.esp" },
  };
  assert(WriteTriageState(outDir, identityA, triageA, &err));
  assert(WriteOutputs(resultA, &err));
  assert(WriteOutputs(resultB, &err));

  const auto familyA = IdentityArtifactDirectory(outDir, identityA);
  const auto familyB = IdentityArtifactDirectory(outDir, identityB);
  assert(familyA != familyB);
  const auto summaryA = nlohmann::json::parse(ReadAllText(familyA / L"Summary.json"));
  const auto summaryB = nlohmann::json::parse(ReadAllText(familyB / L"Summary.json"));
  assert(summaryA["summary_sentence"] == "summary-a");
  assert(summaryB["summary_sentence"] == "summary-b");
  assert(summaryA["triage"]["ground_truth_mod"] == "A.esp");
  assert(summaryB["triage"]["ground_truth_mod"] == "");
  assert(summaryA["dump_identity"] == DumpIdentityJson(identityA));
  assert(summaryB["dump_identity"] == DumpIdentityJson(identityB));
  assert(ReadAllText(familyA / L"Report.txt").find("summary-a") != std::string::npos);
  assert(ReadAllText(familyB / L"Report.txt").find("summary-b") != std::string::npos);

  const auto compatibilitySummary =
    nlohmann::json::parse(ReadAllText(outDir / L"SameStem_SkyrimDiagSummary.json"));
  assert(compatibilitySummary["dump_identity"] == DumpIdentityJson(identityB));

  // The mirror now belongs to B. Touching A must retain A's review from
  // its own verified state and still create a distinct output generation.
  auto touched = identityA;
  touched.last_write_time_utc_100ns += 10000000u;
  assert(IdentityArtifactDirectory(outDir, touched) != familyA);
  nlohmann::json restored;
  const auto mirror = outDir / L"SameStem_SkyrimDiagSummary.json";
  skydiag::dump_tool::internal::output_writer::LoadExistingSummaryTriage(mirror, outDir, touched, &restored);
  assert(restored["ground_truth_mod"] == "A.esp");
  auto another = touched;
  another.last_write_time_utc_100ns += 10000000u;
  auto decision = triageA;
  decision["ground_truth_mod"] = "Other.esp";
  assert(WriteTriageState(outDir, another, decision, &err));
  skydiag::dump_tool::internal::output_writer::LoadExistingSummaryTriage(mirror, outDir, touched, &restored);
  assert(restored["ground_truth_mod"] == "");
  skydiag::dump_tool::internal::output_writer::LoadExistingSummaryTriage(mirror, outDir, identityA, &restored);
  assert(restored["ground_truth_mod"] == "A.esp");

  std::error_code ec;
  std::filesystem::remove_all(root, ec);
}

void TestOutputFamilyLockSerializesConcurrentPublish()
{
  const auto root = MakeTempDir(L"output_family_lock");
  const auto outDir = root / L"out";
  const auto dump = root / L"Concurrent.dmp";
  const std::vector<std::uint8_t> bytes(4096u, 0x63u);
  WriteBytes(dump, bytes);
  const auto identity = ComputeIdentity(dump, bytes);
  auto result = MakeIdentityBoundResult(
    dump,
    outDir,
    identity,
    L"serialized-output");

  const auto lockPath = OutputFamilyLockPath(outDir, dump.stem().wstring());
  std::error_code ec;
  std::filesystem::create_directories(lockPath.parent_path(), ec);
  assert(!ec);
  const HANDLE heldLock = CreateFileW(
    lockPath.c_str(),
    GENERIC_READ | GENERIC_WRITE,
    0,
    nullptr,
    OPEN_ALWAYS,
    FILE_ATTRIBUTE_NORMAL,
    nullptr);
  assert(heldLock != INVALID_HANDLE_VALUE);

  std::atomic_bool started{ false };
  std::atomic_bool finished{ false };
  bool writeSucceeded = false;
  std::wstring writeError;
  std::thread writer([&]() {
    started.store(true, std::memory_order_release);
    writeSucceeded = WriteOutputs(result, &writeError);
    finished.store(true, std::memory_order_release);
  });
  while (!started.load(std::memory_order_acquire)) {
    Sleep(1);
  }
  Sleep(100);
  assert(!finished.load(std::memory_order_acquire));
  assert(!std::filesystem::exists(
    IdentityArtifactDirectory(outDir, identity) / L"Summary.json"));

  CloseHandle(heldLock);
  writer.join();
  assert(writeSucceeded);
  assert(writeError.empty());
  assert(finished.load(std::memory_order_acquire));
  assert(std::filesystem::exists(
    IdentityArtifactDirectory(outDir, identity) / L"Summary.json"));

  std::filesystem::remove_all(root, ec);
}

void TestOptionalArtifactCleanupIsFailSafe()
{
  const auto root = MakeTempDir(L"optional_cleanup");
  const auto outDir = root / L"out";
  const auto dump = root / L"Optional.dmp";
  const std::vector<std::uint8_t> bytes(4096u, 0x51u);
  WriteBytes(dump, bytes);
  const auto identity = ComputeIdentity(dump, bytes);
  auto result = MakeIdentityBoundResult(dump, outDir, identity, L"with-optional");
  result.has_blackbox = true;
  result.has_wct = true;
  result.wct_json_utf8 = R"({"schema":"test"})";

  std::wstring err;
  assert(WriteOutputs(result, &err));
  const auto identityFamily = IdentityArtifactDirectory(outDir, identity);
  const auto identityBlackbox = identityFamily / L"Blackbox.jsonl";
  const auto identityWct = identityFamily / L"Wct.json";
  const auto legacySummary = outDir / L"Optional_SkyrimDiagSummary.json";
  const auto legacyBlackbox = outDir / L"Optional_SkyrimDiagBlackbox.jsonl";
  const auto legacyWct = outDir / L"Optional_SkyrimDiagWct.json";
  assert(std::filesystem::is_regular_file(identityBlackbox));
  assert(std::filesystem::is_regular_file(identityWct));
  assert(std::filesystem::is_regular_file(legacyBlackbox));
  assert(std::filesystem::is_regular_file(legacyWct));

  result.has_blackbox = false;
  result.has_wct = false;
  result.wct_json_utf8.clear();
  result.summary_sentence = L"without-optional";
  assert(WriteOutputs(result, &err));
  assert(!std::filesystem::exists(identityBlackbox));
  assert(!std::filesystem::exists(identityWct));
  assert(!std::filesystem::exists(legacyBlackbox));
  assert(!std::filesystem::exists(legacyWct));
  assert(nlohmann::json::parse(ReadAllText(identityFamily / L"Summary.json"))["summary_sentence"] ==
         "without-optional");
  assert(nlohmann::json::parse(ReadAllText(legacySummary))["summary_sentence"] ==
         "without-optional");

  result.has_blackbox = true;
  result.has_wct = true;
  result.wct_json_utf8 = R"({"schema":"test-locked"})";
  result.summary_sentence = L"before-delete-failure";
  assert(WriteOutputs(result, &err));

  const HANDLE lockedBlackbox = CreateFileW(
    identityBlackbox.c_str(),
    GENERIC_READ,
    FILE_SHARE_READ | FILE_SHARE_WRITE,
    nullptr,
    OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL,
    nullptr);
  assert(lockedBlackbox != INVALID_HANDLE_VALUE);

  result.has_blackbox = false;
  result.has_wct = false;
  result.wct_json_utf8.clear();
  result.summary_sentence = L"must-not-publish";
  err.clear();
  assert(!WriteOutputs(result, &err));
  assert(!err.empty());
  assert(!std::filesystem::exists(identityFamily / L"Summary.json"));
  assert(nlohmann::json::parse(ReadAllText(legacySummary))["summary_sentence"] ==
         "before-delete-failure");
  CloseHandle(lockedBlackbox);

  std::error_code ec;
  std::filesystem::remove_all(root, ec);
}

// With redaction on, the WCT companion masks absolute paths like the summary;
// without it, it is the helper's capture byte for byte.
void TestWctCompanionFollowsPathRedaction()
{
  const auto root = MakeTempDir(L"wct_redaction");
  const auto outDir = root / L"out";
  const auto dump = root / L"Wct.dmp";
  const std::vector<std::uint8_t> bytes(4096u, 0x52u);
  WriteBytes(dump, bytes);
  const auto identity = ComputeIdentity(dump, bytes);
  auto result = MakeIdentityBoundResult(dump, outDir, identity, L"wct");
  result.has_wct = true;
  result.wct_json_utf8 =
    R"({"capture":{"kind":"manual"},"modal_dialogs":[{"title":"C:\\Users\\Someone\\Documents\\My Games\\Skyrim.ini","text":"x"}]})";
  const auto legacyWct = outDir / L"Wct_SkyrimDiagWct.json";

  std::wstring err;
  assert(WriteOutputs(result, &err));
  const auto masked = ReadAllText(legacyWct);
  assert(masked.find("Someone") == std::string::npos);
  assert(masked.find("Skyrim.ini") != std::string::npos);
  assert(ReadAllText(IdentityArtifactDirectory(outDir, identity) / L"Wct.json") == masked);

  // A capture that does not parse is left out rather than copied unmasked.
  result.wct_json_utf8 = R"({"title":"C:\\Users\\Someone\\x.ini")";
  assert(WriteOutputs(result, &err));
  assert(!std::filesystem::exists(legacyWct));

  result.path_redaction_applied = false;
  result.wct_json_utf8 =
    R"({"capture":{"kind":"manual"},"modal_dialogs":[{"title":"C:\\Users\\Someone\\x.ini"}]})";
  assert(WriteOutputs(result, &err));
  assert(ReadAllText(legacyWct) == result.wct_json_utf8);

  std::error_code ec;
  std::filesystem::remove_all(root, ec);
}

void TestExtendedLengthPathForms()
{
  using skydiag::ExtendedLengthPath;
  assert(ExtendedLengthPath(L"C:\\Logs\\Out").native() == LR"(\\?\C:\Logs\Out)");
  // Win32's own clean-up comes first: "/", "." and "..", a trailing dot.
  assert(ExtendedLengthPath(L"C:/Logs/./x/../Out.").native() == LR"(\\?\C:\Logs\Out)");
  assert(ExtendedLengthPath(LR"(\\server\share\Logs)").native() == LR"(\\?\UNC\server\share\Logs)");
  assert(ExtendedLengthPath(LR"(\\?\C:\Logs)").native() == LR"(\\?\C:\Logs)");
  assert(ExtendedLengthPath(LR"(\\.\pipe\x)").native() == LR"(\\.\pipe\x)");
  assert(ExtendedLengthPath(L"").empty());
  assert(ExtendedLengthPath(L"relative\\Out").native() ==
         L"\\\\?\\" + (std::filesystem::current_path() / L"relative" / L"Out").native());
}

// Only paths too long for the plain calls change, so the usual ones reach
// Windows (and MO2's virtual file system) exactly as before.
void TestPathForIoChangesOnlyLongPaths()
{
  using skydiag::PathForIo;
  using skydiag::PlainPath;
  assert(PathForIo(L"C:\\Logs\\Out.json").native() == L"C:\\Logs\\Out.json");
  assert(PathForIo(L"relative\\Out.json").native() == L"relative\\Out.json");
  std::wstring longDir = L"C:\\Logs";
  while (longDir.size() < 240u) {
    longDir += L"\\a_long_output_folder_segment";
  }
  const auto shortDir = longDir.substr(0, 200);
  assert(PathForIo(shortDir).native() == shortDir);
  assert(PathForIo(shortDir, 64).native() == L"\\\\?\\" + shortDir);
  assert(PathForIo(longDir).native() == L"\\\\?\\" + longDir);
  assert(PathForIo(L"\\\\?\\" + longDir).native() == L"\\\\?\\" + longDir);

  assert(PlainPath(LR"(\\?\C:\Logs)").native() == L"C:\\Logs");
  assert(PlainPath(LR"(\\?\UNC\server\share\Logs)").native() == LR"(\\server\share\Logs)");
  assert(PlainPath(L"C:\\Logs").native() == L"C:\\Logs");
  assert(PlainPath(LR"(\\.\pipe\x)").native() == LR"(\\.\pipe\x)");
}

// A dump at a drive root is analyzed into that root. PathForIo leaves a root
// plain, but --out-dir "\\?\C:\" arrives extended, and create_directories on
// that fails with access denied, so the root has to count as existing;
// checked on the temp folder's drive without writing to its root.
void TestCreateDirectoriesAtVolumeRoot()
{
  const auto root = std::filesystem::temp_directory_path().root_path();
  assert(root.native().size() == 3u);
  std::error_code ec;
  assert(skydiag::CreateDirectoriesForIo(root, ec));
  assert(!ec);
  assert(skydiag::CreateDirectoriesForIo(skydiag::ExtendedLengthPath(root), ec));
  assert(!ec);
}

// A dump whose own path passes MAX_PATH, analyzed into its folder (no
// --out-dir): the dump opens, and its outputs land beside it.
void TestLongDumpPathIsAnalyzed()
{
  const auto root = MakeTempDir(L"long_dump");
  auto dir = root;
  while (dir.native().size() < 230u) {
    dir /= L"a_long_output_folder_segment";
  }
  const auto dump = dir / L"SkyrimDiag_Manual_20261031_000000_000.dmp";
  assert(dump.native().size() >= MAX_PATH);
  const std::vector<std::uint8_t> bytes(4096u, 0x44u);
  WriteBytes(skydiag::ExtendedLengthPath(dump), bytes);
  const auto identity = ComputeIdentity(dump, bytes);
  auto result = MakeIdentityBoundResult(dump, std::filesystem::path(), identity, L"summary-long-dump");

  std::wstring err;
  assert(WriteOutputs(result, &err));
  assert(err.empty());
  const auto summary = nlohmann::json::parse(ReadAllText(
    skydiag::ExtendedLengthPath(dir / L"SkyrimDiag_Manual_20261031_000000_000_SkyrimDiagSummary.json")));
  assert(summary["summary_sentence"] == "summary-long-dump");

  std::error_code ec;
  skydiag::RemoveAllForIo(skydiag::ExtendedLengthPath(root), ec);
}

// An output folder long enough that the copies under
// .skydiag-analysis\<sha256>\<key>\ pass MAX_PATH: every write, the lock and
// the review state still work.
void TestLongOutputDirPublishes()
{
  const auto root = MakeTempDir(L"long_out");
  auto outDir = root;
  while (outDir.native().size() < 200u) {
    outDir /= L"a_long_output_folder_segment";
  }
  const auto dump = root / L"Long.dmp";
  const std::vector<std::uint8_t> bytes(4096u, 0x4Cu);
  WriteBytes(dump, bytes);
  const auto identity = ComputeIdentity(dump, bytes);
  const auto family = IdentityArtifactDirectory(outDir, identity);
  assert((family / L"Blackbox.jsonl").native().size() >= MAX_PATH);
  auto result = MakeIdentityBoundResult(dump, outDir, identity, L"summary-long");
  result.has_blackbox = true;

  std::wstring err;
  assert(WriteOutputs(result, &err));
  assert(err.empty());
  const nlohmann::json triage = {
    { "review_status", "confirmed" },
    { "reviewed", true },
    { "ground_truth_mod", "Long.esp" },
  };
  assert(WriteTriageState(outDir, identity, triage, &err));
  assert(WriteOutputs(result, &err));

  const auto ioFamily = skydiag::ExtendedLengthPath(family);
  const auto summary = nlohmann::json::parse(ReadAllText(ioFamily / L"Summary.json"));
  assert(summary["summary_sentence"] == "summary-long");
  assert(summary["triage"]["ground_truth_mod"] == "Long.esp");
  assert(skydiag::IsRegularFileForIo(family / L"Blackbox.jsonl"));
  const auto legacy = nlohmann::json::parse(
    ReadAllText(skydiag::ExtendedLengthPath(outDir / L"Long_SkyrimDiagSummary.json")));
  assert(legacy["dump_identity"] == DumpIdentityJson(identity));

  std::error_code ec;
  skydiag::RemoveAllForIo(skydiag::ExtendedLengthPath(root), ec);
}

// The helpers for paths past MAX_PATH, which take a handle where MO2 refuses
// the attribute and listing calls (SkyrimDiagLongPath.h). Run inside MO2's
// virtual file system too, where std::filesystem fails on the same paths.
void TestLongPathHelpers()
{
  const auto root = MakeTempDir(L"long_helpers");
  auto dir = root;
  while (dir.native().size() < 270u) {
    dir /= L"a_long_output_folder_segment";
  }
  const auto leaf = dir / L"0000000003b8f2c1.01dd68dd1b147105";
  std::error_code ec;
  assert(skydiag::CreateDirectoriesForIo(leaf, ec) && !ec);
  // Again, once every folder exists; then with only the last one missing.
  assert(skydiag::CreateDirectoriesForIo(leaf, ec) && !ec);
  const auto sibling = dir / L"sibling";
  assert(skydiag::CreateDirectoriesForIo(sibling, ec) && !ec);
  assert(skydiag::IsDirectoryForIo(leaf));
  assert(!skydiag::IsRegularFileForIo(leaf));

  const auto file = leaf / L"Summary.json";
  WriteBytes(skydiag::ExtendedLengthPath(file), std::vector<std::uint8_t>(7u, 0x53u));
  assert(skydiag::IsRegularFileForIo(file));
  assert(!skydiag::IsDirectoryForIo(file));
  assert(!skydiag::IsRegularFileForIo(leaf / L"Missing.json"));
  // exists, file_size and last_write_time; a missing path is no error.
  assert(skydiag::ExistsForIo(file, ec) && !ec);
  assert(skydiag::ExistsForIo(leaf, ec) && !ec);
  assert(!skydiag::ExistsForIo(leaf / L"Missing.json", ec) && !ec);
  assert(!skydiag::ExistsForIo(leaf / L"missing" / L"Missing.json", ec) && !ec);
  assert(skydiag::FileSizeForIo(file, ec) == 7u && !ec);
  skydiag::FileSizeForIo(leaf / L"Missing.json", ec);
  assert(ec);
  const auto written = skydiag::LastWriteTimeForIo(file, ec);
  assert(!ec);
  const auto age = std::filesystem::file_time_type::clock::now() - written;
  assert(age > -std::chrono::minutes(1) && age < std::chrono::minutes(10));
  // A file where a folder of the path should be.
  assert(!skydiag::CreateDirectoriesForIo(file / L"below", ec) && ec);

  const auto entries = skydiag::ListDirectoryForIo(dir, ec);
  assert(!ec);
  assert(entries.size() == 2u);
  for (const auto& entry : entries) {
    assert(entry.directory);
    assert(entry.lastWrite.has_value());
    assert(entry.path.filename() == leaf.filename() || entry.path.filename() == sibling.filename());
  }
  const auto files = skydiag::ListDirectoryForIo(leaf, ec);
  assert(!ec);
  assert(files.size() == 1u);
  assert(!files[0].directory && files[0].size == 7u && files[0].path.filename() == L"Summary.json");
  skydiag::ListDirectoryForIo(dir / L"missing", ec);
  assert(ec);

  // The folders below root, with the file, leaf and sibling in them. A tree
  // that reaches past MAX_PATH is passed in its extended form.
  const auto top = skydiag::ExtendedLengthPath(root / L"a_long_output_folder_segment");
  const auto removed = skydiag::RemoveAllForIo(top, ec);
  assert(!ec);
  assert(removed >= 4u);
  assert(!skydiag::IsDirectoryForIo(dir));
  assert(skydiag::RemoveAllForIo(top, ec) == 0u && !ec);
  skydiag::RemoveAllForIo(skydiag::ExtendedLengthPath(root), ec);
}

}  // namespace

int main()
{
  TestAtomicWriterSurvivesLegacyStaleTempCollision();
  TestDumpIdentityHashAndStorageKey();
  TestDumpIdentityStaysBoundToMappedHandleAcrossPathReplacement();
  TestCleanExitEvidenceFailsClosedAndRequiresExactMatch();
  TestSameStemArtifactFamiliesAndTriageAreIsolated();
  TestOutputFamilyLockSerializesConcurrentPublish();
  TestOptionalArtifactCleanupIsFailSafe();
  TestWctCompanionFollowsPathRedaction();
  TestExtendedLengthPathForms();
  TestPathForIoChangesOnlyLongPaths();
  TestCreateDirectoriesAtVolumeRoot();
  TestLongOutputDirPublishes();
  TestLongDumpPathIsAnalyzed();
  TestLongPathHelpers();
  return 0;
}
