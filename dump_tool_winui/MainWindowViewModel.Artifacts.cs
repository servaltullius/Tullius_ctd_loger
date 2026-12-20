using System.Diagnostics;
using System.Text.Json;

namespace SkyrimDiagDumpToolWinUI;

internal sealed partial class MainWindowViewModel
{
    // ── Advanced artifacts loading (static, no UI dependency) ─

    internal sealed class AdvancedArtifactsData
    {
        public List<string> EventLines { get; } = new();
        public int EventCount { get; set; }
        public bool HasReport { get; set; }
        public bool HasWct { get; set; }
        public bool NeedsRegeneration { get; set; }
        public string ReportText { get; set; } = string.Empty;
        public string WctText { get; set; } = string.Empty;
    }

    public static string? ResolveCrashLoggerLogPath(
        string? summaryLogPath,
        string? dumpPath,
        string? outDir,
        string? expectedSha256,
        CancellationToken cancellationToken = default)
    {
        cancellationToken.ThrowIfCancellationRequested();
        if (string.IsNullOrWhiteSpace(summaryLogPath) || !AnalysisFiles.IsDigest(expectedSha256))
            return null;

        var trimmed = summaryLogPath.Trim();
        var fileName = Path.GetFileName(trimmed.Replace('\\', Path.DirectorySeparatorChar));
        if (!IsBareFileName(fileName) || !AnalysisFiles.IsCrashLoggerFile(fileName))
            return null;

        IEnumerable<string> Paths()
        {
            if (Path.IsPathFullyQualified(trimmed))
                yield return trimmed;
            foreach (var dir in AnalysisFiles.CrashLoggerDirectories(dumpPath).Concat(AnalysisFiles.SkseDirectoriesAbove(dumpPath)))
                yield return Path.Combine(dir, fileName);
            if (!string.IsNullOrWhiteSpace(outDir))
                yield return Path.Combine(outDir, fileName);
        }

        // Name and search order are only hints, even for an unredacted path:
        // the original file can have been overwritten since the analysis.
        foreach (var path in Paths().Distinct(StringComparer.OrdinalIgnoreCase))
        {
            using var file = AnalysisFiles.OpenVerified(path, expectedSha256, cancellationToken);
            if (file is not null)
                return path;
        }
        return null;
    }

    public static string? ResolveSecondFaultDumpPath(
        string? secondFaultDumpFilename,
        string? dumpPath)
    {
        if (string.IsNullOrWhiteSpace(secondFaultDumpFilename) ||
            string.IsNullOrWhiteSpace(dumpPath))
        {
            return null;
        }

        var trimmed = secondFaultDumpFilename.Trim();
        if (!IsBareFileName(trimmed) ||
            !string.Equals(Path.GetExtension(trimmed), ".dmp", StringComparison.OrdinalIgnoreCase))
        {
            return null;
        }

        try
        {
            var fullDumpPath = Path.GetFullPath(dumpPath);
            var dumpDir = Path.GetDirectoryName(fullDumpPath);
            if (string.IsNullOrWhiteSpace(dumpDir))
            {
                return null;
            }

            var candidate = Path.GetFullPath(Path.Combine(dumpDir, trimmed));
            if (string.Equals(candidate, fullDumpPath, StringComparison.OrdinalIgnoreCase))
            {
                return null;
            }

            return File.Exists(candidate) ? candidate : null;
        }
        catch
        {
            return null;
        }
    }

    public static string? ResolveHelperLogPath(
        string? dumpPath,
        string? outDir)
    {
        var fileName = HelperLogFileName(dumpPath);
        if (fileName is null)
        {
            return null;
        }

        var candidateDirs = new List<string>();
        try
        {
            var dumpDir = Path.GetDirectoryName(Path.GetFullPath(dumpPath!));
            if (!string.IsNullOrWhiteSpace(dumpDir))
            {
                candidateDirs.Add(dumpDir);
            }
        }
        catch
        {
            // Ignore invalid dump paths.
        }

        if (!string.IsNullOrWhiteSpace(outDir))
        {
            try
            {
                var fullOutDir = Path.GetFullPath(outDir);
                if (!candidateDirs.Any(d => string.Equals(d, fullOutDir, StringComparison.OrdinalIgnoreCase)))
                {
                    candidateDirs.Add(fullOutDir);
                }
            }
            catch
            {
                // Ignore invalid output directories.
            }
        }

        foreach (var dir in candidateDirs)
        {
            try
            {
                var candidate = Path.Combine(dir, fileName);
                if (File.Exists(candidate))
                {
                    return candidate;
                }
            }
            catch
            {
                // Ignore invalid or inaccessible candidate paths.
            }
        }

        return null;
    }

    private static string? HelperLogFileName(string? dumpPath)
    {
        var stem = Path.GetFileNameWithoutExtension(dumpPath?.Replace('\\', Path.DirectorySeparatorChar));
        return !string.IsNullOrWhiteSpace(stem) && IsBareFileName(stem) ? stem + "_HelperLog.txt" : null;
    }

    internal static async Task<string?> WaitForSiblingHelperLogAsync(string dumpPath, CancellationToken cancellationToken)
    {
        var fileName = HelperLogFileName(dumpPath);
        var dumpDir = Path.GetDirectoryName(dumpPath);
        if (fileName is null || string.IsNullOrEmpty(dumpDir) || !Directory.Exists(dumpDir))
        {
            return null;
        }

        var path = Path.Combine(dumpDir, fileName);
        var observed = new TaskCompletionSource<string?>(TaskCreationOptions.RunContinuationsAsynchronously);
        try
        {
            using var watcher = new FileSystemWatcher(dumpDir, fileName) { NotifyFilter = NotifyFilters.FileName };
            void CheckLog(object sender, EventArgs args)
            {
                if (File.Exists(path))
                {
                    observed.TrySetResult(path);
                }
            }
            watcher.Created += CheckLog;
            watcher.Renamed += CheckLog;
            // Monitoring can continue after a buffer overflow.
            watcher.Error += CheckLog;
            watcher.EnableRaisingEvents = true;

            // The helper may have copied the log before the watcher was armed.
            return File.Exists(path) ? path : await observed.Task.WaitAsync(cancellationToken).ConfigureAwait(false);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException)
        {
            return File.Exists(path) ? path : null;
        }
    }

    public static AdvancedArtifactsData LoadBlackboxArtifacts(
        string dumpPath,
        string outDir,
        DumpIdentityContract dumpIdentity,
        CancellationToken cancellationToken,
        AnalysisSummary? summary = null)
    {
        var data = new AdvancedArtifactsData();

        using var file = AnalysisFiles.OpenArtifact(
            dumpPath, outDir, dumpIdentity, summary, AnalysisArtifact.Blackbox, cancellationToken);
        if (file is not null)
        {
            using var reader = new StreamReader(file);
            var rawTail = new Queue<string>(capacity: 200);
            var totalEvents = 0;
            while (reader.ReadLine() is { } line)
            {
                cancellationToken.ThrowIfCancellationRequested();
                if (string.IsNullOrWhiteSpace(line))
                {
                    continue;
                }

                totalEvents++;
                if (rawTail.Count == 200)
                {
                    rawTail.Dequeue();
                }
                rawTail.Enqueue(line);
            }

            foreach (var line in rawTail)
            {
                cancellationToken.ThrowIfCancellationRequested();
                try
                {
                    using var jDoc = JsonDocument.Parse(line);
                    var root = jDoc.RootElement;
                    var idx = root.GetProperty("i").GetInt32();
                    var tMs = root.GetProperty("t_ms").GetDouble();
                    var tid = root.GetProperty("tid").GetUInt32();
                    var typeName = root.GetProperty("type_name").GetString() ?? "?";
                    var detail = root.TryGetProperty("detail", out var detProp) ? detProp.GetString() : null;

                    string formatted;
                    if (!string.IsNullOrEmpty(detail))
                    {
                        formatted = $"[{idx}] t={tMs:F0}ms tid={tid} {typeName} | {detail}";
                    }
                    else
                    {
                        var a = root.GetProperty("a").GetUInt64();
                        var b = root.GetProperty("b").GetUInt64();
                        formatted = $"[{idx}] t={tMs:F0}ms tid={tid} {typeName} a={a} b={b}";
                    }
                    data.EventLines.Add(formatted);
                }
                catch (Exception ex)
                {
                    Debug.WriteLine($"Blackbox line parse failed: {ex.GetType().Name}: {ex.Message}");
                    data.EventLines.Add(line);
                }
            }
            // The list shows the last 200; the count is the whole log.
            data.EventCount = totalEvents;
        }
        else if (summary?.Files.BlackboxSha256.Length > 0)
            data.NeedsRegeneration = true;

        return data;
    }

    public static AdvancedArtifactsData LoadRawDataArtifacts(
        string dumpPath,
        string outDir,
        DumpIdentityContract dumpIdentity,
        string missingReportText,
        string missingWctText,
        CancellationToken cancellationToken,
        AnalysisSummary? summary = null)
    {
        cancellationToken.ThrowIfCancellationRequested();
        var data = new AdvancedArtifactsData { ReportText = missingReportText, WctText = missingWctText };
        string? ReadArtifact(AnalysisArtifact kind)
        {
            using var file = AnalysisFiles.OpenArtifact(dumpPath, outDir, dumpIdentity, summary, kind, cancellationToken);
            if (file is null)
                return null;
            using var reader = new StreamReader(file);
            return reader.ReadToEnd();
        }

        var report = ReadArtifact(AnalysisArtifact.Report);
        data.HasReport = report is not null;
        data.ReportText = report ?? missingReportText;
        var raw = ReadArtifact(AnalysisArtifact.Wct);
        data.HasWct = raw is not null;
        data.NeedsRegeneration = !data.HasReport || (!data.HasWct && summary?.Files.WctSha256.Length > 0);
        if (raw is not null)
        {
            cancellationToken.ThrowIfCancellationRequested();
            try
            {
                using var doc = JsonDocument.Parse(raw);
                // Shown as text: a Korean dialog title must not turn into \uXXXX.
                data.WctText = JsonSerializer.Serialize(doc.RootElement, ViewerJson.Indented);
            }
            catch (Exception ex)
            {
                Debug.WriteLine($"WCT JSON pretty-print failed: {ex.GetType().Name}: {ex.Message}");
                data.WctText = raw;
            }
        }
        return data;
    }

    private static bool IsBareFileName(string name) =>
        name is not ("." or "..") && name.AsSpan().IndexOfAny('/', '\\', ':') < 0;
}
