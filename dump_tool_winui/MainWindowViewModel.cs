using System.Collections.ObjectModel;
using System.Diagnostics;
using System.Linq;
using System.Text.Json;

namespace SkyrimDiagDumpToolWinUI;

internal enum RawDataLoadState { Empty, Loading, Failed }

/// <summary>
/// Presentation logic extracted from MainWindow code-behind.
/// Holds analysis state + ObservableCollections + text building methods.
/// No WinUI/XAML dependency — testable in isolation.
/// </summary>
internal sealed partial class MainWindowViewModel
{
    private readonly bool _isKorean;

    public MainWindowViewModel(bool isKorean)
    {
        _isKorean = isKorean;
    }

    // ── State ──────────────────────────────────────────────────
    public string? CurrentDumpPath { get; set; }
    public string? CurrentOutDir { get; set; }
    public AnalysisSummary? CurrentSummary { get; private set; }
    public bool IsKorean => _isKorean;

    // ── Observable collections (bound to UI) ──────────────────
    public ObservableCollection<SuspectItem> Suspects { get; } = new();
    public ObservableCollection<string> Recommendations { get; } = new();
    public ObservableCollection<RecommendationGroupItem> RecommendationGroups { get; } = new();
    public ObservableCollection<string> ImmediateRecommendations { get; } = new();
    public ObservableCollection<string> VerificationRecommendations { get; } = new();
    public ObservableCollection<string> RecaptureRecommendations { get; } = new();
    public ObservableCollection<ConflictComparisonRow> ConflictComparisonRows { get; } = new();
    public ObservableCollection<string> CallstackFrames { get; } = new();
    public ObservableCollection<EvidenceViewItem> EvidenceItems { get; } = new();
    public ObservableCollection<ResourceViewItem> ResourceItems { get; } = new();
    public ObservableCollection<string> EventItems { get; } = new();
    public ObservableCollection<DumpDiscoveryItem> RecentDumps { get; } = new();
    public ObservableCollection<DumpSearchLocationItem> DumpSearchLocations { get; } = new();

    // ── Summary fields for UI ─────────────────────────────────
    public string SummarySentence { get; private set; } = string.Empty;
    // The quick answer card (first in the analysis view); empty for older summaries.
    public bool HasQuickAnswer { get; private set; }
    public string QuickAnswerHeadline { get; private set; } = string.Empty;
    public string QuickAnswerAction { get; private set; } = string.Empty;
    public string QuickAnswerWhy { get; private set; } = string.Empty;
    public string QuickAnswerHow { get; private set; } = string.Empty;
    public string BucketText { get; private set; } = string.Empty;
    public string ModuleText { get; private set; } = string.Empty;
    public string ModNameText { get; private set; } = string.Empty;
    public string CrashLoggerContextSummary { get; private set; } = string.Empty;
    public string CrashContextSummary { get; private set; } = string.Empty;
    public bool ShowCorrelationBadge { get; private set; }
    public string CorrelationBadgeText { get; private set; } = string.Empty;
    public string QuickPrimaryLabel { get; private set; } = string.Empty;
    public string QuickPrimaryValue { get; private set; } = string.Empty;
    public string QuickConfidenceValue { get; private set; } = string.Empty;
    public string QuickActionsValue { get; private set; } = string.Empty;
    public string QuickEventsValue { get; private set; } = string.Empty;
    public string RecentDumpStatusText { get; private set; } = string.Empty;
    public bool ShowRecaptureContext { get; private set; }
    public string RecaptureContextTitle { get; private set; } = string.Empty;
    public string RecaptureContextDetails { get; private set; } = string.Empty;
    public string TroubleshootingTitle { get; private set; } = string.Empty;
    public IReadOnlyList<string> TroubleshootingSteps { get; private set; } = Array.Empty<string>();
    public bool ShowTroubleshooting { get; private set; }
    // ── Populate from analysis result ─────────────────────────

    public void PopulateSummary(AnalysisSummary summary)
    {
        CurrentSummary = summary;
        PopulateHeaderFields(summary);
        PopulateSuspects(summary);
        PopulateRecommendations(summary);
        PopulateRecaptureContext(summary);
        PopulateConflictComparison(summary);
        PopulateTroubleshooting(summary);
        PopulateCallstack(summary);
        PopulateEvidence(summary);
        PopulateResources(summary);
    }

    // Drops the rendered analysis so nothing (Copy, Share, triage) can pair it
    // with a newly selected dump whose analysis fails or is canceled.
    public void ClearSummary()
    {
        CurrentSummary = null;
        HasQuickAnswer = false;
        QuickAnswerHeadline = string.Empty;
        QuickAnswerAction = string.Empty;
        QuickAnswerWhy = string.Empty;
        QuickAnswerHow = string.Empty;
        QuickEventsValue = string.Empty;
        Suspects.Clear();
        Recommendations.Clear();
        RecommendationGroups.Clear();
        ImmediateRecommendations.Clear();
        VerificationRecommendations.Clear();
        RecaptureRecommendations.Clear();
        ConflictComparisonRows.Clear();
        CallstackFrames.Clear();
        EvidenceItems.Clear();
        ResourceItems.Clear();
        EventItems.Clear();
    }

    private void PopulateHeaderFields(AnalysisSummary summary)
    {
        // Each card line from its own field: an answer without an action or a
        // doubt line must not shift the next line into the wrong text block.
        var quickAnswer = summary.QuickAnswer;
        HasQuickAnswer = quickAnswer is not null;
        QuickAnswerHeadline = quickAnswer?.HeadlineLine ?? string.Empty;
        QuickAnswerAction = quickAnswer is null ? string.Empty : QuickAnswerActionLine(quickAnswer);
        QuickAnswerWhy = quickAnswer is null ? string.Empty : QuickAnswerWhyLine(quickAnswer);
        QuickAnswerHow = quickAnswer is null ? string.Empty : QuickAnswerHowLine(quickAnswer);

        SummarySentence = string.IsNullOrWhiteSpace(summary.SummarySentence)
            ? T("No summary sentence produced.", "요약 문장이 생성되지 않았습니다.")
            : summary.SummarySentence;

        BucketText = summary.IsFilteredCleanExit
            ? T("Classification: CLEAN_EXIT (not CTD)", "분류: 정상 종료 (CTD 아님)")
            : summary.IsForcedClose
            ? T("Classification: FORCED_CLOSE (not CTD)", "분류: 강제 종료 (CTD 아님)")
            : summary.IsProcessExitCrash
            ? T("Classification: PROCESS_EXIT_CRASH", "분류: 프로세스 종료 중 오류")
            : summary.IsSlowShutdown
            ? T("Classification: SLOW_SHUTDOWN (not a freeze in play)", "분류: 느린 종료 (플레이 중 프리징 아님)")
            : string.IsNullOrWhiteSpace(summary.CrashBucketKey)
            ? T("Crash bucket: unavailable", "크래시 버킷: 없음")
            : T("Crash bucket: ", "크래시 버킷: ") + summary.CrashBucketKey;

        if (summary.HistoryCorrelationCount > 1)
        {
            CorrelationBadgeText = _isKorean
                ? $"\u26a0 동일 패턴 {summary.HistoryCorrelationCount}회 반복 발생"
                : $"\u26a0 Same pattern repeated {summary.HistoryCorrelationCount} times";
            ShowCorrelationBadge = true;
        }
        else
        {
            ShowCorrelationBadge = false;
        }

        ModuleText = summary.IsFilteredCleanExit
            ? T("Fault data retained for diagnostics only", "오류 데이터는 진단 목적으로만 보존됨")
            : summary.IsProcessExitCrash && !string.IsNullOrWhiteSpace(summary.ModulePlusOffset)
            ? T("Cleanup fault location: ", "정리 중 오류 위치: ") + summary.ModulePlusOffset
            : string.IsNullOrWhiteSpace(summary.ModulePlusOffset)
            ? T("Fault module: unavailable", "오류 모듈: 없음")
            : T("Fault module: ", "오류 모듈: ") + summary.ModulePlusOffset;
        CrashLoggerContextSummary = BuildCrashLoggerContextSummary(summary);
        CrashContextSummary = BuildCrashContextSummary(summary);

        if (summary.IsFilteredCleanExit)
        {
            ModNameText = T(
                "No mod attribution from a clean-exit dump",
                "정상 종료 덤프에서 모드 원인을 판정하지 않음");
        }
        else if (summary.IsProcessExitCrash)
        {
            ModNameText = string.Empty;
        }
        else if (summary.ActionableCandidates.Count > 0)
        {
            ModNameText = DescribeActionableCandidateLabel(summary.ActionableCandidates[0]) + ": " + BuildPrimaryCandidateValue(summary);
        }
        else
        {
            ModNameText = string.IsNullOrWhiteSpace(summary.InferredModName)
                ? T("Inferred mod: unavailable", "추정 모드: 없음")
                : BuildInferredModLine(summary);
        }

        QuickPrimaryLabel = summary.IsFilteredCleanExit || summary.IsForcedClose || summary.IsProcessExitCrash || summary.IsSlowShutdown
            ? T("Classification", "분류")
            : BuildCrashLoggerContextLabel(summary);
        QuickPrimaryValue = summary.IsFilteredCleanExit
            ? T("Clean exit — not a CTD", "정상 종료 — CTD 아님")
            : summary.IsForcedClose
            ? T("Forced close — not a CTD", "강제 종료 — CTD 아님")
            : summary.IsProcessExitCrash
            ? T("Error during process exit", "프로세스 종료 중 오류")
            : summary.IsSlowShutdown
            ? T("Slow shutdown — not a freeze in play", "느린 종료 — 플레이 중 프리징 아님")
            : CrashLoggerContextSummary;
        if (summary.IsFilteredCleanExit)
        {
            QuickConfidenceValue = T("Validated helper evidence", "검증된 헬퍼 증거");
        }
        else if (summary.IsProcessExitCrash)
        {
            QuickConfidenceValue = T("Shutdown on the call stack", "콜스택에 프로세스 종료 확인");
        }
        else if (summary.ActionableCandidates.Count > 0)
        {
            QuickConfidenceValue = BuildAgreementSummary(summary);
        }
        else if (summary.QuickAnswer is { HasFreezeModuleCause: true } freezeAnswer)
        {
            QuickConfidenceValue = GetFreezeSuspectConfidence(freezeAnswer, T("Unrated", "미평가"));
        }
        else if (summary.CulpritRef is { } culpritRef)
        {
            QuickConfidenceValue = MapRelevanceToConfidence(culpritRef.RelevanceScore);
        }
        else
        {
            var primarySuspect = summary.Suspects.FirstOrDefault();
            QuickConfidenceValue = summary.IsFreezeWithoutQuickAnswerSuspect ||
                                   summary.IsFreezeWithNonModuleCause ||
                                   primarySuspect is null || string.IsNullOrWhiteSpace(primarySuspect.Confidence)
                ? T("Unrated", "미평가")
                : primarySuspect.Confidence;
        }
    }

    private string BuildInferredModLine(AnalysisSummary summary) =>
        (summary.ActionableCandidates.Count == 0 && summary.CulpritRef is not null
            ? T("Referenced mod: ", "참조 모드: ")
            : T("Inferred mod: ", "추정 모드: ")) + summary.InferredModName;

    private string GetFreezeSuspectConfidence(QuickAnswerItem answer, string unknown) =>
        answer.Likelihood switch
        {
            "high" => T("High", "높음"),
            "medium" => T("Medium", "중간"),
            "low" => T("Low", "낮음"),
            _ => unknown,
        };

    private void PopulateSuspects(AnalysisSummary summary)
    {
        Suspects.Clear();
        if (summary.IsProcessExitCrash)
        {
            Suspects.Add(new SuspectItem(
                T("Confirmed", "확인"),
                T("Error during process exit", "프로세스 종료 중 오류"),
                T(
                    "The exception happened during cleanup. Its location alone cannot identify a mod that caused the game to close.",
                    "종료 정리 중에 난 오류입니다. 오류가 난 위치만으로 어떤 모드 때문에 게임이 꺼졌는지 알 수 없습니다.")));
            return;
        }
        if (summary.IsFilteredCleanExit)
        {
            Suspects.Add(new SuspectItem(
                T("High", "높음"),
                T("Not classified as a CTD", "CTD로 분류되지 않음"),
                T(
                    "The finalized clean-exit evidence matches this exact dump. No mod is blamed.",
                    "최종 정상 종료 증거가 이 덤프와 정확히 일치하므로 모드 원인을 지목하지 않습니다.")));
        }
        else if (summary.ActionableCandidates.Count > 0)
        {
            foreach (var candidate in summary.ActionableCandidates.Take(5))
            {
                Suspects.Add(new SuspectItem(
                    DescribeEvidenceAgreement(candidate),
                    BuildCandidateDisplayName(candidate),
                    BuildCandidateReason(candidate)));
            }
        }
        else
        {
            var freezeAnswer = summary.QuickAnswer is { HasFreezeModuleCause: true } answer ? answer : null;
            SuspectItem? freezeStackSuspect = null;
            if (freezeAnswer is not null)
            {
                freezeStackSuspect = summary.Suspects.FirstOrDefault(suspect =>
                    string.Equals(suspect.ModuleFilename, freezeAnswer.SuspectFile, StringComparison.OrdinalIgnoreCase));
                var confidence = GetFreezeSuspectConfidence(freezeAnswer, T("Unrated", "미평가"));
                if (freezeStackSuspect is not null)
                {
                    Suspects.Add(freezeStackSuspect with
                    {
                        Confidence = confidence,
                        Reason = T(
                            "The quick answer names this module; it is also on the stack.",
                            "빠른 답이 지목한 모듈입니다. 스택에도 보입니다."),
                    });
                }
                else
                {
                    var module = string.IsNullOrWhiteSpace(freezeAnswer.SuspectMod) ||
                                 string.Equals(freezeAnswer.SuspectMod, freezeAnswer.SuspectFile, StringComparison.OrdinalIgnoreCase)
                        ? freezeAnswer.SuspectFile
                        : $"{freezeAnswer.SuspectMod} ({freezeAnswer.SuspectFile})";
                    Suspects.Add(new SuspectItem(confidence, module, T(
                        "The quick answer points to this module based on other evidence, such as another thread or an error dialog.",
                        "빠른 답은 다른 스레드나 오류 창 등의 근거를 바탕으로 이 모듈을 지목했습니다.")));
                }
            }

            foreach (var espRef in summary.CrashLoggerRefs.Where(r => !r.IsLocation).Take(3))
            {
                Suspects.Add(new SuspectItem(
                    summary.CrashLoggerPairingAmbiguous
                        ? T("ESP ref (low, log may be another crash's)", "ESP 참조 (낮음, 다른 크래시의 로그일 수 있음)")
                        : MapRelevanceToConfidence(espRef.RelevanceScore),
                    espRef.EspName,
                    BuildEspRefReason(espRef)));
            }
            if (!summary.IsFreezeWithoutQuickAnswerSuspect && !summary.IsFreezeWithNonModuleCause)
            {
                foreach (var suspect in summary.Suspects)
                {
                    if (Suspects.Count >= 7)
                    {
                        break;
                    }
                    if (freezeAnswer is not null &&
                        string.Equals(suspect.ModuleFilename, freezeAnswer.SuspectFile, StringComparison.OrdinalIgnoreCase))
                    {
                        continue;
                    }
                    Suspects.Add(freezeAnswer is not null && freezeStackSuspect is null
                        ? suspect with
                        {
                            Confidence = T("Not a candidate", "후보 아님"),
                            Reason = T("Not a cause candidate: ", "원인 후보 아님: ") + suspect.Reason,
                        }
                        : suspect);
                }
            }
        }
        if (Suspects.Count == 0 && summary.IsFreezeWithNonModuleCause)
        {
            var cause = summary.QuickAnswer?.SuspectMod;
            Suspects.Add(new SuspectItem(
                T("No mod candidate", "모드 후보 없음"),
                string.IsNullOrWhiteSpace(cause) ? T("See the quick answer", "빠른 답 참고") : cause,
                T(
                    "The quick answer names a cause that is not a mod. The modules seen on the stack are listed in the evidence.",
                    "빠른 답이 모드가 아닌 원인을 댑니다. 스택에서 본 모듈은 근거 목록에 있습니다.")));
        }
        else if (Suspects.Count == 0)
        {
            Suspects.Add(new SuspectItem(
                T("Unknown", "알 수 없음"),
                T("No strong suspect was extracted.", "강한 원인 후보를 추출하지 못했습니다."),
                T("Try sharing the dump + report for deeper analysis.", "덤프 + 리포트를 공유해 추가 분석을 진행하세요.")));
        }
    }

    private void PopulateTroubleshooting(AnalysisSummary summary)
    {
        if (summary.TroubleshootingSteps.Count > 0)
        {
            TroubleshootingTitle = string.IsNullOrWhiteSpace(summary.TroubleshootingTitle)
                ? T("Troubleshooting", "트러블슈팅 가이드")
                : summary.TroubleshootingTitle;
            TroubleshootingSteps = summary.TroubleshootingSteps
                .Select((step, i) => $"{i + 1}. {step}")
                .ToList();
            ShowTroubleshooting = true;
        }
        else
        {
            ShowTroubleshooting = false;
        }
    }

    private void PopulateCallstack(AnalysisSummary summary)
    {
        CallstackFrames.Clear();
        foreach (var frame in summary.CallstackFrames.Take(160))
        {
            CallstackFrames.Add(frame);
        }
        if (CallstackFrames.Count == 0)
        {
            CallstackFrames.Add(T("No callstack frames were extracted.", "콜스택 프레임을 추출하지 못했습니다."));
        }
    }

    private void PopulateEvidence(AnalysisSummary summary)
    {
        EvidenceItems.Clear();
        foreach (var evidence in summary.EvidenceItems.Take(80))
        {
            EvidenceItems.Add(evidence);
        }
        if (EvidenceItems.Count == 0)
        {
            EvidenceItems.Add(new EvidenceViewItem(
                T("Unknown", "알 수 없음"),
                T("No evidence list was generated.", "근거 목록이 생성되지 않았습니다."),
                ""));
        }
    }

    private void PopulateResources(AnalysisSummary summary)
    {
        ResourceItems.Clear();
        foreach (var resource in summary.ResourceItems.Take(120))
        {
            ResourceItems.Add(resource);
        }
        if (ResourceItems.Count == 0)
        {
            ResourceItems.Add(new ResourceViewItem(
                "resource",
                T("No resource traces were found.", "리소스 추적이 없습니다."),
                "-",
                ""));
        }
    }

    public void UpdateCurrentTriage(TriageReview triage)
    {
        if (CurrentSummary is not null)
        {
            CurrentSummary.Triage = triage;
        }
    }

    public void PopulateAdvancedArtifacts(AdvancedArtifactsData artifacts)
    {
        EventItems.Clear();
        foreach (var line in artifacts.EventLines)
        {
            EventItems.Add(line);
        }
        if (EventItems.Count == 0)
        {
            EventItems.Add(T("No blackbox events were found.", "블랙박스 이벤트를 찾지 못했습니다."));
        }
        QuickEventsValue = artifacts.EventCount == 0
            ? T("0 events", "0개")
            : $"{artifacts.EventCount} {T("events", "개")}";
    }

    public DumpToolInvocationOptions BuildInvocationOptions(
        string dumpPath, string? outDirText, string? startupLanguage, bool headless,
        DumpToolInvocationOptions startupOptions)
    {
        var lang = string.IsNullOrWhiteSpace(startupLanguage)
            ? (_isKorean ? "ko" : "en")
            : startupLanguage;

        return new DumpToolInvocationOptions
        {
            DumpPath = dumpPath,
            OutDir = string.IsNullOrWhiteSpace(outDirText) ? null : outDirText,
            Language = lang,
            Headless = headless,
            Debug = startupOptions.Debug,
            AllowOnlineSymbols = startupOptions.AllowOnlineSymbols,
            ForceAdvancedUi = startupOptions.ForceAdvancedUi,
            ForceSimpleUi = startupOptions.ForceSimpleUi,
        };
    }

    public string T(string en, string ko) => _isKorean ? ko : en;

    internal (string Title, string Hint) GetRawDataEmptyText(RawDataLoadState state, string? errorMessage)
    {
        return state switch
        {
            RawDataLoadState.Loading => (
                T("Loading raw data…", "원시 데이터를 불러오는 중…"),
                T("Reading the report and WCT files.", "리포트와 WCT 파일을 읽고 있습니다.")),
            RawDataLoadState.Failed => (
                T("Couldn't read raw data", "원시 데이터를 읽지 못했습니다"),
                string.IsNullOrWhiteSpace(errorMessage)
                    ? T("Select Retry to read the files again.", "다시 읽기를 눌러 파일을 다시 읽으세요.")
                    : errorMessage + "\n" + T("Select Retry to read the files again.", "다시 읽기를 눌러 파일을 다시 읽으세요.")),
            _ => (
                T("No raw data loaded", "불러온 원시 데이터가 없습니다"),
                T("Run analysis first. WCT is shown only when the selected capture includes it.",
                    "먼저 분석을 실행하세요. WCT는 선택한 캡처에 포함된 경우에만 표시됩니다.")),
        };
    }

    private static string FirstNonEmpty(params string[] values)
    {
        foreach (var value in values)
        {
            if (!string.IsNullOrWhiteSpace(value))
            {
                return value.Trim();
            }
        }
        return string.Empty;
    }

    // ── Advanced artifacts loading (static, no UI dependency) ─

    internal sealed class AdvancedArtifactsData
    {
        public List<string> EventLines { get; } = new();
        public int EventCount { get; set; }
        public bool HasReport { get; set; }
        public bool HasWct { get; set; }
        public string ReportText { get; set; } = string.Empty;
        public string WctText { get; set; } = string.Empty;
    }

    public static string? ResolveCrashLoggerLogPath(
        string? summaryLogPath,
        string? dumpPath,
        string? outDir)
    {
        if (string.IsNullOrWhiteSpace(summaryLogPath))
        {
            return null;
        }

        var trimmed = summaryLogPath.Trim();
        if (!string.Equals(Path.GetExtension(trimmed), ".log", StringComparison.OrdinalIgnoreCase))
        {
            return null;
        }

        var isRedacted = trimmed.StartsWith("<redacted>", StringComparison.OrdinalIgnoreCase);
        if (!isRedacted && File.Exists(trimmed))
        {
            return trimmed;
        }

        // Normalize backslashes on non-Windows test hosts as well.
        var fileName = Path.GetFileName(trimmed.Replace('\\', Path.DirectorySeparatorChar));
        if (string.IsNullOrWhiteSpace(fileName) ||
            fileName is "." or ".." ||
            fileName.IndexOfAny(new[] { '/', '\\', ':' }) >= 0)
        {
            return null;
        }

        var candidateDirs = new List<string>();
        if (!string.IsNullOrWhiteSpace(outDir))
        {
            candidateDirs.Add(outDir);
        }
        if (!string.IsNullOrWhiteSpace(dumpPath))
        {
            var dumpDir = Path.GetDirectoryName(dumpPath);
            if (!string.IsNullOrWhiteSpace(dumpDir))
            {
                candidateDirs.Add(dumpDir);
            }
        }
        var myDocs = Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments);
        if (!string.IsNullOrWhiteSpace(myDocs))
        {
            candidateDirs.Add(Path.Combine(myDocs, "My Games", "Skyrim Special Edition", "SKSE"));
            candidateDirs.Add(Path.Combine(myDocs, "My Games", "Skyrim Special Edition GOG", "SKSE"));
            candidateDirs.Add(Path.Combine(myDocs, "My Games", "Skyrim VR", "SKSE"));
        }

        foreach (var dir in candidateDirs)
        {
            try
            {
                var candidate = Path.Combine(dir, fileName);
                if (File.Exists(candidate))
                {
                    return candidate;
                }
            }
            catch
            {
                // Ignore invalid or inaccessible candidate paths.
            }
        }
        return null;
    }

    public static string? ResolveSecondFaultDumpPath(
        string? secondFaultDumpFilename,
        string? dumpPath)
    {
        if (string.IsNullOrWhiteSpace(secondFaultDumpFilename) ||
            string.IsNullOrWhiteSpace(dumpPath))
        {
            return null;
        }

        var trimmed = secondFaultDumpFilename.Trim();
        if (trimmed is "." or ".." ||
            trimmed.IndexOfAny(new[] { '/', '\\', ':' }) >= 0 ||
            !string.Equals(Path.GetExtension(trimmed), ".dmp", StringComparison.OrdinalIgnoreCase))
        {
            return null;
        }

        try
        {
            var fullDumpPath = Path.GetFullPath(dumpPath);
            var dumpDir = Path.GetDirectoryName(fullDumpPath);
            if (string.IsNullOrWhiteSpace(dumpDir))
            {
                return null;
            }

            var candidate = Path.GetFullPath(Path.Combine(dumpDir, trimmed));
            if (string.Equals(candidate, fullDumpPath, StringComparison.OrdinalIgnoreCase))
            {
                return null;
            }

            return File.Exists(candidate) ? candidate : null;
        }
        catch
        {
            return null;
        }
    }

    public static string? ResolveHelperLogPath(
        string? dumpPath,
        string? outDir)
    {
        if (string.IsNullOrWhiteSpace(dumpPath))
        {
            return null;
        }

        var stem = Path.GetFileNameWithoutExtension(dumpPath.Replace('\\', Path.DirectorySeparatorChar));
        if (string.IsNullOrWhiteSpace(stem) ||
            stem is "." or ".." ||
            stem.IndexOfAny(new[] { '/', '\\', ':' }) >= 0)
        {
            return null;
        }

        var fileName = stem + "_HelperLog.txt";
        var candidateDirs = new List<string>();
        try
        {
            var dumpDir = Path.GetDirectoryName(Path.GetFullPath(dumpPath));
            if (!string.IsNullOrWhiteSpace(dumpDir))
            {
                candidateDirs.Add(dumpDir);
            }
        }
        catch
        {
            // Ignore invalid dump paths.
        }

        if (!string.IsNullOrWhiteSpace(outDir))
        {
            try
            {
                var fullOutDir = Path.GetFullPath(outDir);
                if (!candidateDirs.Any(d => string.Equals(d, fullOutDir, StringComparison.OrdinalIgnoreCase)))
                {
                    candidateDirs.Add(fullOutDir);
                }
            }
            catch
            {
                // Ignore invalid output directories.
            }
        }

        foreach (var dir in candidateDirs)
        {
            try
            {
                var candidate = Path.Combine(dir, fileName);
                if (File.Exists(candidate))
                {
                    return candidate;
                }
            }
            catch
            {
                // Ignore invalid or inaccessible candidate paths.
            }
        }

        return null;
    }

    public static AdvancedArtifactsData LoadBlackboxArtifacts(
        string dumpPath,
        string outDir,
        DumpIdentityContract dumpIdentity,
        CancellationToken cancellationToken)
    {
        var data = new AdvancedArtifactsData();

        var blackboxPath = dumpIdentity.IsValid
            ? NativeAnalyzerBridge.ResolveBlackboxPath(outDir, dumpIdentity)
            : NativeAnalyzerBridge.ResolveBlackboxPath(dumpPath, outDir);
        if (File.Exists(blackboxPath))
        {
            var rawTail = new Queue<string>(capacity: 200);
            var totalEvents = 0;
            foreach (var line in File.ReadLines(blackboxPath))
            {
                cancellationToken.ThrowIfCancellationRequested();
                if (string.IsNullOrWhiteSpace(line))
                {
                    continue;
                }

                totalEvents++;
                if (rawTail.Count == 200)
                {
                    rawTail.Dequeue();
                }
                rawTail.Enqueue(line);
            }

            foreach (var line in rawTail)
            {
                cancellationToken.ThrowIfCancellationRequested();
                try
                {
                    using var jDoc = JsonDocument.Parse(line);
                    var root = jDoc.RootElement;
                    var idx = root.GetProperty("i").GetInt32();
                    var tMs = root.GetProperty("t_ms").GetDouble();
                    var tid = root.GetProperty("tid").GetUInt32();
                    var typeName = root.GetProperty("type_name").GetString() ?? "?";
                    var detail = root.TryGetProperty("detail", out var detProp) ? detProp.GetString() : null;

                    string formatted;
                    if (!string.IsNullOrEmpty(detail))
                    {
                        formatted = $"[{idx}] t={tMs:F0}ms tid={tid} {typeName} | {detail}";
                    }
                    else
                    {
                        var a = root.GetProperty("a").GetUInt64();
                        var b = root.GetProperty("b").GetUInt64();
                        formatted = $"[{idx}] t={tMs:F0}ms tid={tid} {typeName} a={a} b={b}";
                    }
                    data.EventLines.Add(formatted);
                }
                catch (Exception ex)
                {
                    Debug.WriteLine($"Blackbox line parse failed: {ex.GetType().Name}: {ex.Message}");
                    data.EventLines.Add(line);
                }
            }
            // The list shows the last 200; the count is the whole log.
            data.EventCount = totalEvents;
        }

        return data;
    }

    public static AdvancedArtifactsData LoadRawDataArtifacts(
        string dumpPath,
        string outDir,
        DumpIdentityContract dumpIdentity,
        string missingReportText,
        string missingWctText,
        CancellationToken cancellationToken)
    {
        cancellationToken.ThrowIfCancellationRequested();
        var data = new AdvancedArtifactsData();

        var reportPath = dumpIdentity.IsValid
            ? NativeAnalyzerBridge.ResolveReportPath(outDir, dumpIdentity)
            : NativeAnalyzerBridge.ResolveReportPath(dumpPath, outDir);
        data.HasReport = File.Exists(reportPath);
        data.ReportText = data.HasReport
            ? File.ReadAllText(reportPath)
            : missingReportText;

        cancellationToken.ThrowIfCancellationRequested();
        var wctPath = dumpIdentity.IsValid
            ? NativeAnalyzerBridge.ResolveWctPath(outDir, dumpIdentity)
            : NativeAnalyzerBridge.ResolveWctPath(dumpPath, outDir);
        data.HasWct = File.Exists(wctPath);
        if (data.HasWct)
        {
            var raw = File.ReadAllText(wctPath);
            cancellationToken.ThrowIfCancellationRequested();
            try
            {
                using var doc = JsonDocument.Parse(raw);
                // Shown as text: a Korean dialog title must not turn into \uXXXX.
                data.WctText = JsonSerializer.Serialize(doc.RootElement, new JsonSerializerOptions
                {
                    WriteIndented = true,
                    Encoder = System.Text.Encodings.Web.JavaScriptEncoder.UnsafeRelaxedJsonEscaping,
                });
            }
            catch (Exception ex)
            {
                Debug.WriteLine($"WCT JSON pretty-print failed: {ex.GetType().Name}: {ex.Message}");
                data.WctText = raw;
            }
        }
        else
        {
            data.WctText = missingWctText;
        }

        return data;
    }

    public static AdvancedArtifactsData LoadAdvancedArtifacts(
        string dumpPath,
        string outDir,
        DumpIdentityContract dumpIdentity,
        string missingReportText,
        string missingWctText,
        CancellationToken cancellationToken)
    {
        var data = LoadBlackboxArtifacts(dumpPath, outDir, dumpIdentity, cancellationToken);
        var rawData = LoadRawDataArtifacts(dumpPath, outDir, dumpIdentity, missingReportText, missingWctText, cancellationToken);
        data.HasReport = rawData.HasReport;
        data.ReportText = rawData.ReportText;
        data.HasWct = rawData.HasWct;
        data.WctText = rawData.WctText;
        return data;
    }
}

public sealed record DumpDiscoveryItem(
    string FileName,
    string FullPath,
    string SourceLabel,
    string SourcePath,
    string UpdatedText,
    string SizeText,
    string AnalyzeLabel);

public sealed record DumpSearchLocationItem(string Path, string SourceLabel, bool IsRemovable);
