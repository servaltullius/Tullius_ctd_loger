using System.Text.Json;
using static SkyrimDiagDumpToolWinUI.ViewerJson;

namespace SkyrimDiagDumpToolWinUI;

// The analyzer supplies indices into the unfiltered source arrays. Keep the
// resolved item alongside its original index so filtering never renumbers it.
internal sealed record CandidateRow(
    string Kind, int Index,
    ActionableCandidateItem? Actionable = null,
    CrashLoggerRefItem? ObjectRef = null,
    SuspectItem? Stack = null)
{
    public bool MatchesFault(string modName, string location)
    {
        if (Kind == "stack_context")
            return false;
        if (string.Equals(Actionable?.ModName, modName, StringComparison.OrdinalIgnoreCase))
            return true;
        var file = Actionable?.ModuleFilename ?? Stack?.ModuleFilename;
        return !string.IsNullOrWhiteSpace(file) && location.StartsWith(file + "+", StringComparison.OrdinalIgnoreCase);
    }
}

internal sealed partial class AnalysisSummary
{
    public required bool HasExplicitCandidateRows { get; init; }
    public required IReadOnlyList<CandidateRow> CandidateRows { get; init; }
    public QuickAnswerItem? SelectedFreezeModule { get; init; }
    // Full lists are for the raw diagnostics fallback only. Other surfaces
    // use the analyzer's selection, including its order and explicit omissions.
    public required IReadOnlyList<ActionableCandidateItem> RawActionableCandidates { get; init; }
    public required IReadOnlyList<SuspectItem> RawSuspects { get; init; }
    public required IReadOnlyList<CrashLoggerRefItem> RawCrashLoggerRefs { get; init; }
    public required IReadOnlyList<SuspectItem> Suspects { get; init; }

    private static List<CandidateRow> ParseCandidateRows(
        JsonElement rows, List<ActionableCandidateItem> candidates, List<CrashLoggerRefItem> refs,
        List<SuspectItem> suspects, QuickAnswerItem? answer, bool exit)
    {
        var result = new List<CandidateRow>();
        if (exit)
            return result;

        bool MatchesFreezeModule(SuspectItem s) => answer is { HasFreezeModuleCause: true } &&
            string.Equals(s.ModuleFilename, answer.SuspectFile, StringComparison.OrdinalIgnoreCase);

        void Add(string kind, int index)
        {
            switch (kind)
            {
                case "actionable" when index >= 0 && index < candidates.Count:
                    var candidate = candidates[index];
                    if (candidate.Label.Length > 0)
                        result.Add(new(kind, index, Actionable: candidate));
                    break;
                case "object_ref" when index >= 0 && index < refs.Count:
                    var reference = refs[index];
                    if (!reference.IsLocation && !string.IsNullOrWhiteSpace(reference.EspName))
                        result.Add(new(kind, index, ObjectRef: reference));
                    break;
                case "suspect" or "stack_context" when index >= 0 && index < suspects.Count:
                    if (suspects[index].Module.Length > 0)
                        result.Add(new(kind, index, Stack: suspects[index]));
                    break;
                case "freeze_module" when answer is { HasFreezeModuleCause: true }:
                    if (index == -1)
                        result.Add(new(kind, index));
                    else if (index >= 0 && index < suspects.Count && MatchesFreezeModule(suspects[index]))
                        result.Add(new(kind, index, Stack: suspects[index]));
                    break;
            }
        }

        // An empty or unreadable selection must never restore a raw suspect.
        if (rows.ValueKind != JsonValueKind.Undefined)
        {
            if (rows.ValueKind == JsonValueKind.Array)
            {
                foreach (var row in rows.EnumerateArray())
                {
                    if (result.Count >= 7)
                        break;
                    if (row.ValueKind == JsonValueKind.Object && row.TryGetProperty("index", out var index) &&
                        index.ValueKind == JsonValueKind.Number && index.TryGetInt32(out var i))
                        Add(ReadString(row, "kind"), i);
                }
            }
            return result;
        }

        // Older analyzers did not publish candidate_rows. Mirror CandidateRows.cpp
        // only for these summaries, keeping the ordering and caps in one place.
        for (var i = 0; i < candidates.Count && result.Count < 5; ++i)
            Add("actionable", i);
        if (result.Count > 0)
            return result;

        var freezeModule = answer is { HasFreezeModuleCause: true };
        var match = freezeModule ? suspects.FindIndex(MatchesFreezeModule) : -1;
        if (freezeModule)
            Add("freeze_module", match);
        var referenceLimit = result.Count + 3;
        for (var i = 0; i < refs.Count && result.Count < referenceLimit; ++i)
            Add("object_ref", i);
        if (answer is { IsFreezeKind: true, HasFreezeModuleCause: false } &&
            (answer.Case != "none" || answer.SuspectMod.Length == 0))
            return result;

        var stackKind = freezeModule && match == -1 ? "stack_context" : "suspect";
        for (var i = 0; i < suspects.Count && result.Count < 7; ++i)
        {
            if (!MatchesFreezeModule(suspects[i]))
                Add(stackKind, i);
        }
        return result;
    }

    private static CrashLoggerRefItem? CandidateReference(CandidateRow row, List<CrashLoggerRefItem> refs)
    {
        if (row.ObjectRef is { } reference)
            return reference;
        // An ESP already included in an actionable row can still carry its
        // name and FormID into the supporting context, without a second row.
        if (row.Actionable is not { } candidate ||
            !candidate.SupportingFamilies.Contains("crash_logger_object_ref"))
            return null;
        var plugin = FirstNonEmpty(candidate.PluginName, candidate.Label);
        return refs.FirstOrDefault(r => !r.IsLocation &&
            string.Equals(r.EspName, plugin, StringComparison.OrdinalIgnoreCase));
    }
}
