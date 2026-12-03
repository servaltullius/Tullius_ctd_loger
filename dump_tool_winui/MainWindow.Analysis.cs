using System.Diagnostics;
using System.IO;

using Microsoft.UI.Xaml;

using Windows.ApplicationModel.DataTransfer;

namespace SkyrimDiagDumpToolWinUI;

public sealed partial class MainWindow
{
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

    private sealed record ResolvedCompanionPaths(
        string? CrashLoggerLogPath,
        string? SecondFaultDumpPath,
        string? HelperLogPath);

    private static ResolvedCompanionPaths ResolveCompanionPaths(
        AnalysisSummary summary,
        string dumpPath,
        string outDir)
    {
        return new ResolvedCompanionPaths(
            MainWindowViewModel.ResolveCrashLoggerLogPath(summary.CrashLoggerLogPath, dumpPath, outDir),
            MainWindowViewModel.ResolveSecondFaultDumpPath(summary.SecondFaultDumpFilename, dumpPath),
            MainWindowViewModel.ResolveHelperLogPath(dumpPath, outDir));
    }

    private static Task<(SavedAnalysis? Saved, ResolvedCompanionPaths? Companions)> ReadSavedAnalysisAsync(
        string dumpPath,
        string outDir,
        DumpIdentityContract identity,
        CancellationToken cancellationToken)
    {
        return Task.Run(() =>
        {
            var saved = SavedAnalysis.Read(
                dumpPath, outDir, identity, typeof(MainWindow).Assembly.GetName().Version,
                NativeAnalyzerBridge.AnalyzerBuild, cancellationToken);
            cancellationToken.ThrowIfCancellationRequested();
            var companions = saved is null ? null : ResolveCompanionPaths(saved.Summary, dumpPath, outDir);
            return (saved, companions);
        }, cancellationToken);
    }

    private async Task<bool> TryLoadExistingAnalysisAsync(
        string dumpPath,
        string outDir,
        DumpIdentityContract selectedIdentity,
        bool waitForSummaryAppearance,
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
                var (saved, companions) = await ReadSavedAnalysisAsync(dumpPath, outDir, selectedIdentity, cancellationToken);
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
                SetBusy(false, T(
                    "Loaded existing analysis artifacts. Click Analyze to refresh.",
                    "기존 분석 결과를 불러왔습니다. 다시 분석하려면 \"지금 분석\"을 누르세요."));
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
        string message, string dumpPath, string outDir, DumpIdentityContract? precomputedIdentity)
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
            var (saved, companions) = await ReadSavedAnalysisAsync(dumpPath, outDir, identity, token);
            token.ThrowIfCancellationRequested();
            if (_isClosed || !ReferenceEquals(_analysisCts, fallbackCts) || saved is null)
            {
                return;
            }
            _currentSummaryPath = saved.SummaryPath;
            RenderSummary(saved.Summary, companions);
            NavView.SelectedItem = NavTriage;
            message += Environment.NewLine + (saved.NeedsReanalysis
                ? T("Showing the earlier saved analysis instead; a new one may differ. Press Analyze on the dashboard to try again.",
                    "대신 이전에 저장된 분석 결과를 보여 줍니다. 새로 분석하면 달라질 수 있습니다. 다시 시도하려면 대시보드에서 \"지금 분석\"을 누르세요.")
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
                    SetBusy(false, message);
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

            await PromoteLearnedDumpLocationAsync(dumpPath);
            cancellationToken.ThrowIfCancellationRequested();
            if (_isClosed || !IsCurrentAnalysis())
            {
                return;
            }
            // The recent-dump list refreshes in the background; the analysis
            // does not depend on it.
            _ = RefreshDiscoveredDumpsAsync();

            if (preferExistingArtifacts)
            {
                SetBusy(true, T(
                    "Checking for existing analysis artifacts...",
                    "기존 분석 결과를 확인 중입니다..."));
                precomputedIdentity = await DumpIdentityContract.ComputeAsync(dumpPath, cancellationToken);
                if (await TryLoadExistingAnalysisAsync(
                    dumpPath, outDir, precomputedIdentity, waitForSummaryAppearance, cancellationToken))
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
                    ? ResolveCompanionPaths(loadedSummary, dumpPath, outDir)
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
            SetBusy(false, T("Analysis complete. The quick answer is at the top; details are below it.", "분석 완료. 맨 위의 빠른 답을 먼저 보고, 자세한 내용은 그 아래에서 확인하세요."));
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
                    await EndWithoutResultAsync(failureMessage, dumpPath, outDir, precomputedIdentity);
                }
            }
        }
    }

    private void RenderSummary(AnalysisSummary summary, ResolvedCompanionPaths? companions = null)
    {
        _vm.PopulateSummary(summary);
        SetAnalysisContentVisibility(true);

        QuickAnswerHeadlineText.Text = _vm.QuickAnswerHeadline;
        QuickAnswerActionText.Text = _vm.QuickAnswerAction;
        QuickAnswerWhyText.Text = _vm.QuickAnswerWhy;
        QuickAnswerWhyText.Visibility = string.IsNullOrWhiteSpace(_vm.QuickAnswerWhy)
            ? Visibility.Collapsed
            : Visibility.Visible;
        QuickAnswerHowText.Text = _vm.QuickAnswerHow;
        QuickAnswerHowText.Visibility = string.IsNullOrWhiteSpace(_vm.QuickAnswerHow)
            ? Visibility.Collapsed
            : Visibility.Visible;
        QuickAnswerCard.Visibility = _vm.HasQuickAnswer ? Visibility.Visible : Visibility.Collapsed;

        SummarySentenceText.Text = _vm.SummarySentence;
        BucketText.Text = _vm.BucketText;

        if (_vm.ShowCorrelationBadge)
        {
            CorrelationBadge.Text = _vm.CorrelationBadgeText;
            CorrelationBadge.Visibility = Visibility.Visible;
        }
        else
        {
            CorrelationBadge.Visibility = Visibility.Collapsed;
        }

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

        _currentCrashLoggerLogPath = companions is not null
            ? companions.CrashLoggerLogPath
            : MainWindowViewModel.ResolveCrashLoggerLogPath(
                summary.CrashLoggerLogPath,
                _vm.CurrentDumpPath,
                _vm.CurrentOutDir);
        TriageOpenCrashLoggerButton.Visibility = !string.IsNullOrWhiteSpace(_currentCrashLoggerLogPath)
            ? Visibility.Visible
            : Visibility.Collapsed;

        _currentSecondFaultDumpPath = companions is not null
            ? companions.SecondFaultDumpPath
            : MainWindowViewModel.ResolveSecondFaultDumpPath(
                summary.SecondFaultDumpFilename,
                _vm.CurrentDumpPath);
        TriageOpenSecondFaultButton.Visibility = !string.IsNullOrWhiteSpace(_currentSecondFaultDumpPath)
            ? Visibility.Visible
            : Visibility.Collapsed;

        _currentHelperLogPath = companions is not null
            ? companions.HelperLogPath
            : MainWindowViewModel.ResolveHelperLogPath(
                _vm.CurrentDumpPath,
                _vm.CurrentOutDir);
        TriageOpenHelperLogButton.Visibility = !string.IsNullOrWhiteSpace(_currentHelperLogPath)
            ? Visibility.Visible
            : Visibility.Collapsed;

        TriageArtifactButtonsPanel.Visibility =
            !string.IsNullOrWhiteSpace(_currentSecondFaultDumpPath) ||
            !string.IsNullOrWhiteSpace(_currentHelperLogPath) ||
            !string.IsNullOrWhiteSpace(_currentCrashLoggerLogPath)
                ? Visibility.Visible
                : Visibility.Collapsed;

        PopulateTriageEditor(summary);
    }

    private void ClearRenderedSummary()
    {
        _vm.ClearSummary();
        SetAnalysisContentVisibility(false);
        CopySummaryButton.IsEnabled = false;
        CopyShareButton.IsEnabled = false;
        _currentCrashLoggerLogPath = null;
        TriageOpenCrashLoggerButton.Visibility = Visibility.Collapsed;
        _currentSecondFaultDumpPath = null;
        TriageOpenSecondFaultButton.Visibility = Visibility.Collapsed;
        _currentHelperLogPath = null;
        TriageOpenHelperLogButton.Visibility = Visibility.Collapsed;
        TriageArtifactButtonsPanel.Visibility = Visibility.Collapsed;
        SetTriageEditorEnabled(false);
        QuickEventsValueText.Text = "-";
        ResetDeferredRawDataState();
        ReportTextBox.Text = string.Empty;
        WctTextBox.Text = string.Empty;
        SetRawDataContentVisibility(hasReport: false, hasWct: false);
    }

    private void ResetDeferredRawDataState()
    {
        _rawDataGeneration++;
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
        _rawDataLoaded = false;
        SetRawDataStatus(RawDataLoadState.Empty);
    }

    private void SetRawDataStatus(RawDataLoadState state, string? errorMessage = null)
    {
        _rawDataStatus = (state, errorMessage);
        ApplyRawDataEmptyText();
    }

    private void RawDataRetryButton_Click(object sender, RoutedEventArgs e)
    {
        _ = EnsureRawDataLoadedAsync();
    }

    private void CopySummaryButton_Click(object sender, RoutedEventArgs e)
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
        // Load Blackbox immediately so the Triage event count and tail list stay
        // accurate, while deferring Report.txt and Wct.json until the Raw Data
        // tab is actually opened.
        var blackboxArtifacts = await Task.Run(
            () => MainWindowViewModel.LoadBlackboxArtifacts(
                dumpPath,
                outDir,
                dumpIdentity,
                cancellationToken),
            cancellationToken);
        cancellationToken.ThrowIfCancellationRequested();
        if (_isClosed)
        {
            return;
        }

        _vm.PopulateAdvancedArtifacts(blackboxArtifacts);
        QuickEventsValueText.Text = _vm.QuickEventsValue;

        ResetDeferredRawDataState();
        _rawDataTargetDumpPath = dumpPath;
        _rawDataTargetOutDir = outDir;
        _rawDataTargetIdentity = dumpIdentity;
        ReportTextBox.Text = string.Empty;
        WctTextBox.Text = string.Empty;
        SetRawDataContentVisibility(hasReport: false, hasWct: false);

        if (ReferenceEquals(NavView.SelectedItem, NavRawData))
        {
            await EnsureRawDataLoadedAsync();
        }
    }

    private async Task EnsureRawDataLoadedAsync()
    {
        if (_isClosed ||
            _rawDataLoaded ||
            string.IsNullOrWhiteSpace(_rawDataTargetDumpPath) ||
            string.IsNullOrWhiteSpace(_rawDataTargetOutDir))
        {
            return;
        }

        var dumpPath = _rawDataTargetDumpPath;
        var outDir = _rawDataTargetOutDir;
        var dumpIdentity = _rawDataTargetIdentity;
        var generation = ++_rawDataGeneration;
        var missingReportText = T("Report file not found.", "리포트 파일이 없습니다.");
        var missingWctText = T("WCT file not found for this dump.", "이 덤프에 대한 WCT 파일이 없습니다.");

        try
        {
            _rawDataCts?.Cancel();
        }
        catch (ObjectDisposedException)
        {
        }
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
                    cancellationToken),
                cancellationToken);
            cancellationToken.ThrowIfCancellationRequested();
            if (_isClosed || generation != _rawDataGeneration)
            {
                return;
            }

            ReportTextBox.Text = artifacts.ReportText;
            WctTextBox.Text = artifacts.WctText;
            SetRawDataStatus(RawDataLoadState.Empty);
            SetRawDataContentVisibility(artifacts.HasReport, artifacts.HasWct);
            _rawDataLoaded = true;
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

    private void OpenCrashLoggerLogButton_Click(object sender, RoutedEventArgs e)
    {
        var logPath = _currentCrashLoggerLogPath;
        if (string.IsNullOrWhiteSpace(logPath) || !File.Exists(logPath))
        {
            StatusText.Text = T(
                "Paired Crash Logger log file was not found.",
                "짝지어진 Crash Logger 로그 파일을 찾지 못했습니다.");
            return;
        }
        if (!string.Equals(Path.GetExtension(logPath), ".log", StringComparison.OrdinalIgnoreCase))
        {
            StatusText.Text = T(
                "Opening the paired Crash Logger log requires a .log extension.",
                "짝지어진 Crash Logger 로그는 확장자가 .log일 때만 열 수 있습니다.");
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
