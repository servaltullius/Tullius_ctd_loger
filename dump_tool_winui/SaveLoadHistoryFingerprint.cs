using System.Globalization;
using System.Linq;
using System.Text;
using System.Text.Json;
using static SkyrimDiagDumpToolWinUI.ViewerJson;

namespace SkyrimDiagDumpToolWinUI;

// Both history checks use the analyzer's order-independent sum of FNV-1a
// hashes. A missing history is empty, an unreadable one is unknown.
internal static class HistoryFingerprint
{
    private const ulong FnvOffset = 14695981039346656037ul;
    private const ulong FnvPrime = 1099511628211ul;

    internal static string? Read(string historyPath, Func<JsonElement, string?> compute)
    {
        if (!File.Exists(historyPath))
        {
            return Format(0);
        }

        try
        {
            using var stream = new FileStream(historyPath, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            using var document = JsonDocument.Parse(stream);
            return compute(document.RootElement);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or JsonException)
        {
            return null;
        }
    }

    // Probe an existing history without creating or truncating it. A locked
    // or read-only file must not cause another futile analysis on every open.
    internal static bool CanRetryFreeze(string path)
    {
        try
        {
            using var stream = new FileStream(path, FileMode.Open, FileAccess.ReadWrite,
                FileShare.ReadWrite | FileShare.Delete);
            return true;
        }
        catch (FileNotFoundException) { return true; }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException) { return false; }
    }

    internal static string? Freeze(string path, string group, ulong captureUnix, string excludeSha256)
        => Read(path, root =>
        {
            if (root.ValueKind != JsonValueKind.Object ||
                !root.TryGetProperty("entries", out var entries) || entries.ValueKind != JsonValueKind.Array)
                return null;

            ulong sum = 0;
            foreach (var entry in entries.EnumerateArray())
            {
                if (entry.ValueKind != JsonValueKind.Object || ReadString(entry, "freeze_group_key") != group ||
                    !entry.TryGetProperty("capture_unix", out var captured) || captured.ValueKind != JsonValueKind.Number ||
                    !captured.TryGetUInt64(out var time) || time == 0 || time >= captureUnix)
                    continue;
                var identity = ReadString(entry, "dump_identity_key");
                var incident = ReadString(entry, "root_incident_id");
                if (identity.Length == 0 || identity.StartsWith(excludeSha256 + ".", StringComparison.Ordinal) ||
                    (incident.Length != 0 && entry.TryGetProperty("is_recapture", out var recapture) &&
                     recapture.ValueKind == JsonValueKind.True))
                    continue;
                var row = string.Join('\u001f', identity, incident, ReadString(entry, "freeze_episode_key"),
                    time.ToString(CultureInfo.InvariantCulture));
                unchecked { sum += Fnv1a64(Encoding.UTF8.GetBytes(row)); }
            }
            return Format(sum);
        });

    internal static ulong Fnv1a64(byte[] bytes)
    {
        var hash = FnvOffset;
        foreach (var b in bytes)
        {
            unchecked { hash = (hash ^ b) * FnvPrime; }
        }
        return hash;
    }

    internal static string Format(ulong value) => value.ToString("x16", CultureInfo.InvariantCulture);
}

// ADR-0025: exclude the current dump when checking earlier failed loads.
internal static class SaveLoadHistoryFingerprint
{
    public static string? Compute(string historyPath, string excludeSha256) =>
        HistoryFingerprint.Read(historyPath, root => ComputeFrom(root, excludeSha256));

    public static string? ComputeFrom(JsonElement root, string excludeSha256)
    {
        if (root.ValueKind != JsonValueKind.Object ||
            !root.TryGetProperty("entries", out var entries) ||
            entries.ValueKind != JsonValueKind.Array)
        {
            return null;
        }

        ulong sum = 0;
        foreach (var entry in entries.EnumerateArray())
        {
            if (entry.ValueKind != JsonValueKind.Object)
            {
                continue;
            }
            var saveKey = ReadString(entry, "loading_save_key");
            if (saveKey.Length == 0)
            {
                continue;
            }
            var identity = ReadString(entry, "dump_identity_key");
            var dot = identity.IndexOf('.');
            var content = dot < 0 ? identity : identity[..dot];
            // A recapture represents the entire incident. The view of its
            // original must also exclude this row after the pair is merged.
            var related = entry.TryGetProperty("related_dump_keys", out var keys) &&
                          keys.ValueKind == JsonValueKind.Array &&
                          keys.EnumerateArray().Any(key => key.ValueKind == JsonValueKind.String &&
                              key.GetString()!.StartsWith(excludeSha256 + ".", StringComparison.Ordinal));
            if (excludeSha256.Length != 0 && (content == excludeSha256 || related))
            {
                continue;
            }
            // The analyzer drops placeholders older writers stored
            // (UpsertHistoryEntry).
            var place = ReadString(entry, "loading_fault_place");
            if (place.EndsWith("|||", StringComparison.Ordinal) || place == "freeze|")
            {
                place = string.Empty;
            }
            var captureUnix = entry.TryGetProperty("capture_unix", out var captured) &&
                              captured.ValueKind == JsonValueKind.Number &&
                              captured.TryGetUInt64(out var capturedValue)
                ? capturedValue
                : 0ul;
            var row = string.Join(
                '\u001f',
                identity,
                saveKey,
                place,
                ReadString(entry, "loading_attempt_key"),
                captureUnix.ToString(CultureInfo.InvariantCulture));
            unchecked
            {
                sum += HistoryFingerprint.Fnv1a64(Encoding.UTF8.GetBytes(row));
            }
        }
        return HistoryFingerprint.Format(sum);
    }
}
