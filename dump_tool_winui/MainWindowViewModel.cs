using System.Collections.ObjectModel;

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
    internal bool HasPlainRelatedLogs { get; set; }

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
    public ObservableCollection<string> PlainClueItems { get; } = new();
    public ObservableCollection<PlainLeadItem> PlainLeadItems { get; } = new();
    public ObservableCollection<PlainCheckItem> PlainCheckItems { get; } = new();
    public ObservableCollection<string> CallstackFrames { get; } = new();
    public ObservableCollection<EvidenceViewItem> EvidenceItems { get; } = new();
    public ObservableCollection<ResourceViewItem> ResourceItems { get; } = new();
    public ObservableCollection<string> EventItems { get; } = new();
    public ObservableCollection<DumpDiscoveryItem> RecentDumps { get; } = new();
    public ObservableCollection<DumpSearchLocationItem> DumpSearchLocations { get; } = new();

    // ── Summary fields for UI ─────────────────────────────────
    public string SummarySentence { get; private set; } = string.Empty;
    // The quick answer card (first in the analysis view); empty for older summaries.
    public bool HasQuickAnswer => CurrentSummary?.QuickAnswer is not null;
    public string DumpFileName => Path.GetFileName(CurrentDumpPath?.Replace('\\', '/')) ?? string.Empty;
    public (string Kind, string Title) IncidentHeading => CurrentSummary switch
    {
        { IsFilteredCleanExit: true } or { QuickAnswer.Kind: "clean_exit" } =>
            ("clean_exit", T("Normal exit", "정상 종료")),
        { IsForcedClose: true } or { QuickAnswer.Kind: "forced_close" } =>
            ("forced_close", T("Forced close", "강제 종료")),
        { IsProcessExitCrash: true } or { QuickAnswer.Kind: "process_exit_crash" } =>
            ("process_exit_crash", T("Error while closing the game", "프로세스 종료 중 오류")),
        { IsSlowShutdown: true } or { QuickAnswer.Kind: "slow_shutdown" } =>
            ("slow_shutdown", T("Slow shutdown", "느린 종료")),
        { IsSnapshotLike: true } or { QuickAnswer.Kind: "snapshot" } =>
            ("snapshot", T("Snapshot", "스냅샷")),
        { QuickAnswer.Kind: "loading" } =>
            ("freeze", T("Stuck on a loading screen", "로딩 정지")),
        { QuickAnswer.IsFreezeKind: true } or { IsHangLike: true, QuickAnswer.Kind: not "crash" } or
            { IsHangLike: true, QuickAnswer: null } =>
            ("freeze", T("Game froze", "게임이 멈췄습니다")),
        _ => ("crash", T("Game closed unexpectedly (CTD)", "게임이 갑자기 종료됐습니다 (CTD)")),
    };
    public string QuickAnswerModFile =>
        (IncidentHeading.Kind is "crash" or "freeze") &&
        CurrentSummary?.QuickAnswer is
        {
            Case: not ("gpu_driver" or "none" or "external_software" or "crash_logger_thread_dump" or
                "second_fault_crash" or "crash_logger_later_crash"),
        } answer
            ? Path.GetFileName(answer.SuspectFile.Replace('\\', '/'))
            : string.Empty;
    public string QuickAnswerContextNote =>
        QuickAnswerModFile.Length > 0 &&
        CurrentSummary?.QuickAnswer is { } answer &&
        !string.IsNullOrWhiteSpace(answer.Headline) &&
        (answer.Case == "modal_dialog" ||
         answer.Headline.Contains("separate dump", StringComparison.OrdinalIgnoreCase) ||
         answer.Headline.Contains("보조 덤프입니다", StringComparison.Ordinal))
            ? answer.Headline
            : string.Empty;
    public (int Filled, string Text) QuickAnswerConfidence => CurrentSummary?.QuickAnswer?.Likelihood switch
    {
        "high" => (3, T("High confidence", "확신도 높음")),
        "medium" => (2, T("Medium confidence", "확신도 중간")),
        "low" => (1, T("Low confidence", "확신도 낮음")),
        _ => (0, T("Unrated", "등급 없음")),
    };
    public string PlainCluesHeading => CurrentSummary is null
        ? string.Empty
        : QuickAnswerModFile.Length > 0
            ? T("Why this mod?", "왜 이 모드를 의심했나요?")
            : T("Why this result?", "왜 이렇게 판단했나요?");

    public string PlainDetailsHint
    {
        get
        {
            var sections = new List<string>(4);
            if (PlainClueItems.Count > 0)
                sections.Add(T("Key clues", "핵심 단서 요약"));
            if (PlainLeadItems.Count > 0)
                sections.Add(T("Other leads", "함께 볼 후보"));
            if (PlainCheckItems.Count > 0)
                sections.Add(T("More checks", "추가 확인"));
            if (HasPlainRelatedLogs)
                sections.Add(T("Related logs", "관련 로그"));
            return string.Join(" · ", sections);
        }
    }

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

    public void PopulateSummary(AnalysisSummary summary, bool hasRelatedLogs = false)
    {
        CurrentSummary = summary;
        PopulateHeaderFields(summary);
        PopulateSuspects(summary);
        PopulateRecommendations(summary);
        PopulateRecaptureContext(summary);
        PopulateConflictComparison(summary);
        PopulateTroubleshooting(summary);
        HasPlainRelatedLogs = hasRelatedLogs;
        PopulatePlainCluesAndLeads(summary);
        PopulatePlainChecks(summary);
        PopulateCallstack(summary);
        PopulateEvidence(summary);
        PopulateResources(summary);
    }

    // Drops the rendered analysis so nothing (Copy, Share, triage) can pair it
    // with a newly selected dump whose analysis fails or is canceled.
    public void ClearSummary()
    {
        CurrentSummary = null;
        HasPlainRelatedLogs = false;
        PlainClueItems.Clear();
        PlainLeadItems.Clear();
        PlainCheckItems.Clear();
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

        ShowCorrelationBadge = summary.HistoryCorrelationCount > 1;
        CorrelationBadgeText = ShowCorrelationBadge
            ? string.Format(T("Same pattern repeated {0} times", "동일 패턴 {0}회 반복 발생"),
                summary.HistoryCorrelationCount)
            : string.Empty;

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

public sealed record PlainLeadItem(string Name, string ConfidenceLabel, string Summary);
public sealed record PlainCheckItem(string Number, string Text);
