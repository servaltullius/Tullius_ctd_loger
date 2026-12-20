using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text;

namespace SkyrimDiagDumpToolWinUI;

internal static class NativeAnalyzerBridge
{
    private const string NativeDllName = "SkyrimDiagDumpToolNative.dll";
    public const int UserCanceledExitCode = 1223;

    [DllImport(NativeDllName, CallingConvention = CallingConvention.StdCall, CharSet = CharSet.Unicode, EntryPoint = "SkyrimDiagAnalyzeDumpW")]
    private static extern int SkyrimDiagAnalyzeDumpW(
        string dumpPath,
        string outDir,
        string? languageToken,
        int debug,
        StringBuilder errorBuf,
        int errorBufChars);

    [DllImport(NativeDllName, CallingConvention = CallingConvention.StdCall, EntryPoint = "SkyrimDiagAnalyzerBuild")]
    private static extern IntPtr SkyrimDiagAnalyzerBuild();

    private static readonly Lazy<string> LoadedAnalyzerBuild = new(() =>
    {
        try
        {
            return Marshal.PtrToStringUTF8(SkyrimDiagAnalyzerBuild()) ?? string.Empty;
        }
        catch (Exception ex)
        {
            // Any failure: Lazy would keep throwing it, and every saved
            // analysis would be redone each time it is opened.
            Debug.WriteLine($"Analyzer build lookup failed: {ex.GetType().Name}: {ex.Message}");
            return string.Empty;
        }
    });

    // The analyzer_build that this viewer's analyzer writes to summaries, from
    // the DLL itself so both always agree; empty when it cannot be read.
    public static string AnalyzerBuild => LoadedAnalyzerBuild.Value;

    public static string? ResolveNativeAnalyzerPath()
    {
        var baseDir = AppContext.BaseDirectory;
        var candidates = new[]
        {
            Path.Combine(baseDir, NativeDllName),
            Path.Combine(baseDir, "..", NativeDllName),
        };

        foreach (var candidate in candidates)
        {
            var full = Path.GetFullPath(candidate);
            if (File.Exists(full))
            {
                return full;
            }
        }
        return null;
    }

    public static string ResolveOutputDirectory(string dumpPath, string? preferredOutDir)
    {
        if (!string.IsNullOrWhiteSpace(preferredOutDir))
        {
            return Path.GetFullPath(preferredOutDir);
        }

        var parent = Path.GetDirectoryName(dumpPath);
        return string.IsNullOrWhiteSpace(parent) ? AppContext.BaseDirectory : parent;
    }

    public static string ResolveSummaryPath(string dumpPath, string outDir)
    {
        var stem = Path.GetFileNameWithoutExtension(dumpPath);
        return Path.Combine(outDir, stem + "_SkyrimDiagSummary.json");
    }

    public static string ResolveSummaryPath(string outDir, DumpIdentityContract identity) =>
        Path.Combine(identity.ResolveArtifactDirectory(outDir), "Summary.json");

    public static string ResolveReportPath(string dumpPath, string outDir)
    {
        var stem = Path.GetFileNameWithoutExtension(dumpPath);
        return Path.Combine(outDir, stem + "_SkyrimDiagReport.txt");
    }

    public static string ResolveReportPath(string outDir, DumpIdentityContract identity) =>
        Path.Combine(identity.ResolveArtifactDirectory(outDir), "Report.txt");

    public static string ResolveBlackboxPath(string dumpPath, string outDir)
    {
        var stem = Path.GetFileNameWithoutExtension(dumpPath);
        return Path.Combine(outDir, stem + "_SkyrimDiagBlackbox.jsonl");
    }

    public static string ResolveBlackboxPath(string outDir, DumpIdentityContract identity) =>
        Path.Combine(identity.ResolveArtifactDirectory(outDir), "Blackbox.jsonl");

    public static string ResolveWctPath(string dumpPath, string outDir)
    {
        var stem = Path.GetFileNameWithoutExtension(dumpPath);
        return Path.Combine(outDir, stem + "_SkyrimDiagWct.json");
    }

    public static string ResolveWctPath(string outDir, DumpIdentityContract identity) =>
        Path.Combine(identity.ResolveArtifactDirectory(outDir), "Wct.json");

    // The helper owns this CLI. The viewer may wait or stop waiting, but
    // must not kill its analysis or race it to publish the same dump.
    public static async Task<bool> WaitForHelperAnalysisAsync(int pid, CancellationToken cancellationToken)
    {
        cancellationToken.ThrowIfCancellationRequested();
        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        timeout.CancelAfter(TimeSpan.FromMinutes(2));
        try
        {
            using var process = Process.GetProcessById(pid);
            if (pid != Environment.ProcessId && !process.HasExited &&
                (string.Equals(process.ProcessName, "SkyrimDiagDumpToolCli", StringComparison.OrdinalIgnoreCase) ||
                 string.Equals(process.ProcessName, "SkyrimDiagDumpToolWinUI", StringComparison.OrdinalIgnoreCase)))
                await process.WaitForExitAsync(timeout.Token).ConfigureAwait(false);
            return true;
        }
        catch (Exception ex) when (ex is ArgumentException or InvalidOperationException)
        {
            return true; // Exited before we could attach.
        }
        catch (OperationCanceledException) when (!cancellationToken.IsCancellationRequested)
        {
            return false;
        }
        catch (System.ComponentModel.Win32Exception)
        {
            return false; // Cannot establish that the CLI has exited.
        }
    }

    public static async Task<(int exitCode, string error)> RunAnalyzeAsync(
        DumpToolInvocationOptions options,
        CancellationToken cancellationToken)
    {
        if (string.IsNullOrWhiteSpace(options.DumpPath))
        {
            return (2, "dump path is empty");
        }

        var dumpPath = Path.GetFullPath(options.DumpPath);
        if (!File.Exists(dumpPath))
        {
            return (2, "dump file not found: " + dumpPath);
        }

        var outDir = ResolveOutputDirectory(dumpPath, options.OutDir);
        Directory.CreateDirectory(outDir);

        if (cancellationToken.IsCancellationRequested)
        {
            return (UserCanceledExitCode, "analysis canceled");
        }

        if (!options.Headless)
        {
            return await RunAnalyzeOutOfProcessAsync(options, dumpPath, outDir, cancellationToken);
        }

        return await RunAnalyzeInProcessAsync(options, dumpPath, outDir, cancellationToken);
    }

    private static async Task<(int exitCode, string error)> RunAnalyzeOutOfProcessAsync(
        DumpToolInvocationOptions options,
        string dumpPath,
        string outDir,
        CancellationToken cancellationToken)
    {
        var hostPath = ResolveHeadlessHostPath();
        if (string.IsNullOrWhiteSpace(hostPath) || !File.Exists(hostPath))
        {
            return await RunAnalyzeInProcessAsync(options, dumpPath, outDir, cancellationToken);
        }

        var startInfo = new ProcessStartInfo
        {
            FileName = hostPath,
            UseShellExecute = false,
            CreateNoWindow = true,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            WorkingDirectory = Path.GetDirectoryName(hostPath) ?? AppContext.BaseDirectory,
        };

        startInfo.ArgumentList.Add("--headless");
        startInfo.ArgumentList.Add("--out-dir");
        startInfo.ArgumentList.Add(outDir);

        if (!string.IsNullOrWhiteSpace(options.Language))
        {
            startInfo.ArgumentList.Add("--lang");
            startInfo.ArgumentList.Add(options.Language!);
        }
        if (options.Debug)
        {
            startInfo.ArgumentList.Add("--debug");
        }
        if (options.AllowOnlineSymbols is bool allowOnlineSymbols)
        {
            startInfo.ArgumentList.Add(allowOnlineSymbols ? "--allow-online-symbols" : "--no-online-symbols");
        }
        startInfo.ArgumentList.Add(dumpPath);

        using var process = new Process
        {
            StartInfo = startInfo,
        };

        try
        {
            if (!process.Start())
            {
                return (6, "Failed to start headless analysis host.");
            }

            var stderrTask = process.StandardError.ReadToEndAsync();
            var stdoutTask = process.StandardOutput.ReadToEndAsync();

            using var registration = cancellationToken.Register(() =>
            {
                try
                {
                    if (!process.HasExited)
                    {
                        process.Kill(entireProcessTree: true);
                    }
                }
                catch (Exception ex)
                {
                    Debug.WriteLine($"Process kill on cancel failed: {ex.GetType().Name}: {ex.Message}");
                }
            });

            try
            {
                await process.WaitForExitAsync(cancellationToken);
            }
            catch (OperationCanceledException)
            {
                try
                {
                    if (!process.HasExited)
                    {
                        process.Kill(entireProcessTree: true);
                    }
                }
                catch (Exception ex)
                {
                    Debug.WriteLine($"Process kill after cancel failed: {ex.GetType().Name}: {ex.Message}");
                }
                await process.WaitForExitAsync(CancellationToken.None);
                _ = await stderrTask;
                _ = await stdoutTask;
                return (UserCanceledExitCode, "analysis canceled");
            }

            var stderr = (await stderrTask).Trim();
            var stdout = (await stdoutTask).Trim();
            var message = !string.IsNullOrWhiteSpace(stderr) ? stderr : stdout;
            return (process.ExitCode, message);
        }
        catch (OperationCanceledException)
        {
            return (UserCanceledExitCode, "analysis canceled");
        }
        catch (Exception ex)
        {
            return (6, "Headless process execution failed: " + ex.Message);
        }
    }

    private static async Task<(int exitCode, string error)> RunAnalyzeInProcessAsync(
        DumpToolInvocationOptions options,
        string dumpPath,
        string outDir,
        CancellationToken cancellationToken)
    {
        try
        {
            return await Task.Run(() =>
            {
                cancellationToken.ThrowIfCancellationRequested();
                var err = new StringBuilder(4096);
                var previous = Environment.GetEnvironmentVariable("SKYRIMDIAG_ALLOW_ONLINE_SYMBOLS");
                // Only an explicit flag overrides the variable; without one the
                // analyzer follows the user's setting, as the CLI does.
                if (options.AllowOnlineSymbols is bool allowOnlineSymbols)
                {
                    Environment.SetEnvironmentVariable(
                        "SKYRIMDIAG_ALLOW_ONLINE_SYMBOLS",
                        allowOnlineSymbols ? "1" : "0");
                }
                try
                {
                    var rc = SkyrimDiagAnalyzeDumpW(
                        dumpPath,
                        outDir,
                        options.Language,
                        options.Debug ? 1 : 0,
                        err,
                        err.Capacity);
                    return (rc, err.ToString());
                }
                finally
                {
                    Environment.SetEnvironmentVariable("SKYRIMDIAG_ALLOW_ONLINE_SYMBOLS", previous);
                }
            }, cancellationToken);
        }
        catch (OperationCanceledException)
        {
            return (UserCanceledExitCode, "analysis canceled");
        }
        catch (DllNotFoundException ex)
        {
            return (5, NativeDllName + " was not found: " + ex.Message);
        }
        catch (EntryPointNotFoundException ex)
        {
            return (5, "Native entry point SkyrimDiagAnalyzeDumpW was not found: " + ex.Message);
        }
        catch (Exception ex)
        {
            return (6, DescribeNativeException(ex, dumpPath, outDir));
        }
    }

    // Names the exception log only when it was written.
    internal static string DescribeNativeException(Exception ex, string dumpPath, string outDir)
    {
        var details = $"{ex.GetType().FullName} (0x{ex.HResult:X8}): {ex.Message}";
        var logPath = Path.Combine(
            outDir,
            Path.GetFileNameWithoutExtension(dumpPath) + "_SkyrimDiagNativeException.log");
        try
        {
            File.WriteAllText(logPath, ex.ToString());
        }
        catch (Exception writeEx)
        {
            Debug.WriteLine($"Best-effort native exception log write failed: {writeEx.GetType().Name}: {writeEx.Message}");
            return details;
        }
        return details + "\nLog: " + logPath;
    }

    private static string? ResolveHeadlessHostPath()
    {
        var processPath = Environment.ProcessPath;
        if (!string.IsNullOrWhiteSpace(processPath))
        {
            return processPath;
        }

        var candidate = Path.Combine(AppContext.BaseDirectory, "SkyrimDiagDumpToolWinUI.exe");
        return File.Exists(candidate) ? candidate : null;
    }
}
