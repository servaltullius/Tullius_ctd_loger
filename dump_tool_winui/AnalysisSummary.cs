using System.Linq;
using System.Text.Json;

namespace SkyrimDiagDumpToolWinUI;

internal sealed class AnalysisSummary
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
    public required bool IsManualCapture { get; init; }
    public DumpIdentityContract DumpIdentity { get; init; } = DumpIdentityContract.Invalid;
    public bool IsFilteredCleanExit { get; init; }
    public string CleanExitDumpState { get; init; } = string.Empty;
    public string CleanExitEvidenceFilename { get; init; } = string.Empty;
    // ADR-0022: a crash right after the player asked the game to close: an
    // error during a forced close, not a CTD. The analysis is still shown.
    public bool IsForcedClose { get; init; }
    public string ForcedCloseKind { get; init; } = string.Empty;
    // ADR-0035: a freeze after the game's quit flag: its shutdown took long,
    // not a freeze in play. The analysis is still shown.
    public bool IsSlowShutdown { get; init; }
    public bool IsProcessExitCrash { get; init; }
    public bool IsFreezeWithoutQuickAnswerSuspect =>
        QuickAnswer is { IsFreezeKind: true, Case: "none" } quickAnswer &&
        string.IsNullOrWhiteSpace(quickAnswer.SuspectMod) &&
        string.IsNullOrWhiteSpace(quickAnswer.SuspectFile);
    public bool IsFreezeWithNonModuleCause =>
        QuickAnswer is { IsFreezeKind: true, Case: not "none" } quickAnswer &&
        (string.IsNullOrWhiteSpace(quickAnswer.SuspectFile) || quickAnswer.Case == "gpu_driver");

    public required IReadOnlyList<SuspectItem> Suspects { get; init; }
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
    public required TriageReview Triage { get; set; }
    public int HistoryCorrelationCount { get; init; }
    public bool HasRecaptureEvaluation { get; init; }
    public bool RecaptureTriggered { get; init; }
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
    // The most relevant ref that can name a culprit plugin (not a cell or worldspace),
    // none from an ambiguous pairing (the analyzer's FirstCulpritObjectRef).
    public CrashLoggerRefItem? CulpritRef =>
        CrashLoggerPairingAmbiguous ? null : CrashLoggerRefs.FirstOrDefault(r => !r.IsLocation);
    public string CrashLoggerLogPath { get; init; } = string.Empty;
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
    public string FreezeStateId { get; init; } = string.Empty;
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

        var suspects = ParseObjectArray(root, "suspects", item =>
        {
            var filename = ReadString(item, "module_filename");
            var path = ReadString(item, "module_path");
            return new SuspectItem(
                ReadString(item, "confidence"),
                FirstNonEmpty(filename, path, ReadString(item, "inferred_mod_name")),
                ReadString(item, "reason"))
            {
                ModuleFilename = FirstNonEmpty(filename, Path.GetFileName(path.Replace('\\', '/'))),
            };
        });

        var crashLoggerNode = root.TryGetProperty("crash_logger", out var clNode) ? clNode : default;
        var hasCrashLoggerFrameEligibilityMetadata =
            crashLoggerNode.ValueKind == JsonValueKind.Object &&
            (crashLoggerNode.TryGetProperty("direct_fault_eligible", out _) ||
             crashLoggerNode.TryGetProperty("first_actionable_probable_eligible", out _) ||
             crashLoggerNode.TryGetProperty("probable_streak_eligible", out _));
        var crashLoggerRefs = ParseObjectArray(crashLoggerNode, "object_refs", item => new CrashLoggerRefItem(
            ReadString(item, "esp_name"),
            ReadString(item, "best_object_type"),
            ReadString(item, "best_location"),
            ReadString(item, "object_name"),
            ReadString(item, "form_id"),
            ReadInt32(item, "ref_count"),
            ReadInt32(item, "relevance_score")));
        var pairingNode = crashLoggerNode.ValueKind == JsonValueKind.Object &&
                          crashLoggerNode.TryGetProperty("pairing", out var pairing) &&
                          pairing.ValueKind == JsonValueKind.Object
            ? pairing
            : default;
        var crashLoggerPairingAmbiguous = ReadBool(pairingNode, "ambiguous");

        var recommendations = ParseStringArray(root, "recommendations");
        var recommendationClasses = ParseRecommendationClasses(root);
        var callstackFrames = ParseStringArray(root, "callstack.frames");

        var evidenceItems = ParseObjectArray(root, "evidence", item => new EvidenceViewItem(
            ReadString(item, "confidence"),
            ReadString(item, "title"),
            ReadString(item, "details")));

        var actionableCandidates = ParseObjectArray(root, "actionable_candidates", item => new ActionableCandidateItem(
            ReadString(item, "status_id"),
            ReadString(item, "confidence"),
            ReadString(item, "display_name"),
            ReadString(item, "primary_identifier"),
            ReadString(item, "secondary_label"),
            ReadString(item, "plugin_name"),
            ReadString(item, "mod_name"),
            ReadString(item, "module_filename"),
            ReadString(item, "explanation"),
            ReadInt32(item, "family_count"),
            ReadInt32(item, "score"),
            ReadBool(item, "cross_validated"),
            ReadBool(item, "has_conflict"),
            ReadBool(item, "standalone_callstack"),
            ParseStringArray(item, "supporting_families"),
            ParseStringArray(item, "conflicting_families")));

        var resourceItems = ParseObjectArray(root, "resources", item =>
        {
            var providers = ParseStringArray(item, "providers");
            var kind = ReadString(item, "kind");
            return new ResourceViewItem(
                string.IsNullOrWhiteSpace(kind) ? "resource" : kind,
                ReadString(item, "path"),
                providers.Count == 0 ? "-" : string.Join(", ", providers),
                ReadBool(item, "is_conflict") ? "conflict" : "");
        });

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

        var quickAnswerElement = root.TryGetProperty("quick_answer", out var quickAnswerTemp)
            && quickAnswerTemp.ValueKind == JsonValueKind.Object ? quickAnswerTemp : default;
        var quickAnswer = quickAnswerElement.ValueKind == JsonValueKind.Object &&
                          !string.IsNullOrWhiteSpace(ReadString(quickAnswerElement, "headline"))
            ? new QuickAnswerItem(
                ReadString(quickAnswerElement, "kind"),
                ReadString(quickAnswerElement, "case"),
                ReadString(quickAnswerElement, "suspect_mod"),
                ReadString(quickAnswerElement, "suspect_file"),
                ReadString(quickAnswerElement, "likelihood"),
                ReadString(quickAnswerElement, "likelihood_text"),
                ReadString(quickAnswerElement, "headline"),
                ReadString(quickAnswerElement, "action"),
                ReadString(quickAnswerElement, "why_not_certain"),
                ReadString(quickAnswerElement, "how_it_crashed"))
            : null;

        var isCrashLike = ReadBool(analysis, "is_crash_like");
        var isHangLike = ReadBool(analysis, "is_hang_like");
        var isSlowShutdown = ReadBool(analysis, "is_slow_shutdown");
        var hasFreezeQuickAnswer = quickAnswer?.IsFreezeKind == true;

        return new AnalysisSummary
        {
            SummarySentence = ReadString(root, "summary_sentence"),
            AnalyzerVersion = ReadString(root, "analyzer_version"),
            AnalyzerBuild = ReadString(root, "analyzer_build"),
            QuickAnswer = quickAnswer,
            CrashBucketKey = ReadString(root, "crash_bucket_key"),
            ModulePlusOffset = ReadString(exception, "module_plus_offset"),
            InferredModName = FirstNonEmpty(
                (crashLoggerPairingAmbiguous ? null : crashLoggerRefs.FirstOrDefault(r => !r.IsLocation)?.EspName) ?? string.Empty,
                ReadString(exception, "inferred_mod_name"),
                hasFreezeQuickAnswer ? string.Empty : suspects.FirstOrDefault()?.Module ?? string.Empty),
            IsCrashLike = isCrashLike,
            IsHangLike = isHangLike,
            IsSnapshotLike = ReadBool(analysis, "is_snapshot_like"),
            IsManualCapture = ReadBool(analysis, "is_manual_capture"),
            DumpIdentity = DumpIdentityContract.FromJson(root),
            SaveLoadHistoryFingerprint = root.TryGetProperty("save_load", out var saveLoadNode)
                ? ReadString(saveLoadNode, "history_fingerprint")
                : string.Empty,
            IsFilteredCleanExit = ReadBool(analysis, "is_filtered_clean_exit") &&
                                  ReadBool(cleanExitEvidence, "validated"),
            CleanExitDumpState = ReadString(cleanExitEvidence, "dump_state"),
            CleanExitEvidenceFilename = ReadString(cleanExitEvidence, "sidecar_filename"),
            IsForcedClose = ReadBool(analysis, "is_forced_close"),
            IsProcessExitCrash = ReadBool(analysis, "is_process_exit_crash"),
            ForcedCloseKind = root.TryGetProperty("forced_close", out var forcedCloseNode) &&
                              forcedCloseNode.ValueKind == JsonValueKind.Object
                ? ReadString(forcedCloseNode, "kind")
                : string.Empty,
            IsSlowShutdown = isSlowShutdown,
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
            CrashLoggerRefs = crashLoggerRefs,
            CrashLoggerPairingAmbiguous = crashLoggerPairingAmbiguous,
            CrashLoggerLogPath = ReadString(crashLoggerNode, "log_path"),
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
            HistoryCorrelationCount = root.TryGetProperty("history_correlation", out var histCorr)
                && histCorr.ValueKind == JsonValueKind.Object
                && histCorr.TryGetProperty("count", out var countNode)
                && countNode.TryGetInt32(out var hcCount) ? hcCount : 0,
            TroubleshootingTitle = tsElement.ValueKind != JsonValueKind.Undefined
                ? ReadString(tsElement, "title") : string.Empty,
            TroubleshootingSteps = tsElement.ValueKind != JsonValueKind.Undefined
                ? ParseStringArray(tsElement, "steps")
                : new List<string>(),
            HasRecaptureEvaluation = recaptureElement.ValueKind != JsonValueKind.Undefined,
            RecaptureTriggered = ReadBool(recaptureElement, "triggered"),
            RecaptureKind = ReadString(recaptureElement, "kind"),
            RecaptureTargetProfile = ReadString(recaptureElement, "target_profile"),
            RecaptureEscalationLevel = ReadInt32(recaptureElement, "escalation_level"),
            RecaptureReasons = ParseStringArray(root, "incident.recapture_evaluation.reasons"),
            Diagnostics = ParseStringArray(root, "diagnostics"),
            FreezeStateId = ReadString(freezeAnalysis, "state_id"),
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
        foreach (var item in node.EnumerateArray())
            result.Add(mapper(item));
        return result;
    }

    private static string ReadString(JsonElement node, string name)
    {
        // TryGetProperty throws on anything but an object (an array entry that is
        // a string, a field copied from another version's sidecar).
        if (node.ValueKind != JsonValueKind.Object ||
            !node.TryGetProperty(name, out var child))
        {
            return string.Empty;
        }

        return child.ValueKind == JsonValueKind.String ? child.GetString() ?? string.Empty : string.Empty;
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

    private static int ReadInt32(JsonElement node, string name)
    {
        // TryGetProperty throws on anything but an object (an array entry that is
        // a string, a field copied from another version's sidecar).
        if (node.ValueKind != JsonValueKind.Object ||
            !node.TryGetProperty(name, out var child))
            return 0;
        return child.ValueKind == JsonValueKind.Number && child.TryGetInt32(out var n) ? n : 0;
    }

    private static string FirstNonEmpty(params string[] values)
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
    string HowItCrashed)
{
    public bool IsFreezeKind => Kind is "freeze" or "loading";
    public bool HasFreezeModuleCause =>
        IsFreezeKind && Case != "gpu_driver" && !string.IsNullOrWhiteSpace(SuspectFile);

    // "<headline> — <likelihood>", as the report's first line shows it.
    public string HeadlineLine => string.IsNullOrWhiteSpace(LikelihoodText)
        ? Headline
        : Headline + " — " + LikelihoodText;
}
public sealed record EvidenceViewItem(string Confidence, string Title, string Details);
public sealed record ResourceViewItem(string Kind, string Path, string Providers, string Conflict);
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
    int Score,
    bool CrossValidated,
    bool HasConflict,
    // The analyzer's CandidateHasStandaloneCallstackSupport; false in summaries
    // written before it (they are re-analyzed, NeedsReanalysisFor).
    bool StandaloneCallstack,
    IReadOnlyList<string> SupportingFamilies,
    IReadOnlyList<string> ConflictingFamilies);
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
    // A cell or worldspace only says where the player was; like the native
    // analyzer, never present the plugin defining it as the culprit.
    public bool IsLocation =>
        ObjectType.Contains("TESObjectCELL", StringComparison.OrdinalIgnoreCase) ||
        ObjectType.Contains("TESWorldSpace", StringComparison.OrdinalIgnoreCase);
}
