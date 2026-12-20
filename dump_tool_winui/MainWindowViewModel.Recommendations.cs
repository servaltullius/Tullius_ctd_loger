using System.Text.RegularExpressions;

namespace SkyrimDiagDumpToolWinUI;

internal sealed partial class MainWindowViewModel
{
    private void PopulateRecommendations(AnalysisSummary summary)
    {
        Recommendations.Clear();
        foreach (var recommendation in summary.Recommendations.Take(12))
        {
            Recommendations.Add(recommendation);
        }
        if (Recommendations.Count == 0)
        {
            Recommendations.Add(T("No recommendation text was generated.", "권장 조치 문구가 생성되지 않았습니다."));
        }
        PopulateRecommendationGroups(summary.RecommendationClasses);
        QuickActionsValue = BuildNextActionSummary(summary);
    }

    private void PopulatePlainChecks(AnalysisSummary summary)
    {
        PlainCheckItems.Clear();
        if (IncidentHeading.Kind is "other_process" or "clean_exit" or "forced_close" or "slow_shutdown" or "snapshot")
        {
            return;
        }

        var primaryAction = NormalizePlainCheck(summary.QuickAnswer?.Action).TrimEnd('.', '!', '?');
        var primaryHeadline = NormalizePlainCheck(summary.QuickAnswer?.Headline).TrimEnd('.', '!', '?');
        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase)
        {
            "No recommendation text was generated",
            "권장 조치 문구가 생성되지 않았습니다",
        };
        if (primaryAction.Length > 0)
        {
            seen.Add(primaryAction);
        }

        bool IsDuplicateOrCovered(string normalized)
        {
            var key = normalized.TrimEnd('.', '!', '?');
            if (key.Length == 0 || !seen.Add(key))
            {
                return true;
            }
            if (primaryAction.Length >= 8 &&
                (key.Contains(primaryAction, StringComparison.OrdinalIgnoreCase) ||
                 primaryAction.Contains(key, StringComparison.OrdinalIgnoreCase)))
            {
                return true;
            }
            if (primaryHeadline.Length >= 12 &&
                (key.Contains(primaryHeadline, StringComparison.OrdinalIgnoreCase) ||
                 primaryHeadline.Contains(key, StringComparison.OrdinalIgnoreCase)))
            {
                return true;
            }
            return false;
        }

        var troubleshooting = ShowTroubleshooting ? TroubleshootingSteps : Array.Empty<string>();
        foreach (var recommendation in ImmediateRecommendations.Concat(VerificationRecommendations).Concat(troubleshooting))
        {
            var text = NormalizePlainCheck(recommendation);
            if (text.Length == 0 || text.Length > 180 ||
                IsUnsafePlainCheck(text) || IsTechnicalPlainCheck(text) ||
                IsDuplicateOrCovered(text))
            {
                continue;
            }

            PlainCheckItems.Add(new PlainCheckItem((PlainCheckItems.Count + 1).ToString(), text));
            if (PlainCheckItems.Count == 3)
            {
                return;
            }
        }
    }

    private static bool IsUnsafePlainCheck(string text)
    {
        if (Regex.IsMatch(text, @"(?i)\b(?:do\s+not|don't|never|avoid|without)\s+(?:blindly\s+)?(?:disabl|remov|uninstall|turn\s+off)") ||
            Regex.IsMatch(text, @"(?:끄지\s*마|빼지\s*마|제거하지\s*마|비활성화하지\s*마|함부로\s*끄)"))
        {
            return false;
        }
        return Regex.IsMatch(text, @"(?i)\b(?:disable|deactivate|uninstall|remove)\b(?:[^.\r\n]|\.(?!\s)){0,48}(?:\.(?:dll|esp|esm|esl)\b|\b(?:mod|mods|plugin|plugins|dll|esp|esm|esl|candidate|suspect)\b)") ||
               Regex.IsMatch(text, @"(?i)\b(?:disable|remove)\s+(?:them|it)\b") ||
               Regex.IsMatch(text, @"(?:비활성화(?:해|하고|한|하)|하나씩\s*(?:꺼|제외|빼)|끄거나\s*업데이트|모드를?\s*(?:꺼|끄고|제거|빼)|플러그인을?\s*(?:꺼|끄고|제거|빼))");
    }

    private static bool IsTechnicalPlainCheck(string text) =>
        Regex.IsMatch(text, @"(?i)\b(?:0x[0-9a-f]+|ExceptionCode=|isCycle=|DumpMode=|stackwalk|call\s*stack|actionable\s+stack|hook\s+stub\s+owner|freed\s+hook\s+owner|first-chance|minidump|sidecar|PDB)\b") ||
        Regex.IsMatch(text, @"(?i)\b(?:Crash\s*Logger\s+(?:frames?|object\s+ref(?:erence)?s?)|WCT\s+(?:tab|cycles?|thread\s+chains?)|Events?\s+tab|troubleshooting\s+checklist|crash\s+bucket)\b") ||
        Regex.IsMatch(text, @"(?i)\b(?:register\s+RSI|RSI\s*/\s*BSTriShape|SpellItem)\b|\bMGEF.*\bPROJ\b") ||
        Regex.IsMatch(text, @"(?i)(?:\b콜\s*스택|스택\s*분석|후킹\s*점프\s*코드\s*주인|해제된\s*후킹\s*코드\s*주인|WCT(?:\s*탭|에\s*순환|\s*스레드\s*체인|\s*cycles?)|이벤트\s*탭|단계별\s*체크리스트|사이드카|크래시\s*버킷|선행\s*예외|스택\s*워크|Crash\s*Logger(?:의)?\s*(?:프레임|오브젝트))");

    private static string NormalizePlainCheck(string? text)
    {
        var withoutPrefix = Regex.Replace(text ?? string.Empty, @"^\s*(?:(?:\d+\.(?:\s+|$)|\[[^\]\r\n]+\])\s*)+", string.Empty);
        return Regex.Replace(withoutPrefix.Trim(), @"\s+", " ");
    }

    private void PopulateRecommendationGroups(IReadOnlyList<RecommendationClassItem> classes)
    {
        RecommendationGroups.Clear();
        ImmediateRecommendations.Clear();
        VerificationRecommendations.Clear();
        RecaptureRecommendations.Clear();

        var immediate = new List<string>();
        var verification = new List<string>();
        var recapture = new List<string>();

        for (var i = 0; i < Recommendations.Count; i++)
        {
            var recommendation = Recommendations[i];
            var plain = StripRecommendationTag(recommendation);
            if (string.IsNullOrWhiteSpace(plain))
            {
                continue;
            }

            switch (ResolveRecommendationGroup(recommendation, i < classes.Count ? classes[i] : null))
            {
                case RecommendationGroupRecapture:
                    recapture.Add(plain);
                    break;
                case RecommendationGroupImmediate:
                    immediate.Add(plain);
                    break;
                default:
                    verification.Add(plain);
                    break;
            }
        }

        var groups = BuildRecommendationGroups(immediate, verification, recapture);
        foreach (var group in groups)
        {
            RecommendationGroups.Add(group);
        }

        foreach (var item in groups[0].Items)
        {
            ImmediateRecommendations.Add(item);
        }
        foreach (var item in groups[1].Items)
        {
            VerificationRecommendations.Add(item);
        }
        foreach (var item in groups[2].Items)
        {
            RecaptureRecommendations.Add(item);
        }
    }

    private void PopulateRecaptureContext(AnalysisSummary summary)
    {
        var status = summary.RecaptureStatus;
        var reason = summary.RecaptureStatusReason;
        // A legacy "triggered" is a policy decision, even if the target
        // profile has a name. Show a file only for a confirmed publication.
        if (!summary.HasRecaptureEvaluation || reason is "disabled" or "no_weak_signal"
            || (status.Length == 0 && !summary.RecaptureTriggered))
        {
            ShowRecaptureContext = false;
            RecaptureContextTitle = string.Empty;
            RecaptureContextDetails = string.Empty;
            return;
        }

        var dump = summary.RecaptureDump;
        var written = status == "written" && summary.RecaptureWritten && dump.Length > 4
            && dump.EndsWith(".dmp", StringComparison.OrdinalIgnoreCase)
            && dump.IndexOfAny(['/', '\\', ':', '\r', '\n']) < 0;
        ShowRecaptureContext = true;
        RecaptureContextTitle = status switch
        {
            "written" when written => T("Recapture saved", "재수집 덤프 저장 완료"),
            "failed" => T("Recapture failed", "재수집 저장 실패"),
            "skipped" => T("Recapture skipped", "재수집 건너뜀"),
            "writing" => T("Recapture was in progress", "분석 시점에 재수집 진행 중"),
            "pending" => T("Recapture decision pending", "분석 시점에 재수집 판정 대기 중"),
            _ => T("Recapture not confirmed", "재수집 저장 여부 미확인"),
        };

        var parts = new List<string>();
        if (written)
        {
            parts.Add(dump);
        }
        else
        {
            parts.Add(reason switch
            {
                "freeze_recapture_unsupported" or "single_observation_below_threshold" =>
                    T("Manual and freeze captures take one snapshot. Automatic recapture is unavailable.",
                      "수동 캡처와 프리징 캡처는 한 번만 저장하며 자동 재수집을 지원하지 않습니다."),
                "analysis_disabled" => T("Automatic analysis is disabled.", "자동 분석이 꺼져 있습니다."),
                "process_exited" => T("The game had already closed.", "게임 프로세스가 이미 종료됐습니다."),
                "new_crash" or "superseded" => T("Another crash took priority.", "새 크래시를 먼저 처리했습니다."),
                "below_threshold" => T("Too few repeat incidents.", "반복 발생 횟수가 기준에 미달했습니다."),
                "already_full" => T("This capture already includes full memory.", "이미 전체 메모리를 수집했습니다."),
                "forced_close" => T("The game was closed by force.", "게임이 강제로 종료됐습니다."),
                "analysis_timeout" => T("The recapture window expired.", "재수집 대기 시간이 지났습니다."),
                "dump_write_failed" => T("The helper could not save the additional dump.", "헬퍼가 추가 덤프를 저장하지 못했습니다."),
                "awaiting_analysis" or "requested" => T("Check the incident record for the final result.", "최종 결과는 사건 기록에서 확인하세요."),
                "legacy_decision" or "incomplete_record" or "" =>
                    T("The record does not confirm an additional file.", "기록만으로는 추가 파일의 저장 여부를 확인할 수 없습니다."),
                _ => reason,
            });
            if (summary.RecaptureWriteError != 0)
            {
                parts.Add("Win32 " + summary.RecaptureWriteError);
            }
        }
        if (!string.IsNullOrWhiteSpace(summary.RecaptureTargetProfile) && summary.RecaptureTargetProfile != "none")
        {
            parts.Add(T("Profile ", "프로필 ") + summary.RecaptureTargetProfile);
        }

        if (summary.RecaptureEscalationLevel > 0)
        {
            parts.Add("escalation_level=" + summary.RecaptureEscalationLevel);
        }

        if (summary.RecaptureReasons.Count > 0)
        {
            parts.Add("reasons=" + string.Join(", ", summary.RecaptureReasons));
        }

        if (!string.IsNullOrWhiteSpace(summary.RecaptureKind))
        {
            parts.Add("kind=" + summary.RecaptureKind);
        }

        RecaptureContextDetails = string.Join(" | ", parts);
    }

    private const string RecommendationGroupImmediate = "immediate";
    private const string RecommendationGroupVerify = "verify";
    private const string RecommendationGroupRecapture = "recapture";

    // The analyzer's recommendation_classes decide the group (ADR-0018).
    // Summaries written before it, or a group this viewer does not know, fall
    // back to matching the English and Korean tags and wording of the text.
    private static string ResolveRecommendationGroup(string recommendation, RecommendationClassItem? recommendationClass)
    {
        var group = recommendationClass?.Group;
        if (group is RecommendationGroupImmediate or RecommendationGroupVerify or RecommendationGroupRecapture)
        {
            return group;
        }

        if (IsRecaptureRecommendation(recommendation))
        {
            return RecommendationGroupRecapture;
        }
        return IsImmediateActionRecommendation(recommendation)
            ? RecommendationGroupImmediate
            : RecommendationGroupVerify;
    }

    private IReadOnlyList<RecommendationGroupItem> BuildRecommendationGroups(
        IReadOnlyList<string> immediate,
        IReadOnlyList<string> verification,
        IReadOnlyList<string> recapture)
    {
        return new[]
        {
            new RecommendationGroupItem(T("Do This Now", "지금 바로"), immediate),
            new RecommendationGroupItem(T("Verify Next", "추가 확인"), verification),
            new RecommendationGroupItem(T("Recapture or Compare", "재수집 / 비교"), recapture),
        };
    }

    private string BuildNextActionSummary(AnalysisSummary summary)
    {
        if (summary.QuickAnswer is { HasInputOrigin: true } input && !string.IsNullOrWhiteSpace(input.Action))
            return input.Action;

        // The analyzer picks the same entry as the text report's NextAction
        // (including modal-dialog actions like Address Library missing or
        // incompatible plugin, and slow-shutdown guidance). Only a
        // module-triage line keeps the shorter candidate wording below, which
        // names the same module.
        if (summary.HasNextActionIndex &&
            summary.NextActionIndex >= 0 &&
            summary.NextActionIndex < summary.Recommendations.Count)
        {
            var chosen = summary.Recommendations[summary.NextActionIndex];
            if (!(summary.ActionableCandidates.Count > 0 && IsCandidateLevelRecommendation(summary, summary.NextActionIndex)) &&
                !string.IsNullOrWhiteSpace(chosen))
            {
                return StripRecommendationTag(chosen);
            }
        }

        if (summary.ModalDialogWaitDetected)
        {
            // Fallback when the analyzer did not pick a specific modal action:
            // reading the dialog still beats any module triage.
            return string.IsNullOrWhiteSpace(summary.ModalDialogTitle)
                ? T("Find and read the error dialog behind the game window", "게임 창 뒤의 오류 대화상자를 찾아 내용을 확인")
                : T(
                    $"Find and read the \"{summary.ModalDialogTitle}\" dialog behind the game window",
                    $"게임 창 뒤의 \"{summary.ModalDialogTitle}\" 대화상자를 찾아 내용을 확인");
        }

        if (summary.ActionableCandidates.Count > 0)
        {
            var primaryCandidate = summary.ActionableCandidates[0];
            var candidateName = BuildPrimaryCandidateValue(summary);
            var hasFrameFamily = HasFamily(primaryCandidate, "crash_logger_frame");
            var hasFirstChanceFamily = HasFamily(primaryCandidate, "first_chance_context");
            var hasHistoryFamily = HasFamily(primaryCandidate, "history_repeat");
            var hasResourceFamily = HasFamily(primaryCandidate, "resource_provider");
            var hasHangThreadGroupFamily = HasFamily(primaryCandidate, "hang_thread_group");
            return primaryCandidate.StatusId switch
            {
                "cross_validated" when hasFrameFamily => T(
                    $"DLL guidance: check {candidateName} first",
                    $"DLL 점검 안내: {candidateName}부터 확인"),
                "cross_validated" => T(
                    $"Check whether {candidateName} shows up again and, if you added it yourself, its version and requirements first",
                    $"{candidateName}이(가) 다시 나오는지, 직접 추가했다면 버전·선행 모드부터 확인"),
                "related" when hasFrameFamily && hasFirstChanceFamily => T(
                    $"DLL guidance: check {candidateName} and repeated first-chance path first",
                    $"DLL 점검 안내: {candidateName}와 반복 선행 예외 경로를 먼저 확인"),
                "related" when hasFrameFamily && hasHistoryFamily => T(
                    $"DLL guidance: check {candidateName} and repeated bucket history first",
                    $"DLL 점검 안내: {candidateName}와 반복 버킷 이력을 먼저 확인"),
                "related" when hasFrameFamily && hasResourceFamily => T(
                    $"DLL guidance: check {candidateName} and nearby resource providers first",
                    $"DLL 점검 안내: {candidateName}와 근처 리소스 제공 모드를 먼저 확인"),
                "related" when hasHangThreadGroupFamily => T(
                    $"Synchronization stall: check whether {candidateName} shows up in the same freeze again and, if you added it yourself, its version and requirements first",
                    $"동기화 정지: 같은 프리징에서 {candidateName}이(가) 다시 나오는지, 직접 추가했다면 버전·선행 모드부터 확인"),
                "related" when primaryCandidate.StandaloneCallstack => T(
                    $"Tullius callstack: check {candidateName} before generic EXE/system triage",
                    $"Tullius 콜스택: 일반 EXE/시스템 점검보다 먼저 {candidateName} 확인"),
                "related" when hasFrameFamily => T(
                    $"DLL guidance: check {candidateName} before generic EXE/system triage",
                    $"DLL 점검 안내: 일반 EXE/시스템 점검보다 먼저 {candidateName} 확인"),
                "related" => T($"Check {candidateName} before generic DLL triage", $"{candidateName} 쪽을 일반 DLL 점검보다 먼저 확인"),
                "reference_clue" when hasFrameFamily && hasFirstChanceFamily => T(
                    $"DLL guidance: check {candidateName} and repeated first-chance path before another capture",
                    $"DLL 점검 안내: 추가 캡처 전에 {candidateName}와 반복 선행 예외 경로를 먼저 확인"),
                "reference_clue" when hasFrameFamily => T(
                    $"DLL guidance: use Crash Logger frame clues for {candidateName} first",
                    $"DLL 점검 안내: {candidateName}의 Crash Logger 프레임 단서를 먼저 확인"),
                "reference_clue" => T("Capture another dump or compare a second signal", "다른 덤프를 한 번 더 모으거나 두 번째 신호를 비교"),
                "conflicting" when hasFrameFamily => T(
                    $"DLL guidance conflict: compare {candidateName} one side at a time",
                    $"DLL 근거 충돌: {candidateName} 후보를 한쪽씩 나눠 비교"),
                "conflicting" => T($"Compare {candidateName} one side at a time", $"{candidateName} 후보를 한쪽씩 나눠 비교"),
                _ => T("Review the first recommendation", "첫 번째 권장 조치를 확인"),
            };
        }

        if (summary.HasNextActionIndex)
        {
            return summary.NextActionIndex >= 0 && summary.NextActionIndex < summary.Recommendations.Count
                ? StripRecommendationTag(summary.Recommendations[summary.NextActionIndex])
                : T("None", "없음");
        }

        // Older summaries without next_action_index.
        var taggedAction = summary.Recommendations.FirstOrDefault(IsPriorityActionRecommendation);
        var nextRecommendation = !string.IsNullOrWhiteSpace(taggedAction)
            ? taggedAction
            : summary.Recommendations.FirstOrDefault();
        return string.IsNullOrWhiteSpace(nextRecommendation)
            ? T("None", "없음")
            : StripRecommendationTag(nextRecommendation);
    }

    // Module-triage lines about the same candidate the viewer names above.
    private static readonly HashSet<string> CandidateLevelKinds = new(StringComparer.Ordinal)
    {
        "actionable_candidate",
        "top_suspect",
        "synchronization_stall",
        "crash_logger_frame",
    };

    private static bool IsCandidateLevelRecommendation(AnalysisSummary summary, int index)
    {
        return index < summary.RecommendationClasses.Count
            ? CandidateLevelKinds.Contains(summary.RecommendationClasses[index].Kind)
            : IsCandidateLevelRecommendation(summary.Recommendations[index]);
    }

    // Older summaries without recommendation_classes.
    private static bool IsCandidateLevelRecommendation(string recommendation)
    {
        return recommendation.StartsWith("[Actionable candidate]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[행동 우선 후보]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Top suspect]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[유력 후보]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Synchronization stall]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[동기화 정지]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Crash Logger frame]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[Crash Logger 프레임]", StringComparison.Ordinal);
    }

    private static bool IsPriorityActionRecommendation(string recommendation)
    {
        return recommendation.StartsWith("[Known cause]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[알려진 원인]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Modal dialog]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[Modal 대화상자]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Actionable candidate]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[행동 우선 후보]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Crash Logger frame]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[Crash Logger 프레임]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Object ref]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[오브젝트 참조]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Conflict]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[충돌]", StringComparison.Ordinal);
    }

    private static string StripRecommendationTag(string recommendation)
    {
        if (string.IsNullOrWhiteSpace(recommendation))
        {
            return string.Empty;
        }

        if (recommendation.StartsWith("[", StringComparison.Ordinal))
        {
            var end = recommendation.IndexOf(']');
            if (end >= 0 && end + 1 < recommendation.Length)
            {
                return recommendation[(end + 1)..].TrimStart();
            }
        }

        return recommendation.Trim();
    }

    private static bool IsImmediateActionRecommendation(string recommendation)
    {
        return recommendation.StartsWith("[Known cause]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[알려진 원인]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Known crash site]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[알려진 크래시 지점]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Modal dialog]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[Modal 대화상자]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Main thread]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[메인 스레드]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Synchronization stall]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[동기화 정지]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Actionable candidate]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[행동 우선 후보]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Crash Logger frame]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[Crash Logger 프레임]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Top suspect]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[유력 후보]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[ESP/ESM]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[Object ref]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[오브젝트 참조]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Conflict]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[충돌]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Problem module]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[문제 모듈]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Masters]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[마스터]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[BEES]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[Check]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[점검]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Hook framework]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[훅 프레임워크]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[External software]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[외부 프로그램]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[GPU driver]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[GPU 드라이버]", StringComparison.Ordinal);
    }

    private static bool IsRecaptureRecommendation(string recommendation)
    {
        return recommendation.Contains("DumpMode=2", StringComparison.OrdinalIgnoreCase) ||
               recommendation.Contains("capture another", StringComparison.OrdinalIgnoreCase) ||
               recommendation.Contains("recapture", StringComparison.OrdinalIgnoreCase) ||
               recommendation.Contains("repeat capture", StringComparison.OrdinalIgnoreCase) ||
               recommendation.Contains("capture taken during", StringComparison.OrdinalIgnoreCase) ||
               recommendation.Contains("second signal", StringComparison.OrdinalIgnoreCase) ||
               recommendation.Contains("break the tie", StringComparison.OrdinalIgnoreCase) ||
               recommendation.Contains("다시 캡처", StringComparison.Ordinal) ||
               recommendation.Contains("재수집", StringComparison.Ordinal) ||
               recommendation.Contains("한 번 더", StringComparison.Ordinal) ||
               recommendation.Contains("두 번째 신호", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Snapshot]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[정상/스냅샷]", StringComparison.Ordinal) ||
               recommendation.StartsWith("[Manual]", StringComparison.OrdinalIgnoreCase) ||
               recommendation.StartsWith("[수동]", StringComparison.Ordinal);
    }

}
