using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;

namespace SkyrimDiagDumpToolWinUI;

public sealed partial class MainWindow
{
    private string DetailedCopyLabel => T("Copy detailed diagnostics", "질문용 상세 진단 데이터 복사");

    private void ApplyLocalizedStaticText()
    {
        Title = T("Tullius CTD Logger", "툴리우스 CTD 로거");

        NavAnalyze.Content = T("Dashboard", "최근 기록");
        NavTriage.Content = T("Analysis results", "분석 결과");
        NavRawData.Content = T("Raw Data", "원시 데이터");
        AutomationProperties.SetName(NavView, T("Viewer pages", "뷰어 페이지"));
        AutomationProperties.SetName(NavAnalyze, (string)NavAnalyze.Content);
        AutomationProperties.SetName(NavTriage, (string)NavTriage.Content);
        AutomationProperties.SetName(NavRawData, (string)NavRawData.Content);

        HeaderSubtitleText.Text = T(
            "Ready for dump triage.",
            "덤프 원인 분석을 시작할 수 있습니다.");
        HeaderBadgeText.Text = T("STATUS READY", "상태 준비됨");
        StatusText.Text = T("Ready.", "준비됨.");

        AnalyzeSectionTitleText.Text = T("Direct dump path", "직접 덤프 경로");
        RecentDumpsTitleText.Text = T("Recent discovered dumps", "최근 발견된 덤프");
        RecentDumpsHintText.Text = T(
            "We scan Tullius output locations and show the newest dumps first.",
            "툴리우스 출력 위치를 스캔하고 가장 최근 덤프를 먼저 보여줍니다.");
        RecentDumpsEmptyTitleText.Text = T("No dumps were found.", "덤프를 찾지 못했습니다.");
        RecentDumpsEmptyHintText.Text = T(
            "Add your MO2 overwrite folder or the folder referenced by OutputDir.",
            "MO2 overwrite 또는 OutputDir 폴더를 추가하세요.");
        DumpSearchLocationsTitleText.Text = T("Dump output locations", "덤프 출력 위치");
        DumpSearchLocationsHintText.Text = T(
            "Register your MO2 overwrite folder or OutputDir folder. Subfolders are searched automatically.",
            "MO2 overwrite 또는 OutputDir 폴더를 등록하면 하위 폴더까지 자동 검색합니다.");
        DumpSearchLocationsEmptyText.Text = T(
            "No dump output locations are saved yet.",
            "저장된 덤프 출력 위치가 아직 없습니다.");

        TriageEmptyTitleText.Text = T("No analysis yet", "아직 분석 결과가 없습니다");
        TriageEmptyHintText.Text = T(
            "Choose a dump on the dashboard and run analysis to see candidates and next steps.",
            "최근 기록에서 덤프를 선택해 분석하면 원인 후보와 다음 조치를 확인할 수 있습니다.");
        TriageEmptyDashboardButton.Content = T("Go to dashboard", "최근 기록으로 이동");
        NextStepsSectionTitleText.Text = T("Recommended Next Steps", "권장 다음 단계");
        SuspectsSectionTitleText.Text = T("Actionable Candidates", "행동 우선 후보");
        QuickPrimaryLabelText.Text = T("CrashLogger context", "CrashLogger 기준");
        QuickConfidenceLabelText.Text = T("Evidence agreement", "근거 합의");
        QuickActionsLabelText.Text = T("Next action", "다음 조치");
        QuickEventsLabelText.Text = T("Blackbox events", "블랙박스 이벤트");
        ConflictCandidatesTitleText.Text = T("The clues point to different causes", "단서가 서로 다른 원인을 가리킵니다");
        AdvancedConflictCandidatesTitleText.Text = T("Signal comparison", "신호 비교");
        CrashContextTitleText.Text = T("Crash context", "크래시 컨텍스트");
        ImmediateRecommendationsTitleText.Text = T("Do This Now", "지금 바로");
        VerificationRecommendationsTitleText.Text = T("Verify Next", "추가 확인");
        RecaptureRecommendationsTitleText.Text = T("Recapture or Compare", "재수집 / 비교");
        RecaptureContextTitleText.Text = T("Recapture context", "재수집 문맥");
        RecaptureContextDetailsText.Text = "-";
        QuickPrimaryValueText.Text = "-";
        QuickConfidenceValueText.Text = "-";
        QuickActionsValueText.Text = "-";
        QuickEventsValueText.Text = "-";

        SummarySentenceText.Text = T("No analysis yet.", "아직 분석 결과가 없습니다.");
        QuickAnswerHowLabelText.Text = T("What caused this?", "무슨 문제로 발생했나요?");
        QuickAnswerWhyLabelText.Text = T("Why isn't this certain?", "왜 100% 확실하지 않나요?");
        SecondFaultMessageText.Text = T(
            "A separate dump captured the second error that actually closed the game.",
            "게임을 실제로 끝낸 2차 예외 보조 덤프가 따로 기록되었습니다.");
        TryNowTitleText.Text = T("What you can do now", "지금 해 볼 일");
        FirstStepTitleText.Text = T("Step 1 · Check the lead", "1단계 · 먼저 확인해 보기");
        ModSafetyText.Text = T(
            "This is a lead, not proof — avoid blindly disabling mods in a modlist.",
            "확정 원인이 아니므로 모드팩 사용 중에는 모드를 함부로 끄지 마세요.");
        SecondStepTitleText.Text = T("Step 2 · Ask an AI chat, agent, or community", "2단계 · AI 채팅·에이전트 또는 커뮤니티에 물어보기");
        DetailedDiagnosticsHintText.Text = T(
            "Copy the detailed diagnostic data so an AI chat or agent (ChatGPT, Claude, Gemini, etc.) or a community member can investigate. Paste it as-is into your chat or question.",
            "아래 버튼을 누르면 AI(ChatGPT·Claude·Gemini 등)나 커뮤니티 답변자가 원인을 파악할 수 있는 순수 상세 진단 데이터가 복사됩니다. 채팅창이나 질문 글에 그대로 붙여넣고 물어보세요.");
        SetDetailedCopyLabel(DetailedCopyLabel);
        PreviewCopiedDataButton.Content = T("View raw report", "복사될 내용 보기");
        AutomationProperties.SetName(PreviewCopiedDataButton, (string)PreviewCopiedDataButton.Content);
        PathRedactionBadgeText.Text = T("Local PC paths auto-redacted", "내 PC 경로 자동 가림 적용됨");
        PathReviewHintText.Text = T("Check for local paths before sharing.", "공유 전에 내 PC 경로가 포함되어 있는지 확인하세요.");

        PlainCluesCaptionText.Text = T("Key clues", "핵심 단서 요약");
        PlainLeadsTitleText.Text = T("Other leads to check", "함께 살펴볼 다른 후보");
        PlainLeadsCaptionText.Text = T("Up to 3", "최대 3개");
        PlainChecksTitleText.Text = T("More things to check", "추가로 확인해 볼 점");
        PlainChecksCaptionText.Text = T("Essentials", "핵심만");
        TriageRelatedLogsLabelText.Text = T("Related logs", "관련 로그 파일");
        OpenRawDataDetailsLabelText.Text = T("View callstack & full report in Raw Data", "원시 데이터에서 콜스택 · 리포트 전문 보기");
        AutomationProperties.SetName(OpenRawDataDetailsButton, OpenRawDataDetailsLabelText.Text);
        AutomationProperties.SetName(RawDataTabs, T("Raw data sections", "원시 데이터 항목"));
        UpdateRawDataTabLabels();

        CallstackLabelText.Text = T("Callstack", "콜스택");
        EvidenceLabelText.Text = T("Evidence", "근거");
        ResourcesLabelText.Text = T("Recent Resources", "최근 리소스");
        EventsLabelText.Text = T("Events (Blackbox)", "이벤트 (블랙박스)");
        TroubleshootingTitleText.Text = T("Troubleshooting", "문제 해결 절차");
        RawDataSectionTitleText.Text = T("Raw Data & Technical Details", "원시 데이터 · 기술 상세");
        RawDataPathRedactionBadgeText.Text = PathRedactionBadgeText.Text;
        RawDataEmptyTitleText.Text = T("No analysis yet", "아직 분석 결과가 없습니다");
        RawDataEmptyHintText.Text = T(
            "Choose a dump on the dashboard and run analysis to see its report and diagnostic data.",
            "최근 기록에서 덤프를 선택해 분석하면 리포트와 진단 데이터를 볼 수 있습니다.");
        RawDataEmptyDashboardButton.Content = TriageEmptyDashboardButton.Content;
        RawDataRetryButton.Content = T("Retry", "다시 읽기");
        WctLabelText.Text = T("WCT JSON", "WCT JSON");
        WctSubtitleText.Text = T("Freeze thread wait chain", "프리징 스레드 대기 체인");
        ReportLabelText.Text = T("Full Report", "전체 리포트");

        DumpPathBox.PlaceholderText = T("Select a .dmp file", ".dmp 파일을 선택하세요");
        OutputDirBox.PlaceholderText = T("Optional output directory (empty = dump folder)", "선택 출력 폴더 (비우면 덤프 폴더)");

        RescanDumpsButton.Content = T("Rescan", "다시 스캔");
        ManageDumpFoldersButton.Content = T("Manage folders", "폴더 관리");
        EmptyStateManageFoldersButton.Content = T("Manage folders", "폴더 관리");
        DirectSelectDumpButton.Content = T("Direct select", "직접 선택");
        EmptyStateDirectSelectButton.Content = T("Direct select", "직접 선택");
        AddDumpSearchLocationButton.Content = T("Add location", "위치 추가");
        RemoveDumpSearchLocationButton.Content = T("Remove selected", "선택 제거");
        BrowseDumpButton.Content = T("Select dump", "덤프 선택");
        BrowseOutputButton.Content = T("Select folder", "폴더 선택");
        AnalyzeButton.Content = T("ANALYZE NOW", "지금 분석");
        CancelAnalyzeButton.Content = T("Cancel analysis", "분석 취소");
        OpenOutputButton.Content = T("Open report folder", "리포트 폴더 열기");
        TriageReanalyzeButton.Content = T("Analyze again", "다시 분석");
        TriageOpenOutputButton.Content = T("Open results folder", "결과 폴더 열기");
        TriageOpenSecondFaultButton.Content = T("Open second-fault dump", "보조 덤프 열기");
        TriageOpenSecondFaultPrimaryButton.Content = TriageOpenSecondFaultButton.Content;
        TriageOpenHelperLogButton.Content = T("Open Helper log", "Helper 로그 열기");
        TriageOpenCrashLoggerButton.Content = T("Open Crash Logger log", "Crash Logger 로그 열기");
        RawDataOpenOutputButton.Content = TriageOpenOutputButton.Content;
        RawDataOpenSecondFaultButton.Content = TriageOpenSecondFaultButton.Content;
        RawDataOpenHelperLogButton.Content = TriageOpenHelperLogButton.Content;
        RawDataOpenCrashLoggerButton.Content = TriageOpenCrashLoggerButton.Content;
        CopyWctButton.Content = T("Copy WCT", "WCT 복사");
        CopyReportButton.Content = T("Copy report", "리포트 복사");
        CopySummaryButton.Content = T("Copy summary", "요약 복사");
        CopyShareButton.Content = T("Short share", "짧은 공유문");
        ToolTipService.SetToolTip(CopySummaryButton, T("Copy summary (Ctrl+Shift+C)", "요약 복사 (Ctrl+Shift+C)"));
        foreach (var button in new[]
        {
            TriageReanalyzeButton, TriageOpenOutputButton, TriageOpenSecondFaultPrimaryButton, TriageOpenSecondFaultButton,
            TriageOpenHelperLogButton, TriageOpenCrashLoggerButton, CopySummaryButton, CopyShareButton,
            RawDataOpenOutputButton, RawDataOpenSecondFaultButton, RawDataOpenHelperLogButton, RawDataOpenCrashLoggerButton,
            CopyReportButton, CopyWctButton, RawDataRetryButton, RawDataEmptyDashboardButton,
        })
        {
            AutomationProperties.SetName(button, (string)button.Content);
        }
        TriageEditorTitleText.Text = T("Review Feedback", "검토 피드백");
        ReviewStatusLabelText.Text = T("Review status", "검토 상태");
        ReviewStatusUnreviewedItem.Content = T("Unreviewed", "미검토");
        ReviewStatusReviewedItem.Content = T("Reviewed", "검토 완료");
        ReviewStatusConfirmedItem.Content = T("Confirmed", "확인됨");
        ReviewStatusTriagedItem.Content = T("Triaged", "분류됨");
        ReviewStatusDoneItem.Content = T("Done", "완료");
        foreach (var item in new[]
        {
            ReviewStatusUnreviewedItem, ReviewStatusReviewedItem, ReviewStatusConfirmedItem,
            ReviewStatusTriagedItem, ReviewStatusDoneItem,
        })
        {
            AutomationProperties.SetName(item, (string)item.Content);
        }
        VerdictLabelText.Text = T("Verdict", "판정");
        VerdictBox.PlaceholderText = T("Top conclusion or short verdict", "최종 결론 또는 짧은 판정");
        ActualCauseLabelText.Text = T("Actual cause", "실제 원인");
        ActualCauseBox.PlaceholderText = T("What actually caused the CTD", "CTD의 실제 원인이 무엇이었는지");
        GroundTruthModLabelText.Text = T("Ground truth mod", "확정 모드");
        GroundTruthModBox.PlaceholderText = T("Confirmed mod/plugin if known", "확정된 모드/플러그인이 있으면 입력");
        ReviewNotesLabelText.Text = T("Review notes", "검토 메모");
        ReviewNotesBox.PlaceholderText = T("Why the top candidate was right or wrong", "상위 후보가 맞았는지 틀렸는지 이유를 기록");
        SaveTriageButton.Content = T("Save review", "검토 저장");
        TriageMetaText.Text = T(
            "Run analysis first, then save review feedback into the summary JSON.",
            "먼저 분석을 실행한 뒤, 검토 피드백을 요약 JSON에 저장하세요.");
        AutomationProperties.SetName(ReportTextBox, ReportLabelText.Text);
        AutomationProperties.SetName(WctTextBox, WctLabelText.Text);
        AutomationProperties.SetName(CallstackList, CallstackLabelText.Text);
        AutomationProperties.SetName(ResourcesList, ResourcesLabelText.Text);
        AutomationProperties.SetName(EventsList, EventsLabelText.Text);
        AutomationProperties.SetName(SuspectsList, SuspectsSectionTitleText.Text);
        AutomationProperties.SetName(EvidenceList, EvidenceLabelText.Text);
        AutomationProperties.SetName(ReviewStatusComboBox, ReviewStatusLabelText.Text);
        AutomationProperties.SetName(VerdictBox, VerdictLabelText.Text);
        AutomationProperties.SetName(ActualCauseBox, ActualCauseLabelText.Text);
        AutomationProperties.SetName(GroundTruthModBox, GroundTruthModLabelText.Text);
        AutomationProperties.SetName(ReviewNotesBox, ReviewNotesLabelText.Text);
        AutomationProperties.SetName(SaveTriageButton, (string)SaveTriageButton.Content);
        ToolTipService.SetToolTip(SaveTriageButton, T("Save review (Ctrl+S)", "검토 저장 (Ctrl+S)"));
    }

    private void UpdateRawDataTabLabels(int? eventCount = null)
    {
        SetRawDataTabLabel(RawDataReportTab, T("Report & WCT · AI Source", "리포트 · WCT · AI 원본"));
        SetRawDataTabLabel(RawDataReviewTab, T("Review Feedback (Ctrl+S)", "검토 피드백 (Ctrl+S)"));

        var diagnostics = T("Diagnostics & Evidence", "기술 진단 · 근거");
        var callstack = T("Callstack", "콜스택");
        var resources = T("Resources & Events", "리소스 · 블랙박스");
        if (_vm.CurrentSummary is { } summary)
        {
            var candidateCount = CountRealDiagnosticsCandidates(summary);
            var evidenceCount = summary.EvidenceItems.Count;
            diagnostics += T($" ({candidateCount} · {evidenceCount})",
                             $" (후보 {candidateCount} · 근거 {evidenceCount})");
            callstack += $" ({summary.CallstackFrames.Count})";
            if (eventCount is int events)
                resources += $" ({summary.ResourceItems.Count} · {events})";
            else if (summary.ResourceItems.Count > 0)
                resources += $" ({summary.ResourceItems.Count})";
        }
        SetRawDataTabLabel(RawDataDiagnosticsTab, diagnostics);
        SetRawDataTabLabel(RawDataCallstackTab, callstack);
        SetRawDataTabLabel(RawDataResourcesEventsTab, resources);
    }

    private static int CountRealDiagnosticsCandidates(AnalysisSummary summary)
    {
        if (summary.IsProcessExitCrash || summary.IsFilteredCleanExit || summary.IsFreezeWithNonModuleCause)
        {
            return 0;
        }
        if (summary.ActionableCandidates.Count > 0)
        {
            return summary.ActionableCandidates.Count;
        }

        var freezeAnswer = summary.QuickAnswer is { HasFreezeModuleCause: true } answer ? answer : null;
        var count = freezeAnswer is not null ? 1 : 0;
        foreach (var espRef in summary.CrashLoggerRefs)
        {
            if (!espRef.IsLocation)
            {
                count++;
            }
        }
        if (!summary.IsFreezeWithoutQuickAnswerSuspect)
        {
            foreach (var suspect in summary.Suspects)
            {
                if (freezeAnswer is not null &&
                    string.Equals(suspect.ModuleFilename, freezeAnswer.SuspectFile, StringComparison.OrdinalIgnoreCase))
                {
                    continue;
                }
                count++;
            }
        }
        return count;
    }

    private static void SetRawDataTabLabel(SelectorBarItem tab, string text)
    {
        tab.Text = text;
        AutomationProperties.SetName(tab, text);
    }

    private void SetDetailedCopyLabel(string label)
    {
        CopyDetailedDiagnosticsLabelText.Text = RawDataCopyDetailedLabelText.Text = label;
        AutomationProperties.SetName(CopyDetailedDiagnosticsButton, label);
        AutomationProperties.SetName(RawDataCopyDetailedButton, label);
    }

    private void ApplyRawDataFileStatusText()
    {
        var notLoadedYet = _rawDataStatus.State == RawDataLoadState.Empty && _rawDataArtifacts is null;
        var (title, hint) = _rawDataStatus.State == RawDataLoadState.Empty
            ? notLoadedYet
                ? (T("Raw files not loaded yet", "리포트·WCT 파일을 아직 불러오지 않았습니다"),
                   T("Select Retry to read the report and WCT files.",
                     "다시 읽기를 눌러 리포트와 WCT 파일을 불러오세요."))
                : (T("No report or WCT file", "리포트와 WCT 파일이 없습니다"),
                   T("This analysis has neither file. Check the other tabs for available diagnostics.",
                     "이번 분석에 두 파일이 없습니다. 다른 탭에서 남아 있는 진단 정보를 확인하세요."))
            : _vm.GetRawDataEmptyText(_rawDataStatus.State, _rawDataStatus.ErrorMessage);
        RawDataFileStatusTitleText.Text = title;
        RawDataFileStatusHintText.Text = hint;
        RawDataRetryButton.Visibility = _rawDataStatus.State == RawDataLoadState.Failed || notLoadedYet
            ? Visibility.Visible
            : Visibility.Collapsed;
    }

    private string T(string en, string ko) => _vm.T(en, ko);
}
