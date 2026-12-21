#include <Windows.h>
#include <shellapi.h>

#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "DumpToolCliArgs.h"
#include "DumpToolStartupUtil.h"
#include "HelperRunLog.h"
#include "SkyrimDiagHandle.h"
#include "SkyrimDiagLongPath.h"
#include "SkyrimDiagPublishedAnalysis.h"
#include "SkyrimDiagUtf.h"
#include "SkyrimDiagWine.h"
#include "WinuiLauncherPolicy.h"

namespace {

std::wstring QuoteArg(std::wstring_view arg)
{
  if (arg.empty()) {
    return L"\"\"";
  }

  const bool needsQuotes = arg.find_first_of(L" \t\n\v\"") != std::wstring_view::npos;
  if (!needsQuotes) {
    return std::wstring(arg);
  }

  std::wstring quoted;
  quoted.push_back(L'"');

  std::size_t backslashes = 0;
  for (const wchar_t ch : arg) {
    if (ch == L'\\') {
      ++backslashes;
      continue;
    }

    if (ch == L'"') {
      quoted.append(backslashes * 2u + 1u, L'\\');
      quoted.push_back(ch);
      backslashes = 0;
      continue;
    }

    quoted.append(backslashes, L'\\');
    backslashes = 0;
    quoted.push_back(ch);
  }

  quoted.append(backslashes * 2u, L'\\');
  quoted.push_back(L'"');
  return quoted;
}

bool HasArg(int argc, wchar_t** argv, std::wstring_view expected)
{
  for (int i = 1; i < argc; ++i) {
    if (argv[i] && _wcsicmp(argv[i], std::wstring(expected).c_str()) == 0) {
      return true;
    }
  }
  return false;
}

void WriteLauncherError(const std::filesystem::path& launcherDir, std::wstring_view message)
{
  const auto logPath = launcherDir / L"SkyrimDiagDumpToolWinUI_launcher_error.log";
  // UTF-8 bytes through a narrow stream: a wide stream in the "C" locale
  // stops at the first character it cannot convert (a Korean folder name in
  // the path), and the message, with its error code, ended there.
  std::ofstream log(logPath, std::ios::app | std::ios::binary);
  if (!log) {
    return;
  }

  SYSTEMTIME now{};
  GetLocalTime(&now);
  log << "["
      << now.wYear << "-"
      << now.wMonth << "-"
      << now.wDay << " "
      << now.wHour << ":"
      << now.wMinute << ":"
      << now.wSecond << "] "
      << skydiag::utf::WideToUtf8(message) << "\n";
}

int Fail(const std::filesystem::path& launcherDir, const std::wstring& message, bool headless)
{
  WriteLauncherError(launcherDir, message);
  if (!headless) {
    MessageBoxW(nullptr, message.c_str(), L"SkyrimDiag WinUI launcher", MB_ICONERROR | MB_OK);
  }
  return 2;
}

struct DumpArgs
{
  std::filesystem::path dump;
  std::filesystem::path outDir;
  // The caller's choice about symbol servers, passed on to the CLI.
  std::wstring onlineSymbolsFlag;
  // The caller's report language, passed on to the CLI.
  std::wstring language;
  // The helper run that opened the viewer; its log gets the crash.
  std::wstring helperRun;
  // The helper's analyzer for this dump. Opened at once, before its pid
  // can belong to another process.
  skydiag::UniqueHandle analyzer;
  // It may still run, but Windows did not let the launcher watch it.
  bool analyzerUnwatched = false;
};

DumpArgs ParseDumpArgs(int argc, wchar_t** argv)
{
  DumpArgs args{};
  for (int i = 1; argv && i < argc; ++i) {
    if (!argv[i]) {
      continue;
    }
    const std::wstring_view arg(argv[i]);
    if (_wcsicmp(argv[i], L"--out-dir") == 0 && i + 1 < argc && argv[i + 1]) {
      args.outDir = argv[++i];
      continue;
    }
    if (_wcsicmp(argv[i], L"--wait-analysis-pid") == 0 && i + 1 < argc && argv[i + 1]) {
      if (const auto pid = skydiag::dump_tool::launcher::ParseAnalysisPid(argv[++i])) {
        args.analyzer.reset(OpenProcess(SYNCHRONIZE, FALSE, *pid));
        // ERROR_INVALID_PARAMETER: no such process, so it has finished.
        args.analyzerUnwatched = !args.analyzer && GetLastError() != ERROR_INVALID_PARAMETER;
      }
      continue;
    }
    if ((_wcsicmp(argv[i], L"--lang") == 0 || _wcsicmp(argv[i], L"--language") == 0) && i + 1 < argc && argv[i + 1]) {
      args.language = argv[++i];
      continue;
    }
    if (_wcsicmp(argv[i], L"--helper-run") == 0 && i + 1 < argc && argv[i + 1]) {
      if (const std::wstring_view token(argv[++i]); skydiag::dump_tool::cli::IsHelperRunToken(token)) {
        args.helperRun = token;
      }
      continue;
    }
    for (const wchar_t* flag : {L"--allow-online-symbols", L"--no-online-symbols"}) {
      if (_wcsicmp(argv[i], flag) == 0) {
        args.onlineSymbolsFlag = flag;
      }
    }
    if (args.dump.empty() && !arg.starts_with(L"--")) {
      const std::filesystem::path candidate(arg);
      if (_wcsicmp(candidate.extension().c_str(), L".dmp") == 0) {
        args.dump = candidate;
      }
    }
  }
  if (args.outDir.empty() && !args.dump.empty()) {
    args.outDir = args.dump.parent_path();
  }
  return args;
}

std::filesystem::path ReportPathFor(const DumpArgs& args)
{
  return args.outDir / (args.dump.stem().wstring() + L"_SkyrimDiagReport.txt");
}

// Produces the text report with the headless CLI that ships next to the
// SkyrimDiagWinUI folder; the CLI does not depend on the Windows App Runtime.
void RunCliAnalysis(const std::filesystem::path& launcherDir, const DumpArgs& args)
{
  const auto cliExe = launcherDir.parent_path() / L"SkyrimDiagDumpToolCli.exe";
  if (!std::filesystem::is_regular_file(cliExe)) {
    return;
  }
  std::wstring commandLine = QuoteArg(cliExe.wstring()) + L" " + QuoteArg(args.dump.wstring()) +
    L" --out-dir " + QuoteArg(args.outDir.wstring());
  if (!args.onlineSymbolsFlag.empty()) {
    commandLine += L" " + args.onlineSymbolsFlag;
  }
  if (!args.language.empty()) {
    commandLine += L" --lang " + QuoteArg(args.language);
  }
  STARTUPINFOW startupInfo{};
  startupInfo.cb = sizeof(startupInfo);
  PROCESS_INFORMATION processInfo{};
  if (CreateProcessW(
        cliExe.c_str(), commandLine.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
        &startupInfo, &processInfo)) {
    CloseHandle(processInfo.hThread);
    WaitForSingleObject(processInfo.hProcess, 5u * 60u * 1000u);
    CloseHandle(processInfo.hProcess);
  }
}

// The WinUI app needs the Windows App Runtime, whose WinRT dependencies Wine
// does not provide, so under Wine/Proton it dies during startup. Explain that
// and point at the text report instead of launching it.
int HandleWine(const std::filesystem::path& launcherDir, int argc, wchar_t** argv, bool headless)
{
  const DumpArgs args = ParseDumpArgs(argc, argv);
  std::wstring message =
    L"The SkyrimDiag WinUI viewer cannot run under Wine/Proton: it needs the Windows App Runtime, "
    L"which Wine does not provide.\n\n"
    L"Use the text report instead: *_SkyrimDiagReport.txt next to each dump. SkyrimDiagHelper writes it "
    L"automatically under Wine, or pass a dump to this launcher: SkyrimDiagDumpToolWinUI.exe \"<dump.dmp>\".";
  WriteLauncherError(launcherDir, L"Wine/Proton detected; WinUI viewer not started.");
  if (headless) {
    return 3;
  }

  if (!args.dump.empty()) {
    const auto report = ReportPathFor(args);
    // With the Wine viewer override, the helper may already have started
    // the CLI that owns this report. Do not start a second writer.
    if (!std::filesystem::is_regular_file(report) && !HasArg(argc, argv, L"--wait-analysis-pid")) {
      RunCliAnalysis(launcherDir, args);
    }
    if (std::filesystem::is_regular_file(report)) {
      message += L"\n\nOpen the report for this dump now?\n" + report.wstring();
      if (MessageBoxW(nullptr, message.c_str(), L"SkyrimDiag viewer", MB_ICONINFORMATION | MB_YESNO) == IDYES) {
        ShellExecuteW(nullptr, L"open", report.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
      }
      return 3;
    }
  }

  MessageBoxW(nullptr, message.c_str(), L"SkyrimDiag viewer", MB_ICONINFORMATION | MB_OK);
  return 3;
}

// Waits for the helper's analyzer, or runs one when there is none. True when
// the report of this very dump is there to open.
bool EnsureReport(const std::filesystem::path& launcherDir, const DumpArgs& args)
{
  // Never a second writer beside the helper's analyzer.
  constexpr DWORD kAnalyzerWaitMs = 60'000;
  const bool analyzerDone = args.analyzer
    ? WaitForSingleObject(args.analyzer.get(), kAnalyzerWaitMs) == WAIT_OBJECT_0
    : !args.analyzerUnwatched;
  if (skydiag::HasPublishedAnalysis(args.dump, args.outDir)) {
    return true;
  }
  if (!analyzerDone) {
    return false;
  }
  RunCliAnalysis(launcherDir, args);
  return skydiag::HasPublishedAnalysis(args.dump, args.outDir);
}

// The viewer needs far more memory than the analyzer (about 125 MB against
// 50 MB), so after a game that ran out of memory its window can appear and
// vanish at once while the report is on disk. Say so and offer the report.
void HandleViewerStartupCrash(
  const std::filesystem::path& launcherDir, const DumpArgs& args, DWORD exitCode, std::uint64_t elapsedMs)
{
  wchar_t hex[11]{};
  swprintf_s(hex, L"0x%08lX", exitCode);
  const std::wstring code(hex);
  // Memory is likely short here. A log or a report that cannot be had must not
  // cost the user the message.
  try {
    WriteLauncherError(launcherDir, L"The viewer app crashed while starting (exit_code=" + code + L").");
    // After a crash the helper stops with the game, before the viewer does.
    skydiag::dump_tool::AppendToHelperRun(
      args.outDir, args.dump, args.helperRun, "DumpTool viewer crashed while starting",
      "exit_code=" + skydiag::utf::WideToUtf8(code) + ", elapsed_ms=" + std::to_string(elapsedMs));
  } catch (const std::exception&) {
    OutputDebugStringW(L"SkyrimDiag: unable to log the viewer's crash.\n");
  }

  namespace i18n = skydiag::dump_tool::i18n;
  const auto language = args.language.empty()
    ? i18n::LanguageFromWindowsUiLangId(GetUserDefaultUILanguage())
    : i18n::ParseLanguageTokenAscii(skydiag::utf::WideToUtf8(args.language));
  const bool en = language == i18n::Language::kEnglish;
  std::wstring message = en
    ? L"The viewer crashed while starting (error code " + code + L").\n\n"
      L"This can happen when the PC is out of memory. Close other programs and open the viewer again."
    : L"뷰어가 시작하는 중에 종료되었습니다(오류 코드 " + code + L").\n\n"
      L"PC의 메모리가 부족하면 생길 수 있습니다. 다른 프로그램을 닫고 뷰어를 다시 열어 보세요.";
  const wchar_t* title = en ? L"SkyrimDiag viewer" : L"툴리우스 CTD 로거";
  constexpr UINT kStyle = MB_ICONWARNING | MB_SETFOREGROUND;

  if (!args.dump.empty()) {
    bool hasReport = false;
    try {
      hasReport = EnsureReport(launcherDir, args);
    } catch (const std::exception&) {
      OutputDebugStringW(L"SkyrimDiag: unable to prepare the text report.\n");
    }
    if (hasReport) {
      const auto report = ReportPathFor(args);
      message += (en ? L"\n\nThe text report for this dump is saved. Open it now?\n"
                     : L"\n\n이 덤프의 텍스트 리포트는 저장되어 있습니다. 지금 열까요?\n") + report.wstring();
      if (MessageBoxW(nullptr, message.c_str(), title, kStyle | MB_YESNO) == IDYES) {
        ShellExecuteW(nullptr, L"open", report.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
      }
      return;
    }
    message += (en ? L"\n\nThe dump is saved, but it has no text report yet. The viewer writes one when it opens the dump.\n"
                   : L"\n\n덤프는 저장되어 있지만 텍스트 리포트는 아직 없습니다. 뷰어에서 덤프를 열면 만들어집니다.\n") +
      args.dump.wstring();
  }
  MessageBoxW(nullptr, message.c_str(), title, kStyle | MB_OK);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
  int argc = 0;
  wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  const bool headless = argv && HasArg(argc, argv, L"--headless");

  const auto launcherDir = skydiag::dump_tool::startup::GetCurrentExeDir();
  if (launcherDir.empty()) {
    if (argv) {
      LocalFree(reinterpret_cast<HLOCAL>(argv));
    }
    return 2;
  }

  if (skydiag::IsRunningUnderWine()) {
    const int code = HandleWine(launcherDir, argc, argv, headless);
    if (argv) {
      LocalFree(reinterpret_cast<HLOCAL>(argv));
    }
    return code;
  }

  const auto appExe = launcherDir / L"app" / L"SkyrimDiagDumpToolWinUI.exe";
  if (!std::filesystem::is_regular_file(appExe)) {
    if (argv) {
      LocalFree(reinterpret_cast<HLOCAL>(argv));
    }
    return Fail(launcherDir, L"Missing WinUI app executable: " + appExe.wstring(), headless);
  }

  std::wstring commandLine = QuoteArg(appExe.wstring());
  if (argv) {
    for (int i = 1; i < argc; ++i) {
      commandLine.push_back(L' ');
      commandLine += QuoteArg(argv[i] ? std::wstring_view(argv[i]) : std::wstring_view{});
    }
  }

  const DumpArgs args = ParseDumpArgs(argc, argv);
  if (argv) {
    LocalFree(reinterpret_cast<HLOCAL>(argv));
  }

  STARTUPINFOW startupInfo{};
  startupInfo.cb = sizeof(startupInfo);
  PROCESS_INFORMATION processInfo{};

  const DWORD createFlags = headless ? CREATE_NO_WINDOW : 0;
  std::wstring mutableCommandLine = commandLine;
  const auto startedAt = GetTickCount64();
  const BOOL started = CreateProcessW(
    appExe.c_str(),
    mutableCommandLine.data(),
    nullptr,
    nullptr,
    FALSE,
    createFlags,
    nullptr,
    nullptr,
    &startupInfo,
    &processInfo);

  if (!started) {
    const DWORD error = GetLastError();
    return Fail(
      launcherDir,
      L"Failed to launch WinUI app: "
        + appExe.wstring()
        + L" (win32_error="
        + std::to_wstring(error)
        + L")",
      headless);
  }

  CloseHandle(processInfo.hThread);
  WaitForSingleObject(processInfo.hProcess, INFINITE);

  DWORD exitCode = 0;
  if (!GetExitCodeProcess(processInfo.hProcess, &exitCode)) {
    exitCode = 1;
  }
  CloseHandle(processInfo.hProcess);
  const auto elapsedMs = GetTickCount64() - startedAt;
  if (!headless && skydiag::dump_tool::launcher::IsViewerStartupCrash(exitCode, elapsedMs)) {
    try {
      HandleViewerStartupCrash(launcherDir, args, exitCode, elapsedMs);
    } catch (...) {  // No memory for the message either; the exit code still says it.
      OutputDebugStringW(L"SkyrimDiag: unable to report the viewer's crash.\n");
    }
  }
  return static_cast<int>(exitCode);
}
