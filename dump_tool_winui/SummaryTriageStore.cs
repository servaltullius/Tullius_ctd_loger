using System.Diagnostics;
using System.Text.Json;
using System.Text.Json.Nodes;

namespace SkyrimDiagDumpToolWinUI;

internal static class SummaryTriageStore
{
    public static Task<TriageReview> SaveAsync(
        string summaryPath,
        string dumpPath,
        string outDir,
        TriageReview review,
        CancellationToken cancellationToken)
    {
        return SaveAsync(
            summaryPath,
            dumpPath,
            outDir,
            review,
            cancellationToken,
            AtomicFile.WriteAllTextAsync);
    }

    internal static Task<TriageReview> SaveAsync(
        string summaryPath,
        string dumpPath,
        string outDir,
        TriageReview review,
        CancellationToken cancellationToken,
        Func<string, string, CancellationToken, Task> writeSummaryMirrorAsync)
    {
        ArgumentNullException.ThrowIfNull(writeSummaryMirrorAsync);

        return Task.Run(async () =>
        {
            // Hash the dump once, before taking the output-family lock. The native
            // analyzer waits on the same lock with a bounded timeout, so hashing a
            // multi-GB dump while holding it can fail a concurrent reanalysis.
            DumpIdentityContract identity;
            using (var preflightDocument = JsonDocument.Parse(
                       await File.ReadAllTextAsync(summaryPath, cancellationToken).ConfigureAwait(false)))
            {
                identity = DumpIdentityContract.FromJson(preflightDocument.RootElement);
            }
            if (!await identity.MatchesFileAsync(dumpPath, cancellationToken).ConfigureAwait(false))
            {
                throw new InvalidDataException(
                    "The summary belongs to a different dump. Reanalyze this dump before saving review feedback.");
            }

            await using var outputFamilyLock = await AcquireOutputFamilyLockAsync(
                outDir,
                dumpPath,
                cancellationToken).ConfigureAwait(false);
            // Under the lock, parse once as JsonObject and confirm nothing moved
            // since the hash: the summary still describes the verified identity
            // and the dump keeps the size and FILETIME that were hashed.
            var jsonText = await File.ReadAllTextAsync(summaryPath, cancellationToken).ConfigureAwait(false);
            var rootNode = JsonNode.Parse(jsonText) as JsonObject
                ?? throw new InvalidDataException("Summary JSON root must be an object.");
            if (DumpIdentityContract.FromJson(rootNode) != identity ||
                !identity.MatchesFileMetadata(dumpPath))
            {
                throw new InvalidDataException(
                    "The summary or dump changed while the review was being saved. Reanalyze this dump before saving review feedback.");
            }

            var triageNode = rootNode["triage"] as JsonObject ?? new JsonObject();
            rootNode["triage"] = triageNode;

            var normalizedStatus = NormalizeReviewStatus(review.ReviewStatus);
            var reviewed = IsReviewed(review);
            if (normalizedStatus == TriageReview.UnreviewedStatus && reviewed)
            {
                normalizedStatus = "reviewed";
            }

            var verdict = review.Verdict.Trim();
            var actualCause = review.ActualCause.Trim();
            var groundTruthMod = review.GroundTruthMod.Trim();
            var notes = review.Notes.Trim();
            var reviewedAtUtc = reviewed
                ? DateTime.UtcNow.ToString("yyyy-MM-ddTHH:mm:ssZ")
                : string.Empty;

            triageNode["review_status"] = normalizedStatus;
            triageNode["reviewed"] = reviewed;
            triageNode["verdict"] = verdict;
            triageNode["actual_cause"] = actualCause;
            triageNode["ground_truth_mod"] = groundTruthMod;
            triageNode["notes"] = notes;
            triageNode["reviewed_at_utc"] = reviewedAtUtc;

            var savedReview = new TriageReview
            {
                ReviewStatus = normalizedStatus,
                Reviewed = reviewed,
                Verdict = verdict,
                ActualCause = actualCause,
                GroundTruthCause = ReadOptionalString(triageNode, "ground_truth_cause"),
                GroundTruthMod = groundTruthMod,
                SignatureMatched = ReadOptionalBool(triageNode, "signature_matched"),
                Reviewer = ReadOptionalString(triageNode, "reviewer"),
                ReviewedAtUtc = reviewedAtUtc,
                Notes = notes,
            };

            // The default encoder writes every non-ASCII character (and '+') as
            // \uXXXX, which turned the Korean text of a summary the analyzer wrote
            // as UTF-8 into escapes when a review was saved. The file is read as
            // JSON only, never put into HTML, so the relaxed encoder is safe.
            var options = new JsonSerializerOptions
            {
                WriteIndented = true,
                Encoder = System.Text.Encodings.Web.JavaScriptEncoder.UnsafeRelaxedJsonEscaping,
            };
            var stateNode = new JsonObject
            {
                ["schema"] = "skydiag.triage_state.v1",
                ["dump_identity"] = identity.ToJsonObject(),
                ["triage"] = triageNode.DeepClone(),
            };
            var statePath = identity.ResolveTriageStatePath(outDir);
            var previousStateExists = File.Exists(statePath);
            var previousStateText = previousStateExists
                ? await File.ReadAllTextAsync(statePath, cancellationToken).ConfigureAwait(false)
                : null;
            var stateText = stateNode.ToJsonString(options) + Environment.NewLine;
            var summaryMirrorText = rootNode.ToJsonString(options) + Environment.NewLine;

            // Cancel cleanly before the commit boundary; once the authoritative
            // state write begins, complete the commit pair and best-effort stem
            // mirror without reporting a post-commit cancellation as failure.
            cancellationToken.ThrowIfCancellationRequested();

            // The identity-bound state remains the analyzer's load authority. The
            // UI reports the operation as successful only after its summary mirror
            // is refreshed, so compensate the authoritative write if that mirror
            // fails instead of leaving a save that the UI reports as rejected.
            await AtomicFile.WriteAllTextAsync(
                statePath,
                stateText,
                CancellationToken.None).ConfigureAwait(false);
            try
            {
                await writeSummaryMirrorAsync(
                    summaryPath,
                    summaryMirrorText,
                    CancellationToken.None).ConfigureAwait(false);
            }
            catch (Exception mirrorException)
            {
                try
                {
                    await RestoreAuthoritativeStateAsync(
                        statePath,
                        stateText,
                        previousStateExists,
                        previousStateText).ConfigureAwait(false);
                }
                catch (Exception rollbackException)
                {
                    throw new IOException(
                        "The summary JSON mirror could not be updated, and the authoritative " +
                        "triage state could not be rolled back. The review may already be saved; " +
                        "reanalyze the dump before editing review feedback again.",
                        new AggregateException(mirrorException, rollbackException));
                }
                throw;
            }

            await MirrorToStemSummaryAsync(
                summaryPath,
                dumpPath,
                outDir,
                identity,
                triageNode,
                options,
                CancellationToken.None).ConfigureAwait(false);

            return savedReview;
        }, cancellationToken);
    }

    // The analyzer also writes <stem>_SkyrimDiagSummary.json in the output
    // folder, the file people open and share; the viewer edits the
    // identity-bound copy. Update the stem file too, but only while it still
    // describes this dump (another dump with the same file name shares that
    // path). Best effort: the identity-bound state is what the next analysis
    // reads back. The dump was already verified against `identity`, so the
    // stem file only has to carry the same identity record.
    private static async Task MirrorToStemSummaryAsync(
        string summaryPath,
        string dumpPath,
        string outDir,
        DumpIdentityContract identity,
        JsonObject triageNode,
        JsonSerializerOptions options,
        CancellationToken cancellationToken)
    {
        var stemSummaryPath = Path.Combine(
            outDir,
            Path.GetFileNameWithoutExtension(dumpPath) + "_SkyrimDiagSummary.json");
        if (!File.Exists(stemSummaryPath) ||
            string.Equals(
                Path.GetFullPath(stemSummaryPath),
                Path.GetFullPath(summaryPath),
                StringComparison.OrdinalIgnoreCase))
        {
            return;
        }

        try
        {
            var stemText = await File.ReadAllTextAsync(stemSummaryPath, cancellationToken).ConfigureAwait(false);
            if (JsonNode.Parse(stemText) is not JsonObject stemRoot)
            {
                return;
            }
            if (DumpIdentityContract.FromJson(stemRoot) != identity)
            {
                return;
            }
            stemRoot["triage"] = triageNode.DeepClone();
            await AtomicFile.WriteAllTextAsync(
                stemSummaryPath,
                stemRoot.ToJsonString(options) + Environment.NewLine,
                cancellationToken).ConfigureAwait(false);
        }
        catch (Exception ex) when (ex is not OperationCanceledException)
        {
            Debug.WriteLine($"Stem summary triage mirror skipped: {ex.GetType().Name}: {ex.Message}");
        }
    }

    private static string ReadOptionalString(JsonObject obj, string key)
    {
        if (obj[key] is JsonValue val && val.TryGetValue<string>(out var text))
        {
            return text;
        }
        return string.Empty;
    }

    private static bool ReadOptionalBool(JsonObject obj, string key)
    {
        if (obj[key] is JsonValue val && val.TryGetValue<bool>(out var flag))
        {
            return flag;
        }
        return false;
    }

    private static async Task RestoreAuthoritativeStateAsync(
        string statePath,
        string committedStateText,
        bool previousStateExists,
        string? previousStateText)
    {
        if (File.Exists(statePath))
        {
            var currentStateText = await File.ReadAllTextAsync(
                statePath,
                CancellationToken.None);
            if (!string.Equals(
                    currentStateText,
                    committedStateText,
                    StringComparison.Ordinal))
            {
                throw new IOException(
                    "The authoritative triage state changed concurrently; rollback was not attempted.");
            }
        }
        else if (!previousStateExists)
        {
            return;
        }

        if (previousStateExists)
        {
            await AtomicFile.WriteAllTextAsync(
                statePath,
                previousStateText
                    ?? throw new InvalidDataException("The previous triage state snapshot is missing."),
                CancellationToken.None);
            return;
        }

        File.Delete(statePath);
    }

    private static async Task<FileStream> AcquireOutputFamilyLockAsync(
        string outDir,
        string dumpPath,
        CancellationToken cancellationToken)
    {
        var lockDirectory = Path.Combine(outDir, ".skydiag-locks");
        Directory.CreateDirectory(lockDirectory);
        var dumpStem = Path.GetFileNameWithoutExtension(dumpPath);
        if (string.IsNullOrWhiteSpace(dumpStem))
        {
            throw new InvalidDataException("The dump path has no filename stem.");
        }

        var lockPath = Path.Combine(lockDirectory, dumpStem + ".lock");
        var elapsed = Stopwatch.StartNew();
        IOException? lastContention = null;
        while (elapsed.Elapsed < TimeSpan.FromSeconds(30))
        {
            cancellationToken.ThrowIfCancellationRequested();
            try
            {
                return new FileStream(
                    lockPath,
                    FileMode.OpenOrCreate,
                    FileAccess.ReadWrite,
                    FileShare.None,
                    1,
                    FileOptions.Asynchronous);
            }
            catch (IOException ex) when (IsLockContention(ex))
            {
                lastContention = ex;
                await Task.Delay(TimeSpan.FromMilliseconds(25), cancellationToken);
            }
        }

        throw new IOException(
            "Timed out waiting for another analysis to publish this dump output family.",
            lastContention);
    }

    private static bool IsLockContention(IOException exception)
    {
        var windowsError = exception.HResult & 0xffff;
        return windowsError is 32 or 33;
    }

    public static bool HasReviewContent(TriageReview review)
    {
        return !string.IsNullOrWhiteSpace(review.GroundTruthMod) ||
               !string.IsNullOrWhiteSpace(review.ActualCause) ||
               !string.IsNullOrWhiteSpace(review.Verdict) ||
               !string.IsNullOrWhiteSpace(review.Notes);
    }

    public static bool IsReviewed(TriageReview review)
    {
        return NormalizeReviewStatus(review.ReviewStatus) != TriageReview.UnreviewedStatus ||
               review.Reviewed ||
               HasReviewContent(review);
    }

    public static string NormalizeReviewStatus(string? reviewStatus)
    {
        var normalized = (reviewStatus ?? string.Empty).Trim().ToLowerInvariant();
        return normalized switch
        {
            "reviewed" => "reviewed",
            "confirmed" => "confirmed",
            "triaged" => "triaged",
            "done" => "done",
            _ => TriageReview.UnreviewedStatus,
        };
    }
}
