using System.Diagnostics;
using System.IO;

using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;

using Windows.ApplicationModel.DataTransfer;

namespace SkyrimDiagDumpToolWinUI;

public sealed partial class MainWindow
{
    private bool _blackboxNotVerified;

    private async void AnalyzeButton_Click(object sender, RoutedEventArgs e)
    {
        await RunUiEventAsync(
            () => AnalyzeAsync(preferExistingArtifacts: false),
            "Analysis failed: ",
            "분석 실패: ");
    }

    private void CancelAnalyzeButton_Click(object sender, RoutedEventArgs e)
    {
        _analysisCts?.Cancel();
    }

    private void TriageReanalyzeButton_Click(object sender, RoutedEventArgs e)
    {
        if (string.IsNullOrWhiteSpace(_vm.CurrentDumpPath))
        {
            return;
        }
        DumpPathBox.Text = _vm.CurrentDumpPath;
        var defaultOutDir = NativeAnalyzerBridge.ResolveOutputDirectory(_vm.CurrentDumpPath, null);
        OutputDirBox.Text = !string.IsNullOrWhiteSpace(_vm.CurrentOutDir) &&
                            !string.Equals(_vm.CurrentOutDir, defaultOutDir, StringComparison.OrdinalIgnoreCase)
            ? _vm.CurrentOutDir
            : string.Empty;
        AnalyzeButton_Click(sender, e);
    }

    private sealed record ResolvedCompanionPaths(
        string? CrashLoggerLogPath,
        string? SecondFaultDumpPath,
        string? HelperLogPath);

    private static ResolvedCompanionPaths ResolveCompanionPaths(
        AnalysisSummary summary,
        string dumpPath,
        string outDir,
        CancellationToken cancellationToken)
    {
        return new ResolvedCompanionPaths(
            MainWindowViewModel.ResolveCrashLoggerLogPath(
                summary.CrashLoggerLogPath, dumpPath, outDir, summary.CrashLoggerLogSha256, cancellationToken),
            MainWindowViewModel.ResolveSecondFaultDumpPath(summary.SecondFaultDumpFilename, dumpPath),
            MainWindowViewModel.ResolveHelperLogPath(dumpPath, outDir));
    }

    private static Task<(SavedAnalysis? Saved, ResolvedCompanionPaths? Companions)> ReadSavedAnalysisAsync(
        string dumpPath,
        string outDir,
        DumpIdentityContract identity,
        DumpToolInvocationOptions options,
        CancellationToken cancellationToken,
        bool requireVerifiedReport = false)
    {
        return Task.Run(() =>
        {
            var saved = SavedAnalysis.Read(
                dumpPath, outDir, identity, typeof(MainWindow).Assembly.GetName().Version,
                NativeAnalyzerBridge.AnalyzerBuild, cancellationToken, options, requireVerifiedReport);
            cancellationToken.ThrowIfCancellationRequested();
            var companions = saved is null ? null : ResolveCompanionPaths(saved.Summary, dumpPath, outDir, cancellationToken);
            return (saved, companions);
        }, cancellationToken);
    }

    private async Task<bool> TryLoadExistingAnalysisAsync(
        string dumpPath,
        string outDir,
        DumpIdentityContract selectedIdentity,
        DumpToolInvocationOptions options,
        bool waitForSummaryAppearance,
        bool requireVerifiedReport,
        CancellationToken cancellationToken)
    {
        cancellationToken.ThrowIfCancellationRequested();
        var identitySummaryPath = NativeAnalyzerBridge.ResolveSummaryPath(outDir, selectedIdentity);
        var compatibilitySummaryPath = NativeAnalyzerBridge.ResolveSummaryPath(dumpPath, outDir);

        var summaryExists = await Task.Run(
            () => File.Exists(identitySummaryPath) || File.Exists(compatibilitySummaryPath),
            cancellationToken);
        if (waitForSummaryAppearance && !summaryExists)
        {
            for (var i = 0; i < 15 && !summaryExists; i++)
            {
                cancellationToken.ThrowIfCancellationRequested();
                await Task.Delay(100, cancellationToken);
                summaryExists = await Task.Run(
                    () => File.Exists(identitySummaryPath) || File.Exists(compatibilitySummaryPath),
                    cancellationToken);
            }
        }

        if (_isClosed || !summaryExists)
        {
            return false;
        }

        for (var attempt = 0; attempt < 5; attempt++)
        {
            try
            {
                cancellationToken.ThrowIfCancellationRequested();
                if (_isClosed)
                {
                    return false;
                }
                var (saved, companions) = await ReadSavedAnalysisAsync(
                    dumpPath, outDir, selectedIdentity, options, cancellationToken, requireVerifiedReport);
                cancellationToken.ThrowIfCancellationRequested();
                if (_isClosed || saved is null || saved.NeedsReanalysis)
                {
                    return false;
                }

                _currentSummaryPath = saved.SummaryPath;
                RenderSummary(saved.Summary, companions);
                await RenderAdvancedArtifactsAsync(
                    dumpPath,
                    outDir,
                    saved.Summary.DumpIdentity,
                    cancellationToken);
                cancellationToken.ThrowIfCancellationRequested();
                if (_isClosed)
                {
                    return true;
                }
                SetBusy(false, AnalysisStatus(T(
                    "Loaded the saved analysis. Select Analyze again to refresh.",
                    "저장된 분석 결과를 불러왔습니다. 갱신하려면 다시 분석을 누르세요.")));
                NavView.SelectedItem = NavTriage;
                return true;
            }
            catch (OperationCanceledException)
            {
                throw;
            }
            catch (Exception ex)
            {
                Debug.WriteLine($"TryLoadExistingAnalysisAsync attempt {attempt}: {ex.GetType().Name}: {ex.Message}");
                await Task.Delay(100, cancellationToken);
            }
        }

        return false;
    }

    private async Task EndWithoutResultAsync(
        string message, string dumpPath, string outDir, DumpIdentityContract? precomputedIdentity,
        DumpToolInvocationOptions options)
    {
        // Rendering again would overwrite an unsaved review of this dump.
        if (_vm.CurrentSummary is not null)
        {
            SetBusy(false, message);
            return;
        }

        // The analysis token may already be canceled. A second cancel, a new
        // analysis or closing the window must also stop this disk read.
        using var fallbackCts = new CancellationTokenSource();
        _analysisCts = fallbackCts;
        var token = fallbackCts.Token;
        try
        {
            SetBusy(true, message);
            var identity = await DumpIdentityContract.ResolveOrComputeAsync(dumpPath, precomputedIdentity, token);
            var (saved, companions) = await ReadSavedAnalysisAsync(dumpPath, outDir, identity, options, token);
            token.ThrowIfCancellationRequested();
            if (_isClosed || !ReferenceEquals(_analysisCts, fallbackCts) || saved is null)
            {
                return;
            }
            if (!options.Debug && !saved.Summary.PathRedactionApplied)
            {
                message += Environment.NewLine + T(
                    "The previous report may contain local paths. Analyze again to view a redacted report.",
                    "이전 보고서에 PC 경로가 포함될 수 있어 표시하지 않았습니다. 다시 분석하면 경로를 가린 보고서를 볼 수 있습니다.");
                return;
            }
            _currentSummaryPath = saved.SummaryPath;
            RenderSummary(saved.Summary, companions);
            NavView.SelectedItem = NavTriage;
            message += Environment.NewLine + (saved.NeedsReanalysis
                ? T("Showing the earlier saved analysis instead; a new one may differ. Press Analyze on the dashboard to try again.",
                    "대신 이전에 저장된 분석 결과를 보여 줍니다. 새로 분석하면 달라질 수 있습니다. 다시 시도하려면 최근 기록에서 \"지금 분석\"을 누르세요.")
                : T("Showing the saved analysis.", "저장된 분석 결과를 보여 줍니다."));

            await RenderAdvancedArtifactsAsync(dumpPath, outDir, identity, token);
        }
        catch (OperationCanceledException) when (token.IsCancellationRequested)
        {
            // Keep whatever was already shown.
        }
        catch (Exception ex)
        {
            Debug.WriteLine($"Showing the saved analysis failed: {ex.GetType().Name}: {ex.Message}");
        }
        finally
        {
            if (ReferenceEquals(_analysisCts, fallbackCts))
            {
                _analysisCts = null;
                if (!_isClosed)
                {
                    SetBusy(false, AnalysisStatus(message));
                }
            }
        }
    }

    private async Task AnalyzeAsync(bool preferExistingArtifacts, bool waitForSummaryAppearance = false)
    {
        if (_isClosed)
        {
            return;
        }
        var dumpPath = DumpPathBox.Text.Trim();
        if (string.IsNullOrWhiteSpace(dumpPath))
        {
            StatusText.Text = T("Select a .dmp file first.", "먼저 .dmp 파일을 선택하세요.");
            return;
        }

        dumpPath = Path.GetFullPath(dumpPath);
        if (!File.Exists(dumpPath))
        {
            StatusText.Text = T("Dump file not found: ", "덤프 파일을 찾을 수 없습니다: ") + dumpPath;
            return;
        }

        var options = _vm.BuildInvocationOptions(
            dumpPath, OutputDirBox.Text.Trim(), _startupOptions.Language, false, _startupOptions);
        var outDir = NativeAnalyzerBridge.ResolveOutputDirectory(dumpPath, options.OutDir);

        // Take over from a running analysis before the first await, so a
        // second click cannot interleave with this one and win with the
        // older selection. Each invocation disposes its own CTS on exit
        // so a still-unwinding predecessor never sees a disposed CTS.
        var previousCts = _analysisCts;
        using var analysisCts = new CancellationTokenSource();
        _analysisCts = analysisCts;
        var cancellationToken = analysisCts.Token;
        bool IsCurrentAnalysis() => ReferenceEquals(_analysisCts, analysisCts);

        DumpIdentityContract? precomputedIdentity = null;
        string? failureMessage = null;
        try
        {
            previousCts?.Cancel();
            var targetChanged =
                !string.Equals(_vm.CurrentDumpPath, dumpPath, StringComparison.OrdinalIgnoreCase) ||
                !string.Equals(_vm.CurrentOutDir, outDir, StringComparison.OrdinalIgnoreCase);
            precomputedIdentity =
                !targetChanged && _vm.CurrentSummary?.DumpIdentity is { IsValid: true } existingIdentity
                    ? existingIdentity
                    : null;
            _vm.CurrentDumpPath = dumpPath;
            _vm.CurrentOutDir = outDir;
            if (targetChanged)
            {
                // The panels still show the previous dump. If this analysis
                // fails or is canceled they must not stay under the new name.
                // A failed or canceled re-analysis of the same dump keeps the
                // shown summary, and saving it keeps working.
                _currentSummaryPath = null;
                ClearRenderedSummary();
            }

            SetBusy(true, T("Preparing analysis…", "분석을 준비 중입니다…"));
            await PromoteLearnedDumpLocationAsync(dumpPath);
            cancellationToken.ThrowIfCancellationRequested();
            if (_isClosed || !IsCurrentAnalysis())
            {
                return;
            }
            // The recent-dump list refreshes in the background; the analysis
            // does not depend on it.
            _ = RefreshDiscoveredDumpsAsync();

            var helperAnalysis = _startupOptions.WaitAnalysisPid is not null &&
                !string.IsNullOrWhiteSpace(_startupOptions.DumpPath) &&
                string.Equals(Path.GetFullPath(_startupOptions.DumpPath), dumpPath, StringComparison.OrdinalIgnoreCase);
            if (helperAnalysis && _startupOptions.WaitAnalysisPid is int pid)
            {
                SetBusy(true, T("Waiting for the helper's analysis…", "헬퍼가 시작한 분석을 기다리고 있습니다…"));
                var finished = await NativeAnalyzerBridge.WaitForHelperAnalysisAsync(pid, cancellationToken);
                cancellationToken.ThrowIfCancellationRequested();
                if (_isClosed || !IsCurrentAnalysis())
                    return;
                if (!finished)
                {
                    SetBusy(false, T(
                        "The helper's analysis may still be running. Select Analyze again when it finishes.",
                        "헬퍼가 시작한 분석이 아직 진행 중일 수 있습니다. 완료되면 다시 분석을 누르세요."));
                    return;
                }
                _startupOptions.WaitAnalysisPid = null;
                preferExistingArtifacts = true;
                waitForSummaryAppearance = false;
            }
            if (preferExistingArtifacts)
            {
                SetBusy(true, T(
                    "Checking for existing analysis artifacts...",
                    "기존 분석 결과를 확인 중입니다..."));
                precomputedIdentity = await DumpIdentityContract.ComputeAsync(dumpPath, cancellationToken);
                if (await TryLoadExistingAnalysisAsync(
                    dumpPath, outDir, precomputedIdentity, options, waitForSummaryAppearance, helperAnalysis, cancellationToken))
                {
                    return;
                }
            }

            if (_isClosed || !IsCurrentAnalysis())
            {
                return;
            }
            cancellationToken.ThrowIfCancellationRequested();
            SetBusy(true, T("Analyzing dump with native engine...", "네이티브 엔진으로 덤프를 분석 중입니다..."));

            var (exitCode, nativeErr) = await NativeAnalyzerBridge.RunAnalyzeAsync(options, cancellationToken);
            cancellationToken.ThrowIfCancellationRequested();
            if (_isClosed || !IsCurrentAnalysis())
            {
                return;
            }
            if (exitCode == NativeAnalyzerBridge.UserCanceledExitCode)
            {
                failureMessage = T("Analysis canceled.", "분석이 취소되었습니다.");
                return;
            }

            if (exitCode != 0)
            {
                var prefix = T("Analysis failed. Exit code: ", "분석 실패. 종료 코드: ");
                failureMessage = prefix + exitCode;
                if (!string.IsNullOrWhiteSpace(nativeErr))
                {
                    failureMessage += "\n" + nativeErr;
                }
                return;
            }

            var selectedIdentity = await DumpIdentityContract.ResolveOrComputeAsync(
                dumpPath,
                precomputedIdentity,
                cancellationToken);
            cancellationToken.ThrowIfCancellationRequested();
            if (_isClosed || !IsCurrentAnalysis())
            {
                return;
            }
            precomputedIdentity = selectedIdentity;
            var identitySummaryPath = NativeAnalyzerBridge.ResolveSummaryPath(outDir, selectedIdentity);
            var compatibilitySummaryPath = NativeAnalyzerBridge.ResolveSummaryPath(dumpPath, outDir);
            var postLoad = await Task.Run(() =>
            {
                cancellationToken.ThrowIfCancellationRequested();
                var path = File.Exists(identitySummaryPath)
                    ? identitySummaryPath
                    : compatibilitySummaryPath;
                if (!File.Exists(path))
                {
                    return (Exists: false, SummaryPath: path, Summary: (AnalysisSummary?)null, Companions: (ResolvedCompanionPaths?)null);
                }

                var loadedSummary = AnalysisSummary.LoadFromSummaryFile(path);
                var companions = loadedSummary.DumpIdentity == selectedIdentity
                    ? ResolveCompanionPaths(loadedSummary, dumpPath, outDir, cancellationToken)
                    : null;
                return (Exists: true, SummaryPath: path, Summary: (AnalysisSummary?)loadedSummary, Companions: companions);
            }, cancellationToken);
            cancellationToken.ThrowIfCancellationRequested();
            if (_isClosed || !IsCurrentAnalysis())
            {
                return;
            }
            if (!postLoad.Exists || postLoad.Summary is null)
            {
                failureMessage = T("Analysis finished but summary file is missing: ", "분석은 끝났지만 요약 파일이 없습니다: ") + postLoad.SummaryPath;
                return;
            }

            var summary = postLoad.Summary;
            if (summary.DumpIdentity != selectedIdentity)
            {
                failureMessage = T(
                    "Analysis output does not match the selected dump. Run analysis again.",
                    "분석 결과가 선택한 덤프와 일치하지 않습니다. 다시 분석해 주세요.");
                return;
            }
            if (!options.Debug && !summary.PathRedactionApplied)
            {
                failureMessage = T(
                    "The new report does not confirm path redaction. Analyze again before sharing.",
                    "새 보고서의 경로 가림 여부를 확인할 수 없습니다. 공유하기 전에 다시 분석하세요.");
                return;
            }
            _currentSummaryPath = postLoad.SummaryPath;
            RenderSummary(summary, postLoad.Companions);
            await RenderAdvancedArtifactsAsync(
                dumpPath,
                outDir,
                summary.DumpIdentity,
                cancellationToken);
            cancellationToken.ThrowIfCancellationRequested();
            if (_isClosed || !IsCurrentAnalysis())
            {
                return;
            }
            SetBusy(false, AnalysisStatus(T("Analysis complete.", "분석이 완료됐습니다.")));
            NavView.SelectedItem = NavTriage;
        }
        catch (OperationCanceledException)
        {
            failureMessage = T("Analysis canceled.", "분석이 취소되었습니다.");
        }
        catch (Exception ex)
        {
            failureMessage = T("Analysis failed: ", "분석 실패: ") + ex.Message;
        }
        finally
        {
            if (IsCurrentAnalysis())
            {
                _analysisCts = null;
                if (!_isClosed && failureMessage is not null)
                {
                    await EndWithoutResultAsync(failureMessage, dumpPath, outDir, precomputedIdentity, options);
                }
            }
        }
    }

    private string AnalysisStatus(string message)
    {
        if (_vm.CurrentSummary?.CrashLoggerLogPath is { Length: > 0 } && _currentCrashLoggerLogPath is null)
            message += Environment.NewLine + T(
                "The original Crash Logger file could not be verified. Analyze again before opening the log.",
                "분석에 사용한 Crash Logger 원본을 확인할 수 없어 연결하지 않았습니다. 다시 분석해 주세요.");
        if (_blackboxNotVerified)
            message += Environment.NewLine + T(
                "Blackbox events could not be verified. Restore the original file or analyze again.",
                "블랙박스 기록이 이번 분석과 일치하는지 확인할 수 없습니다. 원본 파일을 복원하거나 다시 분석하세요.");
        return message;
    }

    private void RenderSummary(AnalysisSummary summary, ResolvedCompanionPaths? companions)
    {
        CaptureTriageDraft();
        StopWatchingHelperLog();
        _currentCrashLoggerLogPath = companions?.CrashLoggerLogPath;
        _currentSecondFaultDumpPath = companions?.SecondFaultDumpPath;
        _currentHelperLogPath = companions?.HelperLogPath;
        UpdateArtifactButtonVisibility();

        _vm.PopulateSummary(summary, hasRelatedLogs: TriageArtifactButtonsPanel.Visibility == Visibility.Visible);
        SetAnalysisContentVisibility(true);

        RenderPrimaryAnalysis(summary);

        SummarySentenceText.Text = _vm.SummarySentence;
        BucketText.Text = _vm.BucketText;
        RawDataDumpNameText.Text = _vm.DumpFileName;
        RawDataModuleChipText.Text = _vm.ModuleText;
        RawDataBucketChipText.Text = _vm.BucketText;
        RawDataModChipText.Text = _vm.ModNameText;
        RawDataModChipBox.Visibility = string.IsNullOrWhiteSpace(_vm.ModNameText)
            ? Visibility.Collapsed : Visibility.Visible;
        RawDataPathRedactionBadge.Visibility = summary.PathRedactionApplied ? Visibility.Visible : Visibility.Collapsed;
        UpdateRawDataMetaLayout();
        UpdateRawDataTabLabels();

        CrashContextSummaryText.Text = _vm.CrashContextSummary;
        ModuleText.Text = _vm.ModuleText;
        ModNameText.Text = _vm.ModNameText;

        CopySummaryButton.IsEnabled = true;
        CopyShareButton.IsEnabled = true;

        QuickPrimaryValueText.Text = _vm.QuickPrimaryValue;
        QuickConfidenceValueText.Text = _vm.QuickConfidenceValue;
        QuickPrimaryLabelText.Text = _vm.QuickPrimaryLabel;
        QuickActionsValueText.Text = _vm.QuickActionsValue;
        QuickEventsValueText.Text = _vm.QuickEventsValue;
        RecaptureContextTitleText.Text = _vm.RecaptureContextTitle;
        RecaptureContextDetailsText.Text = _vm.RecaptureContextDetails;
        RecaptureContextCard.Visibility = _vm.ShowRecaptureContext
            ? Visibility.Visible
            : Visibility.Collapsed;

        ConflictCandidatesPanel.Visibility = _vm.ConflictComparisonRows.Count > 0
            ? Visibility.Visible
            : Visibility.Collapsed;
        AdvancedConflictCandidatesPanel.Visibility = ConflictCandidatesPanel.Visibility;
        ImmediateRecommendationsSection.Visibility = _vm.ImmediateRecommendations.Count > 0
            ? Visibility.Visible
            : Visibility.Collapsed;
        VerificationRecommendationsSection.Visibility = _vm.VerificationRecommendations.Count > 0
            ? Visibility.Visible
            : Visibility.Collapsed;
        RecaptureRecommendationsSection.Visibility = _vm.RecaptureRecommendations.Count > 0
            ? Visibility.Visible
            : Visibility.Collapsed;

        if (_vm.ShowTroubleshooting)
        {
            TroubleshootingTitleText.Text = _vm.TroubleshootingTitle;
            TroubleshootingCard.Visibility = Visibility.Visible;
            TroubleshootingList.ItemsSource = _vm.TroubleshootingSteps;
        }
        else
        {
            TroubleshootingCard.Visibility = Visibility.Collapsed;
        }

        PopulateTriageEditor(summary);
        if (_currentHelperLogPath is null && _vm.CurrentDumpPath is { Length: > 0 } dumpPath)
        {
            _ = WatchForHelperLogAsync(dumpPath);
        }
    }

    private void RenderPrimaryAnalysis(AnalysisSummary summary)
    {
        var (kind, title) = _vm.IncidentHeading;
        SnapshotSectionTitleText.Text = title;
        IncidentDumpNameText.Text = _vm.DumpFileName;
        var (glyph, brush) = kind switch
        {
            "other_process" => ("\uE946", "AccentBrush"),
            "clean_exit" => ("\uE73E", "SuccessBrush"),
            "forced_close" => ("\uE711", "ConfidenceLowBrush"),
            "process_exit_crash" => ("\uEA39", "ConfidenceHighBrush"),
            "slow_shutdown" => ("\uE916", "ConfidenceMediumBrush"),
            "snapshot" => ("\uE714", "AccentBrush"),
            "freeze" => ("\uE916", "ConfidenceMediumBrush"),
            _ => ("\uEA39", "ConfidenceHighBrush"),
        };
        IncidentIcon.Glyph = glyph;
        IncidentIcon.Foreground = (Brush)Application.Current.Resources[brush];

        var answer = summary.QuickAnswer;
        var modFile = _vm.QuickAnswerModFile;
        QuickAnswerLabelText.Text = modFile.Length > 0
            ? T("Most likely mod", "원인일 가능성이 높은 모드")
            : kind is "crash" or "freeze"
                ? T("Suspected cause", "의심되는 원인")
                : T("What happened", "발생한 상황");
        QuickAnswerHeadlineText.Text = modFile.Length > 0
            ? AnalysisSummary.FirstNonEmpty(answer?.SuspectMod ?? string.Empty, modFile)
            : answer?.Headline ?? string.Empty;
        QuickAnswerContextNoteText.Text = _vm.QuickAnswerContextNote;
        QuickAnswerContextNoteText.Visibility = string.IsNullOrWhiteSpace(QuickAnswerContextNoteText.Text)
            ? Visibility.Collapsed
            : Visibility.Visible;
        QuickAnswerModFileText.Text = T("Check in your mod manager (MO2, etc.) · ", "모드 매니저(MO2 등)에서 확인 · ") + modFile;
        QuickAnswerModFileText.Visibility = modFile.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
        ModSafetyText.Visibility = kind is "crash" or "freeze" ? Visibility.Visible : Visibility.Collapsed;
        QuickAnswerCard.Visibility = _vm.HasQuickAnswer ? Visibility.Visible : Visibility.Collapsed;
        QuickAnswerFallbackText.Text = _vm.SummarySentence;
        QuickAnswerFallbackCard.Visibility = _vm.HasQuickAnswer ? Visibility.Collapsed : Visibility.Visible;

        var (filled, confidence) = _vm.QuickAnswerConfidence;
        var confidenceColor = (Brush)Application.Current.Resources[filled switch
        {
            3 => "ConfidenceHighBrush",
            2 => "ConfidenceMediumBrush",
            1 => "ConfidenceLowBrush",
            _ => "ConfidenceTrackBrush",
        }];
        var trackColor = (Brush)Application.Current.Resources["ConfidenceTrackBrush"];
        QuickAnswerConfidenceBars.Visibility = filled == 0 ? Visibility.Collapsed : Visibility.Visible;
        QuickAnswerConfidenceBar1.Background = filled >= 1 ? confidenceColor : trackColor;
        QuickAnswerConfidenceBar2.Background = filled >= 2 ? confidenceColor : trackColor;
        QuickAnswerConfidenceBar3.Background = filled >= 3 ? confidenceColor : trackColor;
        QuickAnswerConfidenceText.Text = confidence;

        QuickAnswerActionText.Text = AnalysisSummary.FirstNonEmpty(answer?.Action ?? string.Empty,
            T("Check whether the problem repeats and note what you were doing when it happened.",
              "같은 문제가 반복되는지 확인하고, 문제가 생겼을 때 무엇을 하고 있었는지 기억해 두세요."));
        QuickAnswerWhyText.Text = answer?.WhyNotCertain ?? string.Empty;
        QuickAnswerWhyBox.Visibility = string.IsNullOrWhiteSpace(QuickAnswerWhyText.Text)
            ? Visibility.Collapsed : Visibility.Visible;
        QuickAnswerHowText.Text = answer?.HowItCrashed ?? string.Empty;
        QuickAnswerHowBox.Visibility = string.IsNullOrWhiteSpace(QuickAnswerHowText.Text)
            ? Visibility.Collapsed : Visibility.Visible;
        UpdateQuickAnswerDetailsLayout();

        CorrelationBadge.Text = _vm.CorrelationBadgeText;
        CorrelationInfoBar.IsOpen = _vm.ShowCorrelationBadge;
        PathRedactionBadge.Visibility = summary.PathRedactionApplied ? Visibility.Visible : Visibility.Collapsed;
        PathReviewHintText.Visibility = summary.PathRedactionApplied ? Visibility.Collapsed : Visibility.Visible;
        PlainCluesTitleText.Text = _vm.PlainCluesHeading;
        PlainCluesSection.Visibility = _vm.PlainClueItems.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
        PlainLeadsBox.Visibility = _vm.PlainLeadItems.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
        PlainChecksBox.Visibility = _vm.PlainCheckItems.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
        UpdatePlainDetailsLayout();
        UpdatePlainDetailsHint();
    }

    private void UpdatePlainDetailsHint()
    {
        AdvancedAnalysisCountsText.Text = _vm.PlainDetailsHint;
        AutomationProperties.SetHelpText(AdvancedAnalysisToggleButton, AdvancedAnalysisCountsText.Text);
    }

    private async Task WatchForHelperLogAsync(string dumpPath)
    {
        using var watch = new CancellationTokenSource();
        _helperLogWatchCts = watch;
        try
        {
            var token = watch.Token;
            var path = await Task.Run(() => MainWindowViewModel.WaitForSiblingHelperLogAsync(dumpPath, token), token);
            if (watch.IsCancellationRequested || path is null)
            {
                return;
            }
            _currentHelperLogPath = path;
            UpdateArtifactButtonVisibility();
            _vm.HasPlainRelatedLogs = true;
            UpdatePlainDetailsLayout();
            UpdatePlainDetailsHint();
        }
        catch (OperationCanceledException) when (watch.IsCancellationRequested)
        {
            // The window closed or the rendered dump changed.
        }
        catch (Exception ex)
        {
            Debug.WriteLine($"Watching for the Helper log failed: {ex.GetType().Name}: {ex.Message}");
        }
        finally
        {
            if (ReferenceEquals(_helperLogWatchCts, watch))
            {
                _helperLogWatchCts = null;
            }
        }
    }

    private void StopWatchingHelperLog()
    {
        _helperLogWatchCts?.Cancel();
        _helperLogWatchCts = null;
    }

    private void UpdateArtifactButtonVisibility()
    {
        var hasSecondFault = !string.IsNullOrWhiteSpace(_currentSecondFaultDumpPath);
        var hasHelperLog = !string.IsNullOrWhiteSpace(_currentHelperLogPath);
        var hasCrashLoggerLog = !string.IsNullOrWhiteSpace(_currentCrashLoggerLogPath);
        SecondFaultInfoBar.IsOpen = hasSecondFault;
        TriageOpenSecondFaultButton.Visibility = RawDataOpenSecondFaultButton.Visibility =
            hasSecondFault ? Visibility.Visible : Visibility.Collapsed;
        TriageOpenHelperLogButton.Visibility = RawDataOpenHelperLogButton.Visibility =
            hasHelperLog ? Visibility.Visible : Visibility.Collapsed;
        TriageOpenCrashLoggerButton.Visibility = RawDataOpenCrashLoggerButton.Visibility =
            hasCrashLoggerLog ? Visibility.Visible : Visibility.Collapsed;
        TriageArtifactButtonsPanel.Visibility = hasSecondFault || hasHelperLog || hasCrashLoggerLog
            ? Visibility.Visible : Visibility.Collapsed;
    }

    private void ClearRenderedSummary()
    {
        CaptureTriageDraft();
        StopWatchingHelperLog();
        _vm.ClearSummary();
        SetAnalysisContentVisibility(false);
        CopySummaryButton.IsEnabled = false;
        CopyShareButton.IsEnabled = false;
        _currentCrashLoggerLogPath = null;
        _currentSecondFaultDumpPath = null;
        _currentHelperLogPath = null;
        UpdateArtifactButtonVisibility();
        UpdatePlainDetailsHint();
        PlainCluesTitleText.Text = _vm.PlainCluesHeading;
        PlainCluesSection.Visibility = PlainLeadsBox.Visibility = PlainChecksBox.Visibility = Visibility.Collapsed;
        UpdatePlainDetailsLayout();
        SetTriageEditorEnabled(false);
        QuickEventsValueText.Text = "-";
        ResetDeferredRawDataState();
        ReportTextBox.Text = string.Empty;
        WctTextBox.Text = string.Empty;
        RawDataTabs.SelectedItem = RawDataReportTab;
        UpdateRawDataTabLabels();
    }

    private void ResetDeferredRawDataState()
    {
        _rawDataGeneration++;
        _detailedCopyGeneration++;
        _isCopyingDetailedDiagnostics = false;
        SetDetailedCopyLabel(DetailedCopyLabel);
        UpdateDetailedCopyEnabled();
        try
        {
            _rawDataCts?.Cancel();
        }
        catch (ObjectDisposedException)
        {
        }
        _rawDataTargetDumpPath = null;
        _rawDataTargetOutDir = null;
        _rawDataTargetIdentity = DumpIdentityContract.Invalid;
        _blackboxNotVerified = false;
        _rawDataArtifacts = null;
        _rawDataLoadTask = null;
        SetRawDataStatus(RawDataLoadState.Empty);
    }

    private void SetRawDataStatus(RawDataLoadState state, string? errorMessage = null)
    {
        _rawDataStatus = (state, errorMessage);
        UpdateRawDataFileStatus();
    }

    private void RawDataRetryButton_Click(object sender, RoutedEventArgs e)
    {
        if (_rawDataArtifacts?.NeedsRegeneration == true)
            _rawDataArtifacts = null;
        _ = EnsureRawDataLoadedAsync();
    }

    private void CopySummaryButton_Click(object sender, RoutedEventArgs e) => CopySummaryToClipboard();

    private void CopySummaryToClipboard()
    {
        var text = _vm.BuildSummaryClipboardText();
        if (string.IsNullOrWhiteSpace(text))
        {
            StatusText.Text = T("No summary to copy yet.", "아직 복사할 요약이 없습니다.");
            return;
        }

        try
        {
            var dataPackage = new DataPackage();
            dataPackage.SetText(text);
            Clipboard.SetContent(dataPackage);
            Clipboard.Flush();
            StatusText.Text = T("Copied crash summary to clipboard.", "크래시 요약을 클립보드에 복사했습니다.");
        }
        catch (Exception ex)
        {
            StatusText.Text = T("Failed to copy to clipboard: ", "클립보드 복사 실패: ") + ex.Message;
        }
    }

    private void CopySummaryAccelerator_Invoked(KeyboardAccelerator sender, KeyboardAcceleratorInvokedEventArgs args)
    {
        if ((TriagePanel.Visibility == Visibility.Visible || RawDataPanel.Visibility == Visibility.Visible) &&
            CopySummaryButton.IsEnabled)
        {
            args.Handled = true;
            CopySummaryToClipboard();
        }
    }

    private void UpdateDetailedCopyEnabled()
    {
        CopyDetailedDiagnosticsButton.IsEnabled = RawDataCopyDetailedButton.IsEnabled =
            !BusyRing.IsActive && !_isCopyingDetailedDiagnostics && _vm.CurrentSummary is not null;
    }

    private async void CopyDetailedDiagnosticsButton_Click(object sender, RoutedEventArgs e)
    {
        var generation = ++_detailedCopyGeneration;
        _isCopyingDetailedDiagnostics = true;
        UpdateDetailedCopyEnabled();
        SetDetailedCopyLabel(DetailedCopyLabel);
        var showFeedback = false;
        try
        {
            await EnsureRawDataLoadedAsync();
            if (_isClosed || generation != _detailedCopyGeneration || BusyRing.IsActive)
            {
                return;
            }

            var text = _vm.BuildDetailedDiagnosticsClipboardText(
                _rawDataArtifacts?.ReportText,
                _rawDataArtifacts?.WctText);
            if (string.IsNullOrWhiteSpace(text))
            {
                return;
            }
            var dataPackage = new DataPackage();
            dataPackage.SetText(text);
            Clipboard.SetContent(dataPackage);
            Clipboard.Flush();

            var rawReadFailed = _rawDataStatus.State == RawDataLoadState.Failed || _rawDataArtifacts?.HasReport == false;
            var message = rawReadFailed
                ? T("Copied summary fallback (raw files unreadable)", "요약 기반 복사됨 (원시 파일 읽기 실패)")
                : T("Copied! Paste into AI chat (Ctrl+V)", "복사됨! AI 채팅에 Ctrl+V로 붙여넣으세요");
            SetDetailedCopyLabel(message);
            StatusText.Text = rawReadFailed
                ? T("Could not read report/WCT files; copied the summary-based diagnostics instead.",
                    "리포트/WCT 파일을 읽지 못해 요약 기반 진단 데이터를 대신 복사했습니다.")
                : message;
            showFeedback = true;
        }
        catch (Exception ex)
        {
            if (!_isClosed && generation == _detailedCopyGeneration)
            {
                SetDetailedCopyLabel(T("Copy failed", "복사 실패"));
                StatusText.Text = T("Failed to copy to clipboard: ", "클립보드 복사 실패: ") + ex.Message;
                showFeedback = true;
            }
        }
        finally
        {
            if (!_isClosed && generation == _detailedCopyGeneration)
            {
                _isCopyingDetailedDiagnostics = false;
                UpdateDetailedCopyEnabled();
            }
        }

        if (showFeedback)
        {
            await Task.Delay(2500);
            if (!_isClosed && generation == _detailedCopyGeneration)
            {
                SetDetailedCopyLabel(DetailedCopyLabel);
            }
        }
    }

    private void CopyShareButton_Click(object sender, RoutedEventArgs e)
    {
        var text = _vm.BuildCommunityShareText();
        if (string.IsNullOrWhiteSpace(text))
        {
            StatusText.Text = T("No summary to share yet.", "아직 공유할 요약이 없습니다.");
            return;
        }

        try
        {
            var dataPackage = new DataPackage();
            dataPackage.SetText(text);
            Clipboard.SetContent(dataPackage);
            Clipboard.Flush();
            StatusText.Text = T("Copied community share text to clipboard.", "커뮤니티 공유용 요약을 클립보드에 복사했습니다.");
        }
        catch (Exception ex)
        {
            StatusText.Text = T("Failed to copy to clipboard: ", "클립보드 복사 실패: ") + ex.Message;
        }
    }

    private async Task RenderAdvancedArtifactsAsync(
        string dumpPath,
        string outDir,
        DumpIdentityContract dumpIdentity,
        CancellationToken cancellationToken)
    {
        ResetDeferredRawDataState();
        _rawDataTargetDumpPath = dumpPath;
        _rawDataTargetOutDir = outDir;
        _rawDataTargetIdentity = dumpIdentity;
        ReportTextBox.Text = string.Empty;
        WctTextBox.Text = string.Empty;

        // Blackbox counts are needed for Triage. Report and WCT are read on demand.
        var summary = _vm.CurrentSummary;
        var blackboxArtifacts = await Task.Run(
            () => MainWindowViewModel.LoadBlackboxArtifacts(
                dumpPath,
                outDir,
                dumpIdentity,
                cancellationToken,
                summary),
            cancellationToken);
        cancellationToken.ThrowIfCancellationRequested();
        if (_isClosed)
        {
            return;
        }

        _blackboxNotVerified = blackboxArtifacts.NeedsRegeneration;
        _vm.PopulateAdvancedArtifacts(blackboxArtifacts);
        QuickEventsValueText.Text = _vm.QuickEventsValue;
        UpdateRawDataTabLabels(blackboxArtifacts.EventCount);

        if (ReferenceEquals(NavView.SelectedItem, NavRawData) &&
            ReferenceEquals(RawDataTabs.SelectedItem, RawDataReportTab))
        {
            await EnsureRawDataLoadedAsync();
        }
    }

    private Task EnsureRawDataLoadedAsync()
    {
        if (_isClosed ||
            _rawDataArtifacts is not null ||
            string.IsNullOrWhiteSpace(_rawDataTargetDumpPath) ||
            string.IsNullOrWhiteSpace(_rawDataTargetOutDir))
        {
            return Task.CompletedTask;
        }

        if (_rawDataLoadTask is { IsCompleted: false })
        {
            return _rawDataLoadTask;
        }

        _rawDataLoadTask = LoadRawDataAsync(_rawDataTargetDumpPath, _rawDataTargetOutDir, _rawDataTargetIdentity, _rawDataGeneration);
        return _rawDataLoadTask;
    }

    private async Task LoadRawDataAsync(string dumpPath, string outDir, DumpIdentityContract dumpIdentity, int generation)
    {
        var summary = _vm.CurrentSummary;
        if (summary is null)
            return;
        var missingReportText = T(MainWindowViewModel.MissingReportEn, MainWindowViewModel.MissingReportKo);
        var missingWctText = T(MainWindowViewModel.MissingWctEn, MainWindowViewModel.MissingWctKo);
        var rawDataCts = CancellationTokenSource.CreateLinkedTokenSource(_analysisCts?.Token ?? CancellationToken.None);
        _rawDataCts = rawDataCts;
        var cancellationToken = rawDataCts.Token;

        try
        {
            SetRawDataStatus(RawDataLoadState.Loading);
            var artifacts = await Task.Run(
                () => MainWindowViewModel.LoadRawDataArtifacts(
                    dumpPath,
                    outDir,
                    dumpIdentity,
                    missingReportText,
                    missingWctText,
                    cancellationToken,
                    summary),
                cancellationToken);
            cancellationToken.ThrowIfCancellationRequested();
            if (_isClosed || generation != _rawDataGeneration)
            {
                return;
            }

            ReportTextBox.Text = artifacts.ReportText;
            WctTextBox.Text = artifacts.WctText;
            _rawDataArtifacts = artifacts;
            SetRawDataStatus(RawDataLoadState.Empty);
        }
        catch (OperationCanceledException)
        {
            if (!_isClosed && generation == _rawDataGeneration)
            {
                SetRawDataStatus(RawDataLoadState.Empty);
            }
        }
        catch (Exception ex)
        {
            Debug.WriteLine($"EnsureRawDataLoadedAsync failed: {ex.GetType().Name}: {ex.Message}");
            if (!_isClosed && generation == _rawDataGeneration)
            {
                SetRawDataStatus(RawDataLoadState.Failed, ex.Message);
            }
        }
        finally
        {
            if (ReferenceEquals(_rawDataCts, rawDataCts))
            {
                _rawDataCts = null;
            }
            rawDataCts.Dispose();
        }
    }

    private void OpenOutputButton_Click(object sender, RoutedEventArgs e)
    {
        var outDir = _vm.CurrentOutDir;
        if (string.IsNullOrWhiteSpace(outDir) || !Directory.Exists(outDir))
        {
            StatusText.Text = T("Output folder is not available yet.", "출력 폴더가 아직 없습니다.");
            return;
        }

        try
        {
            Process.Start(new ProcessStartInfo
            {
                FileName = outDir,
                UseShellExecute = true,
                Verb = "open",
            });
        }
        catch (Exception ex)
        {
            StatusText.Text = T("Failed to open output folder: ", "출력 폴더 열기 실패: ") + ex.Message;
        }
    }

    private async void OpenCrashLoggerLogButton_Click(object sender, RoutedEventArgs e)
    {
        var logPath = _currentCrashLoggerLogPath;
        var summary = _vm.CurrentSummary;
        if (summary is null || string.IsNullOrWhiteSpace(logPath) || !AnalysisFiles.IsCrashLoggerFile(logPath))
        {
            StatusText.Text = T(
                "Paired Crash Logger log file was not found.",
                "짝지어진 Crash Logger 로그 파일을 찾지 못했습니다.");
            return;
        }
        try
        {
            using var verified = await Task.Run(() =>
                AnalysisFiles.OpenVerified(logPath, summary.CrashLoggerLogSha256, CancellationToken.None));
            if (_isClosed || !ReferenceEquals(_vm.CurrentSummary, summary) || logPath != _currentCrashLoggerLogPath)
                return;
            if (verified is null)
            {
                _currentCrashLoggerLogPath = null;
                UpdateArtifactButtonVisibility();
                StatusText.Text = T(
                    "The original Crash Logger file changed or is unavailable. Analyze again to refresh the link.",
                    "Crash Logger 원본 파일이 바뀌었거나 없어졌습니다. 다시 분석해 연결을 갱신하세요.");
                return;
            }
            Process.Start(new ProcessStartInfo
            {
                FileName = logPath,
                UseShellExecute = true,
                Verb = "open",
            });
        }
        catch (Exception ex)
        {
            StatusText.Text = T("Failed to open Crash Logger log: ", "Crash Logger 로그 열기 실패: ") + ex.Message;
        }
    }

    private async void OpenSecondFaultDumpButton_Click(object sender, RoutedEventArgs e)
    {
        await RunUiEventAsync(
            async () =>
            {
                var dumpPath = _currentSecondFaultDumpPath;
                if (string.IsNullOrWhiteSpace(dumpPath) || !File.Exists(dumpPath))
                {
                    StatusText.Text = T(
                        "Second-fault dump file was not found.",
                        "보조 덤프 파일을 찾지 못했습니다.");
                    return;
                }
                if (!string.Equals(Path.GetExtension(dumpPath), ".dmp", StringComparison.OrdinalIgnoreCase))
                {
                    StatusText.Text = T(
                        "Opening a second-fault dump requires a .dmp extension.",
                        "보조 덤프는 확장자가 .dmp일 때만 열 수 있습니다.");
                    return;
                }

                DumpPathBox.Text = dumpPath;
                await AnalyzeAsync(preferExistingArtifacts: true, waitForSummaryAppearance: false);
            },
            "Could not open the second-fault dump: ",
            "보조 덤프를 열지 못했습니다: ");
    }

    private void OpenHelperLogButton_Click(object sender, RoutedEventArgs e)
    {
        var logPath = _currentHelperLogPath;
        if (string.IsNullOrWhiteSpace(logPath) || !File.Exists(logPath))
        {
            StatusText.Text = T(
                "Session Helper log file was not found.",
                "세션 Helper 로그 파일을 찾지 못했습니다.");
            return;
        }
        if (!string.Equals(Path.GetExtension(logPath), ".txt", StringComparison.OrdinalIgnoreCase))
        {
            StatusText.Text = T(
                "Opening the session Helper log requires a .txt extension.",
                "세션 Helper 로그는 확장자가 .txt일 때만 열 수 있습니다.");
            return;
        }

        try
        {
            Process.Start(new ProcessStartInfo
            {
                FileName = logPath,
                UseShellExecute = true,
                Verb = "open",
            });
        }
        catch (Exception ex)
        {
            StatusText.Text = T("Failed to open Helper log: ", "Helper 로그 열기 실패: ") + ex.Message;
        }
    }

    private void CopyWctButton_Click(object sender, RoutedEventArgs e)
    {
        var text = WctTextBox.Text;
        if (string.IsNullOrWhiteSpace(text))
        {
            StatusText.Text = T("No WCT JSON to copy yet.", "복사할 WCT JSON이 없습니다.");
            return;
        }

        try
        {
            var dataPackage = new DataPackage();
            dataPackage.SetText(text);
            Clipboard.SetContent(dataPackage);
            Clipboard.Flush();
            StatusText.Text = T("Copied WCT JSON to clipboard.", "WCT JSON을 클립보드에 복사했습니다.");
        }
        catch (Exception ex)
        {
            StatusText.Text = T("Failed to copy to clipboard: ", "클립보드 복사 실패: ") + ex.Message;
        }
    }

    private void CopyReportButton_Click(object sender, RoutedEventArgs e)
    {
        var text = ReportTextBox.Text;
        if (string.IsNullOrWhiteSpace(text))
        {
            StatusText.Text = T("No report text to copy yet.", "복사할 리포트가 없습니다.");
            return;
        }

        try
        {
            var dataPackage = new DataPackage();
            dataPackage.SetText(text);
            Clipboard.SetContent(dataPackage);
            Clipboard.Flush();
            StatusText.Text = T("Copied full report to clipboard.", "전체 리포트를 클립보드에 복사했습니다.");
        }
        catch (Exception ex)
        {
            StatusText.Text = T("Failed to copy to clipboard: ", "클립보드 복사 실패: ") + ex.Message;
        }
    }
}
