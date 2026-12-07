#include <cassert>
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <string>

#include "SourceGuardTestUtils.h"

using skydiag::tests::source_guard::AssertOrdered;
using skydiag::tests::source_guard::ExtractFunctionBody;
using skydiag::tests::source_guard::ReadAllText;
using skydiag::tests::source_guard::ReadSplitAwareText;

static void AssertContains(const std::string& haystack, const char* needle, const char* message)
{
  assert(haystack.find(needle) != std::string::npos && message);
}

static void Test_BinaryVersionCheckLooksForThePackagedNativeDll(const std::string& preflightSource)
{
  assert(
    preflightSource.find("candidate = pluginsDir / L\"SkyrimDiagWinUI\" / L\"app\" / siblingName;") !=
      std::string::npos &&
    "Preflight must look for the packaged Native DLL under Plugins/SkyrimDiagWinUI/app.");
}

int main()
{
  const std::filesystem::path repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();

  const auto preflightCpp = repoRoot / "helper" / "src" / "CompatibilityPreflight.cpp";
  const auto preflightHeader = repoRoot / "helper" / "src" / "CompatibilityPreflight.h";
  const auto helperMain = repoRoot / "helper" / "src" / "main.cpp";
  const auto helperIni = repoRoot / "dist" / "SkyrimDiagHelper.ini";
  const auto wctCapture = repoRoot / "helper" / "src" / "WctCapture.cpp";
  const auto hangCapture = repoRoot / "helper" / "src" / "HangCapture.cpp";
  const auto hangCaptureGuards = repoRoot / "helper" / "src" / "HangCapture.Guards.cpp";
  const auto hangCaptureExecute = repoRoot / "helper" / "src" / "HangCapture.Execute.cpp";
  const auto manualCapture = repoRoot / "helper" / "src" / "ManualCapture.cpp";
  const auto pssSnapshotCpp = repoRoot / "helper" / "src" / "PssSnapshot.cpp";
  const auto pssSpikeDoc = repoRoot / "docs" / "spikes" / "pss-snapshot-evaluation.md";

  assert(std::filesystem::exists(preflightCpp) && "helper/src/CompatibilityPreflight.cpp not found");
  assert(std::filesystem::exists(preflightHeader) && "helper/src/CompatibilityPreflight.h not found");
  assert(std::filesystem::exists(helperMain) && "helper/src/main.cpp not found");
  assert(std::filesystem::exists(helperIni) && "dist/SkyrimDiagHelper.ini not found");
  assert(std::filesystem::exists(wctCapture) && "helper/src/WctCapture.cpp not found");
  assert(std::filesystem::exists(hangCapture) && "helper/src/HangCapture.cpp not found");
  assert(std::filesystem::exists(hangCaptureGuards) && "helper/src/HangCapture.Guards.cpp not found");
  assert(std::filesystem::exists(hangCaptureExecute) && "helper/src/HangCapture.Execute.cpp not found");
  assert(std::filesystem::exists(manualCapture) && "helper/src/ManualCapture.cpp not found");
  assert(std::filesystem::exists(pssSnapshotCpp) && "helper/src/PssSnapshot.cpp not found");
  assert(std::filesystem::exists(pssSpikeDoc) && "docs/spikes/pss-snapshot-evaluation.md not found");

  const auto preflightCppText = ReadAllText(preflightCpp);
  Test_BinaryVersionCheckLooksForThePackagedNativeDll(preflightCppText);
  {
    // The checks are built by helpers defined in the same file, so their IDs
    // stay in the source even if a call drops out: pin the call sequence too.
    const auto runBody = ExtractFunctionBody(preflightCppText, "void RunPreflightChecks(");
    const char* const sequence[] = {
      "AppendCrashLoggerHotkeyCheck(pluginsDir, cfg, checks);",
      "AppendSymbolChecks(symbolHealth, cfg, checks);",
      "AppendSlotLimitCheck(pluginScan, checks);",
      "AppendIncompatibleModCheck(moduleNames, checks);",
      "AppendBinaryVersionCheck(pluginsDir, checks);",
      "AppendAddressLibraryCheck(proc, checks);",
      "WritePreflightJson(",
    };
    for (std::size_t i = 0; i + 1 < std::size(sequence); ++i) {
      AssertOrdered(runBody, sequence[i], sequence[i + 1], "RunPreflightChecks must run every check, then write the JSON, in order.");
    }
  }
  const auto helperMainText = ReadSplitAwareText(helperMain);
  const auto helperIniText = ReadAllText(helperIni);
  const auto wctCaptureText = ReadAllText(wctCapture);
  const auto hangCaptureText =
    ReadAllText(hangCapture) +
    ReadAllText(hangCaptureGuards) +
    ReadAllText(hangCaptureExecute);
  const auto manualCaptureText = ReadAllText(manualCapture);
  const auto pssSnapshotCppText = ReadAllText(pssSnapshotCpp);

  AssertContains(
    preflightCppText,
    "SkyrimDiagPreflight",
    "Compatibility preflight must write schema-tagged output.");
  AssertContains(
    preflightCppText,
    "SkyrimDiag_Preflight.json",
    "Compatibility preflight must emit SkyrimDiag_Preflight.json.");
  AssertContains(
    preflightCppText,
    "CRASH_LOGGER_CONFLICT",
    "Preflight must include crash-logger conflict checks.");
  AssertContains(
    preflightCppText,
    "CRASH_LOGGER_HOTKEY_COLLISION",
    "Preflight must warn when Crash Logger's thread dump hotkey fires on the manual capture hotkey.");
  AssertContains(
    preflightCppText,
    "CheckCrashLoggerThreadDumpHotkey(pluginsDir, cfg.manualCaptureHotkey)",
    "The hotkey collision check must read CrashLogger.ini beside the DLL against the configured hotkey.");
  AssertContains(
    manualCaptureText,
    "CrashLoggerHotkeyCollisionWarning(",
    "A manual capture must log the Crash Logger hotkey collision warning.");
  AssertContains(
    helperIniText,
    "ManualCaptureHotkey=Ctrl+Shift+Backspace",
    "Helper ini must expose the manual capture hotkey with its default.");
  AssertContains(
    helperMainText,
    "RunCompatibilityPreflight(",
    "Helper main loop must run compatibility preflight at startup.");
  // Review M13: the preflight runs before monitoring starts; an exception out
  // of it ended the helper before any capture.
  AssertContains(
    preflightCppText,
    "  try {\n    RunPreflightChecks(cfg, proc, outBase);\n  } catch (const std::exception& ex) {",
    "Compatibility preflight must run its checks inside an exception guard.");
  AssertContains(
    preflightCppText,
    "} catch (...) {\n    AppendLogLine(outBase, L\"Compatibility preflight failed; monitoring continues without it.\");",
    "Compatibility preflight must also swallow non-standard exceptions.");
  assert(
    preflightCppText.find("std::filesystem::exists(candidate))") == std::string::npos &&
    preflightCppText.find("std::filesystem::exists(dir / n))") == std::string::npos &&
    "Preflight existence checks must use the non-throwing error_code overload.");
  AssertContains(
    helperIniText,
    "EnableCompatibilityPreflight",
    "Helper ini must include compatibility preflight toggle.");
  AssertContains(
    wctCaptureText,
    "RegisterWaitChainCOMCallback",
    "WCT capture must register COM callback when available.");
  AssertContains(
    wctCaptureText,
    "comCallbackRegistered",
    "WCT output must include COM callback registration status.");

  AssertContains(
    preflightCppText,
    "FULL_PLUGIN_SLOT_LIMIT",
    "Preflight must warn when non-ESL plugin count approaches 254 limit.");
  AssertContains(
    preflightCppText,
    "slot-limit check is approximate",
    "Preflight must downgrade full-slot warnings when plugin slot classification is incomplete.");
  AssertContains(
    preflightCppText,
    "KNOWN_INCOMPATIBLE_COMBO",
    "Preflight must check known incompatible mod combinations.");
  AssertContains(
    preflightCppText,
    "DBGHELP_RUNTIME",
    "Preflight must report dbghelp runtime health.");
  AssertContains(
    preflightCppText,
    "dbghelp.dll",
    "Preflight must inspect the effective dbghelp.dll runtime.");
  AssertContains(
    preflightCppText,
    "MSDIA_RUNTIME",
    "Preflight must report DIA runtime availability.");
  AssertContains(
    preflightCppText,
    "msdia140.dll",
    "Preflight must inspect msdia140.dll availability.");
  AssertContains(
    preflightCppText,
    "SYMBOL_PATH_HEALTH",
    "Preflight must report symbol search path health.");
  AssertContains(
    preflightCppText,
    "SYMBOL_CACHE_HEALTH",
    "Preflight must report symbol cache health.");
  AssertContains(
    preflightCppText,
    "BINARY_VERSION_CONSISTENCY",
    "Preflight must verify SkyrimDiag sibling binary versions match.");
  AssertContains(
    preflightCppText,
    "ADDRESS_LIBRARY_PRESENT",
    "Preflight must check whether the Address Library database for the running game version is present.");
  AssertContains(
    preflightCppText,
    "GameAddressLibraryBytes(proc.pid)",
    "Preflight must reuse the shared Address Library resolver for ADDRESS_LIBRARY_PRESENT.");
  AssertContains(
    helperIniText,
    "EnablePssSnapshotForFreeze",
    "Helper ini must expose the opt-in PSS snapshot freeze toggle.");
  AssertContains(
    pssSnapshotCppText,
    "PssCaptureSnapshot",
    "PSS spike helper must call PssCaptureSnapshot.");
  AssertContains(
    pssSnapshotCppText,
    "PssFreeSnapshot",
    "PSS spike helper must release snapshots with PssFreeSnapshot.");
  AssertContains(
    ReadAllText(repoRoot / "helper" / "src" / "FreezeCapture.cpp"),
    "TryCapturePssSnapshotForFreeze",
    "The shared freeze capture must attempt a PSS snapshot through the shared helper.");
  AssertContains(
    hangCaptureText,
    "CaptureFreezeDumpAndWct(",
    "Hang capture must take its dump through the shared freeze capture.");
  AssertContains(
    manualCaptureText,
    "CaptureFreezeDumpAndWct(",
    "Manual capture must take its dump through the shared freeze capture.");

  return 0;
}
