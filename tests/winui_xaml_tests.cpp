#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>

#include "SourceGuardTestUtils.h"

static std::string ReadAllText(const std::filesystem::path& path)
{
  std::ifstream in(path, std::ios::in | std::ios::binary);
  assert(in && "Failed to open file");
  std::ostringstream ss;
  ss << in.rdbuf();
  const auto raw = ss.str();
  std::string normalized;
  normalized.reserve(raw.size());
  for (std::size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '\r' && i + 1 < raw.size() && raw[i + 1] == '\n') {
      continue;
    }
    normalized.push_back(raw[i]);
  }
  return normalized;
}

static std::string ReadMainWindowViewModelText(const std::filesystem::path& repoRoot)
{
  std::ostringstream ss;
  ss << ReadAllText(repoRoot / "dump_tool_winui" / "MainWindowViewModel.cs");
  ss << ReadAllText(repoRoot / "dump_tool_winui" / "MainWindowViewModel.Artifacts.cs");
  ss << ReadAllText(repoRoot / "dump_tool_winui" / "MainWindowViewModel.DumpDiscovery.cs");
  ss << ReadAllText(repoRoot / "dump_tool_winui" / "MainWindowViewModel.Recommendations.cs");
  ss << ReadAllText(repoRoot / "dump_tool_winui" / "MainWindowViewModel.Candidates.cs");
  ss << ReadAllText(repoRoot / "dump_tool_winui" / "MainWindowViewModel.ShareText.cs");
  return ss.str();
}

static std::string ReadMainWindowCodeBehindText(const std::filesystem::path& repoRoot)
{
  std::ostringstream ss;
  ss << ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml.cs");
  ss << ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.Localization.cs");
  ss << ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.DumpDiscovery.cs");
  ss << ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.Analysis.cs");
  ss << ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.Triage.cs");
  ss << ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.Layout.cs");
  return ss.str();
}

static void RequireContains(const std::string& haystack, const char* needle, const char* message)
{
  if (haystack.find(needle) == std::string::npos) {
    std::cerr << message << '\n';
    std::exit(1);
  }
}

static void RequireNotContains(const std::string& haystack, const char* needle, const char* message)
{
  if (haystack.find(needle) != std::string::npos) {
    std::cerr << message << '\n';
    std::exit(1);
  }
}

static std::string GetNamedElementTag(const std::string& xaml, const char* name)
{
  const auto attribute = std::string("x:Name=\"") + name + '"';
  RequireContains(xaml, attribute.c_str(), name);
  const auto namePos = xaml.find(attribute);
  const auto start = xaml.rfind('<', namePos);
  const auto end = xaml.find('>', namePos);
  assert(start != std::string::npos && end != std::string::npos);
  return xaml.substr(start, end - start + 1);
}

static void TestMainWindowHasCorrelationBadge()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();

  const auto xaml = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml");
  assert(xaml.find("CorrelationBadge") != std::string::npos);

  const auto cs = ReadMainWindowCodeBehindText(repoRoot);
  assert(cs.find("CorrelationBadge") != std::string::npos);

  const auto summary = ReadAllText(repoRoot / "dump_tool_winui" / "AnalysisSummary.cs");
  assert(summary.find("HistoryCorrelationCount") != std::string::npos);
  assert(summary.find("is_snapshot_like") != std::string::npos);
  assert(summary.find("is_hang_like") != std::string::npos);
  assert(summary.find("is_crash_like") != std::string::npos);
}

static void TestMainWindowHasTroubleshootingSection()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();

  const auto xaml = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml");
  const auto steps = xaml.find("x:Name=\"RawDataDiagnosticsPanel\"");
  const auto callstack = xaml.find("x:Name=\"RawDataCallstackPanel\"");
  assert(steps != std::string::npos && callstack != std::string::npos && steps < callstack);
  const auto stepPanel = xaml.substr(steps, callstack - steps);
  RequireContains(stepPanel, "x:Name=\"TroubleshootingCard\"", "Troubleshooting must live under Raw Data diagnostics.");
  RequireContains(stepPanel, "x:Name=\"TroubleshootingList\"", "Troubleshooting must keep its guidance list.");

  const auto cs = ReadMainWindowCodeBehindText(repoRoot);
  assert(cs.find("TroubleshootingSteps") != std::string::npos || cs.find("troubleshooting_steps") != std::string::npos);

  const auto summary = ReadAllText(repoRoot / "dump_tool_winui" / "AnalysisSummary.cs");
  assert(summary.find("TroubleshootingSteps") != std::string::npos);
}

static void TestMainWindowHasTriageReviewEditor()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();

  const auto xaml = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml");
  skydiag::tests::source_guard::AssertOrdered(xaml, "x:Name=\"RawDataReviewPanel\"", "x:Name=\"ReviewFeedbackCard\"",
    "Review feedback must live under its own Raw Data tab.");
  assert(xaml.find("ReviewStatusComboBox") != std::string::npos && "Review status selector missing in XAML");
  assert(xaml.find("ReviewStatusConfirmedItem") != std::string::npos && "Confirmed review status option missing in XAML");
  assert(xaml.find("ReviewStatusTriagedItem") != std::string::npos && "Triaged review status option missing in XAML");
  assert(xaml.find("ReviewStatusDoneItem") != std::string::npos && "Done review status option missing in XAML");
  assert(xaml.find("SaveTriageButton") != std::string::npos && "Save triage button missing in XAML");
  assert(xaml.find("GroundTruthModBox") != std::string::npos && "Ground truth mod field missing in XAML");
  assert(xaml.find("ReviewNotesBox") != std::string::npos && "Review notes field missing in XAML");

  const auto cs = ReadMainWindowCodeBehindText(repoRoot);
  assert(cs.find("SaveTriageButton_Click") != std::string::npos && "Save triage click handler missing");
  assert(cs.find("PopulateTriageEditor") != std::string::npos && "Triage editor population logic missing");
  assert(cs.find("DescribeReviewStatus") != std::string::npos && "Review status formatter missing");

  const auto summary = ReadAllText(repoRoot / "dump_tool_winui" / "AnalysisSummary.cs");
  assert(summary.find("Triage = ParseTriage") != std::string::npos && "AnalysisSummary must load triage fields");

  const auto store = ReadAllText(repoRoot / "dump_tool_winui" / "SummaryTriageStore.cs");
  assert(store.find("SaveAsync") != std::string::npos && "Summary triage save helper missing");
  assert(store.find("HasReviewContent") != std::string::npos && "Summary triage review-content helper missing");
  assert(store.find("\"confirmed\" => \"confirmed\"") != std::string::npos && "Legacy review status values must round-trip");
  assert(store.find("\"ground_truth_mod\"") != std::string::npos && "Summary triage save helper must persist ground_truth_mod");
}

static void TestMainWindowHasCrashLoggerFirstReadingPath()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();

  const auto xaml = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml");
  RequireContains(xaml, "CrashLoggerContextCard", "Triage surface must show a dedicated CrashLogger-first context card.");
  RequireContains(xaml, "CrashContextCard", "Fault-module details should live in a lower-priority crash-context card.");
  RequireContains(xaml, "ConflictCandidatesPanel", "Conflicting candidates should be rendered in their own comparison block.");
  RequireContains(xaml, "RecommendationGroupsPanel", "Recommendations should be grouped by action type, not only shown as a flat list.");
  RequireContains(xaml, "Do This Now", "Grouped recommendation UI must expose an immediate-action heading.");
  RequireContains(xaml, "Recapture or Compare", "Grouped recommendation UI must expose a recapture/compare heading.");

  const auto vm = ReadMainWindowViewModelText(repoRoot);
  RequireContains(vm, "CrashLoggerContextSummary", "View model must expose a CrashLogger-first context summary.");
  RequireContains(vm, "CrashContextSummary", "View model must expose a lower-priority crash context summary.");
  RequireContains(vm, "RecommendationGroups", "View model must expose grouped recommendations.");
  RequireContains(vm, "BuildRecommendationGroups", "View model must build grouped recommendations.");
  RequireContains(vm, "BuildConflictComparisonRows", "View model must build conflict comparison rows.");
}

static void TestMainWindowCrashLoggerFrameFirstWordingAlignment()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();

  const auto xaml = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml");
  RequireContains(xaml, "CrashLogger-first reading path", "UI must keep the CrashLogger-first reading-path section aligned.");

  const auto localization = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.Localization.cs");
  RequireContains(localization, "CrashLogger context", "CrashLogger-first quick label must remain visible.");

  const auto vm = ReadMainWindowViewModelText(repoRoot);
  RequireContains(vm, "Crash Logger frame", "CrashLogger-first wording must align with the stronger frame-first CTD output.");
  RequireContains(vm, "DLL guidance", "Frame-backed DLL guidance should be reflected in the WinUI reading path copy.");
}

static void TestMainWindowCrashLoggerExpandedFixtureWordingAlignment()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();

  const auto summary = ReadAllText(repoRoot / "dump_tool_winui" / "AnalysisSummary.cs");
  RequireContains(
    summary,
    "ReadInt32(crashLoggerNode, \"frame_signal_strength\")",
    "WinUI summary loader must keep consuming Crash Logger frame signal strength.");
  RequireContains(
    summary,
    "CrashLoggerDirectFaultModule = ReadString(crashLoggerNode, \"direct_fault_module\")",
    "WinUI summary loader must keep consuming direct DLL fault modules.");
  RequireContains(
    summary,
    "CrashLoggerFirstActionableProbableModule = ReadString(crashLoggerNode, \"first_actionable_probable_module\")",
    "WinUI summary loader must keep consuming first actionable probable DLL modules.");
  RequireContains(
    summary,
    "CrashLoggerProbableStreakModule = ReadString(crashLoggerNode, \"probable_streak_module\")",
    "WinUI summary loader must keep consuming probable streak DLL modules.");
  RequireContains(
    summary,
    "CrashLoggerDirectFaultEligible = ReadBool(crashLoggerNode, \"direct_fault_eligible\")",
    "WinUI must parse actionable eligibility separately from raw Crash Logger observations.");
  RequireContains(
    summary,
    "HasCrashLoggerFrameEligibilityMetadata = hasCrashLoggerFrameEligibilityMetadata",
    "WinUI must distinguish legacy summaries from eligibility-aware summaries.");

  const auto vm = ReadMainWindowViewModelText(repoRoot);
  RequireContains(
    vm,
    "IsCrashLoggerDirectFaultActionable(summary)",
    "Frame-first wording must be gated by actionable eligibility.");
  RequireContains(
    vm,
    "not promoted as a causal candidate",
    "Ineligible raw frames must be labeled as observations rather than causes.");
  RequireContains(
    vm,
    "LegacyCrashLoggerFrameCandidateMatches",
    "Legacy frame summaries must require candidate-level module evidence instead of reusing aggregate strength.");
  RequireNotContains(
    vm,
    "!summary.HasCrashLoggerFrameEligibilityMetadata && summary.CrashLoggerFrameSignalStrength > 0",
    "Legacy aggregate strength must not make every raw frame actionable.");
  RequireContains(
    vm,
    "Crash Logger frame first probable DLL frame",
    "Expanded WinUI wording must keep first probable DLL frame guidance.");
  RequireContains(
    vm,
    "Crash Logger frame first probable frame streak x",
    "Expanded WinUI wording must keep probable streak guidance.");
  RequireContains(
    vm,
    "DLL guidance conflict",
    "Expanded WinUI wording must keep DLL guidance conflict copy for disagreement cases.");
  RequireContains(
    vm,
    "Corroborated fault location",
    "Related Crash Logger frame plus same-event stack must be labeled as fault-location corroboration, not independent agreement.");
  RequireContains(
    vm,
    "상호 확인된 오류 위치",
    "Korean WinUI wording must distinguish fault-location corroboration from independent validation.");
  RequireContains(
    vm,
    "Crash Logger frame + first-chance",
    "Expanded WinUI wording must expose frame plus first-chance agreement when both support the DLL candidate.");
  RequireContains(
    vm,
    "Crash Logger frame + history",
    "Expanded WinUI wording must expose frame plus history agreement when repeated bucket evidence supports the DLL candidate.");
  RequireContains(
    vm,
    "Crash Logger frame + resource",
    "Expanded WinUI wording must expose frame plus resource agreement when nearby resource providers support the DLL candidate.");
  RequireContains(
    vm,
    "Tullius callstack first",
    "Expanded WinUI wording must expose standalone Tullius callstack-first guidance for strong stackwalk-backed candidates.");
  RequireContains(
    vm,
    "Tullius callstack: check",
    "Expanded WinUI wording must surface a standalone Tullius callstack next action for strong stackwalk-backed candidates.");
}

static void TestMainWindowShareTextUsesCrashLoggerReadingPath()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const auto shareText = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindowViewModel.ShareText.cs");

  RequireContains(
    shareText,
    "BuildCrashLoggerContextSummary(summary)",
    "Share text must reuse the CrashLogger-first reading path summary.");
  RequireContains(
    shareText,
    "BuildNextActionSummary(summary)",
    "Share text must reuse the next-action summary instead of picking a raw recommendation line.");
  RequireContains(
    shareText,
    "CrashLogger context: ",
    "Share text must label the CrashLogger-first reading path explicitly.");
  RequireContains(
    shareText,
    "Next action: ",
    "Share text must label the next action explicitly.");
  RequireContains(
    shareText,
    "유력 후보",
    "Korean fallback share text must describe an uncorroborated suspect as a candidate.");
  RequireNotContains(
    shareText,
    "\"유력 원인\"",
    "Korean fallback share text must not present a heuristic suspect as a confirmed cause.");
}

static void TestAnalyzePanelHasDumpDiscoveryFlow()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();

  const auto xaml = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml");
  RequireContains(xaml, "RecentDumpsCard", "Analyze/start screen must expose a recent-dumps discovery card.");
  RequireContains(xaml, "RecentDumpList", "Analyze/start screen must render discovered dumps in a list.");
  RequireContains(xaml, "ManageDumpFoldersButton", "Analyze/start screen must expose a folder-management entry point.");
  RequireContains(xaml, "RescanDumpsButton", "Analyze/start screen must expose a rescan action.");
  RequireContains(xaml, "DirectSelectDumpButton", "Analyze/start screen must keep a direct dump-selection action.");
  RequireContains(xaml, "MO2 overwrite", "Empty state guidance must directly mention MO2 overwrite.");
  RequireContains(xaml, "덤프 출력 위치", "Folder-management UX must use dump-output-location wording.");

  const auto vm = ReadMainWindowViewModelText(repoRoot);
  RequireContains(vm, "RecentDumps", "View model must expose recent dump items.");
  RequireContains(vm, "DumpSearchLocations", "View model must expose registered dump search locations.");
  RequireContains(vm, "DumpDiscoveryItem", "View model must define a recent-dump item model.");
  RequireContains(vm, "DumpSearchLocationItem", "View model must define a dump-search-location item model.");

  const auto cs = ReadMainWindowCodeBehindText(repoRoot);
  RequireContains(cs, "RefreshDiscoveredDumpsAsync", "Main window must refresh discovered dumps on startup and after folder changes.");
  RequireContains(cs, "AnalyzeRecentDump_Click", "Analyze/start screen must let users analyze a discovered dump directly.");
  RequireContains(cs, "ManageDumpFoldersButton_Click", "Folder-management entry point handler missing.");
  RequireContains(cs, "AddDumpSearchLocation_Click", "Folder-management UI must let users add dump search locations.");
  RequireContains(cs, "RemoveDumpSearchLocation_Click", "Folder-management UI must let users remove dump search locations.");

  const auto store = ReadAllText(repoRoot / "dump_tool_winui" / "DumpDiscoveryStore.cs");
  RequireContains(store, "RegisteredRoots", "Dump discovery store must persist registered search roots.");
  RequireContains(store, "LearnedRoots", "Dump discovery store must persist learned search roots.");
}

// The 2026-10-19 review's final pass: a failed or canceled re-analysis of the
// same dump keeps saving its review, and results arriving in the background
// do not replace an analysis status or failure.
static void TestWinUiKeepsSaveTargetAndAnalysisStatus()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();

  const auto analysis = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.Analysis.cs");
  const auto targetChanged = analysis.find("if (targetChanged)");
  const auto cleared = analysis.find("_currentSummaryPath = null;");
  RequireContains(analysis, "_currentSummaryPath = null;", "A new dump must drop the previous summary path.");
  if (targetChanged == std::string::npos || cleared < targetChanged ||
      analysis.find("_currentSummaryPath = null;", cleared + 1) != std::string::npos) {
    std::cerr << "The summary path is dropped only when the dump or output folder changed.\n";
    std::exit(1);
  }

  const auto window = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml.cs");
  RequireContains(window, "private void ShowBackgroundStatus(string statusAtStart, string message)",
    "Background results must go through one status rule.");
  const auto triage = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.Triage.cs");
  RequireContains(triage, "ShowBackgroundStatus(savingStatus, T(\"Failed to save review: \"",
    "A review save failure must not replace an analysis status.");
  RequireNotContains(triage, "StatusText.Text = T(\n                \"Review feedback saved to the summary JSON.\"",
    "A saved review must not replace an analysis status.");
  RequireNotContains(triage, "StatusText.Text = T(\n                        \"Review feedback saved for the previously selected dump: \"",
    "A review saved for another dump must not replace an analysis status.");
  const auto discovery = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.DumpDiscovery.cs");
  RequireContains(discovery, "ShowBackgroundStatus(statusAtStart, T(\"Dump discovery failed: \"",
    "A background dump scan failure must not replace an analysis status.");
}

static void TestDumpDiscoveryUsesOutputLocationsOnly()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();

  const auto service = ReadAllText(repoRoot / "dump_tool_winui" / "DumpDiscoveryService.cs");
  RequireContains(service, "SkyrimDiagHelper.ini", "Discovery service must inspect SkyrimDiagHelper.ini to infer the real output root.");
  RequireContains(service, "OutputDir", "Discovery service must honor SkyrimDiagHelper.ini OutputDir.");
  RequireContains(service, "overwrite", "Discovery service must infer MO2 overwrite when OutputDir is blank.");
  RequireContains(service, "Tullius Ctd Logs", "Discovery service must know the default output subfolder name.");
  RequireContains(service, "BuildDefaultOutputRoots", "Discovery service must build new and legacy blank-default roots explicitly.");
  RequireContains(
    service,
    "ResolveHelperDirectoryFromBaseDirectory",
    "Dump discovery must support the launcher layout where the real WinUI app lives under an app subfolder.");
  RequireContains(
    service,
    "string.Equals(baseInfo.Name, \"app\", StringComparison.OrdinalIgnoreCase)",
    "Dump discovery must step out of the app subfolder before looking for SkyrimDiagHelper.ini.");
  RequireContains(
    service,
    "Path.Combine(mo2BaseDirectory, \"overwrite\", \"SKSE\", \"Plugins\", \"Tullius Ctd Logs\")",
    "MO2 blank default should target the dedicated output subfolder.");
  RequireNotContains(service, "CrashDumps", "Generic CrashDumps fallback should not appear in output-root-only discovery.");
  RequireContains(
    service,
    "StartsWith(\"SkyrimDiag_Released_\", StringComparison.OrdinalIgnoreCase)",
    "Discovery must not list a released crash's held dump (or one a stopped helper left behind) as a crash.");
  RequireContains(
    service,
    "roots.AddRange(BuildOutputDirFallbackRoots(layout, isKorean));",
    "Discovery must also search the folders the helper falls back to when OutputDir cannot be written.");
  RequireContains(
    service,
    "candidates.Add(Path.Combine(layout.HelperDirectoryPath, DefaultOutputSubfolderName));",
    "The helper's first OutputDir fallback is the default folder next to it.");
  RequireContains(
    service,
    "candidates.Add(Path.Combine(localAppData, \"SkyrimDiag\", DefaultOutputSubfolderName));",
    "The helper's last OutputDir fallback is %LOCALAPPDATA%\\SkyrimDiag\\Tullius Ctd Logs.");
  RequireContains(
    service,
    "if (Directory.Exists(candidate))",
    "Fallback folders are listed only when they exist.");

  const auto cs = ReadMainWindowCodeBehindText(repoRoot);
  RequireContains(cs, "덤프 출력 위치", "User-facing copy must talk about dump output locations.");
  RequireContains(cs, "OutputDir", "Empty-state/help copy must mention OutputDir for custom output roots.");

  const auto store = ReadAllText(repoRoot / "dump_tool_winui" / "DumpDiscoveryStore.cs");
  RequireContains(store, "CrashDumps", "Store migration must recognize the legacy CrashDumps root.");
  RequireContains(store, "IsLegacyExcludedRoot", "Store must sanitize legacy non-output roots from persisted state.");

  RequireContains(service, "CanPromoteLearnedRoot", "Discovery service must gate learned-root promotion to supported output roots.");
  RequireContains(cs, "CanPromoteLearnedRoot", "Main window must not learn arbitrary direct-selected dump folders.");
}

static void TestWinUiConsumesRecaptureContext()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();

  const auto summary = ReadAllText(repoRoot / "dump_tool_winui" / "AnalysisSummary.cs");
  RequireContains(summary, "HasRecaptureEvaluation", "AnalysisSummary must expose recapture-evaluation presence.");
  RequireContains(summary, "RecaptureTriggered", "AnalysisSummary must expose recapture trigger state.");
  RequireContains(summary, "RecaptureTargetProfile", "AnalysisSummary must expose recapture target profile.");
  RequireContains(summary, "incident.recapture_evaluation", "AnalysisSummary must parse incident.recapture_evaluation.");

  const auto vm = ReadMainWindowViewModelText(repoRoot);
  RequireContains(vm, "ShowRecaptureContext", "View model must expose recapture-context visibility.");
  RequireContains(vm, "RecaptureContextTitle", "View model must expose recapture-context title.");
  RequireContains(vm, "RecaptureContextDetails", "View model must expose recapture-context details.");
  RequireContains(vm, "PopulateRecaptureContext", "View model must compute recapture context from summary metadata.");

  const auto xaml = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml");
  RequireContains(xaml, "RecaptureContextCard", "Recommendations area must render a dedicated recapture-context card.");
  RequireContains(xaml, "RecaptureContextTitleText", "Recapture context card must expose a title text element.");
  RequireContains(xaml, "RecaptureContextDetailsText", "Recapture context card must expose a detail text element.");

  const auto cs = ReadMainWindowCodeBehindText(repoRoot);
  RequireContains(cs, "RecaptureContextCard.Visibility", "Main window must toggle recapture context visibility when rendering.");
  RequireContains(cs, "RecaptureContextTitleText.Text", "Main window must render the recapture-context title.");
  RequireContains(cs, "RecaptureContextDetailsText.Text", "Main window must render the recapture-context details.");
}

static void TestWinUiUsesRepresentativeCandidateIdentifiers()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();

  const auto summary = ReadAllText(repoRoot / "dump_tool_winui" / "AnalysisSummary.cs");
  const auto parsing = ReadAllText(repoRoot / "dump_tool_winui" / "AnalysisSummary.Parsing.cs");
  RequireContains(parsing, "ReadString(item, \"primary_identifier\")", "AnalysisSummary must parse actionable candidate primary_identifier.");
  RequireContains(parsing, "ReadString(item, \"secondary_label\")", "AnalysisSummary must parse actionable candidate secondary_label.");
  RequireContains(summary, "string PrimaryIdentifier", "ActionableCandidateItem must expose primary_identifier.");
  RequireContains(summary, "string SecondaryLabel", "ActionableCandidateItem must expose secondary_label.");

  const auto vm = ReadMainWindowViewModelText(repoRoot);
  RequireContains(vm, "candidate.PrimaryIdentifier", "WinUI titles must prefer the representative primary identifier.");
  RequireContains(vm, "candidate.SecondaryLabel", "WinUI subordinate text must retain the secondary label.");
}

static void TestWinUiRawDataTextBoxesExposeScrollbars()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const auto xaml = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml");

  const auto wct = GetNamedElementTag(xaml, "WctTextBox");
  RequireContains(wct, "IsReadOnly=\"True\" AcceptsReturn=\"True\" TextWrapping=\"NoWrap\"",
    "WCT must remain selectable read-only JSON with no wrapping.");
  RequireContains(wct, "ScrollViewer.HorizontalScrollBarVisibility=\"Auto\"", "WCT must expose horizontal scrolling.");
  RequireContains(wct, "ScrollViewer.VerticalScrollBarVisibility=\"Auto\"", "WCT must expose vertical scrolling.");
  const auto report = GetNamedElementTag(xaml, "ReportTextBox");
  RequireContains(report, "IsReadOnly=\"True\" AcceptsReturn=\"True\" TextWrapping=\"Wrap\"",
    "The full report must remain selectable read-only text with wrapping.");
  RequireContains(report, "ScrollViewer.HorizontalScrollBarVisibility=\"Disabled\"", "Horizontal scrolling must be disabled for the report.");
  RequireContains(report, "ScrollViewer.VerticalScrollBarVisibility=\"Auto\"", "The report must expose vertical scrolling.");
  for (const auto* box : { &wct, &report }) {
    RequireContains(*box, "FontFamily=\"Cascadia Code\"", "Raw data text boxes must use the code font.");
    RequireContains(*box, "Background=\"{ThemeResource CodeSurfaceBrush}\"", "Raw data text boxes must use the recessed code surface.");
  }
}

static void TestWinUiUsesAvailableWidthAndStacksQuickCards()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const auto xaml = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml");

  RequireContains(
    xaml,
    "x:Name=\"RootScrollViewer\"\n          HorizontalContentAlignment=\"Stretch\"",
    "Root scroll content must stretch into the available window width.");
  RequireContains(
    xaml,
    "x:Name=\"RootContentGrid\"\n              MaxWidth=\"1240\"",
    "Root content must retain the bounded wide layout while using available width.");
  const auto contentGrid = xaml.substr(xaml.find("x:Name=\"RootContentGrid\""));
  RequireNotContains(contentGrid.substr(0, contentGrid.find('>')), "MinWidth=",
    "Narrow layout must not force a desktop minimum width.");
  RequireContains(xaml, "x:Name=\"QuickSummaryGrid\"", "Quick-summary grid must remain addressable by adaptive layout code.");
  RequireContains(xaml, "x:Name=\"EvidenceAgreementCard\"", "Evidence agreement card must be named for narrow stacking.");
  RequireContains(xaml, "x:Name=\"NextActionCard\"", "Next-action card must be named for narrow stacking.");

  const auto cs = ReadMainWindowCodeBehindText(repoRoot);
  RequireContains(cs, "if (width < 1100)", "Use the agreed narrow-window breakpoint.");
  RequireContains(cs, "RootScrollViewer.ViewportWidth", "Adaptive layout must size content from the real scroll viewport.");
  RequireContains(cs, "RootContentGrid.Width = Math.Min(availableContentWidth, maxContentWidth)", "Adaptive layout must explicitly fill the available viewport up to its maximum width.");
  RequireContains(cs, "Grid.SetRow(EvidenceAgreementCard, narrow ? 1 : 0)", "Narrow layout must stack evidence agreement below CrashLogger context.");
  RequireContains(cs, "Grid.SetRow(NextActionCard, narrow ? 2 : 0)", "Narrow layout must stack next action below evidence agreement.");
  RequireContains(cs, "Grid.SetRow(QuickAnswerWhyBox, showBoth && !twoColumns ? 1 : 0)", "Narrow layout must stack the plain-language explanations.");
}

static void TestWinUiUsesFocusedEmptyStates()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const auto xaml = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml");

  RequireContains(xaml, "x:Name=\"TriageEmptyStateCard\"", "Triage must show a focused pre-analysis empty state.");
  GetNamedElementTag(xaml, "RawDataEmptyStateCard");
  GetNamedElementTag(xaml, "RawDataFileStatusCard");
  for (const auto* name : { "RawDataResultContent", "WctCard", "ReportCard", "RawDataRetryButton" }) {
    RequireContains(GetNamedElementTag(xaml, name), "Visibility=\"Collapsed\"", "Result controls must start collapsed.");
  }

  const auto cs = ReadMainWindowCodeBehindText(repoRoot);
  RequireContains(cs, "SetAnalysisContentVisibility(false)", "Main window must start with analysis-result cards hidden.");
  RequireContains(cs, "SetAnalysisContentVisibility(true)", "Successful analysis must reveal analysis-result cards.");
  RequireContains(cs, "RawDataEmptyStateCard.Visibility = hasAnalysis ? Visibility.Collapsed : Visibility.Visible;",
    "The empty state must only be shown before analysis.");
  RequireContains(cs, "RawDataResultContent.Visibility = hasAnalysis ? Visibility.Visible : Visibility.Collapsed;",
    "Technical panels must be available for any analyzed result, even without report files.");
  const auto artifacts = skydiag::tests::source_guard::ExtractFunctionBody(cs, "private void UpdateRawDataFileStatus(");
  RequireContains(artifacts, "_rawDataArtifacts?.HasReport == true", "Report visibility must follow real artifact availability.");
  RequireContains(artifacts, "_rawDataArtifacts?.HasWct == true", "WCT visibility must follow real artifact availability.");
  RequireContains(artifacts, "RawDataFileStatusCard.Visibility = RawDataReportGrid.Visibility == Visibility.Visible",
    "No file status message should occupy space alongside existing artifacts.");
  const auto status = skydiag::tests::source_guard::ExtractFunctionBody(cs, "private void ApplyRawDataFileStatusText(");
  RequireContains(status, "_vm.GetRawDataEmptyText(_rawDataStatus.State, _rawDataStatus.ErrorMessage)",
    "The status card must show deferred loading or failure details.");
  RequireContains(status, "RawDataRetryButton.Visibility = _rawDataStatus.State == RawDataLoadState.Failed",
    "Retry must be available when the deferred artifact read fails.");
  RequireContains(GetNamedElementTag(xaml, "RawDataRetryButton"), "Click=\"RawDataRetryButton_Click\"",
    "Retry must invoke the deferred artifact read.");
  const auto vm = ReadMainWindowViewModelText(repoRoot);
  RequireContains(vm, "public bool HasReport", "Advanced artifacts must record report availability.");
  RequireContains(vm, "public bool HasWct", "Advanced artifacts must record WCT availability.");
}

static void TestWinUiKoreanStaticCopyIsLocalized()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const auto localization = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.Localization.cs");
  RequireContains(localization, "준비됨.", "Korean UI must localize the idle status.");
  RequireContains(localization, "문제 해결 절차", "Korean UI must localize the troubleshooting title.");
  RequireContains(localization, "원시 데이터 · 기술 상세", "Korean UI must localize the Raw Data section title.");

  const auto cs = ReadMainWindowCodeBehindText(repoRoot);
  RequireContains(cs, "SkyrimDiagDumpToolNative.dll을 SkyrimDiagDumpToolWinUI.exe 옆에서 찾지 못했습니다.", "Korean UI must localize the missing-native startup warning.");

  const auto vm = ReadMainWindowViewModelText(repoRoot);
  RequireContains(vm, "Tullius 콜스택 첫 후보", "Korean candidate copy must localize the Tullius callstack-first label.");
  RequireContains(vm, "DLL 점검 안내", "Korean recommendation copy must localize DLL guidance.");
  RequireContains(vm, "Crash Logger 직접 오류 프레임", "Korean candidate copy must localize the direct-fault frame label.");
  RequireNotContains(vm, "_isKorean ? \"Tullius callstack\"", "Korean share text must not use the English callstack label.");
  RequireContains(vm, "\"first_chance_context\" => T(", "Candidate families must name the first-chance context family.");
}

// Cells and worldspaces only say where the player was: like the native
// analyzer, the viewer never shows their plugin as the culprit, and freeze
// guidance about the main thread is an action to take now.
// The blackbox card counts the whole log, not the 200 lines it shows, and
// dump discovery does not cut the newest dumps before sorting by time.
static void TestWinUiCountsAllEventsAndKeepsNewestDumps()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const auto vm = ReadMainWindowViewModelText(repoRoot);
  RequireContains(vm, "data.EventCount = totalEvents;", "Event count must be the whole blackbox log.");
  RequireNotContains(vm, "data.EventCount = data.EventLines.Count;", "Event count must not be the 200-line tail size.");
  const auto discovery = ReadAllText(repoRoot / "dump_tool_winui" / "DumpDiscoveryService.cs");
  RequireNotContains(discovery, "maxFiles: 96", "Discovery must not cut dumps (name order, oldest first) before sorting.");
}

static void TestWinUiSkipsLocationRefsAndGroupsFreezeActions()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const auto summary = ReadAllText(repoRoot / "dump_tool_winui" / "AnalysisSummary.cs");
  RequireContains(summary, "public bool IsLocation", "Crash Logger refs must know whether they are a location.");
  RequireContains(summary, "CrashLoggerPairingAmbiguous ? null : CrashLoggerRefs.FirstOrDefault(r => !r.IsLocation)",
    "The culprit ref skips locations and an ambiguous pairing.");
  RequireContains(summary, "(crashLoggerPairingAmbiguous ? null : crashLoggerRefs.FirstOrDefault(r => !r.IsLocation)?.EspName)",
    "The inferred mod skips locations and an ambiguous pairing.");
  RequireContains(summary, "ReadBool(pairingNode, \"ambiguous\")", "The viewer must read crash_logger.pairing.ambiguous.");
  const auto vm = ReadMainWindowViewModelText(repoRoot);
  RequireNotContains(vm, "CrashLoggerRefs[0]", "Culprit displays must go through CulpritRef.");
  // ADR-0018: the analyzer's recommendation_classes decide the section; the
  // tag matching below only places lines of summaries written before it.
  RequireContains(summary, "\"recommendation_classes\"", "The viewer must read the analyzer's recommendation classes.");
  RequireContains(vm, "ResolveRecommendationGroup(recommendation, i < classes.Count ? classes[i] : null)",
    "Recommendation sections must follow recommendation_classes when the summary has them.");
  RequireContains(vm, "StartsWith(\"[메인 스레드]\"", "Main-thread freeze guidance belongs to Do This Now.");
  RequireContains(vm, "StartsWith(\"[Modal 대화상자]\"", "Modal dialog guidance belongs to Do This Now.");
  RequireContains(vm, "StartsWith(\"[동기화 정지]\"", "Synchronization stall guidance belongs to Do This Now.");
}

static void TestReviewFeedbackFollowsPrimaryGuidance()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const auto xaml = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml");

  const auto crashContext = xaml.find("x:Name=\"CrashContextCard\"");
  const auto recommendations = xaml.find("x:Name=\"NextStepsSectionTitleText\"");
  const auto reviewFeedback = xaml.find("x:Name=\"ReviewFeedbackCard\"");
  if (crashContext == std::string::npos || recommendations == std::string::npos ||
      reviewFeedback == std::string::npos || !(crashContext < recommendations && recommendations < reviewFeedback)) {
    std::cerr << "Review feedback must follow crash context and recommended actions in the reading order.\n";
    std::exit(1);
  }
}

static void TestWinUiRootScrollViewerKeepsStableVerticalScrollbarWidth()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const auto xaml = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml");

  RequireContains(
    xaml,
    "VerticalScrollBarVisibility=\"Visible\"",
    "Root scroll viewer must reserve vertical scrollbar width to prevent Triage layout shifts.");
}

// Players read the first card: the quick answer leads the analysis view,
// above the technical summary sentence, and starts hidden.
static void TestWinUiShowsQuickAnswerFirst()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const auto xaml = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml");
  const auto card = xaml.find("x:Name=\"QuickAnswerCard\"");
  const auto summaryCard = xaml.find("x:Name=\"SummarySentenceCard\"");
  if (card == std::string::npos || summaryCard == std::string::npos || card > summaryCard) {
    std::cerr << "The quick answer card must come before the summary sentence card.\n";
    std::exit(1);
  }
  RequireContains(xaml, "x:Name=\"QuickAnswerCard\"\n                      Visibility=\"Collapsed\"",
    "The quick answer card must start collapsed.");
  RequireContains(xaml, "x:Name=\"QuickAnswerHeadlineText\"", "Quick answer headline text.");
  RequireContains(xaml, "x:Name=\"QuickAnswerActionText\"", "Quick answer action text.");
  RequireContains(xaml, "x:Name=\"QuickAnswerWhyText\"", "Quick answer doubt text.");
  RequireContains(xaml, "x:Name=\"QuickAnswerHowText\"", "Quick answer how-it-crashed text (ADR-0019).");

  const auto cs = ReadMainWindowCodeBehindText(repoRoot);
  RequireContains(cs, "QuickAnswerCard.Visibility = _vm.HasQuickAnswer", "Rendering must show the card only with a quick answer.");
  RequireContains(cs, "T(\"Most likely mod\", \"원인일 가능성이 높은 모드\")", "The mod lead label must be localized.");
  RequireContains(cs, "T(\"Suspected cause\", \"의심되는 원인\")", "The cause label must be localized.");
  RequireContains(cs, "T(\"What happened\", \"발생한 상황\")", "The incident label must be localized.");
  RequireContains(cs, "QuickAnswerFallbackText.Text = _vm.SummarySentence", "Older summaries must keep a visible fallback.");
  const auto readSaved = skydiag::tests::source_guard::ExtractFunctionBody(cs, "ReadSavedAnalysisAsync(");
  RequireContains(readSaved, "SavedAnalysis.Read(", "The viewer must use the tested saved-summary selection.");
  RequireContains(readSaved, "typeof(MainWindow).Assembly.GetName().Version", "Use the installed viewer version.");
  RequireContains(readSaved, "NativeAnalyzerBridge.AnalyzerBuild", "Use the installed native analyzer build.");
  const auto initialLoad = skydiag::tests::source_guard::ExtractFunctionBody(cs, "private async Task<bool> TryLoadExistingAnalysisAsync(");
  RequireContains(initialLoad, "await ReadSavedAnalysisAsync(", "Initial loading must use the same disk selection as fallback.");

  const auto vm = ReadMainWindowViewModelText(repoRoot);
  RequireContains(vm, "BuildQuickAnswerLines(summary)", "Share texts must start from the quick answer lines.");
  const auto parsing = ReadAllText(repoRoot / "dump_tool_winui" / "AnalysisSummary.Parsing.cs");
  RequireContains(parsing, "\"quick_answer\"", "The viewer must read the summary's quick_answer object.");
}

void TestWinUiAnalysisCancellationAndRootNormalizationGuards()
{
  const std::filesystem::path repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const auto analysisCs = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.Analysis.cs");
  assert(
    analysisCs.find("_analysisCts?.Dispose();") == std::string::npos &&
    "AnalyzeAsync must not dispose the previous CTS while its invocation is still unwinding.");
  RequireContains(
    analysisCs,
    "bool IsCurrentAnalysis() => ReferenceEquals(_analysisCts, analysisCts);",
    "AnalyzeAsync must guard post-await UI updates against stale superseded invocations.");
  // A saved analysis that had to be redone is shown when the new one gives no
  // result, and never over a new result.
  const auto analyzeStart = analysisCs.find("private async Task AnalyzeAsync(");
  const auto analyzeEnd = analysisCs.find("private void RenderSummary(", analyzeStart);
  assert(analyzeStart != std::string::npos && analyzeEnd != std::string::npos);
  const auto analyzeBody = analysisCs.substr(analyzeStart, analyzeEnd - analyzeStart);
  RequireNotContains(analyzeBody, "SetBusy(false, T(\"Analysis canceled.\"",
    "A canceled analysis must fall back to the saved one.");
  RequireNotContains(analyzeBody, "SetBusy(false, T(\"Analysis failed: \"",
    "A failed analysis must fall back to the saved one.");
  const auto fallback = skydiag::tests::source_guard::ExtractFunctionBody(analysisCs, "private async Task EndWithoutResultAsync(");
  const auto alreadyShown = skydiag::tests::source_guard::ExtractFunctionBody(fallback, "if (_vm.CurrentSummary is not null)");
  RequireContains(alreadyShown, "return;",
    "Keep a shown summary and its unsaved review when reanalysis fails.");
  skydiag::tests::source_guard::AssertOrdered(fallback, "if (_vm.CurrentSummary is not null)", "await ReadSavedAnalysisAsync(",
    "Only an empty view should reload the saved analysis from disk.");

  const auto storeCs = ReadAllText(repoRoot / "dump_tool_winui" / "DumpDiscoveryStore.cs");
  const auto serviceCs = ReadAllText(repoRoot / "dump_tool_winui" / "DumpDiscoveryService.cs");
  RequireContains(
    storeCs,
    "Path.TrimEndingDirectorySeparator(",
    "DumpDiscoveryStore must preserve drive root separators.");
  RequireContains(
    serviceCs,
    "Path.TrimEndingDirectorySeparator(",
    "DumpDiscoveryService must preserve drive root separators.");
  RequireContains(
    serviceCs,
    "Path.EndsInDirectorySeparator(",
    "IsPathWithinRoot must not double-append a separator on drive roots.");
}

static void TestWinUiUxReliabilityContracts()
{
  const std::filesystem::path repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const auto xaml = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml");
  const auto analysisCs = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.Analysis.cs");
  const auto discoveryCs = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.DumpDiscovery.cs");
  const auto mainCs = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml.cs");
  const auto localizationCs = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.Localization.cs");

  const auto scrollClose = xaml.rfind("</ScrollViewer>");
  const auto globalBar = xaml.find("x:Name=\"GlobalStatusBar\"");
  const auto statusText = xaml.find("x:Name=\"StatusText\"");
  assert(
    scrollClose != std::string::npos &&
    globalBar != std::string::npos &&
    statusText != std::string::npos &&
    globalBar > scrollClose &&
    statusText > globalBar &&
    "StatusText must live inside GlobalStatusBar outside AnalyzePanel so Triage/RawData show status & errors.");

  RequireContains(xaml, "IsTextSelectionEnabled=\"True\"", "Triage diagnostic text blocks must allow text selection.");
  RequireContains(xaml, "x:Name=\"TriageOpenOutputButton\"", "Triage header must expose Open report folder button.");
  RequireContains(xaml, "x:Name=\"TriageArtifactButtonsPanel\"", "Conditional artifact buttons must live in their own tool row.");
  RequireContains(xaml, "x:Name=\"TriageOpenSecondFaultButton\"", "Advanced tools must expose Open second-fault dump.");
  RequireContains(xaml, "x:Name=\"TriageOpenHelperLogButton\"", "Advanced tools must expose Open Helper log.");
  RequireContains(xaml, "x:Name=\"TriageOpenCrashLoggerButton\"", "Advanced tools must expose Open Crash Logger log.");
  RequireContains(xaml, "x:Name=\"CopyWctButton\"", "Raw Data WCT card must expose Copy WCT button.");
  RequireContains(xaml, "x:Name=\"CopyReportButton\"", "Raw Data Report card must expose Copy report button.");
  RequireContains(localizationCs, "TriageOpenSecondFaultButton.Content", "Second-fault dump button must be localized.");
  RequireContains(localizationCs, "TriageOpenHelperLogButton.Content", "Helper log button must be localized.");
  RequireContains(localizationCs, "TriageOpenCrashLoggerButton.Content", "Crash Logger button must be localized.");
  RequireContains(localizationCs, "CopyReportButton.Content", "Copy report button must be localized.");
  RequireContains(localizationCs, "CopyWctButton.Content", "Copy WCT button must be localized.");

  RequireContains(mainCs, "Closed += MainWindow_Closed;", "MainWindow must hook Closed to cancel running analysis.");
  RequireContains(mainCs, "private void MainWindow_Closed(", "MainWindow must define MainWindow_Closed.");
  const auto closedStart = mainCs.find("private void MainWindow_Closed(");
  const auto closedEnd = mainCs.find("\n    }", closedStart);
  assert(closedStart != std::string::npos && closedEnd != std::string::npos);
  const auto closedBody = mainCs.substr(closedStart, closedEnd - closedStart);
  RequireContains(closedBody, "_isClosed = true;", "MainWindow_Closed must mark the window closed.");
  RequireContains(closedBody, "_analysisCts?.Cancel();", "MainWindow_Closed must cancel any running analysis.");
  RequireContains(analysisCs, "DumpIdentityContract.ResolveOrComputeAsync(", "AnalyzeAsync must reuse a verified precomputed dump identity.");
  RequireContains(analysisCs, "OpenSecondFaultDumpButton_Click", "MainWindow must wire the second-fault dump button click.");
  RequireContains(analysisCs, "OpenHelperLogButton_Click", "MainWindow must wire the Helper log button click.");
  RequireContains(analysisCs, "TriageArtifactButtonsPanel.Visibility", "MainWindow must toggle the artifact button row visibility.");

  const auto identityCs = ReadAllText(repoRoot / "dump_tool_winui" / "DumpIdentityContract.cs");
  RequireContains(
    identityCs,
    "FileShare.ReadWrite | FileShare.Delete",
    "DumpIdentityContract must match the native analyzer's shared read/write/delete file-sharing mode.");

  RequireContains(
    analysisCs,
    "TroubleshootingTitleText.Text = _vm.TroubleshootingTitle;",
    "Troubleshooting must keep the analyzed title in the styled header.");
  RequireContains(
    mainCs,
    "waitForSummaryAppearance: true",
    "Startup auto-open must keep waiting for summary creation race.");
  RequireContains(
    discoveryCs,
    "waitForSummaryAppearance: false",
    "Manual recent-dump clicks must not incur the 1.5s summary polling delay.");
}

static void TestTriageOutputButtonFollowsBusyState()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const auto mainCs = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml.cs");
  RequireContains(mainCs, "private void SetBusy(", "MainWindow must define SetBusy.");
  const auto start = mainCs.find("private void SetBusy(");
  const auto end = mainCs.find("\n    }", start);
  RequireContains(
    mainCs.substr(start, end - start),
    "TriageOpenOutputButton.IsEnabled = !isBusy;",
    "Triage report folder button must be disabled during analysis.");
  RequireContains(
    mainCs.substr(start, end - start),
    "TriageOpenSecondFaultButton.IsEnabled = !isBusy;",
    "Triage second-fault dump button must be disabled during analysis.");
  RequireContains(mainCs.substr(start, end - start), "TriageOpenSecondFaultPrimaryButton.IsEnabled = !isBusy;",
    "The primary second-fault dump button must be disabled during analysis.");
  RequireContains(mainCs.substr(start, end - start), "TriageReanalyzeButton.IsEnabled = !isBusy;",
    "The reanalysis button must be disabled during analysis.");
  for (const auto* assignment : { "RawDataOpenOutputButton.IsEnabled = !isBusy;", "RawDataOpenSecondFaultButton.IsEnabled = !isBusy;",
                                  "UpdateDetailedCopyEnabled();" }) {
    RequireContains(mainCs.substr(start, end - start), assignment, "Raw Data tools and both detailed copy buttons must follow analysis busy state.");
  }
}

static void TestWinUiTwoLayerAnalysis()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const auto xaml = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml");
  const auto app = ReadAllText(repoRoot / "dump_tool_winui" / "App.xaml");
  const auto cs = ReadMainWindowCodeBehindText(repoRoot);
  RequireContains(xaml, "PaneDisplayMode=\"Top\"", "The three viewer pages must use top navigation.");
  RequireNotContains(app, "AccentGradient", "The dark theme must use solid accents.");
  RequireNotContains(app, "GlowBorderBrush", "The dark theme must use subtle solid borders.");
  RequireNotContains(app, "<AcrylicBrush", "The dark theme must use solid card surfaces.");

  const auto triage = xaml.find("x:Name=\"TriagePanel\"");
  const auto advanced = xaml.find("x:Name=\"AdvancedAnalysisPanel\"", triage);
  const auto raw = xaml.find("x:Name=\"RawDataPanel\"", advanced);
  assert(triage != std::string::npos && advanced != std::string::npos && raw != std::string::npos);
  const auto primary = xaml.substr(triage, advanced - triage);
  const auto details = xaml.substr(advanced, raw - advanced);
  RequireContains(details, "x:Name=\"AdvancedAnalysisPanel\" Visibility=\"Collapsed\"", "Advanced analysis must start collapsed.");
  RequireContains(primary, "x:Name=\"AdvancedAnalysisToggleButton\" IsChecked=\"False\"", "The toggle must start unchecked.");
  RequireContains(primary, "x:Name=\"AdvancedAnalysisCountsText\"", "The toggle must preview the available plain details.");
  RequireNotContains(details, "<SelectorBar", "Plain details must be scannable without sub-tabs.");
  RequireNotContains(details, "<Expander", "Plain details must not require opening nested expanders.");
  RequireNotContains(primary, "{x:Bind Signals}", "Technical comparison signals must stay off the default screen.");
  RequireNotContains(details, "{x:Bind Signals}", "Technical comparison signals must stay out of plain details.");

  const auto triageMarkup = xaml.substr(triage, raw - triage);
  for (const auto* name : { "SummarySentenceCard", "QuickSummaryGrid", "SuspectsList", "EvidenceList", "CrashContextCard",
                          "AdvancedConflictCandidatesList", "RecommendationGroupsPanel", "CallstackList", "ResourcesList",
                          "EventsList", "ReviewFeedbackCard", "CopySummaryButton", "CopyShareButton" }) {
    RequireNotContains(triageMarkup, name, "Technical controls and content must stay off both layers of the analysis results.");
  }
  for (const auto* name : { "PlainDetailsCard", "PlainCluesSection", "PlainCluesTitleText", "PlainCluesList", "PlainDetailsColumnsGrid",
                          "PlainLeadsBox", "PlainLeadsTitleText", "PlainLeadsList", "PlainChecksBox", "PlainChecksTitleText",
                          "PlainChecksList", "PlainDetailsFooterGrid", "TriageArtifactButtonsPanel", "OpenRawDataDetailsButton" }) {
    GetNamedElementTag(details, name);
  }
  for (const auto* binding : { "Text=\"{Binding}\"", "Text=\"{x:Bind Name}\"", "Text=\"{x:Bind ConfidenceLabel}\"",
                               "Text=\"{x:Bind Summary}\"", "Text=\"{x:Bind Number}\"", "Text=\"{x:Bind Text}\"" }) {
    RequireContains(details, binding, "Each plain detail field must be rendered.");
    const auto position = details.find(binding);
    const auto begin = details.rfind('<', position);
    RequireContains(details.substr(begin, details.find('>', position) - begin), "IsTextSelectionEnabled=\"True\"",
      "Every plain clue, lead and check must allow text selection.");
  }

  for (const auto* name : { "SecondFaultInfoBar", "TriageOpenSecondFaultPrimaryButton", "CorrelationInfoBar",
                          "ConflictCandidatesPanel", "QuickAnswerCard", "QuickAnswerFallbackCard", "ModSafetyText",
                          "CopyDetailedDiagnosticsButton", "PathRedactionBadge", "PreviewCopiedDataButton" }) {
    RequireContains(primary, name, "The default view must display the relevant guidance and actions.");
  }
  for (const auto* name : { "QuickAnswerHeadlineText", "QuickAnswerContextNoteText", "QuickAnswerActionText",
                          "QuickAnswerHowText", "QuickAnswerWhyText", "QuickAnswerFallbackText", "CorrelationBadge" }) {
    const auto element = primary.find(std::string("x:Name=\"") + name + "\"");
    assert(element != std::string::npos);
    RequireContains(primary.substr(element, primary.find('>', element) - element), "IsTextSelectionEnabled=\"True\"",
      "The primary diagnosis must allow text selection.");
  }

  const auto sharedAccelerator = xaml.substr(xaml.find("<Grid.KeyboardAccelerators>"),
    xaml.find("</Grid.KeyboardAccelerators>") - xaml.find("<Grid.KeyboardAccelerators>"));
  RequireContains(sharedAccelerator, "Modifiers=\"Control,Shift\" Key=\"C\" Invoked=\"CopySummaryAccelerator_Invoked\"",
    "Summary copy must retain its accelerator above both result pages.");
  const auto summaryCopy = skydiag::tests::source_guard::ExtractFunctionBody(cs, "private void CopySummaryAccelerator_Invoked(");
  RequireContains(summaryCopy, "TriagePanel.Visibility == Visibility.Visible || RawDataPanel.Visibility == Visibility.Visible",
    "The summary accelerator must work on either result page.");
  RequireContains(summaryCopy, "CopySummaryButton.IsEnabled", "The accelerator must require an available result.");
  RequireContains(summaryCopy, "CopySummaryToClipboard()", "The accelerator must invoke the existing summary copy path.");
  RequireContains(cs, "ConflictCandidatesPanel.Visibility = _vm.ConflictComparisonRows.Count > 0",
    "The basic view must reveal conflicting signals immediately.");
  RequireContains(cs, "var hasSecondFault = !string.IsNullOrWhiteSpace(_currentSecondFaultDumpPath);",
    "The basic view must check for a resolved second-fault dump.");
  RequireContains(cs, "SecondFaultInfoBar.IsOpen = hasSecondFault;",
    "The basic view must reveal a recorded second-fault dump immediately.");
  RequireContains(cs, "QuickAnswerContextNoteText.Visibility = string.IsNullOrWhiteSpace(QuickAnswerContextNoteText.Text)",
    "The primary context note must only show when it has text.");
  RequireContains(cs, "ModSafetyText.Visibility = kind is \"crash\" or \"freeze\"",
    "The mod caution must only show for crashes and freezes.");
  RequireContains(cs, "AdvancedAnalysisCountsText.Text = _vm.PlainDetailsHint;", "The toggle hint must follow the current plain details.");
  RequireContains(cs, "PlainCluesTitleText.Text = _vm.PlainCluesHeading;", "The clue title must follow the current incident.");
  RequireContains(cs, "PlainCluesList.ItemsSource = _vm.PlainClueItems;", "The clues need the plain ViewModel collection.");
  RequireContains(cs, "PlainLeadsList.ItemsSource = _vm.PlainLeadItems;", "The alternative leads need the plain ViewModel collection.");
  RequireContains(cs, "PlainChecksList.ItemsSource = _vm.PlainCheckItems;", "The additional checks need the plain ViewModel collection.");
  RequireContains(cs, "CorrelationInfoBar.IsOpen = _vm.ShowCorrelationBadge", "Repeated patterns must show an inline notice.");
  RequireContains(cs, "PathRedactionBadge.Visibility = summary.PathRedactionApplied", "The masking badge must reflect the summary flag.");
  RequireContains(cs, "ReviewStatusUnreviewedItem, ReviewStatusReviewedItem",
    "Review status items must keep their localized AutomationProperties.Name in sync with Content.");
  const auto reanalyze = skydiag::tests::source_guard::ExtractFunctionBody(cs, "private void TriageReanalyzeButton_Click(");
  RequireContains(reanalyze, "NativeAnalyzerBridge.ResolveOutputDirectory(_vm.CurrentDumpPath, null)",
    "Reanalyzing from Triage must not pin a default dump folder into OutputDirBox.");
  const auto copy = skydiag::tests::source_guard::ExtractFunctionBody(cs, "private async void CopyDetailedDiagnosticsButton_Click(");
  skydiag::tests::source_guard::AssertOrdered(copy, "await EnsureRawDataLoadedAsync()", "_vm.BuildDetailedDiagnosticsClipboardText(",
    "Detailed copy must read the on-disk artifacts before composing the text.");
  RequireContains(copy, "_rawDataStatus.State == RawDataLoadState.Failed",
    "Detailed copy must report degraded summary-fallback copy when raw artifacts fail to read.");
  skydiag::tests::source_guard::AssertOrdered(copy, "await Task.Delay(2500)", "generation == _detailedCopyGeneration",
    "Delayed label reset must guard against a newer copy or dump.");
  RequireContains(copy, "!_isClosed && generation == _detailedCopyGeneration", "Detailed copy must avoid touching a closed window.");
  const auto preview = skydiag::tests::source_guard::ExtractFunctionBody(cs, "private void PreviewCopiedDataButton_Click(");
  skydiag::tests::source_guard::AssertOrdered(preview, "RawDataTabs.SelectedItem = RawDataReportTab;", "NavView.SelectedItem = NavRawData;",
    "Preview must select Report and WCT before opening Raw Data.");
}

static void TestWinUiRawDataWorkspace()
{
  const auto repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const auto xaml = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.xaml");
  const auto rawData = xaml.substr(xaml.find("x:Name=\"RawDataPanel\""));
  const auto cs = ReadMainWindowCodeBehindText(repoRoot);
  RequireNotContains(rawData, "<Expander", "Raw data should use a flat tab structure.");
  const auto tabs = rawData.find("<SelectorBar x:Name=\"RawDataTabs\"");
  const auto scroll = rawData.rfind("<ScrollViewer", tabs);
  assert(tabs != std::string::npos && scroll != std::string::npos);
  const auto tabsContainer = GetNamedElementTag(rawData.substr(0, scroll), "RawDataTabsContainer");
  RequireContains(tabsContainer, "Background=\"{ThemeResource TabBarBackgroundBrush}\"", "The tabs must sit on the recessed tab surface.");
  assert(rawData.rfind('<', tabs - 1) == scroll && "The tab selector must be the direct child of its scroll viewer.");
  RequireContains(rawData.substr(scroll, tabs - scroll), "HorizontalScrollBarVisibility=\"Auto\"",
    "The raw-data tabs must be reachable in narrow windows.");
  RequireContains(GetNamedElementTag(rawData, "RawDataTabs"), "SelectionChanged=\"RawDataTabs_SelectionChanged\"",
    "The selector must switch between the five raw data sections.");
  const auto selector = rawData.substr(tabs, rawData.find("</SelectorBar>", tabs) - tabs);
  const auto handler = skydiag::tests::source_guard::ExtractFunctionBody(cs, "private void RawDataTabs_SelectionChanged(");

  struct TabSection {
    const char* tab;
    const char* panel;
    std::initializer_list<const char*> controls;
  };
  const TabSection sections[] = {
    { "RawDataReportTab", "RawDataReportPanel",
      { "RawDataFileStatusCard", "RawDataReportGrid", "ReportCard", "WctCard", "CopyReportButton", "CopyWctButton" } },
    { "RawDataDiagnosticsTab", "RawDataDiagnosticsPanel",
      { "SummarySentenceCard", "QuickSummaryGrid", "AdvancedConflictCandidatesList", "SuspectsList", "EvidenceList",
        "CrashContextCard", "RecommendationGroupsPanel", "TroubleshootingCard" } },
    { "RawDataCallstackTab", "RawDataCallstackPanel", { "CallstackList" } },
    { "RawDataResourcesEventsTab", "RawDataResourcesEventsPanel", { "ResourcesList", "EventsList" } },
    { "RawDataReviewTab", "RawDataReviewPanel",
      { "ReviewFeedbackCard", "VerdictBox", "ActualCauseBox", "GroundTruthModBox", "ReviewNotesBox", "TriageMetaText", "SaveTriageButton" } },
  };
  auto tabPos = std::size_t{0};
  for (std::size_t i = 0; i < std::size(sections); ++i) {
    const auto& section = sections[i];
    const auto tag = GetNamedElementTag(selector, section.tab);
    const auto nextTab = selector.find(tag, tabPos);
    assert(nextTab != std::string::npos);
    tabPos = nextTab + tag.size();
    RequireContains(tag, "AutomationProperties.Name=", "Raw data tabs must expose accessible names.");
    const auto panelStart = rawData.find(GetNamedElementTag(rawData, section.panel));
    const auto panelEnd = i + 1 == std::size(sections)
      ? rawData.size() : rawData.find(GetNamedElementTag(rawData, sections[i + 1].panel));
    assert(panelStart < panelEnd);
    const auto panel = rawData.substr(panelStart, panelEnd - panelStart);
    for (const auto* name : section.controls) {
      GetNamedElementTag(panel, name);
    }
    if (i > 0) {
      RequireContains(GetNamedElementTag(panel, section.panel), "Visibility=\"Collapsed\"", "Only the report tab may start visible.");
    }
    const auto selection = std::string(section.panel) + ".Visibility = ReferenceEquals(selected, " + section.tab + ')';
    RequireContains(handler, selection.c_str(), "Each selector item must switch its associated panel.");
  }

  const auto diagnostics = rawData.substr(rawData.find("x:Name=\"RawDataDiagnosticsPanel\""),
      rawData.find("x:Name=\"RawDataCallstackPanel\"") - rawData.find("x:Name=\"RawDataDiagnosticsPanel\""));
  for (const auto* signal : { "{x:Bind Candidate}", "{x:Bind Signals}", "{x:Bind Detail}" }) {
    RequireContains(diagnostics, signal, "Signal comparison must retain the candidate, evidence and detail fields.");
  }
  const auto review = rawData.substr(rawData.find("x:Name=\"RawDataReviewPanel\""));
  const auto save = review.substr(review.find(GetNamedElementTag(review, "SaveTriageButton")));
  RequireContains(save.substr(0, save.find("</Button>")), "Modifiers=\"Control\" Key=\"S\"", "The review save button must retain Ctrl+S.");
  for (const auto* name : { "ReviewStatusUnreviewedItem", "ReviewStatusReviewedItem", "ReviewStatusConfirmedItem",
                            "ReviewStatusTriagedItem", "ReviewStatusDoneItem" }) {
    RequireContains(GetNamedElementTag(review, name), "AutomationProperties.Name=", "Each review status must have an accessible name.");
  }

  for (const auto* name : { "RawDataHeaderCard", "RawDataActionButtons", "CopySummaryButton", "CopyShareButton", "RawDataMetaStrip",
                            "RawDataModuleChipText", "RawDataBucketChipText", "RawDataModChipText", "RawDataPathRedactionBadge",
                            "RawDataArtifactButtonsPanel", "RawDataOpenSecondFaultButton", "RawDataOpenHelperLogButton",
                            "RawDataOpenCrashLoggerButton", "RawDataOpenOutputButton" }) {
    GetNamedElementTag(rawData.substr(0, scroll), name);
  }
  skydiag::tests::source_guard::AssertOrdered(rawData, "x:Name=\"RawDataArtifactButtonsPanel\"", "x:Name=\"RawDataHeaderCard\"",
    "The artifact utility row must precede the header card.");
  GetNamedElementTag(rawData, "RawDataHeaderTopGrid");
  RequireContains(GetNamedElementTag(rawData, "RawDataModChipColumn"), "Width=\"*\"",
    "The mod column must reserve the space before the right-aligned masking badge.");
  RequireNotContains(cs, "RawDataModChipColumn.Width", "Hiding the mod chip must leave its star column intact.");
  const auto metaStart = rawData.find(GetNamedElementTag(rawData, "RawDataMetaStrip"));
  const auto metaStrip = rawData.substr(metaStart, rawData.find(tabsContainer, metaStart) - metaStart);
  for (const auto* name : { "RawDataModuleChipBox", "RawDataBucketChipBox", "RawDataModChipBox", "RawDataPathRedactionBadge" }) {
    RequireContains(GetNamedElementTag(metaStrip, name), "VerticalAlignment=\"Stretch\"",
      "Raw Data chips and badge must fill the shared row when text wraps.");
  }
  for (const auto* name : { "RawDataModuleChipText", "RawDataBucketChipText", "RawDataModChipText" }) {
    RequireContains(GetNamedElementTag(metaStrip, name), "VerticalAlignment=\"Center\"",
      "Raw Data chip text must be vertically centered when another chip wraps.");
  }
  const auto badge = metaStrip.substr(metaStrip.find(GetNamedElementTag(metaStrip, "RawDataPathRedactionBadge")));
  RequireContains(badge, "<Grid ColumnSpacing=\"6\" VerticalAlignment=\"Center\">",
    "The path masking badge contents must be vertically centered.");
  std::istringstream metaLines(metaStrip);
  std::string metaLine;
  int autoRows = 0;
  while (std::getline(metaLines, metaLine)) {
    if (metaLine.find("<RowDefinition ") != std::string::npos) {
      RequireContains(metaLine, "Height=\"Auto\"", "Each narrow Raw Data chip row must size to its contents.");
      ++autoRows;
    }
  }
  assert(autoRows == 4 && "Raw Data needs four Auto rows for the narrow layout.");
  const auto metaLayout = skydiag::tests::source_guard::ExtractFunctionBody(cs, "private void UpdateRawDataMetaLayout(");
  RequireContains(metaLayout, "Grid.SetRow(chip, narrow ? i : 0)", "Only the narrow layout must stack the Raw Data chips.");
  RequireContains(metaLayout, "Grid.SetColumn(chip, narrow ? 0 : i)", "Narrow Raw Data chips must start in the first column.");
  RequireContains(metaLayout, "RawDataPathRedactionBadge.HorizontalAlignment = narrow ? HorizontalAlignment.Left : HorizontalAlignment.Right",
    "The path masking badge must align to the right in the wide and standard layouts.");
  const auto app = ReadAllText(repoRoot / "dump_tool_winui" / "App.xaml");
  for (const auto* token : { "x:Key=\"CodeSurfaceBrush\"", "x:Key=\"TabBarBackgroundBrush\"", "x:Key=\"SubtleDividerBrush\"",
                             "x:Key=\"CompactPrimaryActionButtonStyle\"", "x:Key=\"CompactUtilityButtonStyle\"" }) {
    RequireContains(app, token, "App resources must define the shared surface brushes and compact button styles.");
  }
  const auto openRawDataPos = xaml.find("x:Name=\"OpenRawDataDetailsButton\"");
  assert(openRawDataPos != std::string::npos);
  RequireContains(xaml.substr(openRawDataPos, xaml.find("</Button>", openRawDataPos) - openRawDataPos),
    "ButtonBackgroundPointerOver",
    "The Raw Data jump pill button must preserve its accent styling on pointer-over.");
  for (const auto* caption : { "PlainCluesCaptionText", "PlainLeadsCaptionText", "PlainChecksCaptionText", "TriageRelatedLogsLabelText" }) {
    GetNamedElementTag(xaml, caption);
  }
  const auto tabLabels = skydiag::tests::source_guard::ExtractFunctionBody(cs, "private void UpdateRawDataTabLabels(");
  RequireContains(tabLabels, "CountRealDiagnosticsCandidates(summary)",
    "Diagnostics tab count must reflect real candidates rather than placeholder list rows.");
  RequireContains(tabLabels, "summary.EvidenceItems.Count",
    "Diagnostics tab count must use the raw evidence count rather than the truncated/placeholder display list.");
  RequireContains(GetNamedElementTag(rawData, "RawDataDumpNameText"), "IsTextSelectionEnabled=\"True\"",
    "The dump name must be selectable.");
  RequireContains(GetNamedElementTag(rawData, "RawDataCopyDetailedButton"), "Click=\"CopyDetailedDiagnosticsButton_Click\"",
    "Both detailed copy buttons must share the same guarded asynchronous copy path.");
  RequireContains(cs, "CopyDetailedDiagnosticsButton.IsEnabled = RawDataCopyDetailedButton.IsEnabled =",
    "Both detailed copy buttons must share enabled state.");
  RequireContains(cs, "CopyDetailedDiagnosticsLabelText.Text = RawDataCopyDetailedLabelText.Text = label;",
    "Both detailed copy buttons must show synchronized feedback.");
  RequireContains(cs, "RawDataPathRedactionBadge.Visibility = summary.PathRedactionApplied", "The raw-data badge must reflect the summary flag.");
  RequireContains(cs, "TriageOpenSecondFaultButton.Visibility = RawDataOpenSecondFaultButton.Visibility =", "Both pages must show an available second-fault dump.");
  RequireContains(cs, "TriageOpenHelperLogButton.Visibility = RawDataOpenHelperLogButton.Visibility =", "Both pages must show an available Helper log.");
  RequireContains(cs, "TriageOpenCrashLoggerButton.Visibility = RawDataOpenCrashLoggerButton.Visibility =", "Both pages must show an available Crash Logger log.");
  RequireContains(cs, "UpdateTwoCardLayout(PlainDetailsColumnsGrid, PlainLeadsBox, PlainChecksBox)",
    "The plain cards must respond to window size and section visibility.");
  RequireContains(cs, "UpdateTwoCardLayout(RawDataReportGrid, ReportCard, WctCard)",
    "The report and WCT cards must respond to window size and file availability.");
  RequireContains(cs, "Grid.SetColumnSpan(second, sideBySide ? 1 : 2)", "A single detail or file card must fill both columns.");
  RequireContains(cs, "Grid.SetRow(second, bothVisible && !sideBySide ? 1 : 0)", "Narrow windows must stack both detail or file cards.");

  const auto clear = skydiag::tests::source_guard::ExtractFunctionBody(cs, "private void ClearRenderedSummary(");
  RequireContains(clear, "_vm.ClearSummary()", "Clearing a result must clear its plain details.");
  RequireContains(clear, "RawDataTabs.SelectedItem = RawDataReportTab;", "New results must default to the report tab.");
  RequireContains(clear, "UpdateArtifactButtonVisibility();", "Clearing a result must hide the previous companion paths.");
  RequireContains(clear, "ResetDeferredRawDataState();", "Clearing a result must cancel pending raw-data reads and copy feedback.");

  const auto fileStatus = skydiag::tests::source_guard::ExtractFunctionBody(cs, "private void ApplyRawDataFileStatusText(");
  RequireContains(fileStatus, "_rawDataArtifacts is null",
    "Raw Data status must distinguish unloaded/canceled files from confirmed missing files and keep Retry available.");

  const auto localization = ReadAllText(repoRoot / "dump_tool_winui" / "MainWindow.Localization.cs");
  for (const auto* koCopy : { "함께 살펴볼 다른 후보", "추가로 확인해 볼 점", "원시 데이터에서 콜스택 · 리포트 전문 보기",
                              "원시 데이터 · 기술 상세", "리포트 · WCT", "기술 진단 · 근거", "리소스 · 블랙박스",
                              "리포트·WCT 파일을 아직 불러오지 않았습니다" }) {
    RequireContains(localization, koCopy, "New Tier 2 and Raw Data static copy must be localized in Korean.");
  }

  const auto vm = ReadMainWindowViewModelText(repoRoot);
  const auto hintBody = skydiag::tests::source_guard::ExtractFunctionBody(vm, "public string PlainDetailsHint");
  RequireNotContains(hintBody, "콜스택", "Plain details toggle hint must stay jargon-free.");
  RequireNotContains(hintBody, "Callstack", "Plain details toggle hint must stay jargon-free.");
  RequireNotContains(hintBody, "검토", "Plain details toggle hint must stay jargon-free.");
  RequireNotContains(hintBody, "Review", "Plain details toggle hint must stay jargon-free.");
}

int main()
{
  const std::filesystem::path repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const std::filesystem::path xamlPath = repoRoot / "dump_tool_winui" / "MainWindow.xaml";

  assert(std::filesystem::exists(xamlPath) && "MainWindow.xaml not found");
  const std::string xaml = ReadAllText(xamlPath);

  // Raw Data keeps summary and community text available for sharing.
  assert(xaml.find("CopySummaryButton") != std::string::npos && "Copy summary button missing in XAML");
  assert(xaml.find("CopySummaryButton_Click") != std::string::npos && "Copy summary click handler not wired in XAML");

  // Community share copy button for Discord/Reddit
  assert(xaml.find("CopyShareButton") != std::string::npos && "Community share copy button missing in XAML");
  assert(xaml.find("CopyShareButton_Click") != std::string::npos && "Community share click handler not wired in XAML");

  const auto vm = ReadMainWindowViewModelText(repoRoot);
  assert(vm.find("Skyrim Snapshot Report") != std::string::npos && "Snapshot community share headline missing");
  assert(vm.find("Skyrim Freeze/ILS Report") != std::string::npos && "Hang community share headline missing");
  assert(vm.find("Cross-validated candidate") != std::string::npos && "Community share text must expose cross-validated wording");
  assert(vm.find("Actionable candidate") != std::string::npos && "View model must expose actionable-candidate wording");
  assert(vm.find("Conflicting candidates") != std::string::npos && "View model must expose conflicting-candidates wording");
  RequireContains(vm, "BuildNextActionSummary", "Quick actions card must summarize the next candidate-specific action.");
  RequireContains(vm, "BuildConflictCandidateLine", "Conflict UX must explain each conflicting candidate separately in share/clipboard text.");
  RequireContains(vm, "CrashLoggerContextSummary", "Top reading path must expose CrashLogger-first context.");
  RequireContains(vm, "RecommendationGroups", "View model must expose grouped recommendation collections.");

  const auto cs = ReadMainWindowCodeBehindText(repoRoot);
  assert(cs.find("CrashLogger context") != std::string::npos && "Quick primary label must use CrashLogger-first wording");
  assert(cs.find("Evidence agreement") != std::string::npos && "Quick agreement label must use evidence-agreement wording");
  RequireContains(cs, "Next action", "Quick actions label must focus on the next action, not only a count.");

  TestMainWindowHasCorrelationBadge();
  TestMainWindowHasTroubleshootingSection();
  TestMainWindowHasTriageReviewEditor();
  TestMainWindowHasCrashLoggerFirstReadingPath();
  TestMainWindowCrashLoggerFrameFirstWordingAlignment();
  TestMainWindowCrashLoggerExpandedFixtureWordingAlignment();
  TestMainWindowShareTextUsesCrashLoggerReadingPath();
  TestAnalyzePanelHasDumpDiscoveryFlow();
  TestDumpDiscoveryUsesOutputLocationsOnly();
  TestWinUiKeepsSaveTargetAndAnalysisStatus();
  TestWinUiConsumesRecaptureContext();
  TestWinUiUsesRepresentativeCandidateIdentifiers();
  TestWinUiRawDataTextBoxesExposeScrollbars();
  TestWinUiUsesAvailableWidthAndStacksQuickCards();
  TestWinUiUsesFocusedEmptyStates();
  TestWinUiKoreanStaticCopyIsLocalized();
  TestWinUiSkipsLocationRefsAndGroupsFreezeActions();
  TestWinUiCountsAllEventsAndKeepsNewestDumps();
  TestReviewFeedbackFollowsPrimaryGuidance();
  TestWinUiRootScrollViewerKeepsStableVerticalScrollbarWidth();
  TestWinUiShowsQuickAnswerFirst();
  TestWinUiAnalysisCancellationAndRootNormalizationGuards();
  TestWinUiUxReliabilityContracts();
  TestTriageOutputButtonFollowsBusyState();
  TestWinUiTwoLayerAnalysis();
  TestWinUiRawDataWorkspace();

  // Accessibility: interactive elements must have AutomationProperties.Name
  assert(xaml.find("AutomationProperties.Name") != std::string::npos && "No AutomationProperties.Name found in XAML");

  // Keyboard accessibility: primary actions should have KeyboardAccelerator
  assert(xaml.find("KeyboardAccelerator") != std::string::npos && "No KeyboardAccelerator found in XAML");

  return 0;
}
