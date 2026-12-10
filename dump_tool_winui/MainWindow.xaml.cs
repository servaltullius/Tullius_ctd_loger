using System.Globalization;

using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;

namespace SkyrimDiagDumpToolWinUI;

public sealed partial class MainWindow : Window
{
    private readonly DumpToolInvocationOptions _startupOptions;
    private readonly MainWindowViewModel _vm;
    private DumpDiscoveryState _dumpDiscoveryState = new();
    private int _dumpDiscoveryGeneration;
    private enum LayoutTier { Wide, Compact, Narrow }
    private LayoutTier _currentLayoutTier = (LayoutTier)(-1);
    private CancellationTokenSource? _analysisCts;
    private CancellationTokenSource? _triageSaveCts;
    private CancellationTokenSource? _rawDataCts;
    private CancellationTokenSource? _helperLogWatchCts;
    private Task? _rawDataLoadTask;
    private bool _isClosed;
    private string? _currentSummaryPath;
    private string? _currentCrashLoggerLogPath;
    private string? _currentSecondFaultDumpPath;
    private string? _currentHelperLogPath;
    private string? _rawDataTargetDumpPath;
    private string? _rawDataTargetOutDir;
    private DumpIdentityContract _rawDataTargetIdentity = DumpIdentityContract.Invalid;
    private MainWindowViewModel.AdvancedArtifactsData? _rawDataArtifacts;
    private int _rawDataGeneration;
    private int _detailedCopyGeneration;
    private bool _isCopyingDetailedDiagnostics;
    private (RawDataLoadState State, string? ErrorMessage) _rawDataStatus;

    internal MainWindow(DumpToolInvocationOptions startupOptions, string? startupWarning)
    {
        _startupOptions = startupOptions;
        var isKorean = DumpToolInvocationOptions.IsKoreanLanguageToken(_startupOptions.Language) ||
                       (string.IsNullOrWhiteSpace(_startupOptions.Language) &&
                        string.Equals(CultureInfo.CurrentUICulture.TwoLetterISOLanguageName, "ko", StringComparison.OrdinalIgnoreCase));
        _vm = new MainWindowViewModel(isKorean);

        InitializeComponent();

        SystemBackdrop = new MicaBackdrop();

        ApplyLocalizedStaticText();
        HookWheelChainingForNestedControls();
        RootGrid.SizeChanged += RootGrid_SizeChanged;
        RootScrollViewer.SizeChanged += RootGrid_SizeChanged;
        Closed += MainWindow_Closed;

        PlainCluesList.ItemsSource = _vm.PlainClueItems;
        PlainLeadsList.ItemsSource = _vm.PlainLeadItems;
        PlainChecksList.ItemsSource = _vm.PlainCheckItems;
        SuspectsList.ItemsSource = _vm.Suspects;
        ImmediateRecommendationsList.ItemsSource = _vm.ImmediateRecommendations;
        VerificationRecommendationsList.ItemsSource = _vm.VerificationRecommendations;
        RecaptureRecommendationsList.ItemsSource = _vm.RecaptureRecommendations;
        ConflictCandidatesList.ItemsSource = _vm.ConflictComparisonRows;
        AdvancedConflictCandidatesList.ItemsSource = _vm.ConflictComparisonRows;
        CallstackList.ItemsSource = _vm.CallstackFrames;
        EvidenceList.ItemsSource = _vm.EvidenceItems;
        ResourcesList.ItemsSource = _vm.ResourceItems;
        EventsList.ItemsSource = _vm.EventItems;
        RecentDumpList.ItemsSource = _vm.RecentDumps;
        DumpSearchLocationsList.ItemsSource = _vm.DumpSearchLocations;

        CopySummaryButton.IsEnabled = false;
        CopyShareButton.IsEnabled = false;
        SetTriageEditorEnabled(false);
        SetAnalysisContentVisibility(false);
        UpdateRawDataFileStatus();
        RawDataTabs.SelectedItem = RawDataReportTab;
        RecentDumpsEmptyState.Visibility = Visibility.Collapsed;
        RecentDumpList.Visibility = Visibility.Collapsed;
        DumpSearchLocationsPanel.Visibility = Visibility.Collapsed;

        if (!string.IsNullOrWhiteSpace(startupOptions.DumpPath))
        {
            DumpPathBox.Text = startupOptions.DumpPath!;
        }
        if (!string.IsNullOrWhiteSpace(startupOptions.OutDir))
        {
            OutputDirBox.Text = startupOptions.OutDir!;
        }
        if (!string.IsNullOrWhiteSpace(startupWarning))
        {
            StatusText.Text = string.Equals(startupWarning, App.MissingNativeAnalyzerWarning, StringComparison.Ordinal)
                ? T(
                    "SkyrimDiagDumpToolNative.dll was not found next to SkyrimDiagDumpToolWinUI.exe.",
                    "SkyrimDiagDumpToolNative.dll을 SkyrimDiagDumpToolWinUI.exe 옆에서 찾지 못했습니다.")
                : startupWarning;
        }

        DispatcherQueue.TryEnqueue(() =>
        {
            if (_isClosed)
            {
                return;
            }
            _ = RunUiEventAsync(
                async () =>
                {
                    // Not awaited: an offline registered folder must not hold
                    // back the analysis of the dump the helper opened us for.
                    _ = RefreshDiscoveredDumpsAsync();
                    if (!string.IsNullOrWhiteSpace(_startupOptions.DumpPath))
                    {
                        await AnalyzeAsync(preferExistingArtifacts: true, waitForSummaryAppearance: true);
                    }
                },
                "Initial dump loading failed: ",
                "초기 덤프 불러오기 실패: ");
        });

        ApplyAdaptiveLayout();
    }

    private void MainWindow_Closed(object sender, WindowEventArgs args)
    {
        _isClosed = true;
        StopWatchingHelperLog();
        try
        {
            _analysisCts?.Cancel();
        }
        catch (ObjectDisposedException)
        {
            // Analysis already completed and disposed its token source.
        }
        try
        {
            _triageSaveCts?.Cancel();
        }
        catch (ObjectDisposedException)
        {
        }
        try
        {
            _rawDataCts?.Cancel();
        }
        catch (ObjectDisposedException)
        {
        }
    }

    private async Task RunUiEventAsync(
        Func<Task> action,
        string englishFailurePrefix,
        string koreanFailurePrefix)
    {
        try
        {
            await action();
        }
        catch (OperationCanceledException)
        {
            if (!_isClosed)
            {
                StatusText.Text = T("Operation canceled.", "작업이 취소되었습니다.");
            }
        }
        catch (Exception ex)
        {
            if (_isClosed)
            {
                return;
            }
            try
            {
                StatusText.Text = T(englishFailurePrefix, koreanFailurePrefix) + ex.Message;
            }
            catch (Exception statusEx)
            {
                System.Diagnostics.Debug.WriteLine(
                    $"UI event error reporting failed: {statusEx.GetType().Name}: {statusEx.Message}; " +
                    $"original={ex.GetType().Name}: {ex.Message}");
            }
        }
    }

    // A result that arrives in the background (a review saved, a dump scan)
    // replaces the status only while it still shows what was there when the
    // operation started; otherwise an analysis status or failure set meanwhile
    // stays, and the result is added on a new line.
    private void ShowBackgroundStatus(string statusAtStart, string message)
    {
        if (_isClosed)
        {
            return;
        }
        StatusText.Text = string.Equals(StatusText.Text, statusAtStart, StringComparison.Ordinal)
            ? message
            : StatusText.Text + Environment.NewLine + message;
    }

    private void SetBusy(bool isBusy, string message)
    {
        if (_isClosed)
        {
            return;
        }
        BusyRing.IsActive = isBusy;
        AnalyzeButton.IsEnabled = !isBusy;
        CancelAnalyzeButton.IsEnabled = isBusy;
        BrowseDumpButton.IsEnabled = !isBusy;
        DirectSelectDumpButton.IsEnabled = !isBusy;
        EmptyStateDirectSelectButton.IsEnabled = !isBusy;
        RescanDumpsButton.IsEnabled = !isBusy;
        ManageDumpFoldersButton.IsEnabled = !isBusy;
        EmptyStateManageFoldersButton.IsEnabled = !isBusy;
        AddDumpSearchLocationButton.IsEnabled = !isBusy;
        DumpSearchLocationsList.IsEnabled = !isBusy;
        RecentDumpList.IsEnabled = !isBusy;
        BrowseOutputButton.IsEnabled = !isBusy;
        DumpPathBox.IsEnabled = !isBusy;
        OutputDirBox.IsEnabled = !isBusy;
        OpenOutputButton.IsEnabled = !isBusy;
        TriageOpenOutputButton.IsEnabled = !isBusy;
        TriageReanalyzeButton.IsEnabled = !isBusy;
        TriageOpenSecondFaultButton.IsEnabled = !isBusy;
        TriageOpenSecondFaultPrimaryButton.IsEnabled = !isBusy;
        RawDataOpenSecondFaultButton.IsEnabled = !isBusy;
        RawDataOpenOutputButton.IsEnabled = !isBusy;
        UpdateDetailedCopyEnabled();
        SetTriageEditorEnabled(!isBusy && _vm.CurrentSummary is not null);
        UpdateDumpSearchLocationSelectionState();
        StatusText.Text = message;
    }
}
