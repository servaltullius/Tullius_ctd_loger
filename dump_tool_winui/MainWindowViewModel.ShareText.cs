using System.Text.RegularExpressions;

namespace SkyrimDiagDumpToolWinUI;

internal sealed partial class MainWindowViewModel
{
    internal const string MissingReportEn = "Report file not found.";
    internal const string MissingReportKo = "리포트 파일이 없습니다.";
    internal const string MissingWctEn = "WCT file not found for this dump.";
    internal const string MissingWctKo = "이 덤프에 대한 WCT 파일이 없습니다.";

    public string? BuildDetailedDiagnosticsClipboardText(string? reportText, string? wctText)
    {
        var lines = new List<string>();
        var rejectedLog = CurrentSummary?.CrashLoggerEvidenceExcluded == true;
        if (CurrentSummary?.CrashLoggerProcessMismatch == true)
        {
            lines.Add(T(
                "Crash Logger log excluded (PID mismatch). The log belongs to a different process.",
                "다른 프로세스의 Crash Logger 로그는 분석에서 제외했습니다(PID 불일치)."));
        }
        else if (rejectedLog)
        {
            lines.Add(T("Crash Logger evidence excluded. The log could not be linked to this incident.",
                "이번 사건과 연결할 수 없는 Crash Logger 로그는 분석에서 제외했습니다."));
        }
        // Older text reports can include the excluded log's modules and ESPs.
        // Rebuild from the filtered summary when copying such an incident.
        if (!rejectedLog && HasArtifactText(reportText, MissingReportEn, MissingReportKo))
        {
            AddArtifact(T("SkyrimDiag Detailed Report", "SkyrimDiag 상세 리포트"), reportText!, "text");
        }
        else if (CurrentSummary is { } summary)
        {
            AddSection(T("SkyrimDiag Detailed Report", "SkyrimDiag 상세 리포트"), new[]
            {
                IncidentHeading.Title,
                string.IsNullOrWhiteSpace(DumpFileName) ? string.Empty : T("Dump: ", "덤프: ") + DumpFileName,
                string.IsNullOrWhiteSpace(SummarySentence) ? string.Empty : T("Conclusion: ", "결론: ") + SummarySentence,
                BucketText,
                string.IsNullOrWhiteSpace(summary.ModulePlusOffset)
                    ? string.Empty
                    : T("Exception location: ", "예외 위치: ") + summary.ModulePlusOffset,
                ModNameText,
                string.IsNullOrWhiteSpace(summary.AnalyzerVersion) ? string.Empty :
                    "SkyrimDiag " + summary.AnalyzerVersion +
                    (string.IsNullOrWhiteSpace(summary.AnalyzerBuild) ? string.Empty : $" ({summary.AnalyzerBuild})"),
                ShowCorrelationBadge ? CorrelationBadgeText : string.Empty,
            }.Where(line => !string.IsNullOrWhiteSpace(line)));
            AddSection(T("Quick answer", "빠른 답"), BuildQuickAnswerLines(summary));
            AddSection(T("Raw analyzer candidates", "분석기 후보 원본"), summary.RawActionableCandidates.Select(c =>
                $"- {c.Label} [{c.StatusId}, {c.Confidence}] — {BuildCandidateReason(c)}"));
            AddSection(T("Stack observations", "스택 관측 모듈"), summary.RawSuspects.Select(s =>
                $"- {s.Module} [{s.Confidence}] — {s.Reason}"));
            var crashLoggerContext = summary.CrashLoggerPairingAmbiguous || summary.HasExplicitCandidateRows
                ? BuildObservedCrashLoggerFrameSummary(summary)
                : CrashLoggerContextSummary;
            var crashLoggerReferences = summary.RawCrashLoggerRefs.Select(r =>
                $"- {r.EspName} [{r.FormId}] · {r.ObjectType} · {r.ObjectName} · {r.Location} " +
                $"({T("refs", "참조")}: {r.RefCount}, {T("relevance", "관련도")}: {r.RelevanceScore})");
            AddSection(WithCrashLoggerPairingCaveat(summary, T("Crash Logger references", "Crash Logger 참조")),
                crashLoggerContext is null ? crashLoggerReferences : crashLoggerReferences.Prepend(crashLoggerContext));
            AddSection(T("Evidence", "근거"), summary.EvidenceItems.Select(e =>
                $"- [{e.Confidence}] {e.Title} — {e.Details}"));
            AddSection(T("Recommended steps", "권장 단계"), summary.Recommendations.Select(r => "- " + r));
            if (ShowRecaptureContext)
            {
                AddSection(RecaptureContextTitle, new[] { RecaptureContextDetails });
            }
            AddSection(TroubleshootingTitle, summary.TroubleshootingSteps.Select(s => "- " + s));
            AddSection(T("Callstack", "콜스택"), summary.CallstackFrames.Select(f => "- " + f));
            AddSection(T("Recent resources", "최근 리소스"), summary.ResourceItems.Take(30).Select(r =>
                $"- [{r.Kind}] {r.Path} · {r.ProviderText(IsKorean)} {r.Conflict}".TrimEnd()));
            AddSection(T("Blackbox events", "블랙박스 이벤트"), EventItems.TakeLast(50).Select(e =>
                // The separate Blackbox.jsonl doesn't have the report's path masking.
                "- " + Regex.Replace(e, @"(?<![\w:/\\])(?:[A-Za-z]:[\\/]|\\\\|//)[^\r\n""|]+", "<redacted>")));
            AddSection(T("Diagnostics", "진단 정보"), summary.Diagnostics.Select(d => "- " + d));
        }

        if (HasArtifactText(wctText, MissingWctEn, MissingWctKo) &&
            !string.Equals(wctText?.Trim().TrimEnd('.'), "WCT file not found", StringComparison.OrdinalIgnoreCase))
        {
            AddArtifact("WCT (Thread Wait Chain)", wctText!, "json");
        }

        return lines.Count == 0 ? null : string.Join(Environment.NewLine, lines);

        void AddSection(string title, IEnumerable<string> entries)
        {
            var section = entries.ToList();
            if (section.Count == 0)
            {
                return;
            }
            if (lines.Count > 0)
            {
                lines.Add(string.Empty);
            }
            lines.Add("## " + title);
            lines.AddRange(section);
        }

        void AddArtifact(string title, string content, string language)
        {
            var longestRun = Regex.Matches(content, "`{3,}").Select(match => match.Length).DefaultIfEmpty(2).Max();
            var fence = new string('`', longestRun + 1);
            AddSection(title, new[] { fence + language, content.TrimEnd('\r', '\n'), fence });
        }
    }

    private static bool HasArtifactText(string? text, string missingEn, string missingKo)
    {
        var trimmed = text?.Trim().TrimEnd('.');
        return !string.IsNullOrWhiteSpace(trimmed) &&
            !string.Equals(trimmed, missingEn.TrimEnd('.'), StringComparison.OrdinalIgnoreCase) &&
            !string.Equals(trimmed, missingKo.TrimEnd('.'), StringComparison.Ordinal);
    }

    private string BuildSharedAgreementLine(AnalysisSummary summary)
    {
        return T("Evidence agreement: ", "근거 합의: ") + BuildAgreementSummary(summary);
    }

    private string WithCrashLoggerPairingCaveat(AnalysisSummary summary, string label) =>
        summary.CrashLoggerPairingAmbiguous
            ? label + T(" (log may be another crash's)", "(다른 크래시의 로그일 수 있음)")
            : label;

    private string? BuildSharedCandidateContext(AnalysisSummary summary)
    {
        var first = summary.ActionableCandidates[0];
        if (first.StatusId == "main_thread_waiter" || first.StandaloneCallstack)
        {
            return $"{BuildCrashLoggerContextLabel(summary)}: {BuildCrashLoggerContextSummary(summary)}";
        }

        return summary.CrashLoggerPairingAmbiguous ||
               (summary.HasExplicitCandidateRows && !HasCrashLoggerFrameSignal(summary) && summary.CulpritRef is null)
            ? null
            : $"{T("CrashLogger context", "CrashLogger 기준")}: {BuildCrashLoggerContextSummary(summary)}";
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
        if (!string.IsNullOrWhiteSpace(quickAnswer.ContextNote))
        {
            lines.Add(quickAnswer.ContextNote);
        }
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

        if (summary.QuickAnswer?.Kind == "other_process")
            return string.Join(Environment.NewLine, lines);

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
            lines.Add("Module+Offset: " + summary.ModulePlusOffset);
        }

        if (summary.QuickAnswer?.HasInputOrigin == true)
        {
            // InferredModName can refer to the spell plugin or be empty
            // when the first candidate differs from the faulting file.
            var file = summary.ModulePlusOffset.Split('+', 2)[0];
            var site = summary.ActionableCandidates.FirstOrDefault(c =>
                file.Length > 0 && string.Equals(c.ModuleFilename, file, StringComparison.OrdinalIgnoreCase));
            if (site != null && !string.IsNullOrWhiteSpace(site.ModName))
                lines.Add(T("Fault site mod: ", "오류가 난 파일의 모드: ") + site.ModName);
        }
        else if (!string.IsNullOrWhiteSpace(summary.InferredModName))
        {
            lines.Add(BuildInferredModLine(summary));
        }

        if (summary.ActionableCandidates.Count > 0)
        {
            lines.Add((_isKorean ? "행동 우선 후보: " : "Actionable candidate: ") + BuildPrimaryCandidateValue(summary));
            lines.Add(BuildSharedAgreementLine(summary));
            if (BuildSharedCandidateContext(summary) is { } context)
            {
                lines.Add(context);
            }
            lines.Add((_isKorean ? "다음 조치: " : "Next action: ") + BuildNextActionSummary(summary));
            if (ShouldCompareCandidates(summary))
            {
                lines.Add((_isKorean ? "충돌 세부: " : "Conflict detail: ") + BuildConflictCandidateLine(summary.ActionableCandidates[0]));
                lines.Add((_isKorean ? "충돌 세부: " : "Conflict detail: ") + BuildConflictCandidateLine(summary.ConflictPeer!));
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
            var label = WithCrashLoggerPairingCaveat(summary, T("CrashLogger referenced mods", "CrashLogger 참조 모드"));
            lines.Add($"{label}: {espDescs}");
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

        if (summary.QuickAnswer?.Kind == "other_process")
            return BuildSummaryClipboardText();

        // The analyzer's flags take priority for exit events and snapshots.
        // For other events the quick answer gives the incident type when available.
        var isFilteredCleanExit = summary.IsFilteredCleanExit;
        var isForcedClose = !isFilteredCleanExit && summary.IsForcedClose;
        var isProcessExitCrash = !isFilteredCleanExit && !isForcedClose && summary.IsProcessExitCrash;
        var usesCaptureKind = !isFilteredCleanExit && !isForcedClose && !isProcessExitCrash;
        var isSlowShutdown = usesCaptureKind && summary.IsSlowShutdown;
        var isSnapshotLike = usesCaptureKind && !isSlowShutdown && summary.IsSnapshotLike;
        var isHangLike = usesCaptureKind && !isSlowShutdown && !isSnapshotLike && summary.IsHangLike;
        var isFreezeIncident = summary.IsFreezeInHandler || summary.QuickAnswer switch
        {
            { Kind: "crash" } => false,
            { IsFreezeKind: true } => true,
            _ => isHangLike,
        };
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
            : isFreezeIncident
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
            if (BuildSharedCandidateContext(summary) is { } context)
            {
                lines.Add($"🧩 {context}");
            }
            if (ShouldCompareCandidates(summary))
            {
                lines.Add($"⚖️ {BuildConflictCandidateLine(primaryCandidate)}");
                lines.Add($"⚖️ {BuildConflictCandidateLine(summary.ConflictPeer!)}");
            }
        }
        else if (!isProcessExitCrash && summary.CulpritRef is { } topEspRef)
        {
            var espLabel = !string.IsNullOrWhiteSpace(topEspRef.FormId)
                ? $"{topEspRef.EspName} [{topEspRef.FormId}]"
                : topEspRef.EspName;
            lines.Add($"📌 {(_isKorean ? "참조 모드 (ESP)" : "Referenced mod (ESP)")}: {espLabel}");
            if (summary.SelectedFreezeModule is { } freezeAnswer)
            {
                var conf = GetFreezeSuspectConfidence(freezeAnswer, "?");
                lines.Add($"🔧 {T("DLL suspect", "DLL 후보")}: {freezeAnswer.SuspectFile} ({conf})");
            }
            else if (!summary.IsFreezeWithoutQuickAnswerSuspect &&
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
                : isFreezeIncident
                    ? "HANG"
                    : summary.CrashBucketKey.StartsWith("HANG1-", StringComparison.OrdinalIgnoreCase)
                        ? "CTD"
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
