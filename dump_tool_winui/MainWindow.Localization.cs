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
            "대시보드에서 덤프를 선택해 분석하면 원인 후보와 다음 조치를 확인할 수 있습니다.");
        TriageEmptyDashboardButton.Content = T("Go to dashboard", "대시보드로 이동");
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
        CopyDetailedDiagnosticsLabelText.Text = DetailedCopyLabel;
        AutomationProperties.SetName(CopyDetailedDiagnosticsButton, DetailedCopyLabel);
        PreviewCopiedDataButton.Content = T("View raw report", "복사될 내용 보기");
        AutomationProperties.SetName(PreviewCopiedDataButton, (string)PreviewCopiedDataButton.Content);
        PathRedactionBadgeText.Text = T("Local PC paths auto-redacted", "내 PC 경로 자동 가림 적용됨");
        PathReviewHintText.Text = T("Check for local paths before sharing.", "공유 전에 내 PC 경로가 포함되어 있는지 확인하세요.");

        AutomationProperties.SetName(AdvancedAnalysisTabs, T("Detailed analysis sections", "자세한 분석 항목"));
        foreach (var (tab, text) in new (SelectorBarItem Tab, string Text)[]
        {
            (AdvancedCandidatesTab, T("Candidates and evidence", "후보 및 근거")),
            (AdvancedStepsTab, T("Additional steps", "추가 권장 단계")),
            (AdvancedCallstackTab, T("Callstack", "콜스택")),
            (AdvancedResourcesTab, T("Recent resources", "최근 리소스")),
            (AdvancedEventsTab, T("Blackbox events", "블랙박스 이벤트")),
            (AdvancedReviewTab, T("Save review feedback", "검토 피드백 저장")),
        })
        {
            tab.Text = text;
            AutomationProperties.SetName(tab, text);
        }
        CallstackLabelText.Text = T("Callstack", "콜스택");
        EvidenceLabelText.Text = T("Evidence", "근거");
        ResourcesLabelText.Text = T("Recent Resources", "최근 리소스");
        EventsLabelText.Text = T("Events (Blackbox)", "이벤트 (블랙박스)");
        TroubleshootingTitleText.Text = T("Troubleshooting", "문제 해결 절차");
        RawDataSectionTitleText.Text = T("Reports & Raw Data", "리포트 및 원시 데이터");
        ApplyRawDataEmptyText();
        WctLabelText.Text = T("WCT JSON", "WCT JSON");
        ReportLabelText.Text = T("Report", "리포트");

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
        CopyWctButton.Content = T("Copy WCT", "WCT 복사");
        CopyReportButton.Content = T("Copy report", "리포트 복사");
        CopySummaryButton.Content = T("Copy summary", "요약 복사");
        CopyShareButton.Content = T("Short share", "짧은 공유문 복사");
        ToolTipService.SetToolTip(CopySummaryButton, T("Copy summary (Ctrl+Shift+C)", "요약 복사 (Ctrl+Shift+C)"));
        foreach (var button in new[]
        {
            TriageReanalyzeButton, TriageOpenOutputButton, TriageOpenSecondFaultPrimaryButton, TriageOpenSecondFaultButton,
            TriageOpenHelperLogButton, TriageOpenCrashLoggerButton, CopySummaryButton, CopyShareButton,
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
    }

    private void ApplyRawDataEmptyText()
    {
        var (title, hint) = _vm.GetRawDataEmptyText(_rawDataStatus.State, _rawDataStatus.ErrorMessage);
        RawDataEmptyTitleText.Text = title;
        RawDataEmptyHintText.Text = hint;
        RawDataRetryButton.Content = T("Retry", "다시 읽기");
        RawDataRetryButton.Visibility = _rawDataStatus.State == RawDataLoadState.Failed
            ? Microsoft.UI.Xaml.Visibility.Visible
            : Microsoft.UI.Xaml.Visibility.Collapsed;
    }

    private string T(string en, string ko) => _vm.T(en, ko);
}
