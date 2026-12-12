using System.Linq;
using System.IO;

using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;

namespace SkyrimDiagDumpToolWinUI;

public sealed partial class MainWindow
{
    private readonly TriageDrafts _triageDrafts = new();

    private void CaptureTriageDraft()
    {
        if (_vm.CurrentSummary is { } summary)
            _triageDrafts.Capture(summary, ReadTriageEditor());
    }

    private async void SaveTriageButton_Click(object sender, RoutedEventArgs e)
    {
        await RunUiEventAsync(
            SaveTriageAsync,
            "Failed to save review: ",
            "검토 저장 실패: ");
    }

    private async Task SaveTriageAsync()
    {
        var summaryPath = ResolveCurrentSummaryPath();
        if (string.IsNullOrWhiteSpace(summaryPath))
        {
            StatusText.Text = T(
                "Summary JSON is not available yet. Analyze a dump first.",
                "요약 JSON이 아직 없습니다. 먼저 덤프를 분석하세요.");
            return;
        }

        // Recent dumps and Analyze stay usable while a large dump is hashed
        // for the save, so pin the target now and repaint it afterwards only
        // if it is still the dump on screen.
        var dumpPath = _vm.CurrentDumpPath;
        var outDir = _vm.CurrentOutDir;
        var identity = _vm.CurrentSummary?.DumpIdentity ?? DumpIdentityContract.Invalid;
        var submitted = ReadTriageEditor();
        var reviewToSave = BuildTriageReviewFromEditor(submitted);
        var savingStatus = T("Saving review feedback...", "검토 피드백을 저장하는 중입니다...");
        CancellationTokenSource? triageCts = null;
        try
        {
            SaveTriageButton.IsEnabled = false;
            if (!await Task.Run(() => File.Exists(summaryPath)))
            {
                if (!_isClosed)
                {
                    StatusText.Text = T(
                        "Summary JSON is not available yet. Analyze a dump first.",
                        "요약 JSON이 아직 없습니다. 먼저 덤프를 분석하세요.");
                }
                return;
            }
            if (_isClosed)
            {
                return;
            }
            StatusText.Text = savingStatus;

            if (string.IsNullOrWhiteSpace(dumpPath))
            {
                throw new InvalidOperationException("The current dump path is unavailable.");
            }
            if (string.IsNullOrWhiteSpace(outDir))
            {
                throw new InvalidOperationException("The current output directory is unavailable.");
            }

            triageCts = new CancellationTokenSource();
            _triageSaveCts = triageCts;
            var savedReview = await SummaryTriageStore.SaveAsync(
                summaryPath,
                dumpPath,
                outDir,
                reviewToSave,
                triageCts.Token);

            if (_isClosed)
            {
                return;
            }
            _triageDrafts.Saved(identity, submitted);
            if (!IsShownTriageTarget(dumpPath, summaryPath))
            {
                if (_analysisCts is null)
                {
                    ShowBackgroundStatus(savingStatus, T(
                        "Review feedback saved for the previously selected dump: ",
                        "이전에 선택한 덤프의 검토 피드백을 저장했습니다: ") + Path.GetFileName(dumpPath));
                }
                return;
            }

            // Update only the triage state and editor fields instead of
            // reparsing the entire summary JSON and rebuilding every list.
            var editor = ReadTriageEditor();
            _vm.UpdateCurrentTriage(savedReview);
            if (_vm.CurrentSummary is not null)
            {
                _triageDrafts.Capture(_vm.CurrentSummary, editor == submitted ? savedReview : editor);
                PopulateTriageEditor(_vm.CurrentSummary);
            }
            ShowBackgroundStatus(savingStatus, T(
                "Review feedback saved to the summary JSON.",
                "검토 피드백을 요약 JSON에 저장했습니다."));
        }
        catch (OperationCanceledException) when (_isClosed)
        {
            return;
        }
        catch (Exception ex)
        {
            ShowBackgroundStatus(savingStatus, T("Failed to save review: ", "검토 저장 실패: ") + ex.Message);
        }
        finally
        {
            if (triageCts is not null && ReferenceEquals(_triageSaveCts, triageCts))
            {
                _triageSaveCts = null;
            }
            triageCts?.Dispose();
            // An analysis started meanwhile owns the editor until it finishes.
            if (!_isClosed)
            {
                SaveTriageButton.IsEnabled = _vm.CurrentSummary is not null && _analysisCts is null;
            }
        }
    }

    private bool IsShownTriageTarget(string dumpPath, string summaryPath)
    {
        return _analysisCts is null &&
               _vm.CurrentSummary is not null &&
               string.Equals(_vm.CurrentDumpPath, dumpPath, StringComparison.OrdinalIgnoreCase) &&
               string.Equals(_currentSummaryPath, summaryPath, StringComparison.OrdinalIgnoreCase);
    }

    private void PopulateTriageEditor(AnalysisSummary summary)
    {
        var review = _triageDrafts.ForEditor(summary);
        SelectReviewStatus(review.ReviewStatus);
        VerdictBox.Text = review.Verdict;
        ActualCauseBox.Text = review.ActualCause;
        GroundTruthModBox.Text = review.GroundTruthMod;
        ReviewNotesBox.Text = review.Notes;
        TriageMetaText.Text = FormatTriageMetadata(summary.Triage);
        if (!ReferenceEquals(review, summary.Triage))
            TriageMetaText.Text += T(" · Unsaved edits restored", " · 저장하지 않은 검토 내용을 복원했습니다");
        SetTriageEditorEnabled(true);
    }

    private void SetTriageEditorEnabled(bool isEnabled)
    {
        ReviewStatusComboBox.IsEnabled = isEnabled;
        VerdictBox.IsEnabled = isEnabled;
        ActualCauseBox.IsEnabled = isEnabled;
        GroundTruthModBox.IsEnabled = isEnabled;
        ReviewNotesBox.IsEnabled = isEnabled;
        SaveTriageButton.IsEnabled = isEnabled;
    }

    private void SelectReviewStatus(string reviewStatus)
    {
        var normalized = SummaryTriageStore.NormalizeReviewStatus(reviewStatus);
        foreach (var item in ReviewStatusComboBox.Items.OfType<ComboBoxItem>())
        {
            if (string.Equals(item.Tag as string, normalized, StringComparison.OrdinalIgnoreCase))
            {
                ReviewStatusComboBox.SelectedItem = item;
                return;
            }
        }

        ReviewStatusComboBox.SelectedIndex = 0;
    }

    private TriageReview ReadTriageEditor()
    {
        var selectedStatus = ReviewStatusComboBox.SelectedItem as ComboBoxItem;
        var reviewStatus = selectedStatus?.Tag as string ?? TriageReview.UnreviewedStatus;
        var normalizedStatus = SummaryTriageStore.NormalizeReviewStatus(reviewStatus);
        return new TriageReview
        {
            ReviewStatus = normalizedStatus,
            Reviewed = normalizedStatus != TriageReview.UnreviewedStatus,
            Verdict = VerdictBox.Text ?? string.Empty,
            ActualCause = ActualCauseBox.Text ?? string.Empty,
            GroundTruthMod = GroundTruthModBox.Text ?? string.Empty,
            Notes = ReviewNotesBox.Text ?? string.Empty,
        };
    }

    private static TriageReview BuildTriageReviewFromEditor(TriageReview draftReview)
    {
        var normalizedStatus = draftReview.ReviewStatus;
        var effectiveReviewed = SummaryTriageStore.IsReviewed(draftReview);
        if (normalizedStatus == TriageReview.UnreviewedStatus && effectiveReviewed)
        {
            normalizedStatus = "reviewed";
        }

        return draftReview with
        {
            ReviewStatus = normalizedStatus,
            Reviewed = effectiveReviewed,
        };
    }

    private string? ResolveCurrentSummaryPath()
    {
        if (string.IsNullOrWhiteSpace(_vm.CurrentDumpPath) || string.IsNullOrWhiteSpace(_vm.CurrentOutDir))
        {
            return null;
        }

        return _currentSummaryPath;
    }

    private string FormatTriageMetadata(TriageReview triage)
    {
        var reviewState = DescribeReviewStatus(triage.ReviewStatus);

        if (string.IsNullOrWhiteSpace(triage.ReviewedAtUtc))
        {
            return T("Review status: ", "검토 상태: ") + reviewState;
        }

        return T("Review status: ", "검토 상태: ") + reviewState + " | "
            + T("Last saved (UTC): ", "마지막 저장 (UTC): ") + triage.ReviewedAtUtc;
    }

    private string DescribeReviewStatus(string reviewStatus)
    {
        return SummaryTriageStore.NormalizeReviewStatus(reviewStatus) switch
        {
            "reviewed" => T("Reviewed", "검토 완료"),
            "confirmed" => T("Confirmed", "확인됨"),
            "triaged" => T("Triaged", "분류됨"),
            "done" => T("Done", "완료"),
            _ => T("Unreviewed", "미검토"),
        };
    }
}
