using System.Text.Json;

namespace SkyrimDiagDumpToolWinUI;

internal sealed class DumpDiscoveryState
{
    public int Version { get; init; } = 1;
    public List<string> RegisteredRoots { get; init; } = new();
    public List<string> LearnedRoots { get; init; } = new();
}

internal static class DumpDiscoveryStore
{
    private static readonly JsonSerializerOptions s_writeOptions = new()
    {
        WriteIndented = true,
    };

    public static DumpDiscoveryState Load()
    {
        return LoadFromPath(GetStatePath());
    }

    internal static DumpDiscoveryState LoadFromPath(string path)
    {
        try
        {
            if (!File.Exists(path))
            {
                return new DumpDiscoveryState();
            }

            var json = File.ReadAllText(path);
            var loaded = JsonSerializer.Deserialize<DumpDiscoveryState>(json) ?? new DumpDiscoveryState();
            return Sanitize(loaded);
        }
        catch
        {
            return new DumpDiscoveryState();
        }
    }

    public static async Task SaveAsync(DumpDiscoveryState state, CancellationToken cancellationToken)
    {
        await SaveToPathAsync(state, GetStatePath(), cancellationToken);
    }

    // Several viewer windows share one state file. Apply each change to the
    // file as it is now, not to this window's startup snapshot, so a change
    // made in another viewer is not overwritten.
    public static Task<DumpDiscoveryState> UpdateAsync(
        Func<DumpDiscoveryState, DumpDiscoveryState> change,
        CancellationToken cancellationToken)
    {
        return UpdateAtPathAsync(GetStatePath(), change, cancellationToken);
    }

    internal static Task<DumpDiscoveryState> UpdateAtPathAsync(
        string path,
        Func<DumpDiscoveryState, DumpDiscoveryState> change,
        CancellationToken cancellationToken)
    {
        ArgumentNullException.ThrowIfNull(change);
        return Task.Run(async () =>
        {
            cancellationToken.ThrowIfCancellationRequested();
            var loaded = LoadForUpdate(path);
            var nextState = Sanitize(change(loaded.Sanitized));
            cancellationToken.ThrowIfCancellationRequested();

            // Skip redundant fsync+rename when the persisted file already exists
            // in canonical form and both ordered root lists are unchanged.
            if (loaded.FileExisted &&
                loaded.WasAlreadyCanonical &&
                loaded.Sanitized.RegisteredRoots.SequenceEqual(nextState.RegisteredRoots, StringComparer.OrdinalIgnoreCase) &&
                loaded.Sanitized.LearnedRoots.SequenceEqual(nextState.LearnedRoots, StringComparer.OrdinalIgnoreCase))
            {
                return nextState;
            }

            await SaveToPathAsync(nextState, path, cancellationToken).ConfigureAwait(false);
            return nextState;
        }, cancellationToken);
    }

    // Only a missing file is an empty state here. A file that cannot be read
    // or parsed throws instead of being saved over with every folder gone;
    // the callers show the error.
    private static (DumpDiscoveryState Sanitized, bool FileExisted, bool WasAlreadyCanonical) LoadForUpdate(string path)
    {
        string json;
        try
        {
            json = File.ReadAllText(path);
        }
        catch (Exception ex) when (ex is FileNotFoundException or DirectoryNotFoundException)
        {
            return (new DumpDiscoveryState(), FileExisted: false, WasAlreadyCanonical: false);
        }

        var loaded = JsonSerializer.Deserialize<DumpDiscoveryState>(json)
            ?? throw new InvalidDataException("The dump discovery state file holds no state: " + path);
        var sanitized = Sanitize(loaded);
        var wasAlreadyCanonical =
            loaded.Version == 1 &&
            loaded.RegisteredRoots.SequenceEqual(sanitized.RegisteredRoots, StringComparer.OrdinalIgnoreCase) &&
            loaded.LearnedRoots.SequenceEqual(sanitized.LearnedRoots, StringComparer.OrdinalIgnoreCase);
        return (sanitized, FileExisted: true, WasAlreadyCanonical: wasAlreadyCanonical);
    }

    internal static Task SaveToPathAsync(
        DumpDiscoveryState state,
        string path,
        CancellationToken cancellationToken)
    {
        return Task.Run(async () =>
        {
            cancellationToken.ThrowIfCancellationRequested();
            var json = JsonSerializer.Serialize(Sanitize(state), s_writeOptions) + Environment.NewLine;
            await AtomicFile.WriteAllTextAsync(path, json, cancellationToken).ConfigureAwait(false);
        }, cancellationToken);
    }

    public static DumpDiscoveryState AddRegisteredRoot(DumpDiscoveryState state, string root)
    {
        var normalized = NormalizeRoot(root);
        if (string.IsNullOrWhiteSpace(normalized))
        {
            return Sanitize(state);
        }

        return Sanitize(new DumpDiscoveryState
        {
            Version = 1,
            RegisteredRoots = new[] { normalized }.Concat(state.RegisteredRoots).ToList(),
            LearnedRoots = state.LearnedRoots,
        });
    }

    public static DumpDiscoveryState PromoteLearnedRoot(DumpDiscoveryState state, string root)
    {
        var normalized = NormalizeRoot(root);
        if (string.IsNullOrWhiteSpace(normalized))
        {
            return Sanitize(state);
        }

        return Sanitize(new DumpDiscoveryState
        {
            Version = 1,
            RegisteredRoots = state.RegisteredRoots,
            LearnedRoots = new[] { normalized }.Concat(state.LearnedRoots).ToList(),
        });
    }

    public static DumpDiscoveryState RemoveRoot(DumpDiscoveryState state, string root)
    {
        var normalized = NormalizeRoot(root);
        if (string.IsNullOrWhiteSpace(normalized))
        {
            return Sanitize(state);
        }

        return Sanitize(new DumpDiscoveryState
        {
            Version = 1,
            RegisteredRoots = state.RegisteredRoots
                .Where(path => !string.Equals(NormalizeRoot(path), normalized, StringComparison.OrdinalIgnoreCase))
                .ToList(),
            LearnedRoots = state.LearnedRoots
                .Where(path => !string.Equals(NormalizeRoot(path), normalized, StringComparison.OrdinalIgnoreCase))
                .ToList(),
        });
    }

    private static DumpDiscoveryState Sanitize(DumpDiscoveryState state)
    {
        return new DumpDiscoveryState
        {
            Version = 1,
            RegisteredRoots = NormalizeList(state.RegisteredRoots),
            LearnedRoots = NormalizeList(state.LearnedRoots),
        };
    }

    private static List<string> NormalizeList(IEnumerable<string> roots)
    {
        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        var result = new List<string>();

        foreach (var root in roots)
        {
            var normalized = NormalizeRoot(root);
            if (string.IsNullOrWhiteSpace(normalized) || IsLegacyExcludedRoot(normalized) || !seen.Add(normalized))
            {
                continue;
            }

            result.Add(normalized);
            if (result.Count >= 12)
            {
                break;
            }
        }

        return result;
    }

    private static bool IsLegacyExcludedRoot(string normalizedRoot)
    {
        var localAppData = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
        if (string.IsNullOrWhiteSpace(localAppData))
        {
            return false;
        }

        string crashDumpsRoot;
        try
        {
            crashDumpsRoot = Path.TrimEndingDirectorySeparator(
                Path.GetFullPath(Path.Combine(localAppData, "CrashDumps")));
        }
        catch
        {
            return false;
        }

        return string.Equals(normalizedRoot, crashDumpsRoot, StringComparison.OrdinalIgnoreCase);
    }

    private static string NormalizeRoot(string? root)
    {
        if (string.IsNullOrWhiteSpace(root))
        {
            return string.Empty;
        }

        try
        {
            return Path.TrimEndingDirectorySeparator(Path.GetFullPath(root.Trim()));
        }
        catch
        {
            return string.Empty;
        }
    }

    private static string GetStatePath()
    {
        var localAppData = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
        return Path.Combine(localAppData, "TulliusCtdLogger", "dump-discovery.json");
    }
}
