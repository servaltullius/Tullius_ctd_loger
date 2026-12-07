using System.Text.Encodings.Web;
using System.Text.Json;

namespace SkyrimDiagDumpToolWinUI;

internal static class ViewerJson
{
    // Preserve readable Korean text in WCT and saved summaries.
    // These outputs are shown as text or read as JSON.
    internal static JsonSerializerOptions Indented { get; } = new()
    {
        WriteIndented = true,
        Encoder = JavaScriptEncoder.UnsafeRelaxedJsonEscaping,
    };

    internal static string ReadString(JsonElement node, string name)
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
}
