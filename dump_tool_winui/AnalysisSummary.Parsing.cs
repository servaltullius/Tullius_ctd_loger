using System.Text.Json;
using static SkyrimDiagDumpToolWinUI.ViewerJson;

namespace SkyrimDiagDumpToolWinUI;

internal sealed partial class AnalysisSummary
{
    private static bool ParsePathRedactionApplied(JsonElement root) =>
        root.TryGetProperty("privacy", out var privacy) &&
        privacy.ValueKind == JsonValueKind.Object &&
        privacy.TryGetProperty("path_redaction_applied", out var applied) &&
        applied.ValueKind == JsonValueKind.True;

    private static List<SuspectItem> ParseSuspects(JsonElement root)
    {
        return ParseObjectArray(root, "suspects", item =>
        {
            var path = ReadString(item, "module_path").Trim();
            var filename = FirstNonEmpty(ReadString(item, "module_filename"), Path.GetFileName(path.Replace('\\', '/')));
            return new SuspectItem(
                ReadString(item, "confidence"),
                FirstNonEmpty(filename, ReadString(item, "inferred_mod_name")),
                ReadString(item, "reason"))
            {
                ModuleFilename = filename,
            };
        });
    }

    private static List<ActionableCandidateItem> ParseActionableCandidates(JsonElement root)
    {
        return ParseObjectArray(root, "actionable_candidates", item => new ActionableCandidateItem(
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
            ReadBool(item, "cross_validated"),
            ReadBool(item, "has_conflict"),
            ReadBool(item, "standalone_callstack"),
            ParseStringArray(item, "supporting_families"),
            ParseStringArray(item, "conflicting_families")));
    }

    private static List<ResourceViewItem> ParseResources(JsonElement root)
    {
        return ParseObjectArray(root, "resources", item =>
        {
            var providers = ParseStringArray(item, "providers");
            var archives = ParseObjectArray(item, "archive_providers", entry =>
            {
                var mod = ReadString(entry, "mod").Trim();
                var archive = ReadString(entry, "archive").Trim();
                return mod.Length > 0 && archive.Length > 0 ? $"{mod} ({archive})" : "";
            });
            var kind = ReadString(item, "kind");
            return new ResourceViewItem(
                string.IsNullOrWhiteSpace(kind) ? "resource" : kind,
                ReadString(item, "path"),
                providers.Count == 0 ? "-" : string.Join(", ", providers),
                ReadBool(item, "is_conflict") ? "conflict" : "")
            {
                Archives = string.Join(", ", archives.Where(a => a.Length != 0).Take(8)),
            };
        });
    }

    private static QuickAnswerItem? ParseQuickAnswer(JsonElement root)
    {
        var quickAnswerElement = root.TryGetProperty("quick_answer", out var quickAnswerTemp)
            && quickAnswerTemp.ValueKind == JsonValueKind.Object ? quickAnswerTemp : default;
        return quickAnswerElement.ValueKind == JsonValueKind.Object &&
               !string.IsNullOrWhiteSpace(ReadString(quickAnswerElement, "headline"))
            ? new QuickAnswerItem(
                ReadString(quickAnswerElement, "kind").Trim(),
                ReadString(quickAnswerElement, "case").Trim(),
                ReadString(quickAnswerElement, "suspect_mod").Trim(),
                ReadString(quickAnswerElement, "suspect_file").Trim(),
                ReadString(quickAnswerElement, "likelihood"),
                ReadString(quickAnswerElement, "likelihood_text"),
                ReadString(quickAnswerElement, "headline"),
                ReadString(quickAnswerElement, "action"),
                ReadString(quickAnswerElement, "why_not_certain"),
                ReadString(quickAnswerElement, "how_it_crashed"),
                ReadString(quickAnswerElement, "context_note"))
            : null;
    }
}
