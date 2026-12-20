using System.Security.Cryptography;
using System.Text.Json;
using static SkyrimDiagDumpToolWinUI.ViewerJson;

namespace SkyrimDiagDumpToolWinUI;

internal enum AnalysisArtifact { Report, Wct, Blackbox }

// Retain the hashes from the summary shown on screen. A later analysis may
// replace the on-disk summary and its same-stem copies before Raw Data opens.
internal sealed record AnalysisFiles(
    string SummaryPath, bool HasArtifactHashes, string ReportSha256, string WctSha256, string BlackboxSha256)
{
    public static AnalysisFiles Parse(JsonElement root, string path)
    {
        var hasHashes = root.TryGetProperty("artifact_hashes", out var hashes);
        return new(Path.GetFullPath(path), hasHashes, ReadString(hashes, "report_sha256"),
            ReadString(hashes, "wct_sha256"), ReadString(hashes, "blackbox_sha256"));
    }

    public static bool IsDigest(string? value) => value is { Length: 64 } && value.All(char.IsAsciiHexDigit);

    public static FileStream? OpenArtifact(
        string dumpPath, string outDir, DumpIdentityContract identity,
        AnalysisSummary? summary, AnalysisArtifact kind, CancellationToken token)
    {
        token.ThrowIfCancellationRequested();
        if (summary is not null && (!identity.IsValid || summary.DumpIdentity != identity))
            return null;
        var copyPath = kind switch
        {
            AnalysisArtifact.Report => NativeAnalyzerBridge.ResolveReportPath(dumpPath, outDir),
            AnalysisArtifact.Wct => NativeAnalyzerBridge.ResolveWctPath(dumpPath, outDir),
            _ => NativeAnalyzerBridge.ResolveBlackboxPath(dumpPath, outDir),
        };
        if (!identity.IsValid)
            return File.Exists(copyPath) ? File.OpenRead(copyPath) : null;
        var familyPath = kind switch
        {
            AnalysisArtifact.Report => NativeAnalyzerBridge.ResolveReportPath(outDir, identity),
            AnalysisArtifact.Wct => NativeAnalyzerBridge.ResolveWctPath(outDir, identity),
            _ => NativeAnalyzerBridge.ResolveBlackboxPath(outDir, identity),
        };
        var files = summary?.Files;
        var fromCopy = string.Equals(files?.SummaryPath,
            Path.GetFullPath(NativeAnalyzerBridge.ResolveSummaryPath(dumpPath, outDir)), StringComparison.OrdinalIgnoreCase);
        if (files is not null && !fromCopy && !string.Equals(files.SummaryPath,
            NativeAnalyzerBridge.ResolveSummaryPath(outDir, identity), StringComparison.OrdinalIgnoreCase))
            return null;

        // Older identity-bound reports can still be read in their own
        // folder. A same-stem copy must never be trusted on name alone.
        if (files?.HasArtifactHashes != true)
            return !fromCopy && File.Exists(familyPath) ? File.OpenRead(familyPath) : null;

        var hash = kind switch
        {
            AnalysisArtifact.Report => files.ReportSha256,
            AnalysisArtifact.Wct => files.WctSha256,
            _ => files.BlackboxSha256,
        };
        return OpenVerified(fromCopy ? copyPath : familyPath, hash, token) ??
               OpenVerified(fromCopy ? familyPath : copyPath, hash, token);
    }

    // Hash the original bytes before BOM removal or JSON reformatting. The
    // caller reads the same open handle so a replacement cannot slip in.
    public static FileStream? OpenVerified(string path, string? expected, CancellationToken cancellationToken)
    {
        cancellationToken.ThrowIfCancellationRequested();
        if (!IsDigest(expected))
            return null;

        FileStream? file = null;
        try
        {
            file = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read, 65536, FileOptions.SequentialScan);
            var digest = Convert.ToHexString(SHA256.HashData(file));
            cancellationToken.ThrowIfCancellationRequested();
            if (!string.Equals(digest, expected, StringComparison.OrdinalIgnoreCase))
                return null;
            file.Position = 0;
            var verified = file;
            file = null;
            return verified;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException or NotSupportedException)
        {
            return null;
        }
        finally
        {
            file?.Dispose();
        }
    }

    public static bool IsCrashLoggerFile(string name) =>
        Path.GetExtension(name).ToLowerInvariant() is ".log" or ".txt";

    // Crash Logger can be set to write into the game's Data folder, which MO2
    // keeps in overwrite. The dump is below the same SKSE folder by default.
    // Only for opening a log already chosen by its digest: the analyzer does
    // not count these folders among the inputs the viewer can check.
    public static string[] SkseDirectoriesAbove(string? dumpPath)
    {
        var dir = string.IsNullOrWhiteSpace(dumpPath) ? null : Path.GetDirectoryName(dumpPath);
        while (dir is { Length: > 0 } && !string.Equals(Path.GetFileName(dir), "SKSE", StringComparison.OrdinalIgnoreCase))
            dir = Path.GetDirectoryName(dir);
        if (dir is not { Length: > 0 })
            return [];
        try
        {
            // The folder for the logs can have any name (CrashLogger.ini).
            return [dir, .. Directory.GetDirectories(dir)];
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return [dir];
        }
    }

    public static IEnumerable<string> CrashLoggerDirectories(string? dumpPath)
    {
        if (!string.IsNullOrWhiteSpace(dumpPath) && Path.GetDirectoryName(dumpPath) is { Length: > 0 } dir)
            yield return dir;
        var documents = Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments);
        if (documents.Length == 0)
            yield break;
        foreach (var edition in new[] { "Skyrim Special Edition", "Skyrim Special Edition GOG", "Skyrim Special Edition EPIC", "Skyrim VR" })
        {
            var skse = Path.Combine(documents, "My Games", edition, "SKSE");
            yield return skse;
            yield return Path.Combine(skse, "CrashLogger");
            yield return Path.Combine(skse, "CrashLogs");
        }
    }
}
