using System.Text.Json;
using static SkyrimDiagDumpToolWinUI.ViewerJson;

namespace SkyrimDiagDumpToolWinUI;

internal sealed partial class AnalysisSummary
{
    // A saved summary is shown again only when the analyzer that wrote it is
    // not older than this viewer (major.minor.patch). Older ones, and those
    // with no analyzer_version (v0.2.70-rc1 and earlier), lack fields added
    // since, such as the quick answer or how it crashed: analyze them again.
    // A newer summary (opened by an older viewer) is shown as it is. RCs of
    // one version share the number, so analyzer_build tells their summaries
    // apart: another build's, or one without it, is analyzed again. Without
    // a viewer version only the quick answer decides; without the build of
    // the viewer's own analyzer (empty) only the version does.
    public bool NeedsReanalysisFor(System.Version? viewerVersion, string analyzerBuild)
    {
        if (QuickAnswer is null)
        {
            return true;
        }
        if (viewerVersion is null)
        {
            return false;
        }
        if (!System.Version.TryParse(AnalyzerVersion, out var written))
        {
            return true;
        }
        static System.Version Release(System.Version v) =>
            new(v.Major, v.Minor, System.Math.Max(v.Build, 0));
        var order = Release(written).CompareTo(Release(viewerVersion));
        return order < 0 ||
            (order == 0 && analyzerBuild.Length != 0 &&
                !string.Equals(AnalyzerBuild, analyzerBuild, StringComparison.Ordinal));
    }

    public required string SummarySentence { get; init; }
    // The product version of the analyzer that wrote the summary ("0.2.70");
    // empty in summaries written by v0.2.70-rc1 and earlier.
    public string AnalyzerVersion { get; init; } = string.Empty;
    // Which build of that version wrote it; empty before v0.2.82-rc3.
    public string AnalyzerBuild { get; init; } = string.Empty;
    // ADR-0025: the save-load history the damaged-save judgement read
    // (SaveLoadHistoryFingerprint); empty when the dump was not loading a save
    // or the summary predates it.
    public string SaveLoadHistoryFingerprint { get; init; } = string.Empty;
    // The plain-language answer for players; null in summaries written before it.
    public QuickAnswerItem? QuickAnswer { get; init; }
    public required string CrashBucketKey { get; init; }
    public required string ModulePlusOffset { get; init; }
    public required string InferredModName { get; init; }
    public required bool IsCrashLike { get; init; }
    public required bool IsHangLike { get; init; }
    public required bool IsSnapshotLike { get; init; }
    public DumpIdentityContract DumpIdentity { get; init; } = DumpIdentityContract.Invalid;
    public required AnalysisFiles Files { get; init; }
    public required AnalysisInputs Inputs { get; init; }
    public bool PathRedactionApplied { get; init; }
    public bool IsFilteredCleanExit { get; init; }
    // ADR-0022: a crash right after the player asked the game to close: an
    // error during a forced close, not a CTD. The analysis is still shown.
    public bool IsForcedClose { get; init; }
    // ADR-0035: a freeze after the game's quit flag: its shutdown took long,
    // not a freeze in play. The analysis is still shown.
    public bool IsSlowShutdown { get; init; }
    public bool IsProcessExitCrash { get; init; }
    // ADR-0055: the game froze inside a handler of this crash's exception. The
    // quick answer's kind stays "crash"; the player saw a freeze.
    public bool IsFreezeInHandler { get; init; }
    public bool IsFreezeWithoutQuickAnswerSuspect =>
        QuickAnswer is { IsFreezeKind: true, Case: "none" } quickAnswer &&
        string.IsNullOrWhiteSpace(quickAnswer.SuspectMod) &&
        string.IsNullOrWhiteSpace(quickAnswer.SuspectFile);
    public bool IsFreezeWithNonModuleCause =>
        QuickAnswer is { IsFreezeKind: true, Case: not "none" } quickAnswer &&
        (string.IsNullOrWhiteSpace(quickAnswer.SuspectFile) || quickAnswer.Case == "gpu_driver");

    public required IReadOnlyList<string> Recommendations { get; init; }
    // The analyzer's group and tag id for each entry of Recommendations (same
    // order); empty in summaries written before recommendation_classes.
    public IReadOnlyList<RecommendationClassItem> RecommendationClasses { get; init; } =
        Array.Empty<RecommendationClassItem>();
    // Index of the report's NextAction in Recommendations (-1 = none).
    public int NextActionIndex { get; init; }
    // Older summaries have no next_action_index; the viewer then picks by tag.
    public bool HasNextActionIndex { get; init; }
    public required IReadOnlyList<string> CallstackFrames { get; init; }
    public required IReadOnlyList<EvidenceViewItem> EvidenceItems { get; init; }
    public required IReadOnlyList<ResourceViewItem> ResourceItems { get; init; }
    public required IReadOnlyList<ActionableCandidateItem> ActionableCandidates { get; init; }
    // The candidate to compare with the first one: the analyzer's choice, or
    // the next one in summaries without it. Null with fewer than two.
    public ActionableCandidateItem? ConflictPeer { get; init; }
    public required TriageReview Triage { get; set; }
    public int HistoryCorrelationCount { get; init; }
    public bool RepeatedWaitOnly { get; init; }
    internal string FreezeGroupKey { get; init; } = string.Empty;
    internal ulong FreezeCaptureUnix { get; init; }
    internal bool FreezeHistoryPending { get; init; }
    internal string FreezeHistoryFingerprint { get; init; } = string.Empty;
    public bool HasRecaptureEvaluation { get; init; }
    public bool RecaptureTriggered { get; init; }
    public string RecaptureStatus { get; init; } = string.Empty;
    public string RecaptureStatusReason { get; init; } = string.Empty;
    public bool RecaptureWritten { get; init; }
    public string RecaptureDump { get; init; } = string.Empty;
    public int RecaptureWriteError { get; init; }
    public string RecaptureKind { get; init; } = string.Empty;
    public string RecaptureTargetProfile { get; init; } = string.Empty;
    public int RecaptureEscalationLevel { get; init; }
    public IReadOnlyList<string> RecaptureReasons { get; init; } = Array.Empty<string>();
    public string TroubleshootingTitle { get; init; } = string.Empty;
    public IReadOnlyList<string> TroubleshootingSteps { get; init; } = Array.Empty<string>();
    public required IReadOnlyList<CrashLoggerRefItem> CrashLoggerRefs { get; init; }
    // The paired log may be another crash's (crash_logger.pairing.ambiguous): its
    // refs stay a low clue and name no culprit, as in the analyzer.
    public bool CrashLoggerPairingAmbiguous { get; init; }
    public bool CrashLoggerProcessMismatch { get; init; }
    public bool CrashLoggerEvidenceExcluded { get; init; }
    // The most relevant ref that can name a culprit plugin (not a cell or worldspace),
    // none from an ambiguous pairing (the analyzer's FirstCulpritObjectRef).
    public CrashLoggerRefItem? CulpritRef { get; init; }
    public string CrashLoggerLogPath { get; init; } = string.Empty;
    public string CrashLoggerLogSha256 { get; init; } = string.Empty;
    public string SecondFaultDumpFilename { get; init; } = string.Empty;
    public string CrashLoggerDirectFaultModule { get; init; } = string.Empty;
    public string CrashLoggerFirstActionableProbableModule { get; init; } = string.Empty;
    public string CrashLoggerProbableStreakModule { get; init; } = string.Empty;
    public int CrashLoggerProbableStreakLength { get; init; }
    public bool HasCrashLoggerFrameEligibilityMetadata { get; init; }
    public bool CrashLoggerDirectFaultEligible { get; init; }
    public bool CrashLoggerFirstActionableProbableEligible { get; init; }
    public bool CrashLoggerProbableStreakEligible { get; init; }
    public int CrashLoggerFrameSignalStrength { get; init; }
    public IReadOnlyList<string> Diagnostics { get; init; } = Array.Empty<string>();
    public bool ModalDialogWaitDetected { get; init; }
    public string ModalDialogTitle { get; init; } = string.Empty;

    public static AnalysisSummary LoadFromSummaryFile(string summaryPath)
    {
        using var stream = File.OpenRead(summaryPath);
        using var doc = JsonDocument.Parse(stream);
        var root = doc.RootElement;

        var exception = root.TryGetProperty("exception", out var exNode) ? exNode : default;
        var analysis = root.TryGetProperty("analysis", out var analysisNode) ? analysisNode : default;
        var cleanExitEvidence = root.TryGetProperty("clean_exit_evidence", out var cleanExitNode)
            ? cleanExitNode
            : default;
        var freezeAnalysis = root.TryGetProperty("freeze_analysis", out var freezeNode) &&
                             freezeNode.ValueKind == JsonValueKind.Object
            ? freezeNode
            : default;
        var modalDialogWait = freezeAnalysis.ValueKind == JsonValueKind.Object &&
                              freezeAnalysis.TryGetProperty("modal_dialog_wait", out var modalNode) &&
                              modalNode.ValueKind == JsonValueKind.Object
            ? modalNode
            : default;

        var rawSuspects = ParseSuspects(root);

        var crashLogger = root.TryGetProperty("crash_logger", out var clNode) ? clNode : default;
        var pairingNode = crashLogger.ValueKind == JsonValueKind.Object &&
                          crashLogger.TryGetProperty("pairing", out var pairing) ? pairing : default;
        // Older summaries can have both process IDs without the mismatch flag.
        // Retain the exclusion itself, but don't offer this log, its frames or
        // its references as part of the selected incident.
        var dumpPid = ReadUInt64(root, "pid");
        var logPid = ReadUInt64(crashLogger, "process_id");
        var crashLoggerProcessMismatch = ReadBool(pairingNode, "process_mismatch") ||
            (dumpPid != 0 && logPid != 0 && dumpPid != logPid);
        var crashLoggerEvidenceExcluded = crashLoggerProcessMismatch ||
            ReadBool(pairingNode, "conflicting_reports") || ReadBool(pairingNode, "evidence_excluded");
        var crashLoggerPairingAmbiguous = crashLoggerEvidenceExcluded || ReadBool(pairingNode, "ambiguous");
        var crashLoggerNode = crashLoggerEvidenceExcluded ? default : crashLogger;
        var hasCrashLoggerFrameEligibilityMetadata =
            crashLoggerNode.ValueKind == JsonValueKind.Object &&
            (crashLoggerNode.TryGetProperty("direct_fault_eligible", out _) ||
             crashLoggerNode.TryGetProperty("first_actionable_probable_eligible", out _) ||
             crashLoggerNode.TryGetProperty("probable_streak_eligible", out _));
        var rawRefs = ParseObjectArray(crashLoggerNode, "object_refs", item => new CrashLoggerRefItem(
            ReadString(item, "esp_name").Trim(),
            ReadString(item, "best_object_type"),
            ReadString(item, "best_location"),
            ReadString(item, "object_name"),
            ReadString(item, "form_id"),
            ReadInt32(item, "ref_count"),
            ReadInt32(item, "relevance_score")));

        var recommendations = ParseStringArray(root, "recommendations");
        var recommendationClasses = ParseRecommendationClasses(root);
        var callstackFrames = ParseStringArray(root, "callstack.frames");

        var evidenceItems = ParseObjectArray(root, "evidence", item => new EvidenceViewItem(
            ReadString(item, "confidence"),
            ReadString(item, "title"),
            ReadString(item, "details")));

        var rawCandidates = ParseActionableCandidates(root);

        var resourceItems = ParseResources(root);

        var tsElement = root.TryGetProperty("troubleshooting_steps", out var tsTemp)
            && tsTemp.ValueKind == JsonValueKind.Object ? tsTemp : default;
        var triageElement = root.TryGetProperty("triage", out var triageTemp)
            && triageTemp.ValueKind == JsonValueKind.Object ? triageTemp : default;
        var incidentElement = root.TryGetProperty("incident", out var incidentTemp)
            && incidentTemp.ValueKind == JsonValueKind.Object ? incidentTemp : default;
        var recaptureElement = incidentElement.ValueKind == JsonValueKind.Object
            && incidentElement.TryGetProperty("recapture_evaluation", out var recaptureTemp)
            && recaptureTemp.ValueKind == JsonValueKind.Object ? recaptureTemp : default;
        var secondFaultElement = incidentElement.ValueKind == JsonValueKind.Object
            && incidentElement.TryGetProperty("second_fault", out var secondFaultTemp)
            && secondFaultTemp.ValueKind == JsonValueKind.Object ? secondFaultTemp : default;

        var quickAnswer = ParseQuickAnswer(root);

        var isCrashLike = ReadBool(analysis, "is_crash_like");
        var isHangLike = ReadBool(analysis, "is_hang_like");
        var isSlowShutdown = ReadBool(analysis, "is_slow_shutdown");
        var hasFreezeQuickAnswer = quickAnswer?.IsFreezeKind == true;
        // New analyses count episodes at a specific wait site. Fall back to
        // the legacy bucket only for reports without the recurrence field.
        JsonElement recurrence = default;
        var correlationCount = hasFreezeQuickAnswer && freezeAnalysis.ValueKind == JsonValueKind.Object &&
                               freezeAnalysis.TryGetProperty("recurrence", out recurrence)
            ? ReadInt32(recurrence, "occurrences")
            : root.TryGetProperty("history_correlation", out var history) ? ReadInt32(history, "count") : 0;
        var cleanExit = ReadBool(analysis, "is_filtered_clean_exit") && ReadBool(cleanExitEvidence, "validated");
        var processExit = ReadBool(analysis, "is_process_exit_crash");
        var hasRows = root.TryGetProperty("candidate_rows", out var rows);
        var candidateRows = ParseCandidateRows(rows, rawCandidates, rawRefs, rawSuspects, quickAnswer, cleanExit || processExit);
        // The short answer and its guidance follow the first eligible row. A
        // later actionable group or ESP must not displace a selected module.
        var primary = candidateRows.FirstOrDefault(row => row.Kind != "stack_context" &&
            !(crashLoggerPairingAmbiguous && row.Kind == "object_ref"));
        var actionableCandidates = primary?.Actionable is null
            ? Array.Empty<ActionableCandidateItem>()
            : candidateRows.Select(row => row.Actionable).OfType<ActionableCandidateItem>().ToArray();
        var peerIndex = ReadInt32(root, "conflict_peer_index");
        var conflictPeer = peerIndex > 0 && peerIndex < rawCandidates.Count && rawCandidates[peerIndex].Label.Length > 0 &&
                           ReferenceEquals(actionableCandidates.FirstOrDefault(), rawCandidates[0])
            ? rawCandidates[peerIndex]
            : actionableCandidates.ElementAtOrDefault(1);
        var suspects = candidateRows.Where(row => row.Kind == "suspect").Select(row => row.Stack!).ToArray();
        // Older summaries also use references as supporting context alongside
        // actionable candidates. An explicit selection supersedes that fallback.
        var crashLoggerRefs = !hasRows && actionableCandidates.Length > 0
            ? rawRefs.Where(r => r.EspName.Length > 0).ToArray()
            : candidateRows.Select(row => CandidateReference(row, rawRefs)).OfType<CrashLoggerRefItem>().ToArray();
        var supportsAction = actionableCandidates.Any(c => c.SupportingFamilies.Contains("crash_logger_object_ref"));
        var culpritRef = crashLoggerPairingAmbiguous || primary?.Kind == "suspect" ||
            (hasRows && primary?.Actionable is not null && !supportsAction)
            ? null : crashLoggerRefs.FirstOrDefault(r => !r.IsLocation);
        var faultLocation = ReadString(exception, "module_plus_offset");
        var faultMod = ReadString(exception, "inferred_mod_name");
        if (hasRows && primary?.MatchesFault(faultMod, faultLocation) != true)
            faultMod = string.Empty;

        return new AnalysisSummary
        {
            SummarySentence = ReadString(root, "summary_sentence"),
            AnalyzerVersion = ReadString(root, "analyzer_version"),
            AnalyzerBuild = ReadString(root, "analyzer_build"),
            QuickAnswer = quickAnswer,
            CrashBucketKey = ReadString(root, "crash_bucket_key"),
            ModulePlusOffset = faultLocation,
            InferredModName = FirstNonEmpty(
                culpritRef?.EspName ?? string.Empty,
                faultMod,
                !hasFreezeQuickAnswer && primary?.Kind == "suspect" ? primary.Stack!.Module : string.Empty),
            IsCrashLike = isCrashLike,
            IsHangLike = isHangLike,
            IsSnapshotLike = ReadBool(analysis, "is_snapshot_like"),
            DumpIdentity = DumpIdentityContract.FromJson(root),
            Files = AnalysisFiles.Parse(root, summaryPath),
            Inputs = new AnalysisInputs(root),
            PathRedactionApplied = ParsePathRedactionApplied(root),
            SaveLoadHistoryFingerprint = root.TryGetProperty("save_load", out var saveLoadNode)
                ? ReadString(saveLoadNode, "history_fingerprint")
                : string.Empty,
            IsFilteredCleanExit = cleanExit,
            IsForcedClose = ReadBool(analysis, "is_forced_close"),
            IsProcessExitCrash = processExit,
            IsSlowShutdown = isSlowShutdown,
            IsFreezeInHandler = ReadBool(analysis, "is_freeze_in_handler"),
            HasExplicitCandidateRows = hasRows,
            CandidateRows = candidateRows,
            SelectedFreezeModule = primary?.Kind == "freeze_module" ? quickAnswer : null,
            RawActionableCandidates = rawCandidates,
            RawSuspects = rawSuspects,
            RawCrashLoggerRefs = rawRefs,
            Suspects = suspects,
            Recommendations = recommendations,
            RecommendationClasses = recommendationClasses.Count == recommendations.Count
                ? recommendationClasses
                : Array.Empty<RecommendationClassItem>(),
            NextActionIndex = ReadInt32(root, "next_action_index"),
            HasNextActionIndex = root.TryGetProperty("next_action_index", out var nextActionIndexElement) &&
                                 nextActionIndexElement.ValueKind == JsonValueKind.Number,
            CallstackFrames = callstackFrames,
            EvidenceItems = evidenceItems,
            ActionableCandidates = actionableCandidates,
            ConflictPeer = conflictPeer,
            CrashLoggerRefs = crashLoggerRefs,
            CulpritRef = culpritRef,
            CrashLoggerPairingAmbiguous = crashLoggerPairingAmbiguous,
            CrashLoggerProcessMismatch = crashLoggerProcessMismatch,
            CrashLoggerEvidenceExcluded = crashLoggerEvidenceExcluded,
            CrashLoggerLogPath = ReadString(crashLoggerNode, "log_path"),
            CrashLoggerLogSha256 = ReadString(crashLoggerNode, "log_sha256"),
            SecondFaultDumpFilename = ReadString(secondFaultElement, "dump_filename"),
            CrashLoggerDirectFaultModule = ReadString(crashLoggerNode, "direct_fault_module"),
            CrashLoggerFirstActionableProbableModule = ReadString(crashLoggerNode, "first_actionable_probable_module"),
            CrashLoggerProbableStreakModule = ReadString(crashLoggerNode, "probable_streak_module"),
            CrashLoggerProbableStreakLength = ReadInt32(crashLoggerNode, "probable_streak_length"),
            HasCrashLoggerFrameEligibilityMetadata = hasCrashLoggerFrameEligibilityMetadata,
            CrashLoggerDirectFaultEligible = ReadBool(crashLoggerNode, "direct_fault_eligible"),
            CrashLoggerFirstActionableProbableEligible = ReadBool(crashLoggerNode, "first_actionable_probable_eligible"),
            CrashLoggerProbableStreakEligible = ReadBool(crashLoggerNode, "probable_streak_eligible"),
            CrashLoggerFrameSignalStrength = ReadInt32(crashLoggerNode, "frame_signal_strength"),
            ResourceItems = resourceItems,
            Triage = ParseTriage(triageElement),
            HistoryCorrelationCount = correlationCount,
            RepeatedWaitOnly = ReadString(recurrence, "match") == "wait_site",
            FreezeHistoryPending = ReadBool(freezeAnalysis, "history_pending"),
            FreezeGroupKey = ReadString(recurrence, "key"),
            FreezeCaptureUnix = ReadUInt64(recurrence, "capture_unix"),
            FreezeHistoryFingerprint = ReadString(recurrence, "history_fingerprint"),
            TroubleshootingTitle = tsElement.ValueKind != JsonValueKind.Undefined
                ? ReadString(tsElement, "title") : string.Empty,
            TroubleshootingSteps = tsElement.ValueKind != JsonValueKind.Undefined
                ? ParseStringArray(tsElement, "steps")
                : new List<string>(),
            HasRecaptureEvaluation = recaptureElement.ValueKind != JsonValueKind.Undefined,
            RecaptureTriggered = ReadBool(recaptureElement, "triggered"),
            RecaptureStatus = ReadString(recaptureElement, "status"),
            RecaptureStatusReason = ReadString(recaptureElement, "status_reason"),
            RecaptureWritten = ReadBool(recaptureElement, "written"),
            RecaptureDump = ReadString(recaptureElement, "dump"),
            RecaptureWriteError = ReadInt32(recaptureElement, "win32_error"),
            RecaptureKind = ReadString(recaptureElement, "kind"),
            RecaptureTargetProfile = ReadString(recaptureElement, "target_profile"),
            RecaptureEscalationLevel = ReadInt32(recaptureElement, "escalation_level"),
            RecaptureReasons = ParseStringArray(root, "incident.recapture_evaluation.reasons"),
            Diagnostics = ParseStringArray(root, "diagnostics"),
            ModalDialogWaitDetected = ReadBool(modalDialogWait, "detected"),
            ModalDialogTitle = ReadString(modalDialogWait, "dialog_title"),
        };
    }

    private static TriageReview ParseTriage(JsonElement triage)
    {
        var parsed = new TriageReview
        {
            ReviewStatus = SummaryTriageStore.NormalizeReviewStatus(ReadString(triage, "review_status")),
            Reviewed = ReadBool(triage, "reviewed"),
            Verdict = ReadString(triage, "verdict"),
            ActualCause = ReadString(triage, "actual_cause"),
            GroundTruthCause = ReadString(triage, "ground_truth_cause"),
            GroundTruthMod = ReadString(triage, "ground_truth_mod"),
            Reviewer = ReadString(triage, "reviewer"),
            ReviewedAtUtc = ReadString(triage, "reviewed_at_utc"),
            Notes = ReadString(triage, "notes"),
            SignatureMatched = ReadBool(triage, "signature_matched"),
        };

        var reviewStatus = parsed.ReviewStatus;
        if (reviewStatus == TriageReview.UnreviewedStatus && SummaryTriageStore.IsReviewed(parsed))
        {
            reviewStatus = "reviewed";
        }

        return parsed with
        {
            ReviewStatus = reviewStatus,
            Reviewed = SummaryTriageStore.IsReviewed(parsed),
        };
    }

    private static List<string> ParseStringArray(JsonElement root, string propertyPath)
    {
        var result = new List<string>();
        var current = root;
        foreach (var segment in propertyPath.Split('.'))
        {
            if (current.ValueKind != JsonValueKind.Object)
                return result;
            if (!current.TryGetProperty(segment, out current))
                return result;
        }
        if (current.ValueKind != JsonValueKind.Array) return result;
        foreach (var item in current.EnumerateArray())
        {
            if (item.ValueKind == JsonValueKind.String)
            {
                var s = item.GetString();
                if (!string.IsNullOrWhiteSpace(s)) result.Add(s.Trim());
            }
        }
        return result;
    }

    // recommendation_classes[i] describes recommendations[i]; keep the classes
    // of the entries ParseStringArray keeps so both lists stay in step.
    private static List<RecommendationClassItem> ParseRecommendationClasses(JsonElement root)
    {
        var result = new List<RecommendationClassItem>();
        if (root.ValueKind != JsonValueKind.Object ||
            !root.TryGetProperty("recommendations", out var texts) ||
            texts.ValueKind != JsonValueKind.Array ||
            !root.TryGetProperty("recommendation_classes", out var classes) ||
            classes.ValueKind != JsonValueKind.Array ||
            classes.GetArrayLength() != texts.GetArrayLength())
            return result;
        var index = 0;
        foreach (var text in texts.EnumerateArray())
        {
            var item = classes[index++];
            if (text.ValueKind != JsonValueKind.String || string.IsNullOrWhiteSpace(text.GetString()))
                continue;
            // Anything but an object leaves the group empty: that line falls back to its text.
            result.Add(item.ValueKind == JsonValueKind.Object
                ? new RecommendationClassItem(ReadString(item, "group"), ReadString(item, "kind"))
                : new RecommendationClassItem(string.Empty, string.Empty));
        }
        return result;
    }

    private static List<T> ParseObjectArray<T>(JsonElement root, string propertyName,
        Func<JsonElement, T> mapper)
    {
        var result = new List<T>();
        if (root.ValueKind != JsonValueKind.Object ||
            !root.TryGetProperty(propertyName, out var node) ||
            node.ValueKind != JsonValueKind.Array)
            return result;
        // candidate_rows uses the original array positions. Even malformed
        // entries must keep a slot here. Their blank data is skipped later.
        foreach (var item in node.EnumerateArray())
            result.Add(mapper(item));
        return result;
    }

    private static bool ReadBool(JsonElement node, string name)
    {
        // TryGetProperty throws on anything but an object (an array entry that is
        // a string, a field copied from another version's sidecar).
        if (node.ValueKind != JsonValueKind.Object ||
            !node.TryGetProperty(name, out var child))
        {
            return false;
        }

        return child.ValueKind == JsonValueKind.True ||
               (child.ValueKind == JsonValueKind.Number && child.TryGetInt32(out var n) && n != 0);
    }

    private static ulong ReadUInt64(JsonElement node, string name) =>
        node.ValueKind == JsonValueKind.Object && node.TryGetProperty(name, out var child) &&
        child.ValueKind == JsonValueKind.Number && child.TryGetUInt64(out var id) ? id : 0;

    private static int ReadInt32(JsonElement node, string name)
    {
        // TryGetProperty throws on anything but an object (an array entry that is
        // a string, a field copied from another version's sidecar).
        if (node.ValueKind != JsonValueKind.Object ||
            !node.TryGetProperty(name, out var child))
            return 0;
        return child.ValueKind == JsonValueKind.Number && child.TryGetInt32(out var n) ? n : 0;
    }

    internal static string FirstNonEmpty(params string[] values)
    {
        foreach (var value in values)
        {
            if (!string.IsNullOrWhiteSpace(value))
            {
                return value.Trim();
            }
        }
        return string.Empty;
    }
}

public sealed record SuspectItem(string Confidence, string Module, string Reason)
{
    public string ModuleFilename { get; init; } = string.Empty;
}
public sealed record QuickAnswerItem(
    string Kind,
    string Case,
    string SuspectMod,
    string SuspectFile,
    string Likelihood,
    string LikelihoodText,
    string Headline,
    string Action,
    string WhyNotCertain,
    // What the faulting instruction did (ADR-0019); empty when not decoded.
    string HowItCrashed,
    string ContextNote = "")
{
    public bool IsFreezeKind => Kind is "freeze" or "loading";
    public bool HasInputOrigin => Kind == "crash" && Case is "event_caller" or "spell_source" or "casting_spell" or "effect_mesh" or "script_source" or "papyrus_call";
    public bool HasFreezeModuleCause =>
        IsFreezeKind && Case != "gpu_driver" && !string.IsNullOrWhiteSpace(SuspectFile);

    // "<headline> — <likelihood>", as the report's first line shows it.
    public string HeadlineLine => string.IsNullOrWhiteSpace(LikelihoodText)
        ? Headline
        : Headline + " — " + LikelihoodText;
}
public sealed record EvidenceViewItem(string Confidence, string Title, string Details);
public sealed record ResourceViewItem(string Kind, string Path, string Providers, string Conflict)
{
    public string Archives { get; init; } = "";

    public string ProviderText(bool korean)
    {
        if (Archives.Length == 0) return Providers;
        var prefix = Providers == "-" ? "" : Providers + " · ";
        return prefix + (korean ? "분석 시점의 BSA: " : "BSA at analysis time: ") + Archives;
    }
}
public sealed record RecommendationGroupItem(string Title, IReadOnlyList<string> Items);
// Group: "immediate", "verify" or "recapture"; Kind: the leading tag's id
// ("known_cause", "actionable_candidate", ...) or empty.
public sealed record RecommendationClassItem(string Group, string Kind);
public sealed record ConflictComparisonRow(string Candidate, string Signals, string Detail);
public sealed record ActionableCandidateItem(
    string StatusId,
    string Confidence,
    string DisplayName,
    string PrimaryIdentifier,
    string SecondaryLabel,
    string PluginName,
    string ModName,
    string ModuleFilename,
    string Explanation,
    int FamilyCount,
    bool CrossValidated,
    bool HasConflict,
    // The analyzer's CandidateHasStandaloneCallstackSupport; false in summaries
    // written before it (they are re-analyzed, NeedsReanalysisFor).
    bool StandaloneCallstack,
    IReadOnlyList<string> SupportingFamilies,
    IReadOnlyList<string> ConflictingFamilies)
{
    public string Label => AnalysisSummary.FirstNonEmpty(PrimaryIdentifier, DisplayName, PluginName, ModName, ModuleFilename);
}
public sealed record TriageReview
{
    public const string UnreviewedStatus = "unreviewed";

    public string ReviewStatus { get; init; } = UnreviewedStatus;
    public bool Reviewed { get; init; }
    public string Verdict { get; init; } = string.Empty;
    public string ActualCause { get; init; } = string.Empty;
    public string GroundTruthCause { get; init; } = string.Empty;
    public string GroundTruthMod { get; init; } = string.Empty;
    public bool SignatureMatched { get; init; }
    public string Reviewer { get; init; } = string.Empty;
    public string ReviewedAtUtc { get; init; } = string.Empty;
    public string Notes { get; init; } = string.Empty;
}
public sealed record CrashLoggerRefItem(
    string EspName, string ObjectType, string Location,
    string ObjectName, string FormId, int RefCount, int RelevanceScore)
{
    // Keep in step with CrashLoggerParseObjects::IsLocationObjectTypeAscii.
    public bool IsLocation
    {
        get
        {
            var type = ObjectType.Trim().TrimEnd('*', ' ');
            return type.Contains("TESObjectCELL", StringComparison.OrdinalIgnoreCase) ||
                   type.Contains("TESWorldSpace", StringComparison.OrdinalIgnoreCase) ||
                   type.Equals("BGSLocation", StringComparison.OrdinalIgnoreCase) ||
                   type.Equals("TESRegion", StringComparison.OrdinalIgnoreCase);
        }
    }
}
