using System.Security.Cryptography;
using System.Text.Json;
using System.Text.Json.Nodes;
using System.Globalization;

namespace SkyrimDiagDumpToolWinUI;

internal sealed record DumpIdentityContract(
    string Sha256,
    long SizeBytes,
    long LastWriteTimeUtc100ns)
{
    public static DumpIdentityContract Invalid { get; } = new(string.Empty, 0, 0);

    public bool IsValid =>
        Sha256.Length == 64 &&
        Sha256.All(static ch =>
            ch is >= '0' and <= '9' ||
            ch is >= 'a' and <= 'f') &&
        SizeBytes > 0 &&
        LastWriteTimeUtc100ns > 0;

    public static DumpIdentityContract FromJson(JsonElement root)
    {
        var node = root;
        if (root.ValueKind == JsonValueKind.Object &&
            root.TryGetProperty("dump_identity", out var nested))
        {
            node = nested;
        }
        // GetString and TryGetInt64 throw on a value of another kind.
        if (node.ValueKind != JsonValueKind.Object ||
            !node.TryGetProperty("schema", out var schema) ||
            schema.ValueKind != JsonValueKind.String ||
            schema.GetString() != "skydiag.dump_identity.v1" ||
            !node.TryGetProperty("sha256", out var sha) ||
            sha.ValueKind != JsonValueKind.String ||
            !node.TryGetProperty("size_bytes", out var size) ||
            !node.TryGetProperty("last_write_time_utc_100ns", out var modified) ||
            size.ValueKind != JsonValueKind.Number ||
            modified.ValueKind != JsonValueKind.Number ||
            !size.TryGetInt64(out var sizeValue) ||
            !modified.TryGetInt64(out var modifiedValue))
        {
            return Invalid;
        }

        var parsed = new DumpIdentityContract(
            (sha.GetString() ?? string.Empty).Trim().ToLowerInvariant(),
            sizeValue,
            modifiedValue);
        return parsed.IsValid ? parsed : Invalid;
    }

    public static DumpIdentityContract FromJson(JsonNode? root)
    {
        var node = root as JsonObject;
        if (node is not null && node.TryGetPropertyValue("dump_identity", out var nested))
        {
            node = nested as JsonObject;
        }
        if (node is null ||
            node["schema"] is not JsonValue schemaVal ||
            !schemaVal.TryGetValue<string>(out var schema) ||
            schema != "skydiag.dump_identity.v1" ||
            node["sha256"] is not JsonValue shaVal ||
            !shaVal.TryGetValue<string>(out var sha) ||
            node["size_bytes"] is not JsonValue sizeVal ||
            !TryReadInt64(sizeVal, out var sizeValue) ||
            node["last_write_time_utc_100ns"] is not JsonValue modifiedVal ||
            !TryReadInt64(modifiedVal, out var modifiedValue))
        {
            return Invalid;
        }

        var parsed = new DumpIdentityContract(
            sha.Trim().ToLowerInvariant(),
            sizeValue,
            modifiedValue);
        return parsed.IsValid ? parsed : Invalid;
    }

    private static bool TryReadInt64(JsonValue value, out long result)
    {
        if (value.TryGetValue<long>(out result))
        {
            return true;
        }
        if (value.TryGetValue<JsonElement>(out var element) &&
            element.ValueKind == JsonValueKind.Number &&
            element.TryGetInt64(out result))
        {
            return true;
        }
        result = 0;
        return false;
    }

    public async Task<bool> MatchesFileAsync(string dumpPath, CancellationToken cancellationToken)
    {
        if (!IsValid)
        {
            return false;
        }

        var fullPath = Path.GetFullPath(dumpPath);
        var before = ReadMetadata(fullPath);
        if (before.size != SizeBytes || before.modified != LastWriteTimeUtc100ns)
        {
            return false;
        }

        var computed = await ComputeAsync(fullPath, cancellationToken);
        return this == computed;
    }

    // Cheap re-check for an identity that was already hashed: the dump still
    // has the size and FILETIME that were verified.
    public bool MatchesFileMetadata(string dumpPath)
    {
        if (!IsValid)
        {
            return false;
        }

        var current = ReadMetadata(Path.GetFullPath(dumpPath));
        return current.size == SizeBytes && current.modified == LastWriteTimeUtc100ns;
    }

    // Reuses a previously computed identity while the dump's size and FILETIME
    // match, avoiding a second full-file SHA-256 pass when nothing changed.
    public static Task<DumpIdentityContract> ResolveOrComputeAsync(
        string dumpPath,
        DumpIdentityContract? precomputed,
        CancellationToken cancellationToken)
    {
        cancellationToken.ThrowIfCancellationRequested();
        if (precomputed is { IsValid: true } cached && cached.MatchesFileMetadata(dumpPath))
        {
            return Task.FromResult(cached);
        }

        return ComputeAsync(dumpPath, cancellationToken);
    }

    public static async Task<DumpIdentityContract> ComputeAsync(
        string dumpPath,
        CancellationToken cancellationToken)
    {
        var fullPath = Path.GetFullPath(dumpPath);
        var before = ReadMetadata(fullPath);
        await using var stream = new FileStream(
            fullPath,
            FileMode.Open,
            FileAccess.Read,
            FileShare.ReadWrite | FileShare.Delete,
            1024 * 1024,
            FileOptions.Asynchronous | FileOptions.SequentialScan);
        var digest = await SHA256.HashDataAsync(stream, cancellationToken);
        var after = ReadMetadata(fullPath);
        if (before != after)
        {
            throw new IOException("Dump changed while its identity was being verified.");
        }

        return new DumpIdentityContract(
            Convert.ToHexString(digest).ToLowerInvariant(),
            before.size,
            before.modified);
    }

    public JsonObject ToJsonObject() => new()
    {
        ["schema"] = "skydiag.dump_identity.v1",
        ["sha256"] = Sha256,
        ["size_bytes"] = SizeBytes,
        ["last_write_time_utc_100ns"] = LastWriteTimeUtc100ns,
    };

    public string StorageMetadataKey =>
        IsValid
            ? SizeBytes.ToString("x16", CultureInfo.InvariantCulture) + "." +
              LastWriteTimeUtc100ns.ToString("x16", CultureInfo.InvariantCulture)
            : string.Empty;

    public string ResolveArtifactDirectory(string outDir)
    {
        if (!IsValid)
        {
            throw new InvalidOperationException("A valid dump identity is required.");
        }
        return Path.Combine(
            Path.GetFullPath(outDir),
            ".skydiag-analysis",
            Sha256,
            StorageMetadataKey);
    }

    public string ResolveTriageStatePath(string outDir) =>
        Path.Combine(
            Path.GetFullPath(outDir),
            ".skydiag-triage",
            Sha256,
            StorageMetadataKey + ".json");

    private static (long size, long modified) ReadMetadata(string path)
    {
        var info = new FileInfo(path);
        info.Refresh();
        if (!info.Exists || info.Length <= 0)
        {
            throw new FileNotFoundException("Dump file is missing or empty.", path);
        }
        return (info.Length, info.LastWriteTimeUtc.ToFileTimeUtc());
    }
}
