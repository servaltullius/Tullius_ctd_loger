#include "DumpToolLaunch.h"

#include <Windows.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>
#include <vector>

#include <nlohmann/json.hpp>

#include "ProcessUtil.h"
#include "HelperCommon.h"
#include "HelperLog.h"
#include "SkyrimDiagHelper/Config.h"
#include "SkyrimDiagHelper/DumpToolResolve.h"
#include "SkyrimDiagHelper/HeadlessAnalysisPolicy.h"
#include "SkyrimDiagLongPath.h"
#include "SkyrimDiagPublishedAnalysis.h"
#include "SkyrimDiagHandle.h"
#include "HelperExePath.h"

namespace skydiag::helper::internal {
namespace {

std::filesystem::path ResolveDumpToolExe(const skydiag::helper::HelperConfig& cfg)
{
  const auto baseDir = HelperExeDir();

  auto toAbs = [&](const std::filesystem::path& p) {
    if (p.empty()) {
      return std::filesystem::path{};
    }
    return p.is_relative() ? (baseDir / p) : p;
  };

  std::filesystem::path configured =
    cfg.dumpToolExe.empty() ? L"SkyrimDiagWinUI\\SkyrimDiagDumpToolWinUI.exe" : cfg.dumpToolExe;
  std::filesystem::path resolved = toAbs(configured);
  // DumpToolExe comes from the ini and may name an unready or unreachable
  // drive; the throwing exists() would end the helper there.
  std::error_code ec;
  if (!resolved.empty() && std::filesystem::exists(resolved, ec)) {
    return resolved;
  }

  const std::filesystem::path fallbackWinUiSubdir = baseDir / L"SkyrimDiagWinUI" / L"SkyrimDiagDumpToolWinUI.exe";
  if (std::filesystem::exists(fallbackWinUiSubdir, ec)) {
    return fallbackWinUiSubdir;
  }

  const std::filesystem::path fallbackWinUiFlat = baseDir / L"SkyrimDiagDumpToolWinUI.exe";
  if (std::filesystem::exists(fallbackWinUiFlat, ec)) {
    return fallbackWinUiFlat;
  }

  // Last-resort behavior: return configured path even if missing so error logging
  // still reports the intended executable path.
  return resolved;
}

std::filesystem::path ResolveDumpToolHeadlessExeForConfig(const skydiag::helper::HelperConfig& cfg)
{
  const auto baseDir = HelperExeDir();
  const auto winuiExe = ResolveDumpToolExe(cfg);
  const auto headless = skydiag::helper::ResolveDumpToolHeadlessExe(baseDir, winuiExe, /*overrideExe=*/{});
  return headless.empty() ? winuiExe : headless;
}

bool StartDumpToolProcessWithHandle(
  const std::filesystem::path& exe,
  std::wstring cmd,
  const std::filesystem::path& outBase,
  DWORD createFlags,
  HANDLE* outProcess,
  std::wstring* err,
  DWORD* outLastError)
{
  if (outProcess) {
    *outProcess = nullptr;
  }
  if (outLastError) {
    *outLastError = ERROR_SUCCESS;
  }
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  const std::wstring cwd = WorkingDirectoryFor(outBase);

  const BOOL ok = CreateProcessW(
    exe.c_str(),
    cmd.data(),
    nullptr,
    nullptr,
    FALSE,
    createFlags,
    nullptr,
    cwd.empty() ? nullptr : cwd.c_str(),
    &si,
    &pi);

  if (!ok) {
    const DWORD le = GetLastError();
    if (outLastError) {
      *outLastError = le;
    }
    if (err) {
      *err = L"CreateProcessW failed: " + std::to_wstring(le);
    }
    return false;
  }

  CloseHandle(pi.hThread);
  if (outProcess) {
    *outProcess = pi.hProcess;
  } else {
    CloseHandle(pi.hProcess);
  }
  if (err) err->clear();
  return true;
}

// Launch and polling are both on the capture loop. A duplicate handle for
// pending crashes leaves their lifetime under the existing filter's control.
struct ObservedTool
{
  skydiag::UniqueHandle process;
  std::filesystem::path outBase;
  std::wstring dump;
  std::wstring reason;
  ULONGLONG started;
  bool viewer;
};

thread_local std::vector<ObservedTool> observed;

DWORD RunningAnalyzerPid(const std::wstring& dumpPath)
{
  for (const auto& tool : observed) {
    if (!tool.viewer && tool.dump == dumpPath && WaitForSingleObject(tool.process.get(), 0) == WAIT_TIMEOUT) {
      return GetProcessId(tool.process.get());
    }
  }
  return 0;
}

std::wstring AnalysisFields(const std::wstring& dump, std::wstring_view reason)
{
  return L"dump=" + std::filesystem::path(dump).filename().wstring() +
    L", reason=" + std::wstring(reason) + L", retry=0";
}

void AppendOnlineSymbolFlag(std::wstring* cmd, bool allowOnlineSymbols)
{
  if (!cmd) {
    return;
  }
  *cmd += allowOnlineSymbols ? L" --allow-online-symbols" : L" --no-online-symbols";
}

std::wstring BuildHeadlessCommand(
  const std::filesystem::path& exe,
  const std::wstring& dumpPath,
  const std::filesystem::path& outBase,
  bool allowOnlineSymbols)
{
  std::wstring cmd = QuoteArg(exe.wstring()) + L" " + QuoteArg(skydiag::PlainPath(dumpPath).wstring()) +
    L" --out-dir " + QuoteArg(skydiag::PlainPath(outBase).wstring()) + L" --headless";
  AppendOnlineSymbolFlag(&cmd, allowOnlineSymbols);
  return cmd;
}

// Names one launch, so that the started tool can add its result to the log of
// this very run (--helper-run) even after the helper has stopped.
std::wstring NewRunToken()
{
  LARGE_INTEGER tick{};
  QueryPerformanceCounter(&tick);
  return std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(tick.QuadPart);
}

}  // namespace

bool HasPublishedDumpAnalysis(const std::wstring& dumpPath, const std::filesystem::path& outBase)
{
  return skydiag::HasPublishedAnalysis(dumpPath, outBase);
}

void ForgetDumpToolAnalysis(HANDLE process)
{
  const DWORD pid = process ? GetProcessId(process) : 0;
  if (pid != 0) {
    std::erase_if(observed, [pid](const ObservedTool& tool) {
      return !tool.viewer && GetProcessId(tool.process.get()) == pid;
    });
  }
}

bool PollDumpToolProcesses(bool shutdown)
{
  std::erase_if(observed, [&](const ObservedTool& tool) {
    const auto elapsed = GetTickCount64() - tool.started;
    const auto wait = WaitForSingleObject(tool.process.get(), 0);
    if (wait == WAIT_TIMEOUT) {
      // The UI can stay open indefinitely. Stop watching a healthy startup
      // after two minutes. Its lifetime never gates the headless report.
      if (shutdown && !tool.viewer) {
        AppendLogLine(tool.outBase, L"DumpTool headless detached (stage=running, " +
          AnalysisFields(tool.dump, tool.reason) + L").");
      }
      return shutdown || (tool.viewer && elapsed >= 120000u);
    }
    DWORD exitCode = 0;
    if (wait != WAIT_OBJECT_0 || !GetExitCodeProcess(tool.process.get(), &exitCode)) {
      const auto error = GetLastError();
      AppendLogLine(tool.outBase, std::wstring(tool.viewer ? L"DumpTool viewer" : L"DumpTool headless") +
        L" status unavailable (stage=wait, " + AnalysisFields(tool.dump, tool.reason) +
        L", win32_error=" + std::to_wstring(error) + L").");
      return true;
    }
    const auto fields = AnalysisFields(tool.dump, tool.reason) + L", exit_code=" + std::to_wstring(exitCode) +
      L", elapsed_ms=" + std::to_wstring(elapsed);
    if (tool.viewer) {
      AppendLogLine(tool.outBase, L"DumpTool viewer exited (stage=exit, " + fields + L").");
    } else {
      const bool complete = exitCode == 0 && HasPublishedDumpAnalysis(tool.dump, tool.outBase);
      AppendLogLine(tool.outBase, std::wstring(complete ? L"DumpTool headless report verified" : L"DumpTool headless failed") +
        L" (stage=" + (exitCode ? L"exit" : L"verify_outputs") + L", " + fields + L").");
    }
    return true;
  });
  return !observed.empty();
}

void StartDumpToolHeadlessIfConfigured(
  const skydiag::helper::HelperConfig& cfg,
  const std::wstring& dumpPath,
  const std::filesystem::path& outBase,
  std::wstring_view reason)
{
  if (ShouldRunHeadlessDumpAnalysis(cfg, RunningAnalyzerPid(dumpPath) != 0u)) {
    StartDumpToolHeadlessAsync(cfg, dumpPath, outBase, nullptr, nullptr, reason);
  }
}

bool StartDumpToolHeadlessAsync(
  const skydiag::helper::HelperConfig& cfg,
  const std::wstring& dumpPath,
  const std::filesystem::path& outBase,
  HANDLE* outProcess,
  std::wstring* err,
  std::wstring_view reason)
{
  if (outProcess) {
    *outProcess = nullptr;
  }
  if (!cfg.autoAnalyzeDump) {
    if (err) {
      *err = L"autoAnalyzeDump disabled";
    }
    return false;
  }

  const auto exe = ResolveDumpToolHeadlessExeForConfig(cfg);
  auto cmd = BuildHeadlessCommand(exe, dumpPath, outBase, cfg.allowOnlineSymbols);
  auto fields = AnalysisFields(dumpPath, reason) + L", exe=" + exe.filename().wstring();
  if (_wcsicmp(exe.filename().c_str(), L"SkyrimDiagDumpToolCli.exe") == 0) {
    const auto token = NewRunToken();
    cmd += L" --helper-run " + token;
    fields += L", run=" + token;
  }
  // Before CreateProcess: even a CLI that outlives the helper can append its
  // result to this particular run's log, never a later session's.
  AppendLogLine(outBase, L"DumpTool headless requested (stage=launch, " + fields + L").");
  DWORD error{};
  HANDLE process{};
  if (!StartDumpToolProcessWithHandle(exe, std::move(cmd), outBase, CREATE_NO_WINDOW, &process, err, &error)) {
    AppendLogLine(outBase, L"DumpTool headless launch failed (stage=launch, " + fields +
      L", win32_error=" + std::to_wstring(error) + L").");
    return false;
  }
  AppendLogLine(outBase, L"DumpTool headless started (stage=running, " + fields +
    L", pid=" + std::to_wstring(GetProcessId(process)) + L").");
  HANDLE observation = process;
  if (outProcess) {
    *outProcess = process;
    if (!DuplicateHandle(GetCurrentProcess(), process, GetCurrentProcess(), &observation, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
      const auto duplicateError = GetLastError();
      AppendLogLine(outBase, L"DumpTool headless observation failed (stage=track, " + fields +
        L", win32_error=" + std::to_wstring(duplicateError) + L").");
      return true;
    }
  }
  observed.push_back({ skydiag::UniqueHandle(observation), outBase, dumpPath, std::wstring(reason), GetTickCount64(), false });
  return true;
}

DumpToolViewerLaunchResult StartDumpToolViewer(
  const skydiag::helper::HelperConfig& cfg,
  const std::wstring& dumpPath,
  const std::filesystem::path& outBase,
  std::wstring_view reason)
{
  const auto exe = ResolveDumpToolExe(cfg);
  std::wstring cmd = QuoteArg(exe.wstring()) + L" " + QuoteArg(skydiag::PlainPath(dumpPath).wstring()) + L" --out-dir " + QuoteArg(skydiag::PlainPath(outBase).wstring());
  AppendOnlineSymbolFlag(&cmd, cfg.allowOnlineSymbols);
  cmd += cfg.autoOpenViewerBeginnerMode ? L" --simple-ui" : L" --advanced-ui";
  if (const auto pid = RunningAnalyzerPid(dumpPath)) {
    cmd += L" --wait-analysis-pid " + std::to_wstring(pid);
  }
  const auto token = NewRunToken();
  cmd += L" --helper-run " + token;
  // Before CreateProcess, as for the CLI: the launcher looks for this token.
  AppendLogLine(outBase, L"DumpTool viewer requested (stage=launch, " + AnalysisFields(dumpPath, reason) +
    L", run=" + token + L").");

  std::wstring err;
  DWORD launchError = ERROR_SUCCESS;
  HANDLE process = nullptr;
  if (!StartDumpToolProcessWithHandle(exe, std::move(cmd), outBase, 0, &process, &err, &launchError)) {
    AppendLogLine(
      outBase,
      L"DumpTool viewer launch failed (reason="
        + std::wstring(reason)
        + L", dump="
        + std::filesystem::path(dumpPath).filename().wstring()
        + L", exe="
        + exe.filename().wstring()
        + L", win32_error="
        + std::to_wstring(launchError)
        + L", detail="
        + err
        + L").");
    std::wcerr << L"[SkyrimDiagHelper] Warning: failed to start DumpTool viewer (" << reason << L"): " << err << L"\n";
    return DumpToolViewerLaunchResult::kLaunchFailed;
  }

  AppendLogLine(
    outBase,
    L"DumpTool viewer launch succeeded (reason="
      + std::wstring(reason)
      + L", dump="
      + std::filesystem::path(dumpPath).filename().wstring()
      + L", exe="
      + exe.filename().wstring()
      + L").");

  observed.push_back({ skydiag::UniqueHandle(process), outBase, dumpPath, std::wstring(reason), GetTickCount64(), true });
  return DumpToolViewerLaunchResult::kLaunched;
}

}  // namespace skydiag::helper::internal
