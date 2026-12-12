using System.Globalization;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;
using static SkyrimDiagDumpToolWinUI.ViewerJson;

namespace SkyrimDiagDumpToolWinUI;

// A saved result depends on files that may arrive after the dump, including
// competitors that change how confidently a log can be paired. No full paths
// are needed to compare these records.
internal sealed class AnalysisInputs
{
    private const int MaxCandidates = 32;
    private const int MaxFileBytes = 16 * 1024 * 1024;
    private const int MaxManifestBytes = 4 * 1024 * 1024;
    private const int MaxSelectedLogBytes = 64 * 1024 * 1024;
    private sealed record Candidate(string Filename, string Sha256, bool SameDirectory);
    private readonly HashSet<Candidate> _logs;
    private readonly HashSet<Candidate> _incidents;
    private readonly Candidate? _selectedLog;
    private readonly string _manifestHash;
    private readonly string _inventoryHash;
    private readonly string _language;
    private readonly bool? _onlineSymbols;
    private readonly bool? _useCrashLogger;
    private readonly bool? _redacted;
    private readonly bool _searched;
    private readonly bool _secondFault;
    private readonly bool _otherProcess;

    public AnalysisInputs(JsonElement root)
    {
        root.TryGetProperty("analysis_inputs", out var inputs);
        root.TryGetProperty("privacy", out var privacy);
        root.TryGetProperty("analysis", out var analysis);
        _language = ReadString(inputs, "language");
        _onlineSymbols = Flag(inputs, "allow_online_symbols");
        _useCrashLogger = Flag(inputs, "use_crash_logger");
        _redacted = Flag(privacy, "path_redaction_applied");
        _searched = Flag(inputs, "crash_logger_searched") ??
            (Flag(analysis, "is_filtered_clean_exit") != true && Flag(analysis, "is_snapshot_like") != true);
        _secondFault = Flag(analysis, "is_second_fault_capture") == true;
        _otherProcess = ReadString(analysis, "target_status") == "other";
        _logs = ReadCandidates(inputs, "crash_logger_candidates");
        _inventoryHash = ReadString(inputs, "crash_logger_inventory_sha256");
        _incidents = ReadCandidates(inputs, "incident_candidates");
        root.TryGetProperty("incident", out var incident);
        _manifestHash = ReadString(incident, "manifest_sha256").ToLowerInvariant();

        // The native analyzer caps background fingerprinting. The selected
        // log has a separate digest over the full bytes it actually parsed.
        if (root.TryGetProperty("crash_logger", out var logger) && logger.ValueKind == JsonValueKind.Object)
        {
            var name = Path.GetFileName(ReadString(logger, "log_path").Replace('\\', '/')).ToLowerInvariant();
            var digest = ReadString(logger, "log_sha256").ToLowerInvariant();
            if (name.Length > 0 && AnalysisFiles.IsDigest(digest))
            {
                logger.TryGetProperty("pairing", out var pairing);
                var local = Flag(pairing, "same_directory") ?? _logs.Any(c => c.Filename == name && c.SameDirectory);
                _selectedLog = new(name, digest, local);
                _logs.Remove(_selectedLog with { Sha256 = "" });
                _logs.Add(_selectedLog);
            }
        }
    }

    private static bool? Flag(JsonElement node, string name) =>
        node.ValueKind == JsonValueKind.Object && node.TryGetProperty(name, out var child) &&
        child.ValueKind is JsonValueKind.True or JsonValueKind.False ? child.GetBoolean() : null;

    private static HashSet<Candidate> ReadCandidates(JsonElement inputs, string name)
    {
        var candidates = new HashSet<Candidate>();
        if (inputs.ValueKind == JsonValueKind.Object && inputs.TryGetProperty(name, out var array) &&
            array.ValueKind == JsonValueKind.Array)
        {
            foreach (var item in array.EnumerateArray().Take(MaxCandidates))
            {
                var filename = ReadString(item, "filename");
                var hash = ReadString(item, "sha256");
                if (filename.Length > 0 && (hash.Length == 0 || AnalysisFiles.IsDigest(hash)))
                    candidates.Add(new(filename.ToLowerInvariant(), hash.ToLowerInvariant(), Flag(item, "same_directory") == true));
            }
        }
        return candidates;
    }

    public bool Changed(string dumpPath, string outDir, DumpToolInvocationOptions? options, CancellationToken token)
    {
        token.ThrowIfCancellationRequested();
        if (options is not null)
        {
            var language = DumpToolInvocationOptions.IsKoreanLanguageToken(options.Language) ? "ko" : "en";
            // The viewer always requests Crash Logger integration. A CLI run
            // with --no-crash-logger must not replace the normal analysis.
            if (_language != language || _onlineSymbols != options.OnlineSymbolsEnabled ||
                _useCrashLogger != true || _redacted != !options.Debug)
                return true;
        }

        if (_otherProcess) return false;
        var dumpDir = Path.GetDirectoryName(Path.GetFullPath(dumpPath))!;
        var stem = Path.GetFileNameWithoutExtension(dumpPath);
        var times = Regex.Matches(stem, @"[0-9]{8}_[0-9]{6}(?:_[0-9]+)?");
        if (!_secondFault && times.Count > 0 && IncidentFilesChanged(dumpDir, outDir, times[^1].Value, token))
            return true;
        if (!_searched || _useCrashLogger == false)
            return false;

        // Match CrashLogger.cpp: local wall-clock timestamps in filenames
        // take precedence over write times, including for copied logs.
        var dumpTime = times.Count > 0 ? Timestamp(times[0].Value[..15], "yyyyMMdd_HHmmss") : null;
        return LogsChanged(dumpPath, dumpDir, stem.ToLowerInvariant(), dumpTime ?? File.GetLastWriteTimeUtc(dumpPath), token);
    }

    private bool IncidentFilesChanged(string dumpDir, string outDir, string timestamp, CancellationToken token)
    {
        var current = new HashSet<Candidate>();
        var output = Path.TrimEndingDirectorySeparator(Path.GetFullPath(outDir));
        foreach (var dir in new[] { dumpDir, output }.Distinct(StringComparer.OrdinalIgnoreCase))
        {
            foreach (var kind in new[] { "Crash", "CrashRecapture", "Hang", "Manual" })
            {
                token.ThrowIfCancellationRequested();
                var path = Path.Combine(dir, $"SkyrimDiag_Incident_{kind}_{timestamp}.json");
                if (File.Exists(path) && Fingerprint(path, dir == dumpDir, checkLog: false) is { } item)
                    current.Add(item);
            }
        }
        return !_incidents.SetEquals(current) ||
            (AnalysisFiles.IsDigest(_manifestHash) && !current.Any(file => file.Sha256 == _manifestHash));
    }

    private bool LogsChanged(string dumpPath, string dumpDir, string lower, DateTime dumpTime, CancellationToken token)
    {
        var crash = _secondFault || lower.Contains("_crash_") || lower.StartsWith("crash-") || lower.StartsWith("crash_");
        var thread = !crash && (lower.Contains("_hang_") || lower.Contains("_manual_") ||
            lower.Contains("thread") || lower.StartsWith("hang-") || lower.StartsWith("hang_"));
        var seen = new HashSet<Candidate>();
        var visible = AnalysisFiles.IsDigest(_inventoryHash) ? new List<string>() : null;
        foreach (var dir in AnalysisFiles.CrashLoggerDirectories(Path.GetFullPath(dumpPath)).Distinct(StringComparer.OrdinalIgnoreCase))
        {
            token.ThrowIfCancellationRequested();
            if (!Directory.Exists(dir))
                continue;
            try
            {
                foreach (var file in new DirectoryInfo(dir).EnumerateFiles())
                {
                    token.ThrowIfCancellationRequested();
                    if (!AnalysisFiles.IsCrashLoggerFile(file.Name))
                        continue;
                    var name = file.Name.ToLowerInvariant();
                    if (name.StartsWith("freezedump-") ||
                        (crash && (name.StartsWith("threaddump-") || name.StartsWith("threaddump_") ||
                                   name.StartsWith("thread-dump-") || name.StartsWith("thread_dump_"))) ||
                        (thread && (name.StartsWith("crash-") || name.StartsWith("crash_"))))
                        continue;
                    var time = Regex.Match(name, @"[0-9]{4}(?:-[0-9]{2}){5}");
                    var nameTime = Timestamp(time.Value, "yyyy-MM-dd-HH-mm-ss");
                    var logTime = nameTime ?? file.LastWriteTimeUtc;
                    if (Math.Abs((logTime - dumpTime).TotalSeconds) > 120)
                        continue;
                    var local = string.Equals(dir, dumpDir, StringComparison.OrdinalIgnoreCase);
                    var selected = _selectedLog is { } winner && winner.Filename == name && winner.SameDirectory == local;
                    var known = _logs.Any(c => c.Filename == name && c.SameDirectory == local);
                    // Entries beyond the 32 per-file records contribute their
                    // prefix only. Never read an unbounded list of full logs.
                    var noDigest = !selected && (!known || _logs.Contains(new Candidate(name, "", local)));
                    if (Fingerprint(file.FullName, local, checkLog: true, selected, noDigest,
                            visible, nameTime.HasValue ? 0 : logTime.ToFileTimeUtc()) is not { } item)
                        continue;
                    if (!_logs.Contains(item) && (_logs.Count < MaxCandidates || selected || known))
                        return true;
                    if (known)
                        seen.Add(item);
                }
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
                // A Documents folder can be offline. Only the dump folder
                // is guaranteed to be accessible to both processes.
            }
        }
        if (visible is not null)
        {
            visible.Sort(StringComparer.Ordinal);
            if (!string.Equals(Digest(Encoding.ASCII.GetBytes(string.Concat(visible))), _inventoryHash,
                    StringComparison.OrdinalIgnoreCase))
                return true;
        }
        // The native analyzer also sees MO2 and custom log folders whose
        // paths the redacted summary deliberately does not disclose.
        return _logs.Any(item => item.SameDirectory && !seen.Contains(item));
    }

    private static DateTime? Timestamp(string text, string format) =>
        DateTime.TryParseExact(text, format, CultureInfo.InvariantCulture,
            DateTimeStyles.AssumeLocal | DateTimeStyles.AdjustToUniversal, out var date) ? date : null;

    private static string Digest(byte[] bytes) => Convert.ToHexString(SHA256.HashData(bytes)).ToLowerInvariant();

    private static Candidate? Fingerprint(
        string path, bool sameDirectory, bool checkLog, bool selected = false, bool noDigest = false,
        List<string>? visible = null, long fileTime = 0)
    {
        try
        {
            using var stream = File.OpenRead(path);
            if (stream.Length == 0 && checkLog)
                return null;
            if (checkLog)
            {
                var prefix = new byte[Math.Min(stream.Length, 256 * 1024)];
                stream.ReadExactly(prefix);
                if (!LooksLikeCrashLoggerLog(Encoding.UTF8.GetString(prefix)))
                    return null;
                if (visible is not null)
                {
                    // Match CrashLogger.cpp. Filename timestamps take precedence
                    // over mtime. No directory name is part of the digest.
                    var key = (sameDirectory ? "local\n" : "documents\n") + Path.GetFileName(path) +
                        "\n" + fileTime.ToString(CultureInfo.InvariantCulture) + "\n" + Digest(prefix);
                    visible.Add(Digest(Encoding.UTF8.GetBytes(key)));
                }
                stream.Position = 0;
            }
            // An empty digest in the candidate list means that the native
            // 32 MiB budget was exhausted. Compare presence, never hash a
            // potentially unbounded file and invalidate every later open.
            // Match SelectIncidentForDump: an empty or oversized manifest
            // is recorded by name only. Completing the write changes the hash.
            var unreadManifest = !checkLog && (stream.Length == 0 || stream.Length > MaxManifestBytes);
            var hash = noDigest || unreadManifest || stream.Length > (selected ? MaxSelectedLogBytes : MaxFileBytes)
                ? string.Empty : Convert.ToHexString(SHA256.HashData(stream)).ToLowerInvariant();
            return new(Path.GetFileName(path).ToLowerInvariant(), hash, sameDirectory);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return null;
        }
    }

    // Same header test as CrashLoggerParseFiles.cpp, before hashing a file.
    private static bool LooksLikeCrashLoggerLog(string prefix)
    {
        bool Has(string part) => prefix.Contains(part, StringComparison.OrdinalIgnoreCase);
        return Has("crashlogger") && (Has("crash time:") || (Has("thread dump") && Has("callstack:")) ||
            Has("probable call stack") || (Has("call stack") && Has("[p]robable") && Has("[s]tack scan")) ||
            Has("process info:"));
    }
}
