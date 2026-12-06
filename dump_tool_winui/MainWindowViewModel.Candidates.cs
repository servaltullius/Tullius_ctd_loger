using System.Linq;

namespace SkyrimDiagDumpToolWinUI;

internal sealed partial class MainWindowViewModel
{
    private void PopulateConflictComparison(AnalysisSummary summary)
    {
        ConflictComparisonRows.Clear();
        foreach (var row in BuildConflictComparisonRows(summary))
        {
            ConflictComparisonRows.Add(row);
        }
    }

    private IReadOnlyList<ConflictComparisonRow> BuildConflictComparisonRows(AnalysisSummary summary)
    {
        var rows = new List<ConflictComparisonRow>();
        if (!ShouldCompareCandidates(summary))
        {
            return rows;
        }

        foreach (var candidate in summary.ActionableCandidates.Take(2))
        {
            rows.Add(new ConflictComparisonRow(
                BuildCandidateDisplayName(candidate),
                BuildFamilySummary(candidate),
                BuildConflictComparisonDetail(candidate)));
        }
        return rows;
    }

    private string DescribeActionableCandidateLabel(ActionableCandidateItem candidate) => candidate.StatusId switch
    {
        "main_thread_waiter" => T("Module on the main-thread wait path", "메인 스레드 대기가 시작된 모듈"),
        "cross_validated" => T("Cross-validated candidate", "교차검증된 후보"),
        "conflicting" => T("Conflicting candidates", "복수 후보"),
        "reference_clue" => !HasFamily(candidate, "crash_logger_object_ref") &&
                            !HasFamily(candidate, "crash_logger_frame") &&
                            HasFamily(candidate, "actionable_stack")
            ? T("Reference clue", "참고 단서")
            : T("Processing at crash", "사고 당시 처리 대상"),
        _ => T("Actionable candidate", "행동 우선 후보"),
    };

    private string DescribeEvidenceAgreement(ActionableCandidateItem candidate)
    {
        if (candidate.StatusId == "main_thread_waiter")
        {
            return candidate.Confidence;
        }
        if (candidate.StatusId == "conflicting" || candidate.HasConflict)
        {
            return T("Signals disagree", "신호 충돌");
        }

        if (HasFamily(candidate, "modal_dialog_owner"))
        {
            return T("Opened the blocking dialog", "멈춘 대화상자를 연 모듈");
        }

        if (HasFamily(candidate, "hook_stub_owner"))
        {
            return T("Crash ran its unfinished hook stub", "다 써지지 않은 후킹 코드에서 크래시");
        }

        if (HasFamily(candidate, "freed_hook_owner"))
        {
            return T("Crash jumped into its freed hook code", "해제된 후킹 코드로 이동해 크래시");
        }

        if (HasFamily(candidate, "hang_thread_group"))
        {
            return T("Main-thread + stable worker group", "메인 스레드 + 정지 워커 그룹");
        }

        if (IsStrongStandaloneCallstackCandidate(candidate))
        {
            return T("Tullius callstack first", "Tullius 콜스택 우선");
        }

        if (candidate.StatusId == "related" &&
            !candidate.CrossValidated &&
            HasFamily(candidate, "crash_logger_frame") &&
            HasFamily(candidate, "actionable_stack"))
        {
            return T("Corroborated fault location", "상호 확인된 오류 위치");
        }

        if (HasFamily(candidate, "crash_logger_frame") && HasFamily(candidate, "first_chance_context"))
        {
            return T("Crash Logger frame + first-chance", "Crash Logger 프레임 + 선행 예외");
        }

        if (HasFamily(candidate, "crash_logger_frame") && HasFamily(candidate, "history_repeat"))
        {
            return T("Crash Logger frame + history", "Crash Logger 프레임 + 반복 이력");
        }

        if (HasFamily(candidate, "crash_logger_frame") && HasFamily(candidate, "resource_provider"))
        {
            return T("Crash Logger frame + resource", "Crash Logger 프레임 + 인접 리소스");
        }

        if (HasFamily(candidate, "crash_logger_frame") && candidate.FamilyCount <= 1)
        {
            return T("Crash Logger frame first", "Crash Logger frame 우선");
        }

        if (candidate.StatusId == "reference_clue")
        {
            if (HasFamily(candidate, "crash_logger_object_ref"))
            {
                return T("Object ref only", "오브젝트 참조 단독");
            }
            if (HasFamily(candidate, "crash_logger_frame"))
            {
                return T("Weak frame/stack clue", "약한 프레임·스택 단서");
            }
            return T("Weak stack clue", "약한 스택 단서");
        }

        if (candidate.FamilyCount > 0)
        {
            return _isKorean
                ? $"{candidate.FamilyCount}개 계열 합의"
                : $"{candidate.FamilyCount} signal families agree";
        }

        return string.IsNullOrWhiteSpace(candidate.Confidence)
            ? T("Limited evidence", "제한된 근거")
            : candidate.Confidence;
    }

    private string BuildAgreementSummary(AnalysisSummary summary)
    {
        var primaryCandidate = summary.ActionableCandidates[0];
        if (primaryCandidate.StatusId == "main_thread_waiter")
        {
            return DescribeFamily(primaryCandidate.StatusId);
        }
        if (ShouldCompareCandidates(summary))
        {
            return BuildConflictAgreementSummary(primaryCandidate, summary.ActionableCandidates[1]);
        }

        return DescribeEvidenceAgreement(primaryCandidate);
    }

    private static bool ShouldCompareCandidates(AnalysisSummary summary)
    {
        if (summary.ActionableCandidates.Count < 2)
        {
            return false;
        }

        var primaryCandidate = summary.ActionableCandidates[0];
        return primaryCandidate.StatusId != "main_thread_waiter" &&
               (primaryCandidate.StatusId == "conflicting" || primaryCandidate.HasConflict);
    }

    private string BuildConflictAgreementSummary(ActionableCandidateItem first, ActionableCandidateItem second)
    {
        return _isKorean
            ? $"{BuildFamilySummary(first)} 대 {BuildFamilySummary(second)}"
            : $"{BuildFamilySummary(first)} vs {BuildFamilySummary(second)}";
    }

    private string BuildConflictCandidateLine(ActionableCandidateItem candidate)
    {
        return $"{BuildCandidateDisplayName(candidate)} <- {BuildFamilySummary(candidate)}";
    }

    private static bool PrimaryCandidatePrefersObjectRefOverFrame(AnalysisSummary summary)
    {
        if (summary.ActionableCandidates.Count == 0 || summary.CulpritRef is null)
        {
            return false;
        }
        var primary = summary.ActionableCandidates[0];
        return HasFamily(primary, "crash_logger_object_ref") && !HasFamily(primary, "crash_logger_frame");
    }

    private string BuildCrashLoggerContextLabel(AnalysisSummary summary)
    {
        if (summary.ActionableCandidates.FirstOrDefault()?.StatusId == "main_thread_waiter")
        {
            return T("Main-thread wait", "메인 스레드 대기");
        }
        if (summary.ActionableCandidates.Count > 0 &&
            IsStrongStandaloneCallstackCandidate(summary.ActionableCandidates[0]))
        {
            return T("Tullius callstack", "Tullius 콜스택");
        }

        if (!PrimaryCandidatePrefersObjectRefOverFrame(summary) && HasCrashLoggerFrameSignal(summary))
        {
            return T("Crash Logger frame", "Crash Logger 프레임");
        }

        if (summary.CulpritRef is not null)
        {
            if (summary.ActionableCandidates.Count > 0 &&
                summary.ActionableCandidates[0].StatusId == "reference_clue")
            {
                return T("Processing at crash", "사고 당시 처리 대상");
            }

            return T("CrashLogger reference", "CrashLogger 참조");
        }

        return T("Actionable candidate", "행동 우선 후보");
    }

    private string BuildCrashLoggerContextSummary(AnalysisSummary summary)
    {
        if (summary.ActionableCandidates.FirstOrDefault()?.StatusId == "main_thread_waiter")
        {
            return BuildCandidateDisplayName(summary.ActionableCandidates[0]);
        }
        var dllGuidance = T("DLL guidance", "DLL 점검 안내");

        if (summary.ActionableCandidates.Count > 0 &&
            IsStrongStandaloneCallstackCandidate(summary.ActionableCandidates[0]))
        {
            return _isKorean
                ? $"{BuildPrimaryCandidateValue(summary)} — Tullius 콜스택 첫 후보 — {dllGuidance}"
                : $"{BuildPrimaryCandidateValue(summary)} — Tullius callstack first — {dllGuidance}";
        }

        if (!PrimaryCandidatePrefersObjectRefOverFrame(summary))
        {
            if (IsCrashLoggerDirectFaultActionable(summary) &&
                !string.IsNullOrWhiteSpace(summary.CrashLoggerDirectFaultModule))
            {
                return _isKorean
                    ? $"{summary.CrashLoggerDirectFaultModule} — Crash Logger 직접 오류 프레임 — {dllGuidance}"
                    : $"{summary.CrashLoggerDirectFaultModule} — Crash Logger frame first (direct DLL fault) — {dllGuidance}";
            }

            if (IsCrashLoggerFirstActionableProbableActionable(summary) &&
                !string.IsNullOrWhiteSpace(summary.CrashLoggerFirstActionableProbableModule))
            {
                return _isKorean
                    ? $"{summary.CrashLoggerFirstActionableProbableModule} — Crash Logger 첫 유효 추정 DLL 프레임 — {dllGuidance}"
                    : $"{summary.CrashLoggerFirstActionableProbableModule} — Crash Logger frame first probable DLL frame — {dllGuidance}";
            }

            if (IsCrashLoggerProbableStreakActionable(summary) &&
                !string.IsNullOrWhiteSpace(summary.CrashLoggerProbableStreakModule) &&
                summary.CrashLoggerProbableStreakLength > 0)
            {
                return _isKorean
                    ? $"{summary.CrashLoggerProbableStreakModule} — Crash Logger 추정 프레임 연속 {summary.CrashLoggerProbableStreakLength}회 — {dllGuidance}"
                    : $"{summary.CrashLoggerProbableStreakModule} — Crash Logger frame first probable frame streak x{summary.CrashLoggerProbableStreakLength} — {dllGuidance}";
            }
        }

        if (summary.CulpritRef is { } topRef)
        {
            var espName = FirstNonEmpty(
                topRef.EspName,
                summary.InferredModName,
                T("CrashLogger object ref", "CrashLogger 오브젝트 참조"));
            var anchor = !string.IsNullOrWhiteSpace(topRef.FormId)
                ? $"{espName} [{topRef.FormId}]"
                : espName;

            var details = new List<string>();
            if (!string.IsNullOrWhiteSpace(topRef.ObjectName))
            {
                details.Add($"\"{topRef.ObjectName}\"");
            }
            else if (!string.IsNullOrWhiteSpace(topRef.ObjectType))
            {
                details.Add(topRef.ObjectType);
            }

            if (!string.IsNullOrWhiteSpace(topRef.Location))
            {
                details.Add(topRef.Location);
            }

            return details.Count == 0
                ? anchor
                : $"{anchor} — {string.Join(" — ", details.Take(2))}";
        }

        if (summary.ActionableCandidates.Count > 0)
        {
            return BuildPrimaryCandidateValue(summary);
        }

        var observedFrame = FirstNonEmpty(
            summary.CrashLoggerDirectFaultModule,
            summary.CrashLoggerFirstActionableProbableModule,
            summary.CrashLoggerProbableStreakModule);
        if (!string.IsNullOrWhiteSpace(observedFrame))
        {
            return T(
                $"{observedFrame} — observed Crash Logger frame (not promoted as a causal candidate)",
                $"{observedFrame} — Crash Logger 관측 프레임 (원인 후보로 승격하지 않음)");
        }

        if (!string.IsNullOrWhiteSpace(summary.InferredModName))
        {
            return summary.InferredModName;
        }

        return T("No CrashLogger object ref was extracted.", "CrashLogger 오브젝트 참조를 추출하지 못했습니다.");
    }

    private string BuildCrashContextSummary(AnalysisSummary summary)
    {
        if (!string.IsNullOrWhiteSpace(summary.ModulePlusOffset) || !string.IsNullOrWhiteSpace(summary.CrashBucketKey))
        {
            return T(
                "Fault module and crash bucket stay here as context, not first blame.",
                "오류 모듈과 크래시 버킷은 1차 범인 지목이 아니라 참고용 컨텍스트입니다.");
        }

        return T(
            "This capture has limited crash-context details.",
            "이번 캡처에는 크래시 컨텍스트 정보가 제한적입니다.");
    }

    // The analyzer decides (stack weight, not the total score this used to
    // compare), so the label and the next action match the report.
    private static bool IsStrongStandaloneCallstackCandidate(ActionableCandidateItem candidate)
    {
        return candidate.StandaloneCallstack;
    }

    private string BuildFamilySummary(ActionableCandidateItem candidate)
    {
        var families = candidate.SupportingFamilies
            .Select(DescribeFamily)
            .Where(family => !string.IsNullOrWhiteSpace(family))
            .Take(2)
            .ToList();
        if (families.Count == 0)
        {
            return T("limited evidence", "제한된 근거");
        }
        return string.Join(" + ", families);
    }

    private string BuildConflictComparisonDetail(ActionableCandidateItem candidate)
    {
        if (!string.IsNullOrWhiteSpace(candidate.Explanation))
        {
            return candidate.Explanation;
        }

        return BuildCandidateReason(candidate);
    }

    private string BuildPrimaryCandidateValue(AnalysisSummary summary)
    {
        var primaryCandidate = summary.ActionableCandidates[0];
        if (ShouldCompareCandidates(summary))
        {
            return $"{BuildCandidateDisplayName(primaryCandidate)} / {BuildCandidateDisplayName(summary.ActionableCandidates[1])}";
        }

        return BuildCandidateDisplayName(primaryCandidate);
    }

    private string BuildCandidateDisplayName(ActionableCandidateItem candidate)
    {
        return FirstNonEmpty(
            candidate.PrimaryIdentifier,
            candidate.DisplayName,
            candidate.PluginName,
            candidate.ModName,
            candidate.ModuleFilename);
    }

    private string BuildCandidateReason(ActionableCandidateItem candidate)
    {
        var families = candidate.SupportingFamilies
            .Select(DescribeFamily)
            .Where(family => !string.IsNullOrWhiteSpace(family))
            .ToList();

        var parts = new List<string>();
        if (families.Count > 0)
        {
            parts.Add(string.Join(" + ", families));
        }

        if (!string.IsNullOrWhiteSpace(candidate.SecondaryLabel))
        {
            parts.Add(_isKorean
                ? $"표시명: {candidate.SecondaryLabel}"
                : $"Label: {candidate.SecondaryLabel}");
        }

        if (!string.IsNullOrWhiteSpace(candidate.Explanation))
        {
            parts.Add(candidate.Explanation);
        }

        if ((candidate.StatusId == "conflicting" || candidate.HasConflict) && candidate.ConflictingFamilies.Count > 0)
        {
            var conflicts = string.Join(", ", candidate.ConflictingFamilies.Select(DescribeFamily));
            parts.Add(_isKorean ? $"충돌 신호: {conflicts}" : $"Conflicting signal: {conflicts}");
        }

        return parts.Count == 0
            ? T("No consensus detail available.", "합의 세부 정보가 없습니다.")
            : string.Join(" — ", parts);
    }

    private string DescribeFamily(string familyId) => familyId switch
    {
        "main_thread_waiter" => T("Main-thread wait on the call stack", "콜스택에서 확인한 메인 스레드 대기"),
        "crash_logger_frame" => T("Crash Logger frame", "Crash Logger 프레임"),
        "crash_logger_object_ref" => T("CrashLogger object ref", "CrashLogger 오브젝트 참조"),
        "actionable_stack" => T("actionable stack", "스택 분석"),
        "hang_thread_group" => T("stable same-module thread group", "동일 모듈 정지 스레드 그룹"),
        "modal_dialog_owner" => T("modal dialog owner", "modal 대화상자 호출 모듈"),
        "hook_stub_owner" => T("hook stub owner", "후킹 점프 코드 주인"),
        "freed_hook_owner" => T("freed hook owner", "해제된 후킹 코드 주인"),
        "resource_provider" => T("near resource provider", "근처 리소스 제공 모드"),
        "history_repeat" => T("history repeat", "반복 이력"),
        "first_chance_context" => T("repeated first-chance context", "반복 선행 예외(first-chance)"),
        _ => familyId,
    };

    public string BuildEspRefReason(CrashLoggerRefItem espRef)
    {
        var parts = new List<string>();
        if (!string.IsNullOrWhiteSpace(espRef.ObjectType))
            parts.Add(espRef.ObjectType);
        if (!string.IsNullOrWhiteSpace(espRef.FormId))
            parts.Add($"[{espRef.FormId}]");
        if (!string.IsNullOrWhiteSpace(espRef.ObjectName))
            parts.Add($"\"{espRef.ObjectName}\"");
        if (!string.IsNullOrWhiteSpace(espRef.Location))
            parts.Add(_isKorean ? $"{espRef.Location}에서 발견" : $"found in {espRef.Location}");
        if (espRef.RefCount > 1)
            parts.Add(_isKorean ? $"참조 {espRef.RefCount}건" : $"{espRef.RefCount} refs");
        return parts.Count == 0
            ? T("ESP/ESM object reference", "ESP/ESM 오브젝트 참조")
            : string.Join(" — ", parts);
    }

    public string MapRelevanceToConfidence(int score)
    {
        if (score >= 16) return T("ESP ref (high)", "ESP 참조 (높음)");
        if (score >= 10) return T("ESP ref", "ESP 참조");
        return T("ESP ref (low)", "ESP 참조 (낮음)");
    }

    private static bool HasFamily(ActionableCandidateItem candidate, string familyId)
    {
        return candidate.SupportingFamilies.Contains(familyId, StringComparer.Ordinal);
    }

    private bool HasCrashLoggerFrameSignal(AnalysisSummary summary)
    {
        if (summary.ActionableCandidates.Any(candidate => HasFamily(candidate, "crash_logger_frame")))
        {
            return true;
        }

        if (summary.HasCrashLoggerFrameEligibilityMetadata)
        {
            return summary.CrashLoggerDirectFaultEligible ||
                   summary.CrashLoggerFirstActionableProbableEligible ||
                   summary.CrashLoggerProbableStreakEligible;
        }

        // A legacy aggregate strength cannot identify which raw frame was
        // actionable. Require candidate-level frame evidence instead.
        return false;
    }

    private static bool IsCrashLoggerDirectFaultActionable(AnalysisSummary summary)
    {
        return summary.HasCrashLoggerFrameEligibilityMetadata
            ? summary.CrashLoggerDirectFaultEligible
            : LegacyCrashLoggerFrameCandidateMatches(summary, summary.CrashLoggerDirectFaultModule);
    }

    private static bool IsCrashLoggerFirstActionableProbableActionable(AnalysisSummary summary)
    {
        return summary.HasCrashLoggerFrameEligibilityMetadata
            ? summary.CrashLoggerFirstActionableProbableEligible
            : LegacyCrashLoggerFrameCandidateMatches(summary, summary.CrashLoggerFirstActionableProbableModule);
    }

    private static bool IsCrashLoggerProbableStreakActionable(AnalysisSummary summary)
    {
        return summary.HasCrashLoggerFrameEligibilityMetadata
            ? summary.CrashLoggerProbableStreakEligible
            : LegacyCrashLoggerFrameCandidateMatches(summary, summary.CrashLoggerProbableStreakModule);
    }

    private static bool LegacyCrashLoggerFrameCandidateMatches(AnalysisSummary summary, string rawModule)
    {
        if (string.IsNullOrWhiteSpace(rawModule))
        {
            return false;
        }

        return summary.ActionableCandidates.Any(candidate =>
            HasFamily(candidate, "crash_logger_frame") &&
            string.Equals(candidate.ModuleFilename, rawModule, StringComparison.OrdinalIgnoreCase));
    }
}
