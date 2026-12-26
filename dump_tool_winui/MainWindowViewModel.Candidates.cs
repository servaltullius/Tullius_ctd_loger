using System.Text.RegularExpressions;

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

        foreach (var candidate in new[] { summary.ActionableCandidates[0], summary.ConflictPeer! })
        {
            rows.Add(new ConflictComparisonRow(
                candidate.Label,
                BuildFamilySummary(candidate),
                BuildConflictComparisonDetail(candidate)));
        }
        return rows;
    }

    private void PopulatePlainCluesAndLeads(AnalysisSummary summary)
    {
        PlainClueItems.Clear();
        PlainLeadItems.Clear();

        var incidentClue = BuildPlainIncidentClue(summary);
        if (incidentClue.Length > 0)
        {
            PlainClueItems.Add(incidentClue);
            return;
        }

        var candidates = summary.ActionableCandidates;
        var primaryFile = QuickAnswerModFile;
        var primaryName = summary.QuickAnswer?.SuspectMod;
        var primary = primaryFile.Length > 0
            ? candidates.FirstOrDefault(c => CandidateMatchesPrimary(c, primaryFile, primaryName))
            : candidates.FirstOrDefault();
        string? mentionedOther = null;

        if (summary.ModalDialogWaitDetected || summary.QuickAnswer?.Case == "modal_dialog")
        {
            PlainClueItems.Add(PlainModalDialogClue);
        }
        else if (primary?.Label is { Length: > 0 } name)
        {
            var others = candidates.Where(c => !ReferenceEquals(c, primary));
            if (ShouldCompareCandidates(summary) && ReferenceEquals(primary, candidates[0]))
                others = others.Prepend(summary.ConflictPeer!);
            mentionedOther = others
                .Select(c => c.Label)
                .FirstOrDefault(n => n.Length > 0 && !string.Equals(n, name, StringComparison.OrdinalIgnoreCase));
            PlainClueItems.Add(BuildPlainCandidateClue(primary, name, mentionedOther, includeConflictSentence: true));
        }
        else if (primaryFile.Length > 0)
        {
            var leadLabel = AnalysisSummary.FirstNonEmpty(primaryName ?? string.Empty, primaryFile);
            PlainClueItems.Add(summary.QuickAnswer?.Case == "lock_owner"
                ? T($"Another game thread was waiting for a lock held by {leadLabel}.",
                    $"다른 게임 스레드가 기다리던 잠금을 {leadLabel}이(가) 쥐고 있었습니다.")
                : T($"The records point to {leadLabel} as the strongest lead around the time of the problem.",
                    $"문제가 생길 무렵 기록에서 {leadLabel}이(가) 가장 유력한 단서로 확인됐습니다."));
        }

        if ((IncidentHeading.Kind == "crash" || summary.IsFreezeInHandler) &&
            !summary.CrashLoggerPairingAmbiguous && summary.CulpritRef is { IsLocation: false } reference &&
            !string.IsNullOrWhiteSpace(reference.EspName) &&
            !string.Equals(reference.EspName, primaryFile, StringComparison.OrdinalIgnoreCase) &&
            !string.Equals(reference.EspName, mentionedOther, StringComparison.OrdinalIgnoreCase) &&
            (primary is null || !new[] { primary.PluginName, primary.ModuleFilename, primary.Label }
                .Contains(reference.EspName, StringComparer.OrdinalIgnoreCase)))
        {
            PlainClueItems.Add(T($"The crash log also mentions {reference.EspName} among nearby game data.",
                $"튕길 때 주변 게임 데이터에 {reference.EspName}도 함께 보였습니다."));
        }
        if (summary.HistoryCorrelationCount > 1)
        {
            PlainClueItems.Add(summary.RepeatedWaitOnly
                ? T($"The same wait pattern appeared {summary.HistoryCorrelationCount} times. The causes may differ.",
                    $"같은 대기 양상이 {summary.HistoryCorrelationCount}회 보였습니다. 원인은 서로 다를 수 있습니다.")
                : IncidentHeading.Kind == "freeze" && !summary.IsFreezeInHandler
                ? T($"The same freeze pattern showed up {summary.HistoryCorrelationCount} times.",
                    $"이전에 기록된 프리징과 같은 형태가 총 {summary.HistoryCorrelationCount}번 반복 확인됐습니다.")
                : T($"The same crash pattern showed up {summary.HistoryCorrelationCount} times.",
                    $"이전에 기록된 크래시와 같은 형태가 총 {summary.HistoryCorrelationCount}번 반복 확인됐습니다."));
        }
        if (PlainClueItems.Count == 0)
        {
            var fallback = new[] { summary.QuickAnswer?.WhyNotCertain, summary.SummarySentence }
                .SelectMany(text => Regex.Split(text ?? string.Empty, @"(?<=[.!?])\s+|\r?\n"))
                .Select(text => text.Trim())
                .FirstOrDefault(text => text.Length is > 0 and <= 200 &&
                    !Regex.IsMatch(text, @"(?i)\b(?:0x[0-9a-f]+|\w+_\w+)\b|\[[^\]]+\]"));
            PlainClueItems.Add(fallback ?? T("The available clues are too limited to pinpoint a cause.",
                "남아 있는 단서만으로는 원인을 좁히기 어렵습니다."));
        }

        PopulatePlainLeads(summary);
    }

    private static bool CandidateMatchesPrimary(ActionableCandidateItem candidate, string primaryFile, string? primaryName)
    {
        var moduleFile = Path.GetFileName(candidate.ModuleFilename.Replace('\\', '/'));
        var pluginFile = Path.GetFileName(candidate.PluginName.Replace('\\', '/'));
        return string.Equals(moduleFile, primaryFile, StringComparison.OrdinalIgnoreCase) ||
               string.Equals(pluginFile, primaryFile, StringComparison.OrdinalIgnoreCase) ||
               string.Equals(candidate.PrimaryIdentifier, primaryFile, StringComparison.OrdinalIgnoreCase) ||
               (!string.IsNullOrWhiteSpace(primaryName) &&
                (string.Equals(candidate.ModName, primaryName, StringComparison.OrdinalIgnoreCase) ||
                 string.Equals(candidate.DisplayName, primaryName, StringComparison.OrdinalIgnoreCase)));
    }

    private string BuildPlainIncidentClue(AnalysisSummary summary) => IncidentHeading.Kind switch
    {
        "other_process" => T("The executable belongs to a different application.", "다른 프로그램의 실행 파일이 기록됐습니다."),
        "clean_exit" => T("The game finished closing normally.", "기록상 게임이 정상적으로 종료됐습니다."),
        "forced_close" => T("The game was closed by a force-quit request.", "게임이 강제 종료 요청으로 닫혔습니다."),
        "process_exit_crash" => T("An error occurred while the game was finishing up after quitting.", "게임을 끈 뒤 마무리 작업 중에 오류가 났습니다."),
        "slow_shutdown" => T("The game took longer than usual to finish closing.", "게임이 종료 작업을 마치는 데 평소보다 오래 걸렸습니다."),
        "snapshot" => T("This capture shows what the game was doing at the time it was taken.", "기록을 남긴 순간에 게임이 하던 작업이 담겨 있습니다."),
        _ => summary.QuickAnswer?.Case switch
        {
            "gpu_driver" => T("The records point to a problem while the graphics driver was working.", "그래픽 드라이버가 작업하던 중에 문제가 생긴 흔적이 있습니다."),
            "external_software" => T("The records point to a program running alongside the game.", "게임과 함께 실행 중이던 외부 프로그램을 가리키는 단서가 있습니다."),
            "crash_logger_thread_dump" => T("The game stopped responding while Crash Logger was collecting its records.", "Crash Logger가 기록을 모으는 동안 게임이 응답을 멈췄습니다."),
            "damaged_save" => T("The records suggest the saved game may be damaged.", "기록을 보면 저장 파일이 손상되었을 수 있습니다."),
            "deadlock" => T("Some of the game's tasks got stuck waiting for each other.", "게임의 작업 몇 개가 서로를 기다리다가 멈췄습니다."),
            "engine_lock_deadlock" => T("The game got stuck waiting for its own tasks to finish.", "게임 내부 작업들이 끝나기를 기다리다가 멈췄습니다."),
            "engine_spin_nan" => T("The game kept repeating a calculation and could not move on.", "게임이 같은 계산을 반복하며 다음 작업으로 넘어가지 못했습니다."),
            "second_fault_crash" => T("A separate capture recorded the later error that closed the game.", "게임을 종료시킨 뒤이은 오류는 별도 덤프에 기록됐습니다."),
            "crash_logger_later_crash" => T("Crash Logger recorded a later error. That log has clues about why the game closed.", "Crash Logger가 뒤이은 오류를 기록했습니다. 그 로그에 게임 종료 원인을 살펴볼 단서가 있습니다."),
            "known_issue" => T("This matches a known issue pattern with a recorded fix.", "해결 방법이 알려진 문제 유형과 일치하는 단서가 확인됐습니다."),
            "known_mechanism" => T("The records match a known crash pattern, but no single mod could be named.", "알려진 크래시 형태와 일치하지만 특정 모드 하나를 지목할 단서는 부족합니다."),
            _ => string.Empty,
        },
    };

    private string PlainModalDialogClue => T("The game got stuck waiting for an error window to close.",
        "게임이 띄운 오류 창이 닫히기를 기다리며 멈췄습니다.");

    private string BuildPlainCandidateClue(
        ActionableCandidateItem candidate,
        string name,
        string? other = null,
        bool includeConflictSentence = true)
    {
        if (includeConflictSentence && (candidate.StatusId == "conflicting" || candidate.HasConflict))
        {
            return other is null
                ? T($"Some clues point to {name}, while others point elsewhere.",
                    $"{name}을(를) 가리키는 단서와 다른 원인을 가리키는 단서가 함께 있습니다.")
                : T($"The clues are split between {name} and {other}.",
                    $"단서가 {name}와(과) {other}(으)로 갈려 한쪽을 단정하기 어렵습니다.");
        }
        if (candidate.StatusId == "main_thread_waiter" || HasFamily(candidate, "main_thread_waiter"))
            return T($"The game got stuck waiting for work started by {name} to finish.",
                $"게임이 {name}에서 시작된 작업이 끝나길 기다리며 멈췄습니다.");
        if (HasFamily(candidate, "modal_dialog_owner"))
            return PlainModalDialogClue;
        if (HasFamily(candidate, "hook_stub_owner") || HasFamily(candidate, "freed_hook_owner"))
            return T($"The crash occurred while the game was using code that {name} had redirected.",
                $"게임이 {name}에서 연결을 바꾼 코드를 실행하던 중에 튕겼습니다.");
        var hasCrashLog = HasFamily(candidate, "crash_logger_frame");
        var hasStack = candidate.StandaloneCallstack || HasFamily(candidate, "actionable_stack");
        if (hasCrashLog && hasStack)
            return T($"Both Crash Logger and the record of what the game was running point to {name}.",
                $"충돌 기록(Crash Logger)과 게임 실행 기록이 모두 {name}을(를) 가리킵니다.");
        if (candidate.CrossValidated || candidate.StatusId == "cross_validated")
            return T($"Separate clues in the records point to {name}.", $"기록에서 서로 다른 단서가 {name}을(를) 가리킵니다.");
        if ((candidate.StatusId == "reference_clue" || (!hasCrashLog && !hasStack)) &&
            HasFamily(candidate, "crash_logger_object_ref"))
            return T($"The log mentions game data from {name} around the crash. This is a clue to check.",
                $"게임이 튕길 무렵의 로그에 {name}의 데이터가 참고 단서로 남았습니다.");
        if (hasCrashLog)
            return T($"Crash Logger recorded {name} around the time of the crash.",
                $"Crash Logger에 게임이 튕길 무렵 {name}이(가) 기록됐습니다.");
        if (hasStack)
            return T($"The record of what the game was running includes {name}.",
                $"문제가 생길 무렵 게임 실행 기록에 {name}이(가) 보입니다.");
        return T($"The records mention {name} around the time of the problem.",
            $"문제가 생길 무렵의 기록에 {name}이(가) 보입니다.");
    }

    private void PopulatePlainLeads(AnalysisSummary summary)
    {
        if (summary.IsFreezeWithoutQuickAnswerSuspect || summary.IsFreezeWithNonModuleCause)
        {
            return;
        }

        var shownNames = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        var primaryName = summary.QuickAnswer?.SuspectMod;
        var primaryFile = QuickAnswerModFile;

        bool IsOtherLead(string name, string file)
        {
            return !string.IsNullOrWhiteSpace(name) &&
                   (primaryFile.Length == 0 ||
                    (!string.Equals(name, primaryName, StringComparison.OrdinalIgnoreCase) &&
                     !string.Equals(name, primaryFile, StringComparison.OrdinalIgnoreCase) &&
                     !name.EndsWith($" ({primaryFile})", StringComparison.OrdinalIgnoreCase) &&
                     !string.Equals(Path.GetFileName(file.Replace('\\', '/')), primaryFile, StringComparison.OrdinalIgnoreCase))) &&
                   shownNames.Add(name);
        }

        foreach (var row in summary.CandidateRows)
        {
            if (row.Actionable is { } candidate)
            {
                var file = AnalysisSummary.FirstNonEmpty(candidate.ModuleFilename, candidate.PluginName);
                if (!IsOtherLead(candidate.Label, file))
                    continue;
                PlainLeadItems.Add(new PlainLeadItem(candidate.Label,
                    PlainConfidenceLabel(candidate.Confidence, candidate.StatusId == "reference_clue"),
                    BuildPlainCandidateClue(candidate, candidate.Label, includeConflictSentence: false)));
            }
            else if (row.ObjectRef is { } reference && IsOtherLead(reference.EspName, reference.EspName))
            {
                // The badge is a single line. Keep the warning in the wrapping text.
                var detail = summary.CrashLoggerPairingAmbiguous
                    ? T("This log may be another crash's. Its link to this plugin is uncertain.",
                        "다른 크래시의 로그일 수 있어 이 플러그인과의 관련성은 불분명합니다.")
                    : T("The log mentions game data from this plugin.", "로그에서 이 플러그인의 게임 데이터가 보입니다.");
                PlainLeadItems.Add(new PlainLeadItem(reference.EspName, T("Reference clue", "참고 단서"), detail));
            }
            else if (row.Kind == "suspect" && row.Stack is { } suspect)
            {
                var name = AnalysisSummary.FirstNonEmpty(suspect.ModuleFilename, suspect.Module);
                if (!IsOtherLead(name, suspect.ModuleFilename))
                    continue;
                PlainLeadItems.Add(new PlainLeadItem(name, PlainConfidenceLabel(suspect.Confidence, false),
                    T("This mod appears in the game's activity around the problem.", "문제가 생길 무렵 게임 실행 기록에 이 모드가 보입니다.")));
            }
            // The freeze module is already the headline. Its stack_context rows
            // describe where a thread was waiting, never another cause.
            if (PlainLeadItems.Count == 3)
                break;
        }
    }

    private string PlainConfidenceLabel(string confidence, bool isReference) => (isReference, confidence.ToLowerInvariant()) switch
    {
        (false, "high" or "높음") => T("High", "가능성 높음"),
        (false, "medium" or "중간") => T("Medium", "가능성 중간"),
        (false, "low" or "낮음") => T("Low", "가능성 낮음"),
        _ => T("Reference clue", "참고 단서"),
    };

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

        if (candidate.StandaloneCallstack)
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

        if (HasFamily(candidate, "script_string_table"))
        {
            return DescribeFamily("script_string_table");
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
            return BuildConflictAgreementSummary(primaryCandidate, summary.ConflictPeer!);
        }

        return DescribeEvidenceAgreement(primaryCandidate);
    }

    private static bool ShouldCompareCandidates(AnalysisSummary summary)
    {
        if (summary.ConflictPeer is null)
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
        return $"{candidate.Label} <- {BuildFamilySummary(candidate)}";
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
            summary.ActionableCandidates[0].StandaloneCallstack)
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
            return summary.ActionableCandidates[0].Label;
        }
        var dllGuidance = T("DLL guidance", "DLL 점검 안내");

        if (summary.ActionableCandidates.Count > 0 &&
            summary.ActionableCandidates[0].StandaloneCallstack)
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
            var espName = AnalysisSummary.FirstNonEmpty(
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

        if (!summary.HasExplicitCandidateRows && !summary.CrashLoggerPairingAmbiguous &&
            BuildObservedCrashLoggerFrameSummary(summary) is { } observation)
        {
            return observation;
        }

        if (!string.IsNullOrWhiteSpace(summary.InferredModName))
        {
            return summary.InferredModName;
        }

        return summary.CrashLoggerPairingAmbiguous
            ? "-"
            : T("No CrashLogger object ref was extracted.", "CrashLogger 오브젝트 참조를 추출하지 못했습니다.");
    }

    private string? BuildObservedCrashLoggerFrameSummary(AnalysisSummary summary)
    {
        var observedFrame = AnalysisSummary.FirstNonEmpty(
            summary.CrashLoggerDirectFaultModule,
            summary.CrashLoggerFirstActionableProbableModule,
            summary.CrashLoggerProbableStreakModule);
        return string.IsNullOrWhiteSpace(observedFrame) ? null : T(
            $"{observedFrame} — observed Crash Logger frame (not promoted as a causal candidate)",
            $"{observedFrame} — Crash Logger 관측 프레임 (원인 후보로 승격하지 않음)");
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
            return $"{primaryCandidate.Label} / {summary.ConflictPeer!.Label}";
        }

        return primaryCandidate.Label;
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
        "script_string_table" => T("Script string table match", "스크립트 문자열 테이블 일치"),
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

    private string BuildEspRefReason(CrashLoggerRefItem espRef)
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

    private string MapRelevanceToConfidence(int score)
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
        if (summary.CrashLoggerPairingAmbiguous)
            return false;
        if (summary.ActionableCandidates.Any(candidate => HasFamily(candidate, "crash_logger_frame")))
        {
            return true;
        }

        if (!summary.HasExplicitCandidateRows && summary.HasCrashLoggerFrameEligibilityMetadata)
        {
            return summary.CrashLoggerDirectFaultEligible ||
                   summary.CrashLoggerFirstActionableProbableEligible ||
                   summary.CrashLoggerProbableStreakEligible;
        }

        // A legacy aggregate strength cannot identify which raw frame was
        // actionable. Require candidate-level frame evidence instead.
        return false;
    }

    private static bool IsCrashLoggerDirectFaultActionable(AnalysisSummary summary) =>
        IsUsableFrame(summary, summary.CrashLoggerDirectFaultEligible, summary.CrashLoggerDirectFaultModule);

    private static bool IsCrashLoggerFirstActionableProbableActionable(AnalysisSummary summary) =>
        IsUsableFrame(summary, summary.CrashLoggerFirstActionableProbableEligible, summary.CrashLoggerFirstActionableProbableModule);

    private static bool IsCrashLoggerProbableStreakActionable(AnalysisSummary summary) =>
        IsUsableFrame(summary, summary.CrashLoggerProbableStreakEligible, summary.CrashLoggerProbableStreakModule);

    private static bool IsUsableFrame(AnalysisSummary summary, bool eligible, string module)
    {
        if (summary.CrashLoggerPairingAmbiguous || (summary.HasCrashLoggerFrameEligibilityMetadata && !eligible))
            return false;
        // A raw frame can be eligible but absent from the final selection.
        return (!summary.HasExplicitCandidateRows && summary.HasCrashLoggerFrameEligibilityMetadata) ||
               LegacyCrashLoggerFrameCandidateMatches(summary, module);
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
