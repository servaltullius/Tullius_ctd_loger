#include "OutputWriter.h"
#include "RecordedCrashLogger.h"
#include "OutputWriterPipeline.h"
#include "OutputWriterInternals.h"
#include "SkyrimDiagLongPath.h"
#include "Utf.h"

#include <Windows.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <string_view>

#include <nlohmann/json.hpp>
namespace skydiag::dump_tool {

using skydiag::dump_tool::internal::output_writer::DefaultOutDirForDump;
using skydiag::dump_tool::internal::output_writer::IdentityArtifactDirectory;
using skydiag::dump_tool::internal::output_writer::OutputFamilyLockPath;
using skydiag::dump_tool::internal::output_writer::RedactAbsolutePathStrings;
using skydiag::dump_tool::internal::output_writer::TriageHasReviewContent;
using skydiag::dump_tool::internal::output_writer::WriteTextUtf8;
using skydiag::dump_tool::internal::output_writer::WriteTriageState;

namespace {

class OutputFamilyFileLock final
{
public:
  OutputFamilyFileLock() = default;
  OutputFamilyFileLock(const OutputFamilyFileLock&) = delete;
  OutputFamilyFileLock& operator=(const OutputFamilyFileLock&) = delete;

  ~OutputFamilyFileLock()
  {
    if (handle_) {
      CloseHandle(handle_);
    }
  }

  bool Acquire(
    const std::filesystem::path& outBase,
    std::wstring_view dumpStem,
    std::wstring* err)
  {
    const auto lockPath = OutputFamilyLockPath(outBase, dumpStem);
    const auto ioLockPath = skydiag::PathForIo(lockPath);
    std::error_code directoryError;
    skydiag::CreateDirectoriesForIo(lockPath.parent_path(), directoryError);
    if (directoryError) {
      if (err) {
        *err = L"Failed to create output-family lock directory: " +
          lockPath.parent_path().wstring();
      }
      return false;
    }

    constexpr ULONGLONG kOutputFamilyLockTimeoutMs = 30000u;
    constexpr DWORD kRetryDelayMs = 25u;
    const ULONGLONG startedAt = GetTickCount64();
    DWORD openError = ERROR_SUCCESS;
    do {
      handle_ = CreateFileW(
        ioLockPath.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
      if (handle_ != INVALID_HANDLE_VALUE) {
        return true;
      }
      handle_ = nullptr;
      openError = GetLastError();
      if (openError != ERROR_SHARING_VIOLATION &&
          openError != ERROR_LOCK_VIOLATION) {
        break;
      }
      Sleep(kRetryDelayMs);
    } while (GetTickCount64() - startedAt < kOutputFamilyLockTimeoutMs);

    if (err) {
      if (openError == ERROR_SHARING_VIOLATION ||
          openError == ERROR_LOCK_VIOLATION) {
        *err = L"Timed out waiting for another analysis to publish this dump output family";
      } else {
        *err = L"Failed to acquire output-family file lock: " +
          std::to_wstring(openError);
      }
    }
    return false;
  }

private:
  HANDLE handle_ = nullptr;
};

void AppendJsonUnsigned(std::string& out, std::uint64_t value)
{
  char buf[32]{};
  const auto res = std::to_chars(buf, buf + sizeof(buf), value);
  if (res.ec == std::errc{}) {
    out.append(buf, static_cast<std::size_t>(res.ptr - buf));
  } else {
    out.push_back('0');
  }
}

void AppendJsonDouble(std::string& out, double value)
{
  if (!std::isfinite(value)) {
    out.append("null");
    return;
  }
  char buf[64]{};
  const auto res = std::to_chars(buf, buf + sizeof(buf), value, std::chars_format::general);
  if (res.ec != std::errc{}) {
    out.append("0.0");
    return;
  }
  const std::string_view sv(buf, static_cast<std::size_t>(res.ptr - buf));
  out.append(sv);
  if (sv.find('.') == std::string_view::npos && sv.find('e') == std::string_view::npos &&
      sv.find('E') == std::string_view::npos) {
    out.append(".0");
  }
}

void AppendJsonEscapedString(std::string& out, std::string_view text)
{
  out.push_back('"');
  for (const unsigned char c : text) {
    switch (c) {
    case '"':
      out.append("\\\"");
      break;
    case '\\':
      out.append("\\\\");
      break;
    case '\b':
      out.append("\\b");
      break;
    case '\f':
      out.append("\\f");
      break;
    case '\n':
      out.append("\\n");
      break;
    case '\r':
      out.append("\\r");
      break;
    case '\t':
      out.append("\\t");
      break;
    default:
      if (c < 0x20u) {
        static constexpr char kHex[] = "0123456789abcdef";
        out.append("\\u00");
        out.push_back(kHex[(c >> 4u) & 0x0Fu]);
        out.push_back(kHex[c & 0x0Fu]);
      } else {
        out.push_back(static_cast<char>(c));
      }
      break;
    }
  }
  out.push_back('"');
}

}  // namespace

bool WriteOutputs(const AnalysisResult& r, std::wstring* err)
{
  const std::filesystem::path dumpFs(r.dump_path);
  std::filesystem::path outBase = r.out_dir.empty() ? DefaultOutDirForDump(dumpFs) : std::filesystem::path(r.out_dir);
  std::error_code ec;
  skydiag::CreateDirectoriesForIo(outBase, ec);

  const std::wstring stem = dumpFs.stem().wstring();
  const bool redactPaths = r.path_redaction_applied;

  const auto summaryPath = outBase / (stem + L"_SkyrimDiagSummary.json");
  const auto reportPath = outBase / (stem + L"_SkyrimDiagReport.txt");
  const auto blackboxPath = outBase / (stem + L"_SkyrimDiagBlackbox.jsonl");
  const auto wctPath = outBase / (stem + L"_SkyrimDiagWct.json");
  const auto identityBase = IdentityArtifactDirectory(outBase, r.dump_identity);
  if (identityBase.empty()) {
    if (err) {
      *err = L"Cannot publish analysis outputs without a valid dump identity";
    }
    return false;
  }

  OutputFamilyFileLock outputFamilyLock;
  if (!outputFamilyLock.Acquire(outBase, stem, err)) {
    return false;
  }

  nlohmann::json summary = BuildSummaryJson(r, outBase, stem, redactPaths);
  const std::string reportText = BuildReportText(r, summary, redactPaths);

  std::string blackboxText;
  if (r.has_blackbox) {
    // Direct JSONL serialization matching nlohmann::json alphabetical key order
    // (a, b, c, d, [detail], i, t_ms, tid, type, type_name).
    blackboxText.reserve(r.events.size() * 144u);
    for (const auto& ev : r.events) {
      blackboxText.append("{\"a\":");
      AppendJsonUnsigned(blackboxText, ev.a);
      blackboxText.append(",\"b\":");
      AppendJsonUnsigned(blackboxText, ev.b);
      blackboxText.append(",\"c\":");
      AppendJsonUnsigned(blackboxText, ev.c);
      blackboxText.append(",\"d\":");
      AppendJsonUnsigned(blackboxText, ev.d);
      if (!ev.detail.empty()) {
        blackboxText.append(",\"" "detail" "\":");
        AppendJsonEscapedString(blackboxText, WideToUtf8(ev.detail));
      }
      blackboxText.append(",\"i\":");
      AppendJsonUnsigned(blackboxText, ev.i);
      blackboxText.append(",\"t_ms\":");
      AppendJsonDouble(blackboxText, ev.t_ms);
      blackboxText.append(",\"tid\":");
      AppendJsonUnsigned(blackboxText, ev.tid);
      blackboxText.append(",\"type\":");
      AppendJsonUnsigned(blackboxText, static_cast<std::uint32_t>(ev.type));
      blackboxText.append(",\"type_name\":");
      AppendJsonEscapedString(blackboxText, WideToUtf8(ev.type_name));
      blackboxText.append("}\n");
    }
  }

  // The WCT companion is the helper's capture as is, unless paths are
  // redacted: then absolute paths in it, also those inside a dialog's text,
  // are masked like the summary's, and a capture that does not parse is left
  // out rather than copied unmasked.
  bool writeWct = r.has_wct;
  std::string wctText;
  if (r.has_wct && redactPaths) {
    auto wct = nlohmann::json::parse(r.wct_json_utf8, nullptr, /*allow_exceptions=*/false);
    if (wct.is_discarded()) {
      writeWct = false;
    } else {
      RedactAbsolutePathStrings(&wct);
      wctText = wct.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    }
  }
  const std::string& wctOut = redactPaths ? wctText : r.wct_json_utf8;

  // The viewer can verify companions even when a user archives just the
  // same-stem copies without the hidden identity directory.
  summary["artifact_hashes"] = {
    { "report_sha256", ContentSha256(reportText) },
    { "wct_sha256", writeWct ? ContentSha256(wctOut) : std::string{} },
    { "blackbox_sha256", r.has_blackbox ? ContentSha256(blackboxText) : std::string{} },
  };
  // Text read from the dump or its sidecars is not guaranteed to be UTF-8;
  // replace bad bytes instead of throwing and losing every output.
  const std::string summaryText =
    summary.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";

  std::wstring writeErr;
  const auto removeArtifactIfPresent = [&](const std::filesystem::path& path, std::wstring_view artifactName) {
    std::error_code removeEc;
    std::filesystem::remove(skydiag::PathForIo(path), removeEc);
    if (!removeEc) {
      return true;
    }
    writeErr = L"Failed to remove stale ";
    writeErr.append(artifactName);
    writeErr.append(L": ");
    writeErr.append(path.wstring());
    writeErr.append(L" (");
    writeErr.append(Utf8ToWide(removeEc.message()));
    writeErr.push_back(L')');
    return false;
  };
  const auto writeFamily = [&](const std::filesystem::path& familySummaryPath,
                               const std::filesystem::path& familyReportPath,
                               const std::filesystem::path& familyBlackboxPath,
                               const std::filesystem::path& familyWctPath) {
    // Invalidate the prior generation before mutating companions, then publish
    // the new summary last. A visible summary therefore authorizes only
    // companions reconciled for the same complete generation.
    if (!removeArtifactIfPresent(familySummaryPath, L"summary")) {
      return false;
    }
    if (!WriteTextUtf8(familyReportPath, reportText, &writeErr)) {
      return false;
    }
    if (r.has_blackbox) {
      if (!WriteTextUtf8(familyBlackboxPath, blackboxText, &writeErr)) {
        return false;
      }
    } else if (!removeArtifactIfPresent(familyBlackboxPath, L"blackbox companion")) {
      return false;
    }
    if (writeWct) {
      if (!WriteTextUtf8(familyWctPath, wctOut, &writeErr)) {
        return false;
      }
    } else if (!removeArtifactIfPresent(familyWctPath, L"WCT companion")) {
      return false;
    }
    return WriteTextUtf8(familySummaryPath, summaryText, &writeErr);
  };

  if (summary.contains("triage") &&
      TriageHasReviewContent(summary["triage"]) &&
      !WriteTriageState(outBase, r.dump_identity, summary["triage"], &writeErr)) {
    if (err) *err = writeErr;
    return false;
  }

  // The identity-bound family is authoritative and lets multiple same-stem
  // dumps coexist in one output directory without sharing reports or review
  // state. Keep the legacy stem paths as a compatibility alias.
  if (!writeFamily(
        identityBase / L"Summary.json",
        identityBase / L"Report.txt",
        identityBase / L"Blackbox.jsonl",
        identityBase / L"Wct.json")) {
    if (err) *err = writeErr;
    return false;
  }
  if (!writeFamily(summaryPath, reportPath, blackboxPath, wctPath)) {
      if (err) *err = writeErr;
      return false;
  }
  try {
    SaveCrashLoggerEvidence(identityBase, r);
  } catch (const std::exception&) {
    // Optional local cache. A successful report remains usable without it.
    OutputDebugStringW(L"SkyrimDiag: Could not save optional Crash Logger evidence.\n");
  }

  if (err) err->clear();
  return true;
}

}  // namespace skydiag::dump_tool
