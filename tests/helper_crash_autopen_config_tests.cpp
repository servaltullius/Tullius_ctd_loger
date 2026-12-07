#include <cassert>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "SourceGuardTestUtils.h"

using skydiag::tests::source_guard::ReadAllText;

static void AssertContains(const std::string& haystack, const char* needle, const char* message)
{
  assert(haystack.find(needle) != std::string::npos && message);
}

int main()
{
  const std::filesystem::path repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();

  const std::filesystem::path iniPath = repoRoot / "dist" / "SkyrimDiagHelper.ini";
  assert(std::filesystem::exists(iniPath) && "SkyrimDiagHelper.ini not found");
  const std::string ini = ReadAllText(iniPath);

  // Option: avoid popping the viewer for first-chance exceptions when the game is still running.
  AssertContains(ini, "AutoOpenCrashOnlyIfProcessExited", "Missing crash viewer gating option in ini");
  AssertContains(ini, "AutoOpenCrashWaitForExitMs", "Missing crash exit wait timeout option in ini");
  AssertContains(ini, "EnableAutoRecaptureOnUnknownCrash", "Missing unknown crash auto-recapture toggle in ini");
  AssertContains(ini, "AutoRecaptureUnknownBucketThreshold", "Missing unknown crash bucket threshold in ini");
  AssertContains(ini, "AutoRecaptureAnalysisTimeoutSec", "Missing unknown crash analysis timeout in ini");
  AssertContains(ini, "EnableCompatibilityPreflight", "Missing compatibility preflight toggle in ini");
  AssertContains(ini, "EnableWerDumpFallbackHint", "Missing WER fallback hint toggle in ini");
  AssertContains(ini, "EtwHangProfile", "Missing ETW hang primary profile key in ini");
  AssertContains(ini, "EtwHangFallbackProfile", "Missing ETW hang fallback profile key in ini");
  AssertContains(ini, "EnablePssSnapshotForFreeze", "Missing PSS snapshot spike feature flag in ini");

  const std::filesystem::path configCppPath = repoRoot / "helper" / "src" / "Config.cpp";
  assert(std::filesystem::exists(configCppPath) && "Config.cpp not found");
  const std::string configCpp = ReadAllText(configCppPath);

  // Ensure the helper actually reads the INI keys.
  AssertContains(configCpp, "AutoOpenCrashOnlyIfProcessExited", "Helper config loader does not read crash gating option");
  AssertContains(configCpp, "AutoOpenCrashWaitForExitMs", "Helper config loader does not read crash wait timeout option");
  AssertContains(configCpp, "EnableAutoRecaptureOnUnknownCrash", "Helper config loader does not read unknown crash auto-recapture toggle");
  AssertContains(configCpp, "AutoRecaptureUnknownBucketThreshold", "Helper config loader does not read unknown crash bucket threshold");
  AssertContains(configCpp, "AutoRecaptureAnalysisTimeoutSec", "Helper config loader does not read unknown crash analysis timeout");
  AssertContains(configCpp, "EnableCompatibilityPreflight", "Helper config loader does not read compatibility preflight toggle");
  AssertContains(configCpp, "EnableWerDumpFallbackHint", "Helper config loader does not read WER fallback hint toggle");
  AssertContains(configCpp, "EtwHangProfile", "Helper config loader does not read ETW hang primary profile key");
  AssertContains(configCpp, "EtwHangFallbackProfile", "Helper config loader does not read ETW hang fallback profile key");
  AssertContains(configCpp, "EnablePssSnapshotForFreeze", "Helper config loader does not read PSS snapshot feature flag");
  AssertContains(configCpp, "L\"ManualCaptureHotkey\"", "Helper config loader does not read the manual capture hotkey");
  AssertContains(configCpp, "ParseManualCaptureHotkey(", "Helper config loader must validate the manual capture hotkey");
  AssertContains(configCpp, "ReadIniUint32Clamped(", "Helper config loader must clamp numeric INI values before casting to uint32_t");
  AssertContains(configCpp, "HangThresholdInGameSec", "Helper config clamp helper must cover in-game hang threshold");
  AssertContains(configCpp, "AutoOpenCrashWaitForExitMs", "Helper config clamp helper must cover crash wait timeout");
  AssertContains(configCpp, "internal::HelperExeDir().wstring()", "Helper config must use the shared executable lookup.");
  const auto helperExePath = ReadAllText(repoRoot / "helper" / "src" / "HelperExePath.h");
  AssertContains(
    helperExePath,
    "GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()))",
    "Helper config loader must resolve exe directory with a dynamic path buffer.");
  AssertContains(
    configCpp,
    "cfg.dumpToolExe = ReadIniString(",
    "Helper config loader must read long string values through the dynamic INI helper.");
  AssertContains(
    configCpp,
    "Tullius Ctd Logs",
    "Blank OutputDir default must resolve to the dedicated default output subfolder.");
  assert(
    configCpp.find("wchar_t outDir[MAX_PATH]{};") == std::string::npos &&
    "Helper config loader must not truncate OutputDir via MAX_PATH fixed buffers.");
  assert(
    configCpp.find("wchar_t dumpToolExe[MAX_PATH]{};") == std::string::npos &&
    "Helper config loader must not truncate DumpToolExe via MAX_PATH fixed buffers.");
  assert(
    configCpp.find("cfg.outputDir = ExeDir();") == std::string::npos &&
    configCpp.find("cfg.outputDir = internal::HelperExeDir()") == std::string::npos &&
    "Blank OutputDir must not fall back to the bare helper exe directory anymore.");
  return 0;
}
