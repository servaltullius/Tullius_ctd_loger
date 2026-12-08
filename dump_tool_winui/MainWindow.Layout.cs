using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;

namespace SkyrimDiagDumpToolWinUI;

public sealed partial class MainWindow
{
    private void HookWheelChainingForNestedControls()
    {
        RootGrid.AddHandler(
            UIElement.PointerWheelChangedEvent,
            new PointerEventHandler(OnRootPointerWheelChanged),
            handledEventsToo: true);
    }

    private void OnRootPointerWheelChanged(object sender, PointerRoutedEventArgs e)
    {
        if (!e.Handled)
        {
            return;
        }

        var delta = e.GetCurrentPoint(RootScrollViewer).Properties.MouseWheelDelta;
        if (delta == 0)
        {
            return;
        }

        var inner = FindInnerScrollViewer(e.OriginalSource as DependencyObject);
        if (inner != null && inner.ScrollableHeight > 0)
        {
            bool atEdge = (delta > 0 && inner.VerticalOffset <= 0)
                       || (delta < 0 && inner.VerticalOffset >= inner.ScrollableHeight - 0.5);
            if (!atEdge)
            {
                return;
            }
        }

        var targetOffset = Math.Clamp(
            RootScrollViewer.VerticalOffset - delta,
            0.0,
            RootScrollViewer.ScrollableHeight);

        if (Math.Abs(targetOffset - RootScrollViewer.VerticalOffset) < 0.1)
        {
            return;
        }

        RootScrollViewer.ChangeView(horizontalOffset: null, verticalOffset: targetOffset, zoomFactor: null, disableAnimation: true);
    }

    private ScrollViewer? FindInnerScrollViewer(DependencyObject? source)
    {
        for (var current = source; current is not null; current = VisualTreeHelper.GetParent(current))
        {
            if (current is ScrollViewer sv && sv != RootScrollViewer)
            {
                return sv;
            }

            if (current == RootScrollViewer || current == RootGrid)
            {
                break;
            }
        }

        return null;
    }

    private void NavView_SelectionChanged(NavigationView sender, NavigationViewSelectionChangedEventArgs args)
    {
        if (args.SelectedItem is NavigationViewItem item && item.Tag is string tag)
        {
            AnalyzePanel.Visibility = tag == "analyze" ? Visibility.Visible : Visibility.Collapsed;
            TriagePanel.Visibility = tag == "triage" ? Visibility.Visible : Visibility.Collapsed;
            RawDataPanel.Visibility = tag == "rawdata" ? Visibility.Visible : Visibility.Collapsed;
            RootScrollViewer.ChangeView(null, 0, null, disableAnimation: true);
            if (tag == "rawdata")
            {
                _ = EnsureRawDataLoadedAsync();
            }
        }
    }

    private void TriageEmptyDashboardButton_Click(object sender, RoutedEventArgs e)
    {
        NavView.SelectedItem = NavAnalyze;
    }

    private void SetAnalysisContentVisibility(bool hasAnalysis)
    {
        TriageResultContent.Visibility = hasAnalysis ? Visibility.Visible : Visibility.Collapsed;
        TriageEmptyStateCard.Visibility = hasAnalysis ? Visibility.Collapsed : Visibility.Visible;
        if (!hasAnalysis)
        {
            QuickAnswerCard.Visibility = Visibility.Collapsed;
            QuickAnswerFallbackCard.Visibility = Visibility.Collapsed;
            ConflictCandidatesPanel.Visibility = Visibility.Collapsed;
            SecondFaultInfoBar.IsOpen = false;
            CorrelationInfoBar.IsOpen = false;
            SetAdvancedAnalysisExpanded(false);
        }
    }

    private void AdvancedAnalysisToggleButton_Click(object sender, RoutedEventArgs e)
    {
        SetAdvancedAnalysisExpanded(AdvancedAnalysisToggleButton.IsChecked == true);
    }

    private void SetAdvancedAnalysisExpanded(bool isExpanded)
    {
        AdvancedAnalysisToggleButton.IsChecked = isExpanded;
        AdvancedAnalysisPanel.Visibility = isExpanded ? Visibility.Visible : Visibility.Collapsed;
        AdvancedAnalysisChevron.Glyph = isExpanded ? "\uE70E" : "\uE70D";
        AdvancedAnalysisToggleLabelText.Text = isExpanded
            ? T("Hide detailed analysis", "자세한 분석 정보 숨기기")
            : T("Show detailed analysis (advanced)", "자세한 분석 정보 보기 (고급)");
        AutomationProperties.SetName(AdvancedAnalysisToggleButton, AdvancedAnalysisToggleLabelText.Text);
        AutomationProperties.SetHelpText(AdvancedAnalysisToggleButton, AdvancedAnalysisCountsText.Text);
        if (!isExpanded && _vm.CurrentSummary is null)
        {
            AdvancedAnalysisTabs.SelectedItem = AdvancedCandidatesTab;
        }
    }

    private void AdvancedAnalysisTabs_SelectionChanged(SelectorBar sender, SelectorBarSelectionChangedEventArgs args)
    {
        var selected = sender.SelectedItem;
        AdvancedCandidatesPanel.Visibility = ReferenceEquals(selected, AdvancedCandidatesTab) ? Visibility.Visible : Visibility.Collapsed;
        AdvancedStepsPanel.Visibility = ReferenceEquals(selected, AdvancedStepsTab) ? Visibility.Visible : Visibility.Collapsed;
        AdvancedCallstackPanel.Visibility = ReferenceEquals(selected, AdvancedCallstackTab) ? Visibility.Visible : Visibility.Collapsed;
        AdvancedResourcesPanel.Visibility = ReferenceEquals(selected, AdvancedResourcesTab) ? Visibility.Visible : Visibility.Collapsed;
        AdvancedEventsPanel.Visibility = ReferenceEquals(selected, AdvancedEventsTab) ? Visibility.Visible : Visibility.Collapsed;
        AdvancedReviewPanel.Visibility = ReferenceEquals(selected, AdvancedReviewTab) ? Visibility.Visible : Visibility.Collapsed;
    }

    private void PreviewCopiedDataButton_Click(object sender, RoutedEventArgs e)
    {
        NavView.SelectedItem = NavRawData;
    }

    private void SetRawDataContentVisibility(bool hasReport, bool hasWct)
    {
        ReportCard.Visibility = hasReport ? Visibility.Visible : Visibility.Collapsed;
        WctCard.Visibility = hasWct ? Visibility.Visible : Visibility.Collapsed;
        RawDataEmptyStateCard.Visibility = hasReport || hasWct
            ? Visibility.Collapsed
            : Visibility.Visible;
    }

    private void RootGrid_SizeChanged(object sender, SizeChangedEventArgs e)
    {
        ApplyAdaptiveLayout();
    }

    private void ApplyAdaptiveLayout()
    {
        var width = RootGrid.ActualWidth;
        var height = RootGrid.ActualHeight;

        LayoutTier tier;
        if (width < 1100)
            tier = LayoutTier.Narrow;
        else if (width < 1550 || height < 900)
            tier = LayoutTier.Compact;
        else
            tier = LayoutTier.Wide;

        var maxContentWidth = tier == LayoutTier.Narrow ? 960 : (tier == LayoutTier.Compact ? 1140 : 1240);
        RootContentGrid.MaxWidth = maxContentWidth;

        var availableContentWidth = RootScrollViewer.ViewportWidth > 0
            ? RootScrollViewer.ViewportWidth
            : RootScrollViewer.ActualWidth;
        if (availableContentWidth > 0)
        {
            RootContentGrid.Width = Math.Min(availableContentWidth, maxContentWidth);
        }

        var buttonOrientation = width < 550 ? Orientation.Vertical : Orientation.Horizontal;
        TriageHeaderActions.Orientation = buttonOrientation;
        TriageArtifactButtonsPanel.Orientation = buttonOrientation;
        TriageCopyButtons.Orientation = buttonOrientation;
        DetailedDiagnosticsActions.Orientation = width < 750 ? Orientation.Vertical : Orientation.Horizontal;
        Grid.SetRow(QuickAnswerConfidenceBadge, width < 550 ? 1 : 0);
        Grid.SetColumn(QuickAnswerConfidenceBadge, width < 550 ? 0 : 1);
        Grid.SetColumnSpan(QuickAnswerConfidenceBadge, width < 550 ? 2 : 1);

        if (tier == _currentLayoutTier)
        {
            return;
        }

        _currentLayoutTier = tier;
        var compact = tier != LayoutTier.Wide;
        var narrow = tier == LayoutTier.Narrow;

        Grid.SetRow(TriageHeaderActions, narrow ? 1 : 0);
        Grid.SetColumn(TriageHeaderActions, narrow ? 0 : 1);
        Grid.SetColumnSpan(TriageHeaderActions, narrow ? 2 : 1);
        Grid.SetColumnSpan(AdvancedAnalysisToggleLabelText, narrow ? 2 : 1);
        Grid.SetRow(AdvancedAnalysisCountsText, narrow ? 1 : 0);
        Grid.SetColumn(AdvancedAnalysisCountsText, narrow ? 0 : 1);
        Grid.SetColumnSpan(AdvancedAnalysisCountsText, narrow ? 2 : 1);
        UpdateQuickAnswerDetailsLayout();

        RootContentGrid.Padding = narrow
            ? new Thickness(10, 8, 10, 8)
            : compact ? new Thickness(14, 12, 14, 12) : new Thickness(22, 18, 22, 18);
        GlobalStatusBar.Margin = narrow
            ? new Thickness(10, 0, 10, 8)
            : compact ? new Thickness(14, 0, 14, 10) : new Thickness(22, 0, 22, 12);

        AnalyzePanel.Spacing = compact ? 12 : 16;
        TriagePanel.Spacing = compact ? 12 : 16;
        RawDataPanel.Spacing = compact ? 12 : 16;

        AnalyzeSectionTitleText.FontSize = compact ? 22 : 24;
        RecentDumpsTitleText.FontSize = compact ? 22 : 24;
        SnapshotSectionTitleText.FontSize = narrow ? 22 : (compact ? 26 : 30);

        Grid.SetColumnSpan(CrashLoggerContextCard, narrow ? 3 : 1);
        Grid.SetRow(EvidenceAgreementCard, narrow ? 1 : 0);
        Grid.SetColumn(EvidenceAgreementCard, narrow ? 0 : 1);
        Grid.SetColumnSpan(EvidenceAgreementCard, narrow ? 3 : 1);
        Grid.SetRow(NextActionCard, narrow ? 2 : 0);
        Grid.SetColumn(NextActionCard, narrow ? 0 : 2);
        Grid.SetColumnSpan(NextActionCard, narrow ? 3 : 1);
        QuickSummaryGrid.RowSpacing = narrow ? 12 : 0;
        QuickSummaryGrid.ColumnSpacing = narrow ? 0 : 12;

        QuickPrimaryValueText.FontSize = compact ? 16 : 18;
        QuickConfidenceValueText.FontSize = compact ? 16 : 18;
        QuickActionsValueText.FontSize = compact ? 16 : 18;
        QuickEventsValueText.FontSize = compact ? 16 : 18;

        RecentDumpList.MaxHeight = compact ? 260 : 320;
        DumpSearchLocationsList.MaxHeight = compact ? 180 : 220;
        SuspectsList.MaxHeight = compact ? 240 : 320;
        CallstackList.MaxHeight = compact ? 320 : 500;
        EvidenceList.MaxHeight = compact ? 320 : 500;
        ResourcesList.MaxHeight = compact ? 320 : 500;
        EventsList.MaxHeight = compact ? 380 : 600;

        WctTextBox.MinHeight = compact ? 160 : 200;
        WctTextBox.MaxHeight = compact ? 300 : 400;
        ReportTextBox.MinHeight = compact ? 180 : 200;
        ReportTextBox.MaxHeight = compact ? 360 : 500;
    }

    private void UpdateQuickAnswerDetailsLayout()
    {
        var showBoth = QuickAnswerHowBox.Visibility == Visibility.Visible &&
                       QuickAnswerWhyBox.Visibility == Visibility.Visible;
        var twoColumns = showBoth && _currentLayoutTier != LayoutTier.Narrow;
        Grid.SetColumnSpan(QuickAnswerHowBox, twoColumns ? 1 : 2);
        Grid.SetRow(QuickAnswerWhyBox, showBoth && !twoColumns ? 1 : 0);
        Grid.SetColumn(QuickAnswerWhyBox, twoColumns ? 1 : 0);
        Grid.SetColumnSpan(QuickAnswerWhyBox, twoColumns ? 1 : 2);
        QuickAnswerDetailsGrid.RowSpacing = showBoth && !twoColumns ? 8 : 0;
        QuickAnswerDetailsGrid.ColumnSpacing = twoColumns ? 8 : 0;
        QuickAnswerDetailsGrid.Visibility = QuickAnswerHowBox.Visibility == Visibility.Visible ||
                                            QuickAnswerWhyBox.Visibility == Visibility.Visible
            ? Visibility.Visible
            : Visibility.Collapsed;
    }
}
