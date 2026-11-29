namespace SkyrimDiagDumpToolWinUI;

internal static class DumpDiscoveryService
{
    private const string DefaultOutputSubfolderName = "Tullius Ctd Logs";

    private enum DumpSearchRootKind
    {
        Learned,
        Registered,
        Automatic,
    }

    private sealed record DumpSearchRoot(string Path, DumpSearchRootKind Kind, string SourceLabel, bool IsRemovable);
    private sealed record DumpFileCandidate(string FullPath, string DirectoryPath, string SourceLabel, DateTime LastWriteTimeLocal, long SizeBytes);
    private sealed record HelperLayout(string HelperDirectoryPath, string HelperIniPath);

    public static IReadOnlyList<DumpDiscoveryItem> DiscoverRecentDumps(
        DumpDiscoveryState state,
        string? currentDumpPath,
        bool isKorean,
        int maxResults = 30)
    {
        var roots = BuildSearchRoots(state, currentDumpPath, isKorean);
        return DiscoverRecentDumpsFromRoots(roots, isKorean, maxResults);
    }

    public static (IReadOnlyList<DumpDiscoveryItem> RecentDumps, IReadOnlyList<DumpSearchLocationItem> SearchLocations)
        DiscoverRecentDumpsAndLocations(
            DumpDiscoveryState state,
            string? currentDumpPath,
            bool isKorean,
            int maxResults = 30)
    {
        var roots = BuildSearchRoots(state, currentDumpPath, isKorean);
        return (
            DiscoverRecentDumpsFromRoots(roots, isKorean, maxResults),
            BuildSearchLocationItemsFromRoots(roots));
    }

    private static IReadOnlyList<DumpDiscoveryItem> DiscoverRecentDumpsFromRoots(
        IReadOnlyList<DumpSearchRoot> roots,
        bool isKorean,
        int maxResults)
    {
        var discovered = new List<DumpFileCandidate>();
        var seenFiles = new HashSet<string>(StringComparer.OrdinalIgnoreCase);

        foreach (var root in roots)
        {
            if (!Directory.Exists(root.Path))
            {
                continue;
            }

            // The cap only bounds a runaway folder: files come in name order
            // (oldest timestamp first), so a low cap dropped the newest dumps
            // before the list below is sorted by time.
            foreach (var file in EnumerateDumpFiles(root.Path, maxDirectories: 256, maxFiles: 4096))
            {
                string fullPath;
                try
                {
                    fullPath = Path.GetFullPath(file);
                }
                catch
                {
                    continue;
                }

                if (!seenFiles.Add(fullPath))
                {
                    continue;
                }

                try
                {
                    var info = new FileInfo(fullPath);
                    discovered.Add(new DumpFileCandidate(
                        fullPath,
                        info.DirectoryName ?? root.Path,
                        root.SourceLabel,
                        info.LastWriteTime,
                        info.Length));
                }
                catch
                {
                    // Ignore files that disappear during scanning.
                }
            }
        }

        return discovered
            .OrderByDescending(item => item.LastWriteTimeLocal)
            .Take(maxResults)
            .Select(item => new DumpDiscoveryItem(
                Path.GetFileName(item.FullPath),
                item.FullPath,
                item.SourceLabel,
                item.DirectoryPath,
                item.LastWriteTimeLocal.ToString("yyyy-MM-dd HH:mm"),
                FormatSize(item.SizeBytes),
                isKorean ? "분석" : "Analyze"))
            .ToList();
    }

    public static IReadOnlyList<DumpSearchLocationItem> BuildSearchLocationItems(
        DumpDiscoveryState state,
        string? currentDumpPath,
        bool isKorean)
    {
        return BuildSearchLocationItemsFromRoots(BuildSearchRoots(state, currentDumpPath, isKorean));
    }

    private static IReadOnlyList<DumpSearchLocationItem> BuildSearchLocationItemsFromRoots(
        IReadOnlyList<DumpSearchRoot> roots)
    {
        return roots
            .Select(root => new DumpSearchLocationItem(root.Path, root.SourceLabel, root.IsRemovable))
            .ToList();
    }

    public static bool CanPromoteLearnedRoot(
        DumpDiscoveryState state,
        string dumpPath)
    {
        if (string.IsNullOrWhiteSpace(dumpPath))
        {
            return false;
        }

        string? directoryPath;
        try
        {
            directoryPath = Path.GetDirectoryName(Path.GetFullPath(dumpPath));
        }
        catch
        {
            return false;
        }

        if (string.IsNullOrWhiteSpace(directoryPath))
        {
            return false;
        }

        foreach (var root in BuildSearchRoots(state, currentDumpPath: null, isKorean: false))
        {
            if (IsPathWithinRoot(directoryPath, root.Path))
            {
                return true;
            }
        }

        return false;
    }

    private static IReadOnlyList<DumpSearchRoot> BuildSearchRoots(
        DumpDiscoveryState state,
        string? currentDumpPath,
        bool isKorean)
    {
        var roots = new List<DumpSearchRoot>();
        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);

        void addRoot(string path, DumpSearchRootKind kind, string sourceLabel, bool isRemovable)
        {
            if (string.IsNullOrWhiteSpace(path))
            {
                return;
            }

            string fullPath;
            try
            {
                fullPath = Path.GetFullPath(path);
            }
            catch
            {
                return;
            }

            var normalized = Path.TrimEndingDirectorySeparator(fullPath);
            if (!seen.Add(normalized))
            {
                return;
            }

            roots.Add(new DumpSearchRoot(normalized, kind, sourceLabel, isRemovable));
        }

        foreach (var root in state.LearnedRoots)
        {
            addRoot(root, DumpSearchRootKind.Learned, isKorean ? "최근 성공 출력 위치" : "Recent output location", true);
        }

        foreach (var root in state.RegisteredRoots)
        {
            addRoot(root, DumpSearchRootKind.Registered, isKorean ? "등록된 출력 위치" : "Saved output location", true);
        }

        foreach (var automaticRoot in BuildAutomaticOutputRoots(isKorean))
        {
            addRoot(automaticRoot.Path, automaticRoot.Kind, automaticRoot.SourceLabel, automaticRoot.IsRemovable);
        }

        return roots;
    }

    private static IReadOnlyList<DumpSearchRoot> BuildAutomaticOutputRoots(bool isKorean)
    {
        if (!TryResolveHelperLayout(out var layout))
        {
            return BuildOutputDirFallbackRoots(null, isKorean);
        }

        var roots = new List<DumpSearchRoot>();
        if (TryResolveConfiguredOutputRoot(layout, out var configuredOutputRoot))
        {
            roots.Add(new DumpSearchRoot(
                configuredOutputRoot,
                DumpSearchRootKind.Automatic,
                isKorean ? "설정된 OutputDir" : "Configured OutputDir",
                false));
        }
        else
        {
            roots.AddRange(BuildDefaultOutputRoots(layout, isKorean));
        }

        roots.AddRange(BuildOutputDirFallbackRoots(layout, isKorean));
        return roots;
    }

    // The helper writes here when OutputDir cannot be written (MakeOutputBase
    // in helper/src/HelperCommon.cpp): the default "Tullius Ctd Logs" folder
    // next to the helper (MO2 overwrite under MO2), then
    // %LOCALAPPDATA%\SkyrimDiag\Tullius Ctd Logs. Listed only when they exist;
    // BuildSearchRoots drops one that is already a search root.
    private static IReadOnlyList<DumpSearchRoot> BuildOutputDirFallbackRoots(HelperLayout? layout, bool isKorean)
    {
        var candidates = new List<string>();
        if (layout is not null)
        {
            if (TryInferMo2BaseDirectory(layout.HelperDirectoryPath, out var mo2BaseDirectory))
            {
                candidates.Add(Path.Combine(mo2BaseDirectory, "overwrite", "SKSE", "Plugins", DefaultOutputSubfolderName));
            }

            candidates.Add(Path.Combine(layout.HelperDirectoryPath, DefaultOutputSubfolderName));
        }

        var localAppData = Environment.GetEnvironmentVariable("LOCALAPPDATA");
        if (!string.IsNullOrWhiteSpace(localAppData) && Path.IsPathFullyQualified(localAppData))
        {
            candidates.Add(Path.Combine(localAppData, "SkyrimDiag", DefaultOutputSubfolderName));
        }

        var label = isKorean ? "OutputDir 대체 출력 위치" : "OutputDir fallback folder";
        var roots = new List<DumpSearchRoot>();
        foreach (var candidate in candidates)
        {
            if (Directory.Exists(candidate))
            {
                roots.Add(new DumpSearchRoot(candidate, DumpSearchRootKind.Automatic, label, false));
            }
        }

        return roots;
    }

    private static bool TryResolveHelperLayout(out HelperLayout layout)
    {
        layout = default!;

        string baseDirectory;
        try
        {
            baseDirectory = Path.GetFullPath(AppContext.BaseDirectory);
        }
        catch
        {
            return false;
        }

        var helperDirectory = ResolveHelperDirectoryFromBaseDirectory(baseDirectory);
        var helperIniPath = Path.Combine(helperDirectory, "SkyrimDiagHelper.ini");
        if (!File.Exists(helperIniPath))
        {
            return false;
        }

        layout = new HelperLayout(helperDirectory, helperIniPath);
        return true;
    }

    private static string ResolveHelperDirectoryFromBaseDirectory(string baseDirectory)
    {
        var baseInfo = new DirectoryInfo(baseDirectory.TrimEnd(
            Path.DirectorySeparatorChar,
            Path.AltDirectorySeparatorChar));
        if (string.Equals(baseInfo.Name, "app", StringComparison.OrdinalIgnoreCase) &&
            baseInfo.Parent is not null &&
            string.Equals(baseInfo.Parent.Name, "SkyrimDiagWinUI", StringComparison.OrdinalIgnoreCase) &&
            baseInfo.Parent.Parent is not null)
        {
            return baseInfo.Parent.Parent.FullName;
        }

        return Path.GetFullPath(Path.Combine(baseDirectory, ".."));
    }

    private static bool TryResolveConfiguredOutputRoot(HelperLayout layout, out string outputRoot)
    {
        outputRoot = string.Empty;

        var configuredValue = TryReadIniValue(layout.HelperIniPath, "SkyrimDiagHelper", "OutputDir");
        if (string.IsNullOrWhiteSpace(configuredValue))
        {
            return false;
        }

        var trimmed = configuredValue.Trim();
        if (string.IsNullOrWhiteSpace(trimmed))
        {
            return false;
        }

        try
        {
            outputRoot = Path.IsPathRooted(trimmed)
                ? Path.GetFullPath(trimmed)
                : Path.GetFullPath(Path.Combine(layout.HelperDirectoryPath, trimmed));
            return true;
        }
        catch
        {
            outputRoot = string.Empty;
            return false;
        }
    }

    private static IReadOnlyList<DumpSearchRoot> BuildDefaultOutputRoots(HelperLayout layout, bool isKorean)
    {
        if (TryInferMo2BaseDirectory(layout.HelperDirectoryPath, out var mo2BaseDirectory))
        {
            return new[]
            {
                new DumpSearchRoot(
                    Path.Combine(mo2BaseDirectory, "overwrite", "SKSE", "Plugins", "Tullius Ctd Logs"),
                    DumpSearchRootKind.Automatic,
                    "MO2 overwrite",
                    false),
                new DumpSearchRoot(
                    Path.Combine(mo2BaseDirectory, "overwrite", "SKSE", "Plugins"),
                    DumpSearchRootKind.Automatic,
                    isKorean ? "기존 기본 출력 위치" : "Legacy default output folder",
                    false),
            };
        }

        return new[]
        {
            new DumpSearchRoot(
                Path.Combine(layout.HelperDirectoryPath, DefaultOutputSubfolderName),
                DumpSearchRootKind.Automatic,
                isKorean ? "기본 출력 위치" : "Default output folder",
                false),
            new DumpSearchRoot(
                layout.HelperDirectoryPath,
                DumpSearchRootKind.Automatic,
                isKorean ? "기존 기본 출력 위치" : "Legacy default output folder",
                false),
        };
    }

    private static bool TryInferMo2BaseDirectory(string helperDirectoryPath, out string mo2BaseDirectory)
    {
        mo2BaseDirectory = string.Empty;

        DirectoryInfo? current;
        try
        {
            current = new DirectoryInfo(helperDirectoryPath);
        }
        catch
        {
            return false;
        }

        while (current is not null)
        {
            if (string.Equals(current.Name, "mods", StringComparison.OrdinalIgnoreCase) &&
                current.Parent is not null)
            {
                mo2BaseDirectory = current.Parent.FullName;
                return true;
            }

            current = current.Parent;
        }

        return false;
    }

    // Read as the helper reads it (IniText.h IniDocument::FindValue), so both find
    // the same folder: the first section of that name only, its first such key,
    // and one pair of matching quotes (" or ') removed.
    internal static string? TryReadIniValue(string iniPath, string sectionName, string keyName)
    {
        IEnumerable<string> lines;
        try
        {
            // Decoded as the helper decodes it (IniTextDecoder); lines split at CR or LF.
            lines = IniTextDecoder.Decode(File.ReadAllBytes(iniPath)).Split('\r', '\n');
        }
        catch
        {
            return null;
        }

        var inSection = false;
        foreach (var rawLine in lines)
        {
            var nul = rawLine.IndexOf('\0');
            var line = (nul >= 0 ? rawLine[..nul] : rawLine).Trim();
            if (line.Length == 0 || line.StartsWith(';') || line.StartsWith('#'))
            {
                continue;
            }

            if (line.StartsWith('['))
            {
                if (inSection)
                {
                    return null;  // a later section of the same name is not searched
                }
                var close = line.IndexOf(']');
                var name = (close < 0 ? line[1..] : line[1..close]).Trim();
                inSection = string.Equals(name, sectionName, StringComparison.OrdinalIgnoreCase);
                continue;
            }

            if (!inSection)
            {
                continue;
            }

            var separatorIndex = line.IndexOf('=');
            if (separatorIndex <= 0)
            {
                continue;
            }

            var key = line[..separatorIndex].Trim();
            if (!string.Equals(key, keyName, StringComparison.OrdinalIgnoreCase))
            {
                continue;
            }

            var value = line[(separatorIndex + 1)..].Trim();
            if (value.Length >= 2 && (value[0] == '"' || value[0] == '\'') && value[^1] == value[0])
            {
                value = value[1..^1];
            }
            return value;
        }

        return null;
    }

    private static IEnumerable<string> EnumerateDumpFiles(string root, int maxDirectories, int maxFiles)
    {
        var pending = new Stack<string>();
        pending.Push(root);

        var visitedDirectories = 0;
        var yieldedFiles = 0;

        while (pending.Count > 0 && visitedDirectories < maxDirectories && yieldedFiles < maxFiles)
        {
            var current = pending.Pop();
            visitedDirectories++;

            IEnumerable<string> files;
            try
            {
                files = Directory.EnumerateFiles(current, "*.dmp", SearchOption.TopDirectoryOnly);
            }
            catch
            {
                continue;
            }

            foreach (var file in files)
            {
                // The helper holds a released crash's dump under this name
                // until the release is settled; one left behind is not a crash.
                if (Path.GetFileName(file).StartsWith("SkyrimDiag_Released_", StringComparison.OrdinalIgnoreCase))
                {
                    continue;
                }

                yield return file;
                yieldedFiles++;
                if (yieldedFiles >= maxFiles)
                {
                    yield break;
                }
            }

            IEnumerable<string> subdirectories;
            try
            {
                subdirectories = Directory.EnumerateDirectories(current);
            }
            catch
            {
                continue;
            }

            foreach (var subdirectory in subdirectories)
            {
                pending.Push(subdirectory);
            }
        }
    }

    private static bool IsPathWithinRoot(string candidatePath, string rootPath)
    {
        try
        {
            var normalizedCandidate = Path.TrimEndingDirectorySeparator(Path.GetFullPath(candidatePath));
            var normalizedRoot = Path.TrimEndingDirectorySeparator(Path.GetFullPath(rootPath));

            if (string.Equals(normalizedCandidate, normalizedRoot, StringComparison.OrdinalIgnoreCase))
            {
                return true;
            }

            var rootWithSeparator = Path.EndsInDirectorySeparator(normalizedRoot)
                ? normalizedRoot
                : normalizedRoot + Path.DirectorySeparatorChar;
            return normalizedCandidate.StartsWith(rootWithSeparator, StringComparison.OrdinalIgnoreCase);
        }
        catch
        {
            return false;
        }
    }

    private static string FormatSize(long sizeBytes)
    {
        if (sizeBytes >= 1024 * 1024)
        {
            return $"{sizeBytes / (1024.0 * 1024.0):F1} MB";
        }

        if (sizeBytes >= 1024)
        {
            return $"{sizeBytes / 1024.0:F1} KB";
        }

        return $"{sizeBytes} B";
    }
}
