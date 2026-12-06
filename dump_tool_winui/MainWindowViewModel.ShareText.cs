using System.Linq;

namespace SkyrimDiagDumpToolWinUI;

internal sealed partial class MainWindowViewModel
{
    private string BuildSharedAgreementLine(AnalysisSummary summary)
    {
        var first = summary.ActionableCandidates[0];
        var agreement = first.StatusId == "main_thread_waiter"
            ? DescribeFamily(first.StatusId) : BuildAgreementSummary(summary);
        return T("Evidence agreement: ", "근거 합의: ") + agreement;
    }

    private string BuildSharedCandidateContext(AnalysisSummary summary)
    {
        var first = summary.ActionableCandidates[0];
        var label = first.StatusId == "main_thread_waiter" || IsStrongStandaloneCallstackCandidate(first)
            ? BuildCrashLoggerContextLabel(summary) : T("CrashLogger context", "CrashLogger 기준");
        return $"{label}: {BuildCrashLoggerContextSummary(summary)}";
    }

    // The quick answer as the report shows it: the headline with its
    // likelihood, then "What to try", "Why not certain" when the lead is not
    // certain, and "How it crashed" when the faulting instruction was decoded.
    // Empty for summaries written before it existed.
    internal List<string> BuildQuickAnswerLines(AnalysisSummary summary)
    {
        var lines = new List<string>();
        var quickAnswer = summary.QuickAnswer;
        if (quickAnswer is null)
        {
            return lines;
        }

        lines.Add(quickAnswer.HeadlineLine);
        foreach (var line in new[]
                 {
                     QuickAnswerActionLine(quickAnswer),
                     QuickAnswerWhyLine(quickAnswer),
                     QuickAnswerHowLine(quickAnswer),
                 })
        {
            if (!string.IsNullOrEmpty(line))
            {
                lines.Add(line);
            }
        }
        return lines;
    }

    // Each quick answer line with its label; empty when the answer has none.
    private string QuickAnswerActionLine(QuickAnswerItem quickAnswer) =>
        string.IsNullOrWhiteSpace(quickAnswer.Action) ? string.Empty : T("What to try: ", "해볼 일: ") + quickAnswer.Action;

    private string QuickAnswerWhyLine(QuickAnswerItem quickAnswer) =>
        string.IsNullOrWhiteSpace(quickAnswer.WhyNotCertain)
            ? string.Empty
            : T("Why not certain: ", "확실하지 않은 이유: ") + quickAnswer.WhyNotCertain;

    private string QuickAnswerHowLine(QuickAnswerItem quickAnswer) =>
        string.IsNullOrWhiteSpace(quickAnswer.HowItCrashed)
            ? string.Empty
            : T("How it crashed: ", "어떻게 튕겼나: ") + quickAnswer.HowItCrashed;

    public string? BuildSummaryClipboardText()
    {
        var summary = CurrentSummary;
        if (summary is null)
        {
            return null;
        }

        var lines = new List<string>
        {
            _isKorean ? "SkyrimDiag 리포트" : "SkyrimDiag report",
        };

        // Players read the first lines: the quick answer comes first, the
        // detailed fields after it.
        var quickAnswerLines = BuildQuickAnswerLines(summary);
        if (quickAnswerLines.Count > 0)
        {
            lines.Add((_isKorean ? "빠른 답: " : "Quick answer: ") + quickAnswerLines[0]);
            lines.AddRange(quickAnswerLines.Skip(1));
            lines.Add(string.Empty);
            lines.Add(_isKorean ? "자세한 분석" : "Details");
        }

        if (!string.IsNullOrWhiteSpace(CurrentDumpPath))
        {
            var privacySafePath = CurrentDumpPath.Replace('\\', '/');
            var slash = privacySafePath.LastIndexOf('/');
            var filename = slash >= 0 ? privacySafePath[(slash + 1)..] : privacySafePath;
            lines.Add((_isKorean ? "덤프: " : "Dump: ") + filename);
        }

        if (!string.IsNullOrWhiteSpace(summary.SummarySentence))
        {
            lines.Add((_isKorean ? "결론: " : "Conclusion: ") + summary.SummarySentence);
        }

        if (summary.IsProcessExitCrash)
        {
            lines.Add(T("Classification: PROCESS_EXIT_CRASH", "분류: 프로세스 종료 중 오류"));
            if (!string.IsNullOrWhiteSpace(summary.ModulePlusOffset))
            {
                lines.Add(T("Cleanup fault location: ", "정리 중 오류 위치: ") + summary.ModulePlusOffset);
            }
            if (summary.Recommendations.Count > 0)
            {
                lines.Add(T("Next action: ", "다음 조치: ") + BuildNextActionSummary(summary));
            }
            return string.Join(Environment.NewLine, lines);
        }

        if (!string.IsNullOrWhiteSpace(summary.CrashBucketKey))
        {
            lines.Add((_isKorean ? "크래시 버킷 키: " : "Crash bucket key: ") + summary.CrashBucketKey);
        }

        if (!string.IsNullOrWhiteSpace(summary.ModulePlusOffset))
        {
            lines.Add((_isKorean ? "Module+Offset: " : "Module+Offset: ") + summary.ModulePlusOffset);
        }

        if (!string.IsNullOrWhiteSpace(summary.InferredModName))
        {
            lines.Add((_isKorean ? "추정 모드: " : "Inferred mod: ") + summary.InferredModName);
        }

        if (summary.ActionableCandidates.Count > 0)
        {
            var primaryCandidate = summary.ActionableCandidates[0];
            lines.Add((_isKorean ? "행동 우선 후보: " : "Actionable candidate: ") + BuildPrimaryCandidateValue(summary));
            lines.Add(BuildSharedAgreementLine(summary));
            lines.Add(BuildSharedCandidateContext(summary));
            lines.Add((_isKorean ? "다음 조치: " : "Next action: ") + BuildNextActionSummary(summary));
            if ((primaryCandidate.StatusId == "conflicting" || primaryCandidate.HasConflict) &&
                summary.ActionableCandidates.Count > 1)
            {
                lines.Add((_isKorean ? "충돌 세부: " : "Conflict detail: ") + BuildConflictCandidateLine(primaryCandidate));
                lines.Add((_isKorean ? "충돌 세부: " : "Conflict detail: ") + BuildConflictCandidateLine(summary.ActionableCandidates[1]));
            }
        }
        else if (HasCrashLoggerFrameSignal(summary) || summary.CulpritRef is not null)
        {
            lines.Add((_isKorean ? "CrashLogger 기준: " : "CrashLogger context: ") + BuildCrashLoggerContextSummary(summary));
            lines.Add((_isKorean ? "다음 조치: " : "Next action: ") + BuildNextActionSummary(summary));
        }

        if (summary.CrashLoggerRefs.Count > 0)
        {
            var espDescs = string.Join(", ", summary.CrashLoggerRefs.Select(r =>
                !string.IsNullOrWhiteSpace(r.FormId) ? $"{r.EspName} [{r.FormId}]" : r.EspName));
            lines.Add((_isKorean ? "CrashLogger 참조 모드: " : "CrashLogger referenced mods: ") + espDescs);
        }

        return string.Join(Environment.NewLine, lines);
    }

    public string? BuildCommunityShareText()
    {
        var summary = CurrentSummary;
        if (summary is null)
        {
            return null;
        }

        var lines = new List<string>();

        // The analyzer's flags only: words in the summary sentence (a mod or DLL
        // named "...Freeze...") or a recommendation tag once made a CTD read as a
        // freeze. Every summary the viewer shows has them (NeedsReanalysisFor).
        var isFilteredCleanExit = summary.IsFilteredCleanExit;
        var isForcedClose = !isFilteredCleanExit && summary.IsForcedClose;
        var isProcessExitCrash = !isFilteredCleanExit && !isForcedClose && summary.IsProcessExitCrash;
        var usesCaptureKind = !isFilteredCleanExit && !isForcedClose && !isProcessExitCrash;
        var isSlowShutdown = usesCaptureKind && summary.IsSlowShutdown;
        var isSnapshotLike = usesCaptureKind && !isSlowShutdown && summary.IsSnapshotLike;
        var isHangLike = usesCaptureKind && !isSlowShutdown && !isSnapshotLike && summary.IsHangLike;
        lines.Add(isFilteredCleanExit
            ? (_isKorean ? "🟢 Skyrim 정상 종료 진단 리포트 — SkyrimDiag" : "🟢 Skyrim Clean-Exit Diagnostic Report — SkyrimDiag")
            : isForcedClose
            ? (_isKorean ? "⚪ Skyrim 강제 종료 중 오류 리포트 — SkyrimDiag" : "⚪ Skyrim Forced-Close Error Report — SkyrimDiag")
            : isProcessExitCrash
            ? T("⚪ Skyrim Process-Exit Error Report — SkyrimDiag", "⚪ Skyrim 프로세스 종료 중 오류 리포트 — SkyrimDiag")
            : isSlowShutdown
            ? (_isKorean ? "⚪ Skyrim 느린 종료 리포트 — SkyrimDiag" : "⚪ Skyrim Slow-Shutdown Report — SkyrimDiag")
            : isSnapshotLike
            ? (_isKorean ? "🟡 Skyrim 상태 스냅샷 리포트 — SkyrimDiag" : "🟡 Skyrim Snapshot Report — SkyrimDiag")
            : isHangLike
                ? (_isKorean ? "🟠 Skyrim 프리징/무한로딩 리포트 — SkyrimDiag" : "🟠 Skyrim Freeze/ILS Report — SkyrimDiag")
                : (_isKorean ? "🔴 Skyrim CTD 리포트 — SkyrimDiag" : "🔴 Skyrim CTD Report — SkyrimDiag"));

        var quickAnswerLines = BuildQuickAnswerLines(summary);
        if (quickAnswerLines.Count > 0)
        {
            lines.Add($"💬 {(_isKorean ? "빠른 답" : "Quick answer")}: {quickAnswerLines[0]}");
            foreach (var line in quickAnswerLines.Skip(1))
            {
                lines.Add($"👉 {line}");
            }
        }

        if (!isProcessExitCrash && summary.ActionableCandidates.Count > 0)
        {
            var primaryCandidate = summary.ActionableCandidates[0];
            lines.Add($"📌 {DescribeActionableCandidateLabel(primaryCandidate)}: {BuildPrimaryCandidateValue(summary)}");
            lines.Add($"🧭 {BuildSharedAgreementLine(summary)}");
            lines.Add($"🧩 {BuildSharedCandidateContext(summary)}");
            if ((primaryCandidate.StatusId == "conflicting" || primaryCandidate.HasConflict) &&
                summary.ActionableCandidates.Count > 1)
            {
                lines.Add($"⚖️ {BuildConflictCandidateLine(primaryCandidate)}");
                lines.Add($"⚖️ {BuildConflictCandidateLine(summary.ActionableCandidates[1])}");
            }
        }
        else if (!isProcessExitCrash && summary.CulpritRef is { } topEspRef)
        {
            var espLabel = !string.IsNullOrWhiteSpace(topEspRef.FormId)
                ? $"{topEspRef.EspName} [{topEspRef.FormId}]"
                : topEspRef.EspName;
            lines.Add($"📌 {(_isKorean ? "참조 모드 (ESP)" : "Referenced mod (ESP)")}: {espLabel}");
            if (!summary.IsFreezeWithoutQuickAnswerSuspect &&
                !summary.IsFreezeWithNonModuleCause && summary.Suspects.Count > 0)
            {
                var topSuspect = summary.Suspects[0];
                var conf = !string.IsNullOrWhiteSpace(topSuspect.Confidence) ? topSuspect.Confidence : "?";
                lines.Add($"🔧 {(_isKorean ? "DLL 후보" : "DLL suspect")}: {topSuspect.Module} ({conf})");
            }
            lines.Add($"🧩 {(_isKorean ? "CrashLogger 기준" : "CrashLogger context")}: {BuildCrashLoggerContextSummary(summary)}");
        }
        else if (!isProcessExitCrash && summary.Suspects.Count > 0 &&
                 summary.QuickAnswer?.IsFreezeKind != true)
        {
            var top = summary.Suspects[0];
            var conf = !string.IsNullOrWhiteSpace(top.Confidence) ? top.Confidence : "?";
            lines.Add($"📌 {(_isKorean ? (isSnapshotLike ? "참고 후보" : "유력 후보") : (isSnapshotLike ? "Reference candidate" : "Primary suspect"))}: {top.Module} ({conf})");
        }

        if (isProcessExitCrash)
        {
            lines.Add(T("🔍 Category: PROCESS_EXIT_CRASH", "🔍 분류: 프로세스 종료 중 오류"));
        }
        else if (!string.IsNullOrWhiteSpace(summary.CrashBucketKey))
        {
            var typeLabel = isFilteredCleanExit || isForcedClose || isSlowShutdown || isSnapshotLike
                ? (_isKorean ? "분류" : "Category")
                : (_isKorean ? "유형" : "Type");
            var typeValue = isFilteredCleanExit
                ? "CLEAN_EXIT"
                : isForcedClose
                ? "FORCED_CLOSE"
                : isSlowShutdown
                ? "SLOW_SHUTDOWN"
                : isSnapshotLike
                ? "SNAPSHOT"
                : isHangLike
                    ? "HANG"
                    : summary.CrashBucketKey;
            lines.Add($"🔍 {typeLabel}: {typeValue}");
        }

        if (!string.IsNullOrWhiteSpace(summary.ModulePlusOffset))
        {
            var label = isProcessExitCrash ? T("Cleanup fault location", "정리 중 오류 위치") : "Module+Offset";
            lines.Add($"📍 {label}: {summary.ModulePlusOffset}");
        }

        if (!string.IsNullOrWhiteSpace(summary.SummarySentence))
        {
            lines.Add($"💡 {(_isKorean ? "결론" : "Conclusion")}: {summary.SummarySentence}");
        }

        if (summary.Recommendations.Count > 0)
        {
            string firstAction;
            if (isFilteredCleanExit)
            {
                firstAction = summary.Recommendations.FirstOrDefault(r =>
                    r.StartsWith("[Clean exit]", StringComparison.OrdinalIgnoreCase) ||
                    r.StartsWith("[정상 종료]", StringComparison.Ordinal)) ?? summary.Recommendations[0];
            }
            else if (isForcedClose && !summary.HasNextActionIndex)
            {
                firstAction = summary.Recommendations.FirstOrDefault(r =>
                    r.StartsWith("[Forced close]", StringComparison.OrdinalIgnoreCase) ||
                    r.StartsWith("[강제 종료]", StringComparison.Ordinal)) ?? summary.Recommendations[0];
            }
            else if (isSlowShutdown && !summary.HasNextActionIndex)
            {
                firstAction = summary.Recommendations.FirstOrDefault(r =>
                    r.StartsWith("[Slow shutdown]", StringComparison.OrdinalIgnoreCase) ||
                    r.StartsWith("[느린 종료]", StringComparison.Ordinal)) ?? summary.Recommendations[0];
            }
            else if (isSnapshotLike)
            {
                firstAction = summary.Recommendations.FirstOrDefault(r =>
                    r.StartsWith("[Snapshot]", StringComparison.OrdinalIgnoreCase) ||
                    r.StartsWith("[정상/스냅샷]", StringComparison.Ordinal) ||
                    r.StartsWith("[Manual]", StringComparison.OrdinalIgnoreCase) ||
                    r.StartsWith("[수동]", StringComparison.Ordinal)) ?? summary.Recommendations[0];
            }
            else if (isHangLike && !summary.HasNextActionIndex)
            {
                // Older summaries without next_action_index.
                firstAction = summary.Recommendations.FirstOrDefault(r =>
                    r.StartsWith("[Hang]", StringComparison.OrdinalIgnoreCase) ||
                    r.StartsWith("[프리징]", StringComparison.Ordinal)) ?? summary.Recommendations[0];
            }
            else
            {
                firstAction = BuildNextActionSummary(summary);
            }
            lines.Add($"🛠️ {(_isKorean ? "다음 조치" : "Next action")}: {StripRecommendationTag(firstAction)}");
        }

        lines.Add("— Tullius CTD Logger");

        return string.Join(Environment.NewLine, lines);
    }
}
