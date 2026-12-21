#include <Windows.h>

#include "Analyzer.h"
#include "DumpToolCliArgs.h"
#include "DumpToolStartupUtil.h"
#include "HelperRunLog.h"
#include "I18nCore.h"
#include "OutputWriter.h"
#include "Utf.h"

#include <exception>
#include <filesystem>
#include <iostream>

namespace {

using namespace skydiag::dump_tool::startup;

std::filesystem::path ResolveCliOutputDir(
  const skydiag::dump_tool::cli::DumpToolCliArgs& args)
{
  if (!args.out_dir.empty()) {
    return std::filesystem::path(args.out_dir);
  }
  const std::filesystem::path dumpPath(args.dump_path);
  if (dumpPath.has_parent_path()) {
    return dumpPath.parent_path();
  }
  return std::filesystem::current_path();
}

void PrintUtf8KeyValue(const char* key, std::wstring_view value)
{
  std::cout << key << "=" << skydiag::dump_tool::WideToUtf8(value) << "\n";
}

// Errors as UTF-8 too: std::wcerr in the "C" locale stops at the first
// character it cannot convert, so a message with a Korean path ended there.
void PrintError(std::wstring_view message)
{
  std::cerr << skydiag::dump_tool::WideToUtf8(message);
}

void PrintOutputPaths(const skydiag::dump_tool::cli::DumpToolCliArgs& args)
{
  const std::filesystem::path dumpPath(args.dump_path);
  const std::filesystem::path outDir = ResolveCliOutputDir(args);
  const std::wstring stem = dumpPath.stem().wstring();

  std::cout << "ANALYSIS_OK=1\n";
  PrintUtf8KeyValue("OUTPUT_DIR", outDir.wstring());
  PrintUtf8KeyValue("SUMMARY_JSON", (outDir / (stem + L"_SkyrimDiagSummary.json")).wstring());
  PrintUtf8KeyValue("REPORT_TXT", (outDir / (stem + L"_SkyrimDiagReport.txt")).wstring());
}

void BestEffortLowerPriority()
{
  // Headless analysis is post-incident; prefer to be a "good citizen" if other
  // apps are still active.
  SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
}

int FinishHelperRun(const skydiag::dump_tool::cli::DumpToolCliArgs& args, int code) noexcept
{
  try {
    const auto stage = code == 0 ? "published" : code == 3 ? "analyze" : "write_outputs";
    skydiag::dump_tool::AppendToHelperRun(
      ResolveCliOutputDir(args), args.dump_path, args.helper_run, "DumpTool CLI finished",
      std::string("stage=") + stage + ", exit_code=" + std::to_string(code));
  } catch (...) {  // A diagnostic must never change the analysis result.
    OutputDebugStringW(L"SkyrimDiag: unable to append the CLI completion status to the helper log.\n");
  }
  return code;
}

}  // namespace

int wmain(int argc, wchar_t** argv)
{
  using namespace skydiag::dump_tool;

  BestEffortLowerPriority();

  std::vector<std::wstring_view> args;
  if (argc > 0 && argv) {
    args.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; i++) {
      const wchar_t* s = argv[i];
      args.emplace_back(s ? std::wstring_view(s) : std::wstring_view{});
    }
  }

  cli::DumpToolCliArgs a{};
  std::wstring parseErr;
  if (!cli::ParseDumpToolCliArgs(args, &a, &parseErr)) {
    if (!parseErr.empty() && parseErr.rfind(L"Usage:", 0) == 0) {
      std::cout << skydiag::dump_tool::WideToUtf8(parseErr);
      return 0;
    }
    if (!parseErr.empty()) {
      PrintError(L"[SkyrimDiagDumpToolCli] " + parseErr + L"\n");
    }
    PrintError(cli::DumpToolCliUsage());
    return 2;
  }

  auto opt = BuildAnalyzeOptions(a.lang_token, a.out_dir, a.debug, a.allow_online_symbols);
  opt.use_crash_logger = !a.no_crash_logger;

  // Same exit codes as a reported failure: an exception from a malformed dump
  // or sidecar must not end the process through std::terminate.
  AnalysisResult result{};
  std::wstring err;
  try {
    if (!AnalyzeDump(a.dump_path, a.out_dir, opt, result, &err)) {
      PrintError(L"[SkyrimDiagDumpToolCli] AnalyzeDump failed: " + err + L"\n");
      return FinishHelperRun(a, 3);
    }
  } catch (const std::exception& ex) {
    PrintError(L"[SkyrimDiagDumpToolCli] AnalyzeDump threw: " + Utf8OrAnsiToWide(ex.what()) + L"\n");
    return FinishHelperRun(a, 3);
  }
  try {
    if (!WriteOutputs(result, &err)) {
      PrintError(L"[SkyrimDiagDumpToolCli] WriteOutputs failed: " + err + L"\n");
      return FinishHelperRun(a, 4);
    }
  } catch (const std::exception& ex) {
    PrintError(L"[SkyrimDiagDumpToolCli] WriteOutputs threw: " + Utf8OrAnsiToWide(ex.what()) + L"\n");
    return FinishHelperRun(a, 4);
  }

  PrintOutputPaths(a);
  return FinishHelperRun(a, 0);
}
