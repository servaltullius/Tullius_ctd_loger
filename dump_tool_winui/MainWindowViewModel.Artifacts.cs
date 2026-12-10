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
        public string ReportText { get; set; } = string.Empty;
        public string WctText { get; set; } = string.Empty;
    }

    public static string? ResolveCrashLoggerLogPath(
        string? summaryLogPath,
        string? dumpPath,
        string? outDir)
    {
        if (string.IsNullOrWhiteSpace(summaryLogPath))
        {
            return null;
        }

        var trimmed = summaryLogPath.Trim();
        if (!string.Equals(Path.GetExtension(trimmed), ".log", StringComparison.OrdinalIgnoreCase))
        {
            return null;
        }

        var isRedacted = trimmed.StartsWith("<redacted>", StringComparison.OrdinalIgnoreCase);
        if (!isRedacted && File.Exists(trimmed))
        {
            return trimmed;
        }

        // Normalize backslashes on non-Windows test hosts as well.
        var fileName = Path.GetFileName(trimmed.Replace('\\', Path.DirectorySeparatorChar));
        if (string.IsNullOrWhiteSpace(fileName) ||
            !IsBareFileName(fileName))
        {
            return null;
        }

        var candidateDirs = new List<string>();
        if (!string.IsNullOrWhiteSpace(outDir))
        {
            candidateDirs.Add(outDir);
        }
        if (!string.IsNullOrWhiteSpace(dumpPath))
        {
            var dumpDir = Path.GetDirectoryName(dumpPath);
            if (!string.IsNullOrWhiteSpace(dumpDir))
            {
                candidateDirs.Add(dumpDir);
            }
        }
        var myDocs = Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments);
        if (!string.IsNullOrWhiteSpace(myDocs))
        {
            candidateDirs.Add(Path.Combine(myDocs, "My Games", "Skyrim Special Edition", "SKSE"));
            candidateDirs.Add(Path.Combine(myDocs, "My Games", "Skyrim Special Edition GOG", "SKSE"));
            candidateDirs.Add(Path.Combine(myDocs, "My Games", "Skyrim VR", "SKSE"));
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
        CancellationToken cancellationToken)
    {
        var data = new AdvancedArtifactsData();

        var blackboxPath = dumpIdentity.IsValid
            ? NativeAnalyzerBridge.ResolveBlackboxPath(outDir, dumpIdentity)
            : NativeAnalyzerBridge.ResolveBlackboxPath(dumpPath, outDir);
        if (File.Exists(blackboxPath))
        {
            var rawTail = new Queue<string>(capacity: 200);
            var totalEvents = 0;
            foreach (var line in File.ReadLines(blackboxPath))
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

        return data;
    }

    public static AdvancedArtifactsData LoadRawDataArtifacts(
        string dumpPath,
        string outDir,
        DumpIdentityContract dumpIdentity,
        string missingReportText,
        string missingWctText,
        CancellationToken cancellationToken)
    {
        cancellationToken.ThrowIfCancellationRequested();
        var data = new AdvancedArtifactsData();

        var reportPath = dumpIdentity.IsValid
            ? NativeAnalyzerBridge.ResolveReportPath(outDir, dumpIdentity)
            : NativeAnalyzerBridge.ResolveReportPath(dumpPath, outDir);
        data.HasReport = File.Exists(reportPath);
        data.ReportText = data.HasReport
            ? File.ReadAllText(reportPath)
            : missingReportText;

        cancellationToken.ThrowIfCancellationRequested();
        var wctPath = dumpIdentity.IsValid
            ? NativeAnalyzerBridge.ResolveWctPath(outDir, dumpIdentity)
            : NativeAnalyzerBridge.ResolveWctPath(dumpPath, outDir);
        data.HasWct = File.Exists(wctPath);
        if (data.HasWct)
        {
            var raw = File.ReadAllText(wctPath);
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
        else
        {
            data.WctText = missingWctText;
        }

        return data;
    }

    private static bool IsBareFileName(string name) =>
        name is not ("." or "..") && name.AsSpan().IndexOfAny('/', '\\', ':') < 0;
}
