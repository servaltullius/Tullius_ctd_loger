using System.Text.Json;

namespace SkyrimDiagDumpToolWinUI;

internal sealed record SavedAnalysis(string SummaryPath, AnalysisSummary Summary, bool NeedsReanalysis)
{
    public static SavedAnalysis? Read(
        string dumpPath,
        string outDir,
        DumpIdentityContract identity,
        Version? viewerVersion,
        string analyzerBuild,
        CancellationToken cancellationToken,
        DumpToolInvocationOptions? options = null,
        bool requireVerifiedReport = false)
    {
        // The writer publishes the identity family before updating the same-stem copy.
        var paths = new[]
        {
            NativeAnalyzerBridge.ResolveSummaryPath(outDir, identity),
            NativeAnalyzerBridge.ResolveSummaryPath(dumpPath, outDir),
        };
        var readAny = false;
        Exception? readError = null;
        foreach (var path in paths)
        {
            cancellationToken.ThrowIfCancellationRequested();
            if (!File.Exists(path))
            {
                continue;
            }
            AnalysisSummary summary;
            try
            {
                summary = AnalysisSummary.LoadFromSummaryFile(path);
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or JsonException or InvalidOperationException)
            {
                readError = ex;
                continue;
            }
            readAny = true;
            cancellationToken.ThrowIfCancellationRequested();
            if (summary.DumpIdentity != identity)
            {
                continue;
            }
            // Before v0.2.69 other fields the viewer relies on may also be missing.
            if (summary.QuickAnswer is null)
            {
                return null;
            }
            var needsReanalysis = summary.NeedsReanalysisFor(viewerVersion, analyzerBuild);
            if (!needsReanalysis && summary.SaveLoadHistoryFingerprint.Length != 0)
            {
                needsReanalysis = SaveLoadHistoryFingerprint.Compute(
                    Path.Combine(outDir, "crash_history.json"),
                    identity.Sha256) != summary.SaveLoadHistoryFingerprint;
            }
            if (!needsReanalysis && summary.FreezeHistoryPending)
                needsReanalysis = HistoryFingerprint.CanRetryFreeze(Path.Combine(outDir, "crash_history.json"));
            else if (!needsReanalysis && summary.FreezeGroupKey.Length != 0)
            {
                needsReanalysis = summary.FreezeCaptureUnix == 0 || summary.FreezeHistoryFingerprint.Length == 0 ||
                    HistoryFingerprint.Freeze(Path.Combine(outDir, "crash_history.json"),
                        summary.FreezeGroupKey, summary.FreezeCaptureUnix, identity.Sha256) != summary.FreezeHistoryFingerprint;
            }
            if (!needsReanalysis)
                needsReanalysis = summary.Inputs.Changed(dumpPath, outDir, options, cancellationToken);
            if (!needsReanalysis && requireVerifiedReport)
            {
                using var report = AnalysisFiles.OpenArtifact(
                    dumpPath, outDir, identity, summary, AnalysisArtifact.Report, cancellationToken);
                needsReanalysis = !summary.Files.HasArtifactHashes || report is null;
            }
            cancellationToken.ThrowIfCancellationRequested();
            return new SavedAnalysis(path, summary, needsReanalysis);
        }
        // On initial open the Helper may still be publishing. Let that caller retry.
        if (!readAny || readError is not null)
        {
            throw new IOException("No saved analysis could be read.", readError);
        }
        return null;
    }
}
