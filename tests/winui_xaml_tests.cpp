#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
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
  const auto steps = xaml.find("x:Name=\"AdvancedStepsPanel\"");
  const auto callstack = xaml.find("x:Name=\"AdvancedCallstackPanel\"");
  assert(steps != std::string::npos && callstack != std::string::npos && steps < callstack);
  const auto stepPanel = xaml.substr(steps, callstack - steps);
  RequireContains(stepPanel, "x:Name=\"TroubleshootingCard\"", "Troubleshooting must live under Additional steps.");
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
  skydiag::tests::source_guard::AssertOrdered(xaml, "x:Name=\"AdvancedReviewPanel\"", "x:Name=\"ReviewFeedbackCard\"",
    "Review feedback must live under its advanced tab.");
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

  RequireContains(
    xaml,
    "x:Name=\"WctTextBox\"\n                         IsReadOnly=\"True\" AcceptsReturn=\"True\" TextWrapping=\"NoWrap\"\n                         ScrollViewer.HorizontalScrollBarVisibility=\"Auto\"\n                         ScrollViewer.VerticalScrollBarVisibility=\"Auto\"",
    "Raw Data WCT textbox must expose both horizontal and vertical scrollbars.");
  RequireContains(
    xaml,
    "x:Name=\"ReportTextBox\"\n                         IsReadOnly=\"True\" AcceptsReturn=\"True\" TextWrapping=\"Wrap\"\n                         ScrollViewer.HorizontalScrollBarVisibility=\"Disabled\"\n                         ScrollViewer.VerticalScrollBarVisibility=\"Auto\"",
    "Raw Data report textbox must expose a stable vertical scrollbar.");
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
  RequireContains(xaml, "x:Name=\"RawDataEmptyStateCard\"", "Raw Data must show a focused empty state before artifacts exist.");
  RequireContains(xaml, "x:Name=\"WctCard\"\n                    Visibility=\"Collapsed\"", "WCT card must start collapsed instead of showing an empty shell.");
  RequireContains(xaml, "x:Name=\"ReportCard\"\n                    Visibility=\"Collapsed\"", "Report card must start collapsed instead of showing an empty shell.");

  const auto cs = ReadMainWindowCodeBehindText(repoRoot);
  RequireContains(cs, "SetAnalysisContentVisibility(false)", "Main window must start with analysis-result cards hidden.");
  RequireContains(cs, "SetRawDataContentVisibility(hasReport: false, hasWct: false)", "Main window must start with raw-data artifact cards hidden.");
  RequireContains(cs, "SetAnalysisContentVisibility(true)", "Successful analysis must reveal analysis-result cards.");
  RequireContains(cs, "SetRawDataContentVisibility(artifacts.HasReport, artifacts.HasWct)", "Raw Data visibility must follow real artifact availability.");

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
  RequireContains(localization, "리포트 및 원시 데이터", "Korean UI must localize the Raw Data section title.");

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

  const auto scrollClose = xaml.find("</ScrollViewer>");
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
  RequireContains(primary, "x:Name=\"AdvancedAnalysisCountsText\"", "The toggle must preview the available technical details.");
  RequireNotContains(details, "<Expander", "The advanced tabs must not require opening nested expanders.");
  RequireContains(details, "x:Name=\"AdvancedAnalysisTabs\" SelectionChanged=\"AdvancedAnalysisTabs_SelectionChanged\"", "The advanced tabs must switch content.");
  RequireNotContains(primary, "{x:Bind Signals}", "Technical comparison signals must stay off the default screen.");
  RequireContains(details, "x:Name=\"AdvancedConflictCandidatesList\"", "Advanced candidates must keep the signal comparison.");
  RequireContains(details, "{x:Bind Signals}", "The signal comparison must show each candidate's signals.");
  RequireContains(details, "{x:Bind Detail}", "The signal comparison must show each candidate's details.");

  for (const auto* name : { "SummarySentenceCard", "QuickSummaryGrid", "SuspectsList", "EvidenceList", "CrashContextCard",
                          "RecommendationGroupsPanel", "CallstackList", "ResourcesList", "EventsList", "ReviewFeedbackCard",
                          "TriageArtifactButtonsPanel", "CopySummaryButton", "CopyShareButton" }) {
    RequireNotContains(primary, name, "Technical controls and content must stay off the default screen.");
    RequireContains(details, name, "Existing technical controls and content must be available under the advanced toggle.");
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

  RequireContains(primary, "Modifiers=\"Control,Shift\" Key=\"C\" Invoked=\"CopySummaryAccelerator_Invoked\"",
    "Summary copy must retain its accelerator when the advanced panel is collapsed.");
  RequireContains(details, "Modifiers=\"Control\" Key=\"S\"", "Review save must retain its accelerator.");
  RequireContains(cs, "ConflictCandidatesPanel.Visibility = _vm.ConflictComparisonRows.Count > 0",
    "The basic view must reveal conflicting signals immediately.");
  RequireContains(cs, "SecondFaultInfoBar.IsOpen = !string.IsNullOrWhiteSpace(_currentSecondFaultDumpPath)",
    "The basic view must reveal a recorded second-fault dump immediately.");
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
  RequireContains(preview, "NavView.SelectedItem = NavRawData;", "Preview must open the Raw Data tab.");
}

int main()
{
  const std::filesystem::path repoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  const std::filesystem::path xamlPath = repoRoot / "dump_tool_winui" / "MainWindow.xaml";

  assert(std::filesystem::exists(xamlPath) && "MainWindow.xaml not found");
  const std::string xaml = ReadAllText(xamlPath);

  // Triage UX: allow users to copy the crash summary section quickly for sharing.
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

  // Accessibility: interactive elements must have AutomationProperties.Name
  assert(xaml.find("AutomationProperties.Name") != std::string::npos && "No AutomationProperties.Name found in XAML");

  // Keyboard accessibility: primary actions should have KeyboardAccelerator
  assert(xaml.find("KeyboardAccelerator") != std::string::npos && "No KeyboardAccelerator found in XAML");

  return 0;
}
