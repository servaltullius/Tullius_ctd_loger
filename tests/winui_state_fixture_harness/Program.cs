using System.Text.Json;
using System.Text.Json.Nodes;
using SkyrimDiagDumpToolWinUI;

internal static partial class Program
{
    private static async Task<int> Main()
    {
        var root = Path.Combine(
            Path.GetTempPath(),
            "SkyrimDiagWinUIStateTests-" + Guid.NewGuid().ToString("N"));
        try
        {
            var aDir = Path.Combine(root, "a");
            var bDir = Path.Combine(root, "b");
            var outDir = Path.Combine(root, "out");
            Directory.CreateDirectory(aDir);
            Directory.CreateDirectory(bDir);
            Directory.CreateDirectory(outDir);

            var dumpA = Path.Combine(aDir, "SameStem.dmp");
            var dumpB = Path.Combine(bDir, "SameStem.dmp");
            var dumpAWithDifferentFileTime = Path.Combine(bDir, "SameBytesDifferentFileTime.dmp");
            await File.WriteAllBytesAsync(dumpA, Enumerable.Repeat((byte)0x41, 4096).ToArray());
            // The viewer also looks for Crash Logger logs in the real Documents folder.
            // Far from the time of any log there, or a game crash minutes ago fails the checks.
            File.SetLastWriteTimeUtc(dumpA, new DateTime(2004, 1, 2, 3, 4, 5, DateTimeKind.Utc));
            await File.WriteAllBytesAsync(dumpB, Enumerable.Repeat((byte)0x42, 4096).ToArray());
            File.Copy(dumpA, dumpAWithDifferentFileTime);
            File.SetLastWriteTimeUtc(
                dumpAWithDifferentFileTime,
                File.GetLastWriteTimeUtc(dumpA).AddSeconds(2));

            var identityA = await DumpIdentityContract.ComputeAsync(dumpA, CancellationToken.None);
            var identityB = await DumpIdentityContract.ComputeAsync(dumpB, CancellationToken.None);
            var identityAWithDifferentFileTime =
                await DumpIdentityContract.ComputeAsync(dumpAWithDifferentFileTime, CancellationToken.None);
            Require(identityA.IsValid && identityB.IsValid, "identities must be valid");
            Require(identityA.Sha256 != identityB.Sha256, "same-stem dumps must have distinct hashes");
            Require(
                identityA.Sha256 == identityAWithDifferentFileTime.Sha256 &&
                identityA.LastWriteTimeUtc100ns != identityAWithDifferentFileTime.LastWriteTimeUtc100ns,
                "fixture must isolate identical bytes by FILETIME too");
            Require(
                identityA.ResolveArtifactDirectory(outDir) !=
                    identityAWithDifferentFileTime.ResolveArtifactDirectory(outDir),
                "artifact storage key must include SHA256, size, and FILETIME");
            Require(
                identityA.ResolveTriageStatePath(outDir) !=
                    identityAWithDifferentFileTime.ResolveTriageStatePath(outDir),
                "triage storage key must include SHA256, size, and FILETIME");

            Require(identityA.MatchesFileMetadata(dumpA), "hashed identity must match its unchanged dump metadata");
            Require(
                !identityA.MatchesFileMetadata(dumpAWithDifferentFileTime),
                "metadata re-check must reject a dump with another FILETIME");

            var summaryPathA = Path.Combine(identityA.ResolveArtifactDirectory(outDir), "Summary.json");
            var summaryPathB = Path.Combine(identityB.ResolveArtifactDirectory(outDir), "Summary.json");
            await AtomicFile.WriteAllTextAsync(
                summaryPathA,
                BuildSummary(identityA),
                CancellationToken.None);
            var reviewA = new TriageReview
            {
                ReviewStatus = "confirmed",
                Reviewed = true,
                Verdict = "A verdict",
                ActualCause = "A cause",
                GroundTruthMod = "A.esp",
                Notes = "A notes",
            };
            var savedReviewA = await SummaryTriageStore.SaveAsync(
                summaryPathA,
                dumpA,
                outDir,
                reviewA,
                CancellationToken.None);
            Require(
                savedReviewA.ReviewStatus == "confirmed" &&
                savedReviewA.Reviewed &&
                savedReviewA.GroundTruthMod == "A.esp" &&
                !string.IsNullOrWhiteSpace(savedReviewA.ReviewedAtUtc),
                "SaveAsync must return the normalized committed triage review");

            var stateA = identityA.ResolveTriageStatePath(outDir);
            Require(File.Exists(stateA), "identity A state must exist");
            Require((await File.ReadAllTextAsync(stateA)).Contains("A.esp"), "identity A state lost its review");
            Require(
                File.Exists(Path.Combine(outDir, ".skydiag-locks", "SameStem.lock")),
                "triage save must use the same per-stem output-family lock as the native writer");

            var summaryBeforeMirrorFailure = await File.ReadAllTextAsync(summaryPathA);
            var stateBeforeMirrorFailure = await File.ReadAllTextAsync(stateA);
            var replacementReviewA = new TriageReview
            {
                ReviewStatus = "confirmed",
                Reviewed = true,
                Verdict = "replacement verdict",
                ActualCause = "replacement cause",
                GroundTruthMod = "Replacement.esp",
                Notes = "replacement notes",
            };
            var mirrorWriteAttempted = false;
            var mirrorFailureObserved = false;
            try
            {
                await SummaryTriageStore.SaveAsync(
                    summaryPathA,
                    dumpA,
                    outDir,
                    replacementReviewA,
                    CancellationToken.None,
                    async (mirrorPath, _, cancellationToken) =>
                    {
                        mirrorWriteAttempted = true;
                        Require(mirrorPath == summaryPathA, "unexpected summary mirror path");
                        var committedState = await File.ReadAllTextAsync(
                            stateA,
                            cancellationToken);
                        Require(
                            committedState.Contains("Replacement.esp"),
                            "authoritative state write must precede the forced mirror failure");
                        throw new IOException("forced summary mirror write failure");
                    });
            }
            catch (IOException ex) when (ex.Message.Contains("forced summary mirror write failure"))
            {
                mirrorFailureObserved = true;
            }
            Require(mirrorWriteAttempted, "summary mirror writer was not invoked");
            Require(mirrorFailureObserved, "forced summary mirror failure was not reported");
            Require(
                await File.ReadAllTextAsync(stateA) == stateBeforeMirrorFailure,
                "failed summary mirror write left the new authoritative state committed");
            Require(
                await File.ReadAllTextAsync(summaryPathA) == summaryBeforeMirrorFailure,
                "failed summary mirror write changed the summary mirror");

            // Simulate analyzer publication for a different dump with the same
            // stem. Both authoritative summary families must coexist.
            await AtomicFile.WriteAllTextAsync(
                summaryPathB,
                BuildSummary(identityB),
                CancellationToken.None);
            var loadedA = AnalysisSummary.LoadFromSummaryFile(summaryPathA);
            var loadedB = AnalysisSummary.LoadFromSummaryFile(summaryPathB);
            Require(loadedA.DumpIdentity == identityA, "summary A was overwritten");
            Require(loadedA.Triage.GroundTruthMod == "A.esp", "summary A lost its review");
            Require(loadedB.DumpIdentity == identityB, "summary B must identify dump B");
            Require(!loadedB.Triage.Reviewed, "dump B must not inherit dump A review");
            Require(string.IsNullOrEmpty(loadedB.Triage.GroundTruthMod), "dump B inherited dump A ground truth");

            var mismatchRejected = false;
            try
            {
                await SummaryTriageStore.SaveAsync(
                    summaryPathB,
                    dumpA,
                    outDir,
                    reviewA,
                    CancellationToken.None);
            }
            catch (InvalidDataException)
            {
                mismatchRejected = true;
            }
            Require(mismatchRejected, "saving a review through a mismatched canonical summary must fail");

            var reviewB = new TriageReview
            {
                ReviewStatus = "reviewed",
                Reviewed = true,
                Verdict = "B verdict",
                ActualCause = "B cause",
                GroundTruthMod = "B.esp",
            };
            await SummaryTriageStore.SaveAsync(
                summaryPathB,
                dumpB,
                outDir,
                reviewB,
                CancellationToken.None);
            var stateB = identityB.ResolveTriageStatePath(outDir);
            Require(File.Exists(stateB), "identity B state must exist");
            Require(stateA != stateB, "triage state paths must be identity-isolated");
            Require((await File.ReadAllTextAsync(stateA)).Contains("A.esp"), "dump B overwrote dump A state");
            Require((await File.ReadAllTextAsync(stateB)).Contains("B.esp"), "dump B state was not saved");

            // The stem summary next to the dump output gets the review when it
            // describes the same dump, and is left alone when it does not.
            var cDir = Path.Combine(root, "c");
            Directory.CreateDirectory(cDir);
            var dumpC = Path.Combine(cDir, "Unique.dmp");
            await File.WriteAllBytesAsync(dumpC, Enumerable.Repeat((byte)0x43, 4096).ToArray());
            var identityC = await DumpIdentityContract.ComputeAsync(dumpC, CancellationToken.None);
            var summaryPathC = Path.Combine(identityC.ResolveArtifactDirectory(outDir), "Summary.json");
            var stemSummaryC = Path.Combine(outDir, "Unique_SkyrimDiagSummary.json");
            await AtomicFile.WriteAllTextAsync(summaryPathC, BuildSummary(identityC), CancellationToken.None);
            await AtomicFile.WriteAllTextAsync(stemSummaryC, BuildSummary(identityC), CancellationToken.None);
            await SummaryTriageStore.SaveAsync(
                summaryPathC,
                dumpC,
                outDir,
                new TriageReview { ReviewStatus = "confirmed", Reviewed = true, GroundTruthMod = "C.esp" },
                CancellationToken.None);
            Require(
                AnalysisSummary.LoadFromSummaryFile(stemSummaryC).Triage.GroundTruthMod == "C.esp",
                "the stem summary of the same dump must get the review");

            var stemSummaryOfB = Path.Combine(outDir, "SameStem_SkyrimDiagSummary.json");
            await AtomicFile.WriteAllTextAsync(stemSummaryOfB, BuildSummary(identityB), CancellationToken.None);
            var stemOfBBefore = await File.ReadAllTextAsync(stemSummaryOfB);
            await SummaryTriageStore.SaveAsync(summaryPathA, dumpA, outDir, reviewA, CancellationToken.None);
            Require(
                await File.ReadAllTextAsync(stemSummaryOfB) == stemOfBBefore,
                "a stem summary of another dump with the same name must be left alone");

            var discoveryPath = Path.Combine(root, "dump-discovery.json");
            var discoveryA = new DumpDiscoveryState
            {
                RegisteredRoots = new List<string> { aDir },
            };
            await DumpDiscoveryStore.SaveToPathAsync(
                discoveryA,
                discoveryPath,
                CancellationToken.None);
            var authoritativeDiscovery = await File.ReadAllTextAsync(discoveryPath);
            var discoveryB = new DumpDiscoveryState
            {
                RegisteredRoots = new List<string> { bDir },
            };
            using (var canceled = new CancellationTokenSource())
            {
                canceled.Cancel();
                var canceledWriteObserved = false;
                try
                {
                    await DumpDiscoveryStore.SaveToPathAsync(
                        discoveryB,
                        discoveryPath,
                        canceled.Token);
                }
                catch (OperationCanceledException)
                {
                    canceledWriteObserved = true;
                }
                Require(canceledWriteObserved, "canceled discovery-state write must fail");
            }
            Require(
                await File.ReadAllTextAsync(discoveryPath) == authoritativeDiscovery,
                "failed discovery-state write destroyed the previous authoritative file");
            // Two viewers start from the same snapshot. The second one's change
            // must be applied to the file as it is now, not to its snapshot.
            var staleSnapshot = DumpDiscoveryStore.LoadFromPath(discoveryPath);
            await DumpDiscoveryStore.UpdateAtPathAsync(
                discoveryPath,
                state => DumpDiscoveryStore.AddRegisteredRoot(state, bDir),
                CancellationToken.None);
            Require(
                staleSnapshot.RegisteredRoots.Count == 1,
                "fixture snapshot must predate the other viewer's change");
            var merged = await DumpDiscoveryStore.UpdateAtPathAsync(
                discoveryPath,
                state => DumpDiscoveryStore.PromoteLearnedRoot(state, cDir),
                CancellationToken.None);
            var reloaded = DumpDiscoveryStore.LoadFromPath(discoveryPath);
            Require(
                reloaded.RegisteredRoots.Contains(Path.GetFullPath(aDir), StringComparer.OrdinalIgnoreCase) &&
                reloaded.RegisteredRoots.Contains(Path.GetFullPath(bDir), StringComparer.OrdinalIgnoreCase),
                "a discovery update dropped a folder another viewer registered");
            Require(
                reloaded.LearnedRoots.Contains(Path.GetFullPath(cDir), StringComparer.OrdinalIgnoreCase),
                "a discovery update lost its own change");
            Require(
                merged.RegisteredRoots.SequenceEqual(reloaded.RegisteredRoots) &&
                merged.LearnedRoots.SequenceEqual(reloaded.LearnedRoots),
                "a discovery update must return the state it saved");

            // A state file that does not parse is not saved over with an
            // empty list: the update fails and the file keeps its folders.
            var corruptDiscovery = "{ \"RegisteredRoots\": [ " + Environment.NewLine;
            await File.WriteAllTextAsync(discoveryPath, corruptDiscovery);
            var corruptUpdateFailed = false;
            try
            {
                await DumpDiscoveryStore.UpdateAtPathAsync(
                    discoveryPath,
                    state => DumpDiscoveryStore.PromoteLearnedRoot(state, cDir),
                    CancellationToken.None);
            }
            catch (JsonException)
            {
                corruptUpdateFailed = true;
            }
            Require(corruptUpdateFailed, "a discovery update over an unreadable state file must fail");
            Require(
                await File.ReadAllTextAsync(discoveryPath) == corruptDiscovery,
                "a failed discovery update must leave the state file alone");

            // A missing file is an empty state.
            File.Delete(discoveryPath);
            var fromMissing = await DumpDiscoveryStore.UpdateAtPathAsync(
                discoveryPath,
                state => DumpDiscoveryStore.AddRegisteredRoot(state, aDir),
                CancellationToken.None);
            Require(
                fromMissing.RegisteredRoots.Count == 1 && fromMissing.LearnedRoots.Count == 0,
                "a discovery update without a state file starts from an empty state");

            // No-op update with identical ordered roots skips rewriting the file,
            // while an order change (MRU promotion) persists the new order.
            var sentinelTime = new DateTime(2020, 1, 2, 3, 4, 5, DateTimeKind.Utc);
            File.SetLastWriteTimeUtc(discoveryPath, sentinelTime);
            await DumpDiscoveryStore.UpdateAtPathAsync(
                discoveryPath,
                state => DumpDiscoveryStore.AddRegisteredRoot(state, aDir),
                CancellationToken.None);
            Require(
                File.GetLastWriteTimeUtc(discoveryPath) == sentinelTime,
                "no-op discovery update must skip redundant disk write");

            await DumpDiscoveryStore.UpdateAtPathAsync(
                discoveryPath,
                state => DumpDiscoveryStore.AddRegisteredRoot(state, bDir),
                CancellationToken.None);
            File.SetLastWriteTimeUtc(discoveryPath, sentinelTime);
            var reordered = await DumpDiscoveryStore.UpdateAtPathAsync(
                discoveryPath,
                state => DumpDiscoveryStore.AddRegisteredRoot(state, aDir),
                CancellationToken.None);
            Require(
                File.GetLastWriteTimeUtc(discoveryPath) != sentinelTime &&
                string.Equals(reordered.RegisteredRoots[0], Path.GetFullPath(aDir), StringComparison.OrdinalIgnoreCase),
                "reordering registered roots must still persist to disk");

            // Drive roots (e.g. "C:\") must keep their trailing separator rather
            // than turning into drive-relative paths ("C:").
            var driveRoot = Path.GetPathRoot(root)!;
            var withDriveRoot = DumpDiscoveryStore.AddRegisteredRoot(new DumpDiscoveryState(), driveRoot);
            Require(
                withDriveRoot.RegisteredRoots.Count == 1 &&
                string.Equals(withDriveRoot.RegisteredRoots[0], driveRoot, StringComparison.OrdinalIgnoreCase) &&
                Path.EndsInDirectorySeparator(withDriveRoot.RegisteredRoots[0]),
                "NormalizeRoot must preserve the trailing separator on a drive root");

            Require(
                !Directory.EnumerateFiles(root, "*.tmp.*", SearchOption.AllDirectories).Any(),
                "atomic writes left temporary files behind");

            await CheckReanalysisByAnalyzerVersion(root, identityA);
            await CheckSavedAnalysisSelection(root, dumpA, identityA, identityB);
            await CheckAnalysisInputs(root);
            await CheckVerifiedArtifacts(root, dumpA, identityA, identityB);
            await CheckHelperAnalysisOptions();
            await CheckSaveLoadHistoryFingerprint(root, identityA);
            CheckIniTextDecoding();
            CheckLegacyLayoutFlags();
            CheckRawDataEmptyText();
            await CheckDetailedDiagnosticsClipboardText(root, identityA);
            await CheckPathRedactionApplied(root, identityA);

            await CheckAdvancedArtifactIdentityAndTailParsing(root, dumpA, dumpB, identityA);
            await CheckCrashLoggerLogPathResolution(root);
            await CheckCrashLoggerLogPathExtensions(root);
            CheckNativeExceptionDetails(root);
            CheckBootstrapLogSize();
            await CheckSecondFaultAndHelperLogResolution(root);
            await CheckLateHelperLogWatch(root);
            await CheckCrashShareWithHangBucket(root);
            await CheckDumpIdentityReuseAndSharedRead(root);
            await CheckRecentDumpsDefaultCapIncludesMoreThanTwelve(root);
            await CheckProcessExitPresentation(root);
            await CheckOtherProcessPresentation(root);
            await CheckMainThreadWaiterPresentation(root, identityA);
            CheckPlainDetails(root, identityA);

            Console.WriteLine("winui_state_fixture_harness: OK");
            return 0;
        }
        finally
        {
            try
            {
                Directory.Delete(root, recursive: true);
            }
            catch
            {
            }
        }
    }

    // A saved summary is reused only when the analyzer that wrote it is not
    // older than the viewer, and is the viewer's own build when the version is
    // the same; one without analyzer_version or without a quick answer is
    // analyzed again.
    private static async Task CheckReanalysisByAnalyzerVersion(string root, DumpIdentityContract identity)
    {
        async Task<AnalysisSummary> Load(string? analyzerVersion, bool withQuickAnswer, string? analyzerBuild = "rc3")
        {
            var node = JsonNode.Parse(BuildSummary(identity))!.AsObject();
            if (analyzerVersion is not null)
            {
                node["analyzer_version"] = analyzerVersion;
            }
            if (analyzerBuild is not null)
            {
                node["analyzer_build"] = analyzerBuild;
            }
            if (withQuickAnswer)
            {
                node["quick_answer"] = new JsonObject
                {
                    ["kind"] = "crash",
                    ["headline"] = "The game crashed to desktop (CTD).",
                };
            }
            var dir = Path.Combine(root, "reanalysis");
            Directory.CreateDirectory(dir);
            var path = Path.Combine(dir, Guid.NewGuid().ToString("N") + ".json");
            await AtomicFile.WriteAllTextAsync(path, node.ToJsonString(), CancellationToken.None);
            return AnalysisSummary.LoadFromSummaryFile(path);
        }

        var viewer = new Version(0, 2, 71, 0);  // AssemblyVersion is the product version + ".0"
        Require((await Load("0.2.71", true)).AnalyzerVersion == "0.2.71", "analyzer_version is read");
        Require((await Load("0.2.71", true)).AnalyzerBuild == "rc3", "analyzer_build is read");
        Require(!(await Load("0.2.71", true)).NeedsReanalysisFor(viewer, "rc3"), "the same version and build is reused");
        Require((await Load("0.2.71", true)).NeedsReanalysisFor(viewer, "rc4"), "another build of the same version: analyzed again");
        Require((await Load("0.2.71", true, null)).NeedsReanalysisFor(viewer, "rc3"),
            "the same version without analyzer_build (v0.2.82-rc2 and earlier): analyzed again");
        Require(!(await Load("0.2.71", true)).NeedsReanalysisFor(viewer, ""), "no own build: only the version decides");
        Require(!(await Load("0.2.72", true)).NeedsReanalysisFor(viewer, "rc4"),
            "a newer analyzer's summary is reused, whatever its build");
        Require((await Load("0.2.70", true)).NeedsReanalysisFor(viewer, "rc3"), "an older analyzer's summary is analyzed again");
        Require((await Load("0.2.9", true)).NeedsReanalysisFor(new Version(0, 2, 10, 0), "rc3"),
            "versions compare as numbers, not text");
        Require((await Load(null, true)).NeedsReanalysisFor(viewer, "rc3"), "no analyzer_version: analyzed again");
        Require((await Load("not a version", true)).NeedsReanalysisFor(viewer, "rc3"), "an unreadable version: analyzed again");
        Require((await Load("0.2.71", false)).NeedsReanalysisFor(viewer, "rc3"), "no quick answer: analyzed again");
        Require(!(await Load(null, true)).NeedsReanalysisFor(null, "rc4"), "no viewer version: only the quick answer decides");
    }

    private static async Task CheckSavedAnalysisSelection(
        string root, string dumpPath, DumpIdentityContract identity, DumpIdentityContract otherIdentity)
    {
        var outDir = Path.Combine(root, "saved-analysis");
        var identityPath = NativeAnalyzerBridge.ResolveSummaryPath(outDir, identity);
        var copyPath = NativeAnalyzerBridge.ResolveSummaryPath(dumpPath, outDir);
        var viewerVersion = new Version(0, 2, 82, 0);
        SavedAnalysis? Read() =>
            SavedAnalysis.Read(dumpPath, outDir, identity, viewerVersion, "rc4", CancellationToken.None);

        var node = JsonNode.Parse(BuildSummary(identity))!.AsObject();
        node["analyzer_version"] = "0.2.82";
        node["analyzer_build"] = "rc3";
        node["quick_answer"] = new JsonObject { ["headline"] = "Earlier answer" };
        await AtomicFile.WriteAllTextAsync(copyPath, node.ToJsonString(), CancellationToken.None);
        Require(Read() is { NeedsReanalysis: true } old && old.SummaryPath == copyPath,
            "without an identity summary the other build's copy is shown as outdated");

        // A failed publication can leave the new identity family beside the old copy.
        node["analyzer_build"] = "rc4";
        node["quick_answer"]!["headline"] = "New answer";
        node["save_load"] = new JsonObject { ["history_fingerprint"] = "0000000000000000" };
        await AtomicFile.WriteAllTextAsync(identityPath, node.ToJsonString(), CancellationToken.None);
        var saved = Read();
        Require(saved is { NeedsReanalysis: false } && saved.SummaryPath == identityPath &&
                saved.Summary.QuickAnswer?.Headline == "New answer",
            "the newly published identity summary must win over the stale copy and need no reanalysis");
        var canceled = false;
        try
        {
            SavedAnalysis.Read(dumpPath, outDir, identity, viewerVersion, "rc4", new CancellationToken(canceled: true));
        }
        catch (OperationCanceledException)
        {
            canceled = true;
        }
        Require(canceled, "canceling the read must prevent publication of a saved result");

        await File.WriteAllTextAsync(Path.Combine(outDir, "crash_history.json"),
            """{"entries":[{"loading_save_key":"another save"}]}""");
        Require(Read() is { NeedsReanalysis: true } changed && changed.SummaryPath == identityPath,
            "a changed save-load history must still require reanalysis of the matching build");

        node.Remove("save_load");
        node["quick_answer"]!["kind"] = "freeze";
        var recurrence = new JsonObject { ["key"] = "FRZ1-group", ["capture_unix"] = 20,
            ["history_fingerprint"] = "0000000000000000", ["occurrences"] = 1 };
        node["freeze_analysis"] = new JsonObject { ["recurrence"] = recurrence };
        await AtomicFile.WriteAllTextAsync(identityPath, node.ToJsonString(), CancellationToken.None);
        var historyPath = Path.Combine(outDir, "crash_history.json");
        var rows = new JsonArray(
            new JsonObject { ["freeze_group_key"] = "other", ["capture_unix"] = 5, ["dump_identity_key"] = "x" },
            new JsonObject { ["freeze_group_key"] = "FRZ1-group", ["capture_unix"] = 30, ["dump_identity_key"] = "c" },
            new JsonObject { ["freeze_group_key"] = "FRZ1-group", ["capture_unix"] = 20, ["dump_identity_key"] = "b" });
        var history = new JsonObject { ["entries"] = rows };
        await File.WriteAllTextAsync(historyPath, history.ToJsonString());
        Require(Read() is { NeedsReanalysis: false }, "another group and future freezes cannot stale the count");
        rows.Add(new JsonObject { ["freeze_group_key"] = "FRZ1-group", ["capture_unix"] = 10,
            ["dump_identity_key"] = "a", ["freeze_episode_key"] = "hb", ["root_incident_id"] = "hang_1" });
        await File.WriteAllTextAsync(historyPath, history.ToJsonString());
        Require(Read() is { NeedsReanalysis: true }, "an older freeze analyzed later changes the saved count");
        recurrence["history_fingerprint"] = "197e2e0ce642f1ac";
        await AtomicFile.WriteAllTextAsync(identityPath, node.ToJsonString(), CancellationToken.None);
        Require(Read() is { NeedsReanalysis: false }, "refreshed native fingerprint must be reusable");
        rows[3]!["root_incident_id"] = "hang_2";
        await File.WriteAllTextAsync(historyPath, history.ToJsonString());
        Require(Read() is { NeedsReanalysis: true }, "changing the earlier incident binding invalidates the count");
        File.Delete(historyPath);
        Require(Read() is { NeedsReanalysis: true }, "removing the earlier history invalidates the count");

        node["freeze_analysis"] = new JsonObject { ["history_pending"] = true, ["recurrence"] = null };
        await AtomicFile.WriteAllTextAsync(identityPath, node.ToJsonString(), CancellationToken.None);
        Require(Read() is { NeedsReanalysis: true } && !File.Exists(historyPath),
            "a pending freeze retries without creating history during the cache check");
        await File.WriteAllTextAsync(historyPath, history.ToJsonString());
        using (File.Open(historyPath, FileMode.Open, FileAccess.ReadWrite, FileShare.None))
            Require(Read() is { NeedsReanalysis: false }, "a locked history defers the retry");
        Require(Read() is { NeedsReanalysis: true }, "an unlocked history retries a pending freeze");
        File.Delete(historyPath);

        await File.WriteAllTextAsync(identityPath, "{ broken");
        Require(Read()?.SummaryPath == copyPath, "an unreadable identity summary must fall back to the copy");
        node["dump_identity"] = otherIdentity.ToJsonObject();
        await File.WriteAllTextAsync(identityPath, node.ToJsonString());
        Require(Read()?.SummaryPath == copyPath, "a mismatched identity summary must fall back to the matching copy");
        await File.WriteAllTextAsync(copyPath, node.ToJsonString());
        Require(Read() is null, "neither summary of a different dump may be shown");

        node["dump_identity"] = identity.ToJsonObject();
        node.Remove("quick_answer");
        await File.WriteAllTextAsync(identityPath, node.ToJsonString());
        Require(Read() is null, "an identity summary without a quick answer must not be shown");
        File.Delete(identityPath);
        await File.WriteAllTextAsync(copyPath, node.ToJsonString());
        Require(Read() is null, "a copy without a quick answer must not be shown");
    }

    // ADR-0025: the viewer's fingerprint of crash_history.json matches the
    // analyzer's (analysis_engine_runtime_tests, TestSaveLoadHistoryFingerprint,
    // reads the same file), and a summary keeps the one it was judged on.
    private static async Task CheckSaveLoadHistoryFingerprint(string root, DumpIdentityContract identity)
    {
        using var linked = JsonDocument.Parse("""{"entries":[{"dump_identity_key":"bbb.size.time","related_dump_keys":["aaa.size.time"],"loading_save_key":"save"}]}""");
        Require(SaveLoadHistoryFingerprint.ComputeFrom(linked.RootElement, "aaa") == "0000000000000000" &&
                SaveLoadHistoryFingerprint.ComputeFrom(linked.RootElement, "ccc") != "0000000000000000",
            "a recapture does not count as earlier history for its own original");
        var fixture = Path.Combine(
            Directory.GetCurrentDirectory(), "tests", "data", "save_load_history", "crash_history.json");
        Require(File.Exists(fixture), "the shared crash_history.json fixture is found from the repository root");
        Require(
            SaveLoadHistoryFingerprint.Compute(fixture, "dddd") == "9509785e8fa8add1",
            "the viewer's fingerprint matches the analyzer's");
        Require(
            SaveLoadHistoryFingerprint.Compute(fixture, string.Empty) != "9509785e8fa8add1",
            "the rows of the dump being shown are left out");

        var dir = Path.Combine(root, "fingerprint");
        Directory.CreateDirectory(dir);
        Require(
            SaveLoadHistoryFingerprint.Compute(Path.Combine(dir, "missing.json"), "dddd") == "0000000000000000",
            "no history file is an empty history");
        var broken = Path.Combine(dir, "broken.json");
        await File.WriteAllTextAsync(broken, "{ not json");
        Require(SaveLoadHistoryFingerprint.Compute(broken, "dddd") is null, "an unreadable history is not a match");

        var node = JsonNode.Parse(BuildSummary(identity))!.AsObject();
        node["save_load"] = new JsonObject { ["key"] = "0646f9dee25d300b", ["history_fingerprint"] = "9509785e8fa8add1" };
        var path = Path.Combine(dir, "summary.json");
        await AtomicFile.WriteAllTextAsync(path, node.ToJsonString(), CancellationToken.None);
        Require(
            AnalysisSummary.LoadFromSummaryFile(path).SaveLoadHistoryFingerprint == "9509785e8fa8add1",
            "the summary's history fingerprint is read");
        await AtomicFile.WriteAllTextAsync(path, BuildSummary(identity), CancellationToken.None);
        Require(
            AnalysisSummary.LoadFromSummaryFile(path).SaveLoadHistoryFingerprint.Length == 0,
            "a summary without a save load has none");
    }

    private static string BuildSummary(DumpIdentityContract identity)
    {
        var root = new JsonObject
        {
            ["schema"] = new JsonObject
            {
                ["name"] = "SkyrimDiagSummary",
                ["version"] = 2,
            },
            ["dump_identity"] = identity.ToJsonObject(),
            ["summary_sentence"] = "fixture",
            ["crash_bucket_key"] = "fixture",
            ["analysis"] = new JsonObject
            {
                ["is_crash_like"] = true,
                ["is_hang_like"] = false,
                ["is_snapshot_like"] = false,
                ["is_manual_capture"] = false,
                ["is_filtered_clean_exit"] = false,
            },
            ["triage"] = new JsonObject
            {
                ["review_status"] = "unreviewed",
                ["reviewed"] = false,
                ["verdict"] = "",
                ["actual_cause"] = "",
                ["ground_truth_mod"] = "",
                ["notes"] = "",
            },
        };
        return root.ToJsonString(new JsonSerializerOptions { WriteIndented = true }) + Environment.NewLine;
    }

    // SkyrimDiagHelper.ini decodes as the helper reads it (IniText.h): every
    // BOM, UTF-16LE without one, UTF-8, and bytes that are not UTF-8 in the
    // ANSI code page (a Korean OutputDir saved in CP949).
    private static void CheckIniTextDecoding()
    {
        const string text = "[SkyrimDiagHelper]\r\nOutputDir=D:\\스카이림 로그\r\n";
        byte[] WithPreamble(System.Text.Encoding encoding) =>
            encoding.GetPreamble().Concat(encoding.GetBytes(text)).ToArray();
        Require(IniTextDecoder.Decode(System.Text.Encoding.UTF8.GetBytes(text)) == text, "UTF-8 ini");
        Require(IniTextDecoder.Decode(WithPreamble(System.Text.Encoding.UTF8)) == text, "UTF-8 BOM ini");
        Require(IniTextDecoder.Decode(WithPreamble(System.Text.Encoding.Unicode)) == text, "UTF-16LE BOM ini");
        Require(IniTextDecoder.Decode(System.Text.Encoding.Unicode.GetBytes(text)) == text, "UTF-16LE ini without a BOM");
        Require(IniTextDecoder.Decode(WithPreamble(System.Text.Encoding.BigEndianUnicode)) == text, "UTF-16BE BOM ini");

        // CP949 given explicitly: the machine's own ANSI code page may be UTF-8
        // (the "worldwide language support" option), where no bytes reach the fallback.
        System.Text.Encoding.RegisterProvider(System.Text.CodePagesEncodingProvider.Instance);
        var cp949 = System.Text.Encoding.GetEncoding(949);
        const string sample = "[SkyrimDiagHelper]\r\nOutputDir=D:\\스카이림 로그\r\n";
        Require(IniTextDecoder.Decode(cp949.GetBytes(sample), cp949) == sample,
            "an ini that is not UTF-8 decodes with the ANSI code page");
        Require(IniTextDecoder.AnsiEncoding() is not null, "the system ANSI code page resolves");
        Require(IniTextDecoder.Decode(Array.Empty<byte>()) == string.Empty, "an empty ini");
    }

    private static void CheckLegacyLayoutFlags()
    {
        foreach (var flag in new[] { "--simple-ui", "--advanced-ui" })
        {
            Require(DumpToolInvocationOptions.Parse([flag, "x.dmp"]).DumpPath == "x.dmp",
                $"{flag} must leave the dump path available for parsing");
        }
    }

    private static async Task CheckDetailedDiagnosticsClipboardText(string root, DumpIdentityContract identity)
    {
        var node = JsonNode.Parse(BuildSummary(identity))!.AsObject();
        node["summary_sentence"] = "Conclusion detail";
        node["crash_bucket_key"] = "bucket-key";
        node["exception"] = new JsonObject { ["module_plus_offset"] = "example.dll+0x42" };
        node["quick_answer"] = new JsonObject
        {
            ["kind"] = "freeze",
            ["case"] = "dll",
            ["suspect_file"] = "Example.dll",
            ["likelihood"] = "medium",
            ["headline"] = "Freeze lead",
            ["action"] = "Recorded action",
            ["why_not_certain"] = "Recorded uncertainty",
            ["how_it_crashed"] = "Recorded mechanism",
        };
        node["actionable_candidates"] = new JsonArray(Enumerable.Range(1, 6).Select(i => new JsonObject
        {
            ["display_name"] = $"Candidate {i}",
            ["explanation"] = $"Explanation {i}",
        }).ToArray());
        node["crash_logger"] = new JsonObject
        {
            ["object_refs"] = new JsonArray(new JsonObject
            {
                ["esp_name"] = "Reference.esp",
                ["form_id"] = "0123ABCD",
            }),
        };
        node["evidence"] = new JsonArray(Enumerable.Range(1, 81).Select(i => new JsonObject
        {
            ["title"] = $"Evidence {i}",
            ["details"] = $"Details {i}",
        }).ToArray());
        node["recommendations"] = new JsonArray(Enumerable.Range(1, 13).Select(i => JsonValue.Create($"Step {i}")).ToArray());
        node["callstack"] = new JsonObject
        {
            ["frames"] = new JsonArray(Enumerable.Range(1, 161).Select(i => JsonValue.Create($"Frame {i}")).ToArray()),
        };
        node["resources"] = new JsonArray(Enumerable.Range(1, 31).Select(i => new JsonObject
        {
            ["path"] = $"textures/resource-{i}.dds",
            ["archive_providers"] = i == 1 ? new JsonArray(
                new JsonObject { ["mod"] = "Sky", ["archive"] = "Sky - Textures.bsa" },
                new JsonObject { ["archive"] = "missing-mod.bsa" }) : null,
        }).ToArray());

        var path = Path.Combine(root, "detailed-diagnostics.json");
        await File.WriteAllTextAsync(path, node.ToJsonString());
        var summary = AnalysisSummary.LoadFromSummaryFile(path);
        var events = new MainWindowViewModel.AdvancedArtifactsData { EventCount = 51 };
        events.EventLines.AddRange(Enumerable.Range(1, 50).Select(i => $"Event #{i}"));
        events.EventLines.Add(@"Event #51 | C:\Users\Worker\Folder\example.dll");

        const string report = "Report data\n```\n<redacted>\\Example.dll";
        const string wct = "{\"wait\": \"Thread 1\"}";
        var nl = Environment.NewLine;
        foreach (var isKorean in new[] { false, true })
        {
            var vm = new MainWindowViewModel(isKorean) { CurrentDumpPath = @"C:\Users\Worker\Test.dmp" };
            vm.PopulateSummary(summary);
            vm.PopulateAdvancedArtifacts(events);
            var title = isKorean ? "## SkyrimDiag 상세 리포트" : "## SkyrimDiag Detailed Report";
            var expectedWct = $"## WCT (Thread Wait Chain){nl}```json{nl}{wct}{nl}```";
            var detailed = vm.BuildDetailedDiagnosticsClipboardText(report, wct);
            Require(detailed == $"{title}{nl}````text{nl}{report}{nl}````{nl}{nl}{expectedWct}",
                "report and WCT must be the only copied text, localized and framed as Markdown data");

            var missingReport = isKorean ? "리포트 파일이 없습니다" : "Report file not found";
            var fallback = vm.BuildDetailedDiagnosticsClipboardText(missingReport, wct)!;
            Require(fallback.StartsWith(title, StringComparison.Ordinal) && fallback.EndsWith(expectedWct, StringComparison.Ordinal),
                "missing reports must fall back to localized summary and keep existing WCT");
            foreach (var content in new[]
            {
                "Test.dmp", "Conclusion detail", "bucket-key", "example.dll+0x42",
                "Freeze lead", "Recorded action", "Recorded uncertainty", "Recorded mechanism",
                "Candidate 6", "Explanation 6", "Reference.esp", "0123ABCD", "Evidence 81", "Details 81",
                "Step 13", "Frame 161", "textures/resource-30.dds", "Event #51 | <redacted>",
                isKorean ? "분석 시점의 BSA: Sky (Sky - Textures.bsa)" : "BSA at analysis time: Sky (Sky - Textures.bsa)",
                isKorean ? "## 콜스택" : "## Callstack",
            })
            {
                Require(fallback.Contains(content, StringComparison.Ordinal), $"diagnostic fallback is missing {content}");
            }
            foreach (var excluded in new[]
            {
                missingReport, "textures/resource-31.dds", "Event #1" + nl, @"C:\Users\Worker",
                "ChatGPT", "Claude", "Paste into AI chat", "설명해 줘", "붙여넣",
            })
            {
                Require(!fallback.Contains(excluded, StringComparison.Ordinal), $"diagnostic fallback exposes {excluded}");
            }
            Require(vm.BuildDetailedDiagnosticsClipboardText(report, "WCT file not found for this dump.") ==
                    $"{title}{nl}````text{nl}{report}{nl}````",
                "a missing WCT placeholder in either locale must not become diagnostic data");
            Require(vm.QuickAnswerModFile == "Example.dll" && vm.QuickAnswerConfidence.Filled == 2,
                "a module lead must expose the mod-manager filename and the analyzer's confidence");
        }

        var noSummary = new MainWindowViewModel(isKorean: false);
        Require(noSummary.BuildDetailedDiagnosticsClipboardText(" ", "이 덤프에 대한 WCT 파일이 없습니다.") is null,
            "empty input and a localized missing artifact are not copyable data");

        var safetyVm = new MainWindowViewModel(isKorean: false);
        foreach (var (kind, answerCase) in new[]
        {
            ("freeze", "gpu_driver"), ("crash", "none"), ("crash", "external_software"),
            ("freeze", "crash_logger_thread_dump"), ("crash", "second_fault_crash"),
            ("crash", "crash_logger_later_crash"), ("process_exit_crash", "process_exit_crash"),
            ("clean_exit", "clean_exit"), ("forced_close", "forced_close"), ("slow_shutdown", "freeze_after_quit"),
            ("snapshot", "snapshot"),
        })
        {
            node["quick_answer"]!["kind"] = kind;
            node["quick_answer"]!["case"] = answerCase;
            await File.WriteAllTextAsync(path, node.ToJsonString());
            safetyVm.PopulateSummary(AnalysisSummary.LoadFromSummaryFile(path));
            Require(safetyVm.QuickAnswerModFile.Length == 0, $"{answerCase} must not suggest searching for a mod");
        }

        // Special mod cases whose headline adds vital context (modal dialog title, second-fault dump note)
        // must keep QuickAnswerContextNote populated, while ordinary mod leads leave it empty.
        node["quick_answer"]!["kind"] = "freeze";
        node["quick_answer"]!["case"] = "modal_dialog";
        node["quick_answer"]!["headline"] = "The game froze. It is waiting for an error window (\"SKSE\") to be closed.";
        await File.WriteAllTextAsync(path, node.ToJsonString());
        safetyVm.PopulateSummary(AnalysisSummary.LoadFromSummaryFile(path));
        Require(safetyVm.QuickAnswerModFile == "Example.dll" &&
                safetyVm.QuickAnswerContextNote.Contains("SKSE", StringComparison.Ordinal),
            "modal_dialog mod lead must keep its headline context note");

        node["quick_answer"]!["kind"] = "crash";
        node["quick_answer"]!["case"] = "fault_module";
        node["quick_answer"]!["headline"] = "The game crashed to desktop (CTD). This is the separate dump of an exception.";
        await File.WriteAllTextAsync(path, node.ToJsonString());
        safetyVm.PopulateSummary(AnalysisSummary.LoadFromSummaryFile(path));
        Require(safetyVm.QuickAnswerModFile == "Example.dll" &&
                safetyVm.QuickAnswerContextNote.Contains("separate dump", StringComparison.Ordinal),
            "second-fault dump mod lead must keep its headline context note");

        node["quick_answer"]!["headline"] = "The game crashed to desktop (CTD). Suspected mod: Example (Example.dll)";
        await File.WriteAllTextAsync(path, node.ToJsonString());
        safetyVm.PopulateSummary(AnalysisSummary.LoadFromSummaryFile(path));
        Require(safetyVm.QuickAnswerModFile == "Example.dll" && safetyVm.QuickAnswerContextNote.Length == 0,
            "ordinary mod leads should not duplicate their plain headline in QuickAnswerContextNote");

        // ADR-0055: the game froze inside a handler of the crash's exception. The
        // title and the note say so although the card names the suspected mod,
        // and what belongs to a crash's exception stays.
        var frozen = node.DeepClone();
        frozen["analysis"]!["is_freeze_in_handler"] = true;
        frozen["quick_answer"]!["headline"] = "The game froze while it was handling an error that can crash it.";
        frozen["quick_answer"]!["context_note"] = "It means the moment of that error.";
        frozen["crash_logger"] = JsonNode.Parse(
            """{"object_refs":[{"esp_name":"Nearby.esp","form_id":"0x1","ref_count":1,"relevance_score":9}]}""");
        frozen["history_correlation"] = JsonNode.Parse("""{"count":3}""");
        await File.WriteAllTextAsync(path, frozen.ToJsonString());
        var frozenSummary = AnalysisSummary.LoadFromSummaryFile(path);
        safetyVm.PopulateSummary(frozenSummary);
        Require(safetyVm.IncidentHeading == ("freeze", "Game froze") && safetyVm.QuickAnswerModFile == "Example.dll" &&
                safetyVm.QuickAnswerContextNote ==
                    "The game froze while it was handling an error that can crash it. It means the moment of that error.",
            "a freeze inside a handler must not be titled a CTD");
        var koreanFrozen = new MainWindowViewModel(isKorean: true);
        koreanFrozen.PopulateSummary(frozenSummary);
        Require(koreanFrozen.IncidentHeading == ("freeze", "게임이 멈췄습니다"), "nor in Korean");
        Require(safetyVm.PlainClueItems.Any(clue => clue.Contains("Nearby.esp", StringComparison.Ordinal)) &&
                safetyVm.PlainClueItems.Any(clue => clue.Contains("same crash pattern", StringComparison.Ordinal)),
            "the clues of the crash's exception must stay: " + string.Join(" | ", safetyVm.PlainClueItems));

        var input = node.DeepClone();
        input["quick_answer"]!["context_note"] = "Origin.dll called Example.dll.";
        input["quick_answer"]!["suspect_file"] = "Origin.dll";
        input["exception"]!["inferred_mod_name"] = "Receiver";
        input["actionable_candidates"] = JsonNode.Parse("""
            [{"module_filename":"Origin.dll","display_name":"Origin","status_id":"reference_clue"},
             {"module_filename":"Example.dll","display_name":"Example","mod_name":"Receiver","status_id":"related"}]
            """);
        input["candidate_rows"] = JsonNode.Parse("""[{"kind":"actionable","index":0},{"kind":"actionable","index":1}]""");
        input["recommendations"] = new JsonArray("[Actionable candidate] Recorded action");
        foreach (var role in new[] { "event_caller", "spell_source" })
        {
            input["quick_answer"]!["case"] = role;
            await File.WriteAllTextAsync(path, input.ToJsonString());
            safetyVm.PopulateSummary(AnalysisSummary.LoadFromSummaryFile(path));
            var copied = safetyVm.BuildSummaryClipboardText()!;
            Require(copied.Contains("Fault site mod: Receiver") && copied.Contains("Next action: Recorded action") &&
                    safetyVm.QuickAnswerModFile == "Origin.dll" &&
                    safetyVm.BuildCommunityShareText()!.Contains("Origin.dll called Example.dll."),
                "the first check and the receiving mod must remain distinct in copied text");
        }

        // The suspect is the faulting file itself. The recorded action names
        // the mods that call it, so it must replace the viewer's own advice.
        input["quick_answer"]!["case"] = "papyrus_call";
        input["quick_answer"]!["suspect_file"] = "Example.dll";
        input["quick_answer"]!["context_note"] = "A Papyrus script called a function in Example.dll.";
        await File.WriteAllTextAsync(path, input.ToJsonString());
        safetyVm.PopulateSummary(AnalysisSummary.LoadFromSummaryFile(path));
        var scriptCall = safetyVm.BuildSummaryClipboardText()!;
        Require(scriptCall.Contains("Fault site mod: Receiver") && scriptCall.Contains("Next action: Recorded action") &&
                safetyVm.QuickAnswerModFile == "Example.dll" &&
                safetyVm.BuildCommunityShareText()!.Contains("A Papyrus script called a function in Example.dll."),
            "a script call must keep the recorded action and its explanation in copied text");

        input["exception"]!["module_plus_offset"] = "SkyrimSE.exe+0x123";
        foreach (var (role, source) in new[] { ("casting_spell", "Example.esp"), ("effect_mesh", "Arc.nif") })
        {
            input["quick_answer"]!["case"] = role;
            input["quick_answer"]!["suspect_file"] = source;
            input["quick_answer"]!["context_note"] = $"Check the source of {source}.";
            await File.WriteAllTextAsync(path, input.ToJsonString());
            safetyVm.PopulateSummary(AnalysisSummary.LoadFromSummaryFile(path));
            var copied = safetyVm.BuildSummaryClipboardText()!;
            Require(!copied.Contains("Fault site mod: Receiver") && copied.Contains("Next action: Recorded action") &&
                    safetyVm.QuickAnswerModFile == source &&
                    safetyVm.BuildCommunityShareText()!.Contains($"Check the source of {source}."),
                "an engine crash must preserve the data source and its recorded action");
        }

        // Fallback with empty exception location and empty dump path must not emit dangling label-only lines.
        node["exception"] = new JsonObject { ["module_plus_offset"] = "" };
        await File.WriteAllTextAsync(path, node.ToJsonString());
        var emptyFieldSummary = AnalysisSummary.LoadFromSummaryFile(path);
        foreach (var isKorean in new[] { false, true })
        {
            var emptyVm = new MainWindowViewModel(isKorean);
            emptyVm.PopulateSummary(emptyFieldSummary);
            var fallbackNoExc = emptyVm.BuildDetailedDiagnosticsClipboardText(null, null)!;
            Require(!fallbackNoExc.Contains("Exception location:", StringComparison.Ordinal) &&
                    !fallbackNoExc.Contains("예외 위치:", StringComparison.Ordinal) &&
                    !fallbackNoExc.Contains("Dump:", StringComparison.Ordinal) &&
                    !fallbackNoExc.Contains("덤프:", StringComparison.Ordinal),
                "fallback must omit label-only lines when dump filename or exception location is empty");
        }
    }

    private static async Task CheckPathRedactionApplied(string root, DumpIdentityContract identity)
    {
        var node = JsonNode.Parse(BuildSummary(identity))!.AsObject();
        var path = Path.Combine(root, "path-redaction-summary.json");
        await File.WriteAllTextAsync(path, node.ToJsonString());
        Require(!AnalysisSummary.LoadFromSummaryFile(path).PathRedactionApplied, "old summaries must not claim path redaction");

        foreach (var privacy in new[] { "{\"path_redaction_applied\":true}", "{\"path_redaction_applied\":false}",
                                        "{\"path_redaction_applied\":1}", "{\"path_redaction_applied\":\"true\"}", "[]" })
        {
            node["privacy"] = JsonNode.Parse(privacy);
            await File.WriteAllTextAsync(path, node.ToJsonString());
            Require(AnalysisSummary.LoadFromSummaryFile(path).PathRedactionApplied == (privacy == "{\"path_redaction_applied\":true}"),
                $"only a JSON boolean true must claim path redaction ({privacy})");
        }
    }

    private static async Task CheckAdvancedArtifactIdentityAndTailParsing(
        string root,
        string dumpA,
        string dumpB,
        DumpIdentityContract identityA)
    {
        var dir = Path.Combine(root, "compat_artifacts");
        Directory.CreateDirectory(dir);

        var reportPath = NativeAnalyzerBridge.ResolveReportPath(dumpB, dir);
        var wctPath = NativeAnalyzerBridge.ResolveWctPath(dumpB, dir);
        var blackboxPath = NativeAnalyzerBridge.ResolveBlackboxPath(dumpB, dir);

        await File.WriteAllTextAsync(reportPath, "compat report body");
        await File.WriteAllTextAsync(wctPath, "{\"threads\":[{\"tid\":42}]}");
        var bbLines = Enumerable.Range(0, 260)
            .Select(i => $"{{\"i\":{i},\"t_ms\":{i * 10},\"tid\":1,\"type_name\":\"evt\",\"detail\":\"d{i}\"}}");
        await File.WriteAllLinesAsync(blackboxPath, bbLines);

        // Only dump B has been analyzed. Its compatibility files share dump A's stem.
        var rawA = MainWindowViewModel.LoadRawDataArtifacts(
            dumpA,
            dir,
            identityA,
            "missing report",
            "missing wct",
            CancellationToken.None);
        var blackboxA = MainWindowViewModel.LoadBlackboxArtifacts(
            dumpA,
            dir,
            identityA,
            CancellationToken.None);
        Require(!rawA.HasReport && rawA.ReportText == "missing report", "report must not come from another same-stem dump");
        Require(!rawA.HasWct && rawA.WctText == "missing wct", "WCT must not come from another same-stem dump");
        Require(blackboxA.EventCount == 0 && blackboxA.EventLines.Count == 0, "blackbox must not come from another same-stem dump");

        var raw = MainWindowViewModel.LoadRawDataArtifacts(
            dumpB,
            dir,
            DumpIdentityContract.Invalid,
            "missing report",
            "missing wct",
            CancellationToken.None);
        Require(raw.HasReport && raw.ReportText == "compat report body", "report must use the compatibility path without an identity");
        Require(raw.HasWct && raw.WctText.Contains("\"tid\": 42", StringComparison.Ordinal), "WCT must use the compatibility path without an identity");

        var blackbox = MainWindowViewModel.LoadBlackboxArtifacts(
            dumpB,
            dir,
            DumpIdentityContract.Invalid,
            CancellationToken.None);
        Require(blackbox.EventCount == 260, "blackbox must count all 260 events");
        Require(blackbox.EventLines.Count == 200, "blackbox must retain the final 200 events");
        Require(blackbox.EventLines[0].StartsWith("[60]", StringComparison.Ordinal), "tail window must start at event 60");
        Require(blackbox.EventLines[^1].StartsWith("[259]", StringComparison.Ordinal), "tail window must end at event 259");
        Require(!blackbox.HasReport && !blackbox.HasWct, "LoadBlackboxArtifacts must load only blackbox events");

        var repeatedBlackbox = MainWindowViewModel.LoadBlackboxArtifacts(
            dumpB,
            dir,
            DumpIdentityContract.Invalid,
            CancellationToken.None);
        Require(
            repeatedBlackbox.EventCount == blackbox.EventCount &&
            repeatedBlackbox.EventLines.SequenceEqual(blackbox.EventLines) &&
            !repeatedBlackbox.HasReport && !repeatedBlackbox.HasWct,
            "reloading blackbox artifacts must preserve the full count and formatted event tail");

        var repeatedRaw = MainWindowViewModel.LoadRawDataArtifacts(
            dumpB,
            dir,
            DumpIdentityContract.Invalid,
            "missing report",
            "missing wct",
            CancellationToken.None);
        Require(
            repeatedRaw.HasReport == raw.HasReport &&
            repeatedRaw.ReportText == raw.ReportText &&
            repeatedRaw.HasWct == raw.HasWct &&
            repeatedRaw.WctText == raw.WctText,
            "reloading raw data artifacts must preserve the full report and WCT output");
    }

    private static void CheckRawDataEmptyText()
    {
        const string error = "The file is in use.";
        var english = new MainWindowViewModel(isKorean: false);
        var korean = new MainWindowViewModel(isKorean: true);

        Require(
            english.GetRawDataEmptyText(RawDataLoadState.Empty, null) ==
                ("No raw data loaded", "Run analysis first. WCT is shown only when the selected capture includes it.") &&
            korean.GetRawDataEmptyText(RawDataLoadState.Empty, null) ==
                ("불러온 원시 데이터가 없습니다", "먼저 분석을 실행하세요. WCT는 선택한 캡처에 포함된 경우에만 표시됩니다."),
            "the empty raw data card keeps the original text in both languages");
        Require(
            english.GetRawDataEmptyText(RawDataLoadState.Loading, null) ==
                ("Loading raw data…", "Reading the report and WCT files.") &&
            korean.GetRawDataEmptyText(RawDataLoadState.Loading, null) ==
                ("원시 데이터를 불러오는 중…", "리포트와 WCT 파일을 읽고 있습니다."),
            "the raw data card shows loading text in both languages");
        Require(
            english.GetRawDataEmptyText(RawDataLoadState.Failed, error) ==
                ("Couldn't read raw data", error + "\nSelect Retry to read the files again.") &&
            korean.GetRawDataEmptyText(RawDataLoadState.Failed, error) ==
                ("원시 데이터를 읽지 못했습니다", error + "\n다시 읽기를 눌러 파일을 다시 읽으세요."),
            "the raw data card shows the failure and retry instructions in both languages");
        Require(
            english.GetRawDataEmptyText(RawDataLoadState.Failed, null) ==
                ("Couldn't read raw data", "Select Retry to read the files again.") &&
            korean.GetRawDataEmptyText(RawDataLoadState.Failed, "  ") ==
                ("원시 데이터를 읽지 못했습니다", "다시 읽기를 눌러 파일을 다시 읽으세요."),
            "a failure without a message shows only the retry instruction");
    }

    private static async Task CheckCrashLoggerLogPathResolution(string root)
    {
        var dir = Path.Combine(root, "cl_resolve");
        Directory.CreateDirectory(dir);
        var directLog = Path.Combine(dir, "crash-2026-11-20-01-00-00.log");
        await File.WriteAllTextAsync(directLog, "Skyrim SSE v1.6.1170");
        var digest = HashFile(directLog);

        Require(
            string.Equals(
                MainWindowViewModel.ResolveCrashLoggerLogPath(directLog, null, null, digest),
                directLog,
                StringComparison.OrdinalIgnoreCase),
            "unredacted existing Crash Logger log path must resolve directly");
        Require(
            string.Equals(
                MainWindowViewModel.ResolveCrashLoggerLogPath("<redacted>\\crash-2026-11-20-01-00-00.log", null, dir, digest),
                directLog,
                StringComparison.OrdinalIgnoreCase),
            "redacted Crash Logger log path must resolve by filename in outDir");
        Require(
            MainWindowViewModel.ResolveCrashLoggerLogPath("<redacted>\\missing-crash.log", null, dir, digest) is null,
            "missing Crash Logger log must resolve to null");
        Require(
            MainWindowViewModel.ResolveCrashLoggerLogPath("<redacted>\\..", null, dir, digest) is null,
            "traversal filename must resolve to null");
        Require(MainWindowViewModel.ResolveCrashLoggerLogPath(directLog, null, null, null) is null,
            "older summaries without a log digest do not establish which original to open");
        var outDir = Path.Combine(root, "same-name");
        Directory.CreateDirectory(outDir);
        var other = Path.Combine(outDir, Path.GetFileName(directLog));
        await File.WriteAllTextAsync(other, "OtherFile.esp");
        var redacted = "<redacted>\\" + Path.GetFileName(directLog);
        var dump = Path.Combine(dir, "fixture.dmp");
        Require(MainWindowViewModel.ResolveCrashLoggerLogPath(redacted, dump, outDir, digest) == directLog,
            "the analyzed input wins over an unrelated same-name output");
        Require(MainWindowViewModel.ResolveCrashLoggerLogPath(redacted, dump, outDir, HashFile(other)) == other,
            "the digest, not directory order, chooses the original");

        // Crash Logger can be set to write into the game's Data folder, which
        // MO2 keeps in overwrite. The dump is below the same SKSE folder.
        var skse = Path.Combine(root, "overwrite", "SKSE");
        var nested = Path.Combine(skse, "Plugins", "Tullius Ctd Logs", "nested.dmp");
        Require(MainWindowViewModel.ResolveCrashLoggerLogPath(
                    "<redacted>\\crash-2026-11-21-01-00-00.log", nested, outDir, digest) is null, "a missing SKSE folder has no logs");
        foreach (var folder in new[] { skse, Path.Combine(skse, "CrashLogger"), Path.Combine(skse, "MyLogs") })
        {
            Directory.CreateDirectory(folder);
            var log = Path.Combine(folder, "crash-2026-11-21-01-00-00.log");
            await File.WriteAllTextAsync(log, folder);
            Require(string.Equals(MainWindowViewModel.ResolveCrashLoggerLogPath(
                        "<redacted>\\crash-2026-11-21-01-00-00.log", nested, outDir, HashFile(log)), log, StringComparison.OrdinalIgnoreCase),
                "a redacted log beside the dump's SKSE folder must resolve");
            File.Delete(log);
        }

        await File.WriteAllTextAsync(directLog, "Replaced log");
        Require(MainWindowViewModel.ResolveCrashLoggerLogPath(redacted, dump, outDir, digest) is null &&
                MainWindowViewModel.ResolveCrashLoggerLogPath(directLog, dump, outDir, digest) is null,
            "replacing an original invalidates both redacted and absolute links");
        using var afterReplacement = AnalysisFiles.OpenVerified(directLog, digest, CancellationToken.None);
        Require(afterReplacement is null, "the click-time check must reject a replacement after rendering");
    }

    private static void CheckNativeExceptionDetails(string root)
    {
        var dump = Path.Combine(root, "a.dmp");
        var details = NativeAnalyzerBridge.DescribeNativeException(new InvalidOperationException("broken"), dump, root);
        var log = Path.Combine(root, "a_SkyrimDiagNativeException.log");
        Require(details.Contains("broken") && details.EndsWith("Log: " + log, StringComparison.Ordinal) && File.Exists(log),
            "a written exception log must be named");
        details = NativeAnalyzerBridge.DescribeNativeException(
            new InvalidOperationException("broken"), dump, Path.Combine(root, "no-such-folder"));
        Require(details.Contains("broken") && !details.Contains("Log:"), "a log that was not written must not be named");
    }

    private static void CheckBootstrapLogSize()
    {
        var log = HeadlessBootstrapLog.PathOnDisk;
        File.Delete(log);
        HeadlessBootstrapLog.Write("first");
        HeadlessBootstrapLog.Write("second");
        Require(File.ReadAllLines(log).Length == 2, "the start log keeps earlier lines");
        File.WriteAllText(log, new string('x', 2 * 1024 * 1024));
        HeadlessBootstrapLog.Write("latest");
        Require(new FileInfo(log).Length < 1024 && File.ReadAllText(log).Contains("[latest]"),
            "a start log that has grown large must start over with the latest line");
        File.Delete(log);
    }

    private static async Task CheckCrashLoggerLogPathExtensions(string root)
    {
        var dir = Path.Combine(root, "cl_extensions");
        Directory.CreateDirectory(dir);
        var summaryPath = Path.Combine(dir, "summary.json");
        var batchPath = Path.Combine(dir, "not-a-log.bat");
        var logPath = Path.Combine(dir, "crash.LOG");
        await File.WriteAllTextAsync(batchPath, "fixture");
        await File.WriteAllTextAsync(logPath, "Skyrim SSE v1.6.1170");

        async Task<string?> ResolveSummaryLogPath(string path, string expectedPath)
        {
            var summary = new JsonObject
            {
                ["crash_logger"] = new JsonObject { ["log_path"] = path, ["log_sha256"] = HashFile(expectedPath) },
            };
            await File.WriteAllTextAsync(summaryPath, summary.ToJsonString());
            var loaded = AnalysisSummary.LoadFromSummaryFile(summaryPath);
            return MainWindowViewModel.ResolveCrashLoggerLogPath(loaded.CrashLoggerLogPath, null, dir, loaded.CrashLoggerLogSha256);
        }

        Require(await ResolveSummaryLogPath(batchPath, batchPath) is null, "summary must reject an existing .bat path");
        Require(
            await ResolveSummaryLogPath("<redacted>\\" + Path.GetFileName(batchPath), batchPath) is null,
            "summary must reject a matching .bat candidate in outDir");
        Require(await ResolveSummaryLogPath(logPath, logPath) == logPath, "summary must accept an existing uppercase .LOG path");
        Require(
            await ResolveSummaryLogPath("<redacted>\\" + Path.GetFileName(logPath), logPath) == logPath,
            "summary must accept a matching uppercase .LOG candidate in outDir");
        var textLog = Path.Combine(dir, "crash.txt");
        await File.WriteAllTextAsync(textLog, "CrashLoggerSSE v1\nCrash time: local", System.Text.Encoding.UTF8);
        Require(await ResolveSummaryLogPath("<redacted>\\crash.txt", textLog) == textLog &&
                await ResolveSummaryLogPath(textLog, textLog) == textLog,
            "verified .txt reports are valid, including a UTF-8 BOM in the digest");
        Require(await ResolveSummaryLogPath("<redacted>\\crash.txt", logPath) is null,
            "a sibling .LOG never substitutes for a differently hashed .txt");
    }

    private static async Task CheckSecondFaultAndHelperLogResolution(string root)
    {
        var dumpDir = Path.Combine(root, "sf_dumps");
        var otherOutDir = Path.Combine(root, "sf_out");
        Directory.CreateDirectory(dumpDir);
        Directory.CreateDirectory(otherOutDir);

        var primaryDump = Path.Combine(dumpDir, "SkyrimDiag_Crash_20261129_010000_000.dmp");
        var secondFaultDump = Path.Combine(dumpDir, "SkyrimDiag_SecondFault_20261129_010003_123.dmp");
        var uppercaseSecondFault = Path.Combine(dumpDir, "SkyrimDiag_SecondFault_UPPER.DMP");
        var nonDumpFile = Path.Combine(dumpDir, "not-a-dump.bat");
        var outsideDump = Path.Combine(root, "outside.dmp");
        await File.WriteAllBytesAsync(primaryDump, new byte[] { 0x4D, 0x44, 0x4D, 0x50 });
        await File.WriteAllBytesAsync(secondFaultDump, new byte[] { 0x4D, 0x44, 0x4D, 0x50 });
        await File.WriteAllBytesAsync(uppercaseSecondFault, new byte[] { 0x4D, 0x44, 0x4D, 0x50 });
        await File.WriteAllTextAsync(nonDumpFile, "fixture");
        await File.WriteAllBytesAsync(outsideDump, new byte[] { 0x4D, 0x44, 0x4D, 0x50 });

        var summaryPath = Path.Combine(dumpDir, "summary.json");
        var summaryJson = new JsonObject
        {
            ["incident"] = new JsonObject
            {
                ["second_fault"] = new JsonObject
                {
                    ["dump_filename"] = Path.GetFileName(secondFaultDump),
                },
            },
        };
        await File.WriteAllTextAsync(summaryPath, summaryJson.ToJsonString());
        var loaded = AnalysisSummary.LoadFromSummaryFile(summaryPath);
        Require(
            loaded.SecondFaultDumpFilename == Path.GetFileName(secondFaultDump),
            "summary must parse incident.second_fault.dump_filename");

        Require(
            string.Equals(
                MainWindowViewModel.ResolveSecondFaultDumpPath(loaded.SecondFaultDumpFilename, primaryDump),
                Path.GetFullPath(secondFaultDump),
                StringComparison.OrdinalIgnoreCase),
            "existing sibling second-fault dump must resolve");
        Require(
            string.Equals(
                MainWindowViewModel.ResolveSecondFaultDumpPath(Path.GetFileName(uppercaseSecondFault), primaryDump),
                Path.GetFullPath(uppercaseSecondFault),
                StringComparison.OrdinalIgnoreCase),
            "uppercase .DMP second-fault dump must resolve");
        Require(
            MainWindowViewModel.ResolveSecondFaultDumpPath("missing.dmp", primaryDump) is null,
            "missing second-fault dump must resolve to null");
        Require(
            MainWindowViewModel.ResolveSecondFaultDumpPath(Path.GetFileName(primaryDump), primaryDump) is null,
            "second-fault dump pointing to the current dump itself must be rejected");
        Require(
            MainWindowViewModel.ResolveSecondFaultDumpPath(Path.GetFileName(nonDumpFile), primaryDump) is null,
            "non-.dmp second-fault filename must be rejected");
        Require(
            MainWindowViewModel.ResolveSecondFaultDumpPath("..\\outside.dmp", primaryDump) is null &&
            MainWindowViewModel.ResolveSecondFaultDumpPath("../outside.dmp", primaryDump) is null &&
            MainWindowViewModel.ResolveSecondFaultDumpPath(outsideDump, primaryDump) is null,
            "second-fault filename with directory separators or drive prefix must be rejected");

        // Helper log resolution: prefers dump folder, falls back to outDir.
        Require(
            MainWindowViewModel.ResolveHelperLogPath(primaryDump, otherOutDir) is null,
            "missing Helper log must resolve to null");
        var outDirHelperLog = Path.Combine(otherOutDir, "SkyrimDiag_Crash_20261129_010000_000_HelperLog.txt");
        await File.WriteAllTextAsync(outDirHelperLog, "Attached to pid=1234");
        Require(
            string.Equals(
                MainWindowViewModel.ResolveHelperLogPath(primaryDump, otherOutDir),
                Path.GetFullPath(outDirHelperLog),
                StringComparison.OrdinalIgnoreCase),
            "Helper log in outDir must resolve as fallback");
        var siblingHelperLog = Path.Combine(dumpDir, "SkyrimDiag_Crash_20261129_010000_000_HelperLog.txt");
        await File.WriteAllTextAsync(siblingHelperLog, "Attached to pid=5678");
        Require(
            string.Equals(
                MainWindowViewModel.ResolveHelperLogPath(primaryDump, otherOutDir),
                Path.GetFullPath(siblingHelperLog),
                StringComparison.OrdinalIgnoreCase),
            "Helper log beside the dump must take priority over outDir");
    }

    private static async Task CheckDumpIdentityReuseAndSharedRead(string root)
    {
        var dir = Path.Combine(root, "identity_reuse");
        Directory.CreateDirectory(dir);
        var dumpPath = Path.Combine(dir, "reuse.dmp");
        await File.WriteAllBytesAsync(dumpPath, Enumerable.Repeat((byte)0x55, 2048).ToArray());

        // ComputeAsync must succeed while another reader/writer holds the dump with shared write access.
        DumpIdentityContract realIdentity;
        using (new FileStream(
                   dumpPath,
                   FileMode.Open,
                   FileAccess.ReadWrite,
                   FileShare.ReadWrite | FileShare.Delete))
        {
            realIdentity = await DumpIdentityContract.ComputeAsync(dumpPath, CancellationToken.None);
        }
        Require(realIdentity.IsValid, "shared-write dump identity must compute cleanly");

        // Sentinel precomputed identity with identical metadata proves ResolveOrComputeAsync skips rehashing.
        var sentinelHash = new string('a', 64);
        Require(sentinelHash != realIdentity.Sha256, "fixture sentinel hash must differ from real hash");
        var precomputed = new DumpIdentityContract(
            sentinelHash,
            realIdentity.SizeBytes,
            realIdentity.LastWriteTimeUtc100ns);
        var reused = await DumpIdentityContract.ResolveOrComputeAsync(dumpPath, precomputed, CancellationToken.None);
        Require(
            reused == precomputed,
            "ResolveOrComputeAsync must reuse precomputed identity when size and FILETIME are unchanged");

        // A canceled token must throw even on the fast reuse path.
        using (var canceledCts = new CancellationTokenSource())
        {
            canceledCts.Cancel();
            var threwCanceled = false;
            try
            {
                _ = await DumpIdentityContract.ResolveOrComputeAsync(dumpPath, precomputed, canceledCts.Token);
            }
            catch (OperationCanceledException)
            {
                threwCanceled = true;
            }
            Require(threwCanceled, "ResolveOrComputeAsync must honor a canceled token on the fast reuse path");
        }

        // Changing only LastWriteTimeUtc (keeping size identical) must invalidate precomputed identity.
        File.SetLastWriteTimeUtc(dumpPath, File.GetLastWriteTimeUtc(dumpPath).AddSeconds(3));
        var recomputedAfterMtime = await DumpIdentityContract.ResolveOrComputeAsync(dumpPath, precomputed, CancellationToken.None);
        Require(
            recomputedAfterMtime.IsValid &&
            recomputedAfterMtime.Sha256 == realIdentity.Sha256 &&
            recomputedAfterMtime.LastWriteTimeUtc100ns != precomputed.LastWriteTimeUtc100ns,
            "ResolveOrComputeAsync must recompute when FILETIME changes even if size stays equal");

        // Modifying the dump invalidates metadata and forces a fresh hash.
        await File.WriteAllBytesAsync(dumpPath, Enumerable.Repeat((byte)0x66, 3072).ToArray());
        var recomputed = await DumpIdentityContract.ResolveOrComputeAsync(dumpPath, precomputed, CancellationToken.None);
        Require(
            recomputed.IsValid && recomputed.Sha256 != sentinelHash && recomputed.SizeBytes == 3072,
            "ResolveOrComputeAsync must recompute when the dump changes");

        // Null or invalid precomputed identity always computes from disk.
        var fromNull = await DumpIdentityContract.ResolveOrComputeAsync(dumpPath, null, CancellationToken.None);
        var fromInvalid = await DumpIdentityContract.ResolveOrComputeAsync(
            dumpPath,
            DumpIdentityContract.Invalid,
            CancellationToken.None);
        Require(
            fromNull == recomputed && fromInvalid == recomputed,
            "ResolveOrComputeAsync must compute when precomputed identity is missing or invalid");
    }

    private static async Task CheckRecentDumpsDefaultCapIncludesMoreThanTwelve(string root)
    {
        var dir = Path.Combine(root, "many_dumps");
        Directory.CreateDirectory(dir);
        var baseTime = new DateTime(2026, 11, 20, 0, 0, 0, DateTimeKind.Utc);
        for (var i = 0; i < 18; i++)
        {
            var dump = Path.Combine(dir, $"SkyrimDiag_Crash_20261120_0000{i:D2}_000.dmp");
            await File.WriteAllBytesAsync(dump, new byte[] { 0x4D, 0x44, 0x4D, 0x50 });
            File.SetLastWriteTimeUtc(dump, baseTime.AddMinutes(i));
        }

        var state = new DumpDiscoveryState { RegisteredRoots = new List<string> { dir } };
        var dumps = DumpDiscoveryService
            .DiscoverRecentDumpsAndLocations(state, isKorean: false)
            .RecentDumps;
        Require(dumps.Count >= 18, $"default recent-dump discovery cap must show at least 18 dumps, got {dumps.Count}");

        var nestedDump = Path.Combine(dir, "sub", "keep.dmp");
        var backupDump = Path.Combine(dir, ".skydiag-backup", "user.dmp");
        var cachedDumps = new[] { ".skydiag-analysis", ".skydiag-triage", ".SKYDIAG-LOCKS" }
            .Select(cache => Path.Combine(dir, cache, "cached.dmp"))
            .ToArray();
        foreach (var dump in cachedDumps.Append(nestedDump).Append(backupDump))
        {
            Directory.CreateDirectory(Path.GetDirectoryName(dump)!);
            await File.WriteAllBytesAsync(dump, new byte[] { 0x4D, 0x44, 0x4D, 0x50 });
        }

        // Automatic search roots can contain more recent dumps than the test root.
        var discoveredPaths = DumpDiscoveryService
            .DiscoverRecentDumpsAndLocations(state, isKorean: false, maxResults: int.MaxValue)
            .RecentDumps
            .Select(dump => dump.FullPath)
            .ToHashSet(StringComparer.OrdinalIgnoreCase);
        Require(discoveredPaths.Contains(nestedDump), "recent-dump discovery must visit ordinary subfolders");
        Require(discoveredPaths.Contains(backupDump), "recent-dump discovery must keep dumps in .skydiag-backup");
        foreach (var cachedDump in cachedDumps)
        {
            Require(!discoveredPaths.Contains(cachedDump), $"recent-dump discovery must skip {cachedDump}");
        }
    }

    private static async Task CheckOtherProcessPresentation(string root)
    {
        var dir = Path.Combine(root, "other_process");
        Directory.CreateDirectory(dir);
        var dump = Path.Combine(dir, "SkyrimDiag_Crash_20261204_035540_780.dmp");
        await File.WriteAllBytesAsync(dump, new byte[] { 0x4D, 0x44, 0x4D, 0x50 });
        var identity = await DumpIdentityContract.ComputeAsync(dump, CancellationToken.None);
        var node = JsonNode.Parse(BuildSummary(identity))!.AsObject();
        node["analysis"]!["target_status"] = "other";
        node["quick_answer"] = new JsonObject
        {
            ["kind"] = "other_process", ["case"] = "other_process",
            ["headline"] = "Example.exe", ["action"] = "Check the dump source."
        };
        var path = NativeAnalyzerBridge.ResolveSummaryPath(dump, dir);
        await File.WriteAllTextAsync(path, node.ToJsonString());
        foreach (var korean in new[] { false, true })
        {
            var vm = new MainWindowViewModel(isKorean: korean) { CurrentDumpPath = dump };
            vm.PopulateSummary(AnalysisSummary.LoadFromSummaryFile(path));
            Require(vm.IncidentHeading.Kind == "other_process" && vm.QuickAnswerModFile.Length == 0 &&
                vm.Suspects.Count == 0 && vm.ModNameText.Length == 0 && !vm.ShowCorrelationBadge,
                "a non-game executable is not a mod candidate");
            foreach (var text in new[] { vm.BuildCommunityShareText(), vm.BuildSummaryClipboardText() })
                Require(text!.Contains("Example.exe") && !text.Contains("CTD"), "share the process warning");
        }
    }

    private static async Task CheckProcessExitPresentation(string root)
    {
        var dir = Path.Combine(root, "process_exit");
        Directory.CreateDirectory(dir);
        var dump = Path.Combine(dir, "SkyrimDiag_Crash_20261204_035540_780.dmp");
        await File.WriteAllBytesAsync(dump, new byte[] { 0x4D, 0x44, 0x4D, 0x50 });
        var identity = await DumpIdentityContract.ComputeAsync(dump, CancellationToken.None);
        var node = JsonNode.Parse(BuildSummary(identity))!.AsObject();
        node["analysis"]!["is_process_exit_crash"] = true;
        node["exception"] = new JsonObject
        {
            ["module_plus_offset"] = "Precision.dll+0x10",
            ["inferred_mod_name"] = "Precision",
        };
        // Even if a saved summary contains old candidate data, the viewer
        // should display the classification and the cleanup location.
        node["suspects"] = new JsonArray(new JsonObject
        {
            ["module_filename"] = "Precision.dll",
            ["confidence"] = "Medium",
        });
        node["next_action_index"] = 0;
        var summaryPath = NativeAnalyzerBridge.ResolveSummaryPath(dump, dir);
        foreach (var korean in new[] { false, true })
        {
            var headline = korean ? "게임이 켜지는 도중에 종료되면서 오류가 났습니다." : "An error happened while the game was closing.";
            var action = korean ? "작업 관리자에서 SkyrimSE.exe를 끝내고 다시 켜 보세요." : "End SkyrimSE.exe in Task Manager and try again.";
            node["quick_answer"] = new JsonObject
            {
                ["kind"] = "process_exit_crash",
                ["case"] = "process_exit_crash",
                ["likelihood"] = "none",
                ["headline"] = headline,
                ["action"] = action,
            };
            node["summary_sentence"] = headline;
            node["recommendations"] = new JsonArray((korean ? "[프로세스 종료] " : "[Process exit] ") + action);
            await File.WriteAllTextAsync(summaryPath, node.ToJsonString());
            var summary = AnalysisSummary.LoadFromSummaryFile(summaryPath);
            var vm = new MainWindowViewModel(isKorean: korean) { CurrentDumpPath = dump };
            vm.PopulateSummary(summary);
            var classification = korean ? "프로세스 종료 중 오류" : "PROCESS_EXIT_CRASH";
            var cleanup = korean ? "정리 중 오류 위치: " : "Cleanup fault location: ";
            Require(vm.BucketText == (korean ? "분류: " : "Classification: ") + classification && vm.ModuleText == cleanup + "Precision.dll+0x10",
                "viewer shows the process-exit classification and separates the cleanup location");
            Require(vm.Suspects.Count == 1 && vm.ModNameText.Length == 0 &&
                    vm.Suspects[0].Module == (korean ? "프로세스 종료 중 오류" : "Error during process exit") &&
                    vm.Suspects[0].Reason.Contains(korean ? "오류가 난 위치만으로" : "Its location alone"),
                "the viewer shows one explanation instead of a module candidate");
            Require(vm.QuickActionsValue == action, "the viewer shows the process-exit next action");
            var community = vm.BuildCommunityShareText()!;
            var clipboard = vm.BuildSummaryClipboardText()!;
            foreach (var text in new[] { community, clipboard })
            {
                Require(text.Contains(classification) && text.Contains(action) &&
                        text.Contains(cleanup + "Precision.dll+0x10") &&
                        !text.Contains("Primary suspect") && !text.Contains("유력 후보") &&
                        !text.Contains(vm.Suspects[0].Reason) &&
                        !text.Contains("Disable") && !text.Contains("끄거나"),
                    "sharing retains classification, cleanup location, and shutdown guidance");
            }
            Require(!community.Contains("CTD Report") && !clipboard.Contains("Inferred mod"),
                "sharing names no in-play crash or suspected mod");
        }
    }

    private static async Task CheckLateHelperLogWatch(string root)
    {
        var dir = Directory.CreateDirectory(Path.Combine(root, "late-helper-log")).FullName;
        var dump = Path.Combine(dir, "capture.dmp");
        var expected = Path.Combine(dir, "capture_HelperLog.txt");
        using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(10));
        var watch = MainWindowViewModel.WaitForSiblingHelperLogAsync(dump, timeout.Token);
        var otherLog = Path.Combine(dir, "other_HelperLog.txt");
        await File.WriteAllTextAsync(otherLog, "Helper session");
        await Task.WhenAny(watch, Task.Delay(500));
        Require(!watch.IsCompleted, "watch waits for the selected dump's log");
        File.Move(otherLog, expected);
        Require(await watch == expected, "watch finds a late log renamed into place");
        Require(await MainWindowViewModel.WaitForSiblingHelperLogAsync(dump, timeout.Token) == expected,
            "watch rechecks a log that already exists");

        File.Delete(expected);
        watch = MainWindowViewModel.WaitForSiblingHelperLogAsync(dump, timeout.Token);
        await File.WriteAllTextAsync(expected, "Helper session");
        Require(await watch == expected, "watch finds a late log written directly");

        using var changedDump = new CancellationTokenSource();
        var staleWatch = MainWindowViewModel.WaitForSiblingHelperLogAsync(Path.Combine(dir, "previous.dmp"), changedDump.Token);
        changedDump.Cancel();
        try
        {
            await staleWatch.WaitAsync(timeout.Token);
            Require(false, "the previous watch must be canceled");
        }
        catch (OperationCanceledException ex) when (ex.CancellationToken == changedDump.Token)
        {
            Require(staleWatch.IsCanceled, "the previous watch ends after cancellation");
        }
    }

    private static async Task CheckCrashShareWithHangBucket(string root)
    {
        const string bucket = "HANG1-0123456789abcdef";
        var summaryPath = Path.Combine(root, "crash-share.json");
        await File.WriteAllTextAsync(summaryPath, $$"""
            {
              "analysis": { "is_hang_like": true },
              "crash_bucket_key": "{{bucket}}",
              "quick_answer": { "kind": "crash", "case": "second_fault", "headline": "A crash ended the game." }
            }
            """);
        var summary = AnalysisSummary.LoadFromSummaryFile(summaryPath);
        Require(summary.IsHangLike && summary.QuickAnswer?.Kind == "crash" && summary.CrashBucketKey == bucket,
            "the fixture has a crash quick answer and a freeze bucket");
        foreach (var korean in new[] { false, true })
        {
            var vm = new MainWindowViewModel(isKorean: korean);
            vm.PopulateSummary(summary);
            var share = vm.BuildCommunityShareText()!;
            Require(share.StartsWith(korean ? "🔴 Skyrim CTD 리포트" : "🔴 Skyrim CTD Report", StringComparison.Ordinal) &&
                    share.Contains(korean ? "🔍 유형: CTD" : "🔍 Type: CTD", StringComparison.Ordinal) &&
                    !share.Contains(bucket, StringComparison.Ordinal),
                "the short share text uses CTD for the heading and type");
            Require(vm.BuildSummaryClipboardText()!.Contains(bucket, StringComparison.Ordinal),
                "the detailed clipboard summary retains the bucket");
        }
    }

    private static async Task CheckMainThreadWaiterPresentation(string root, DumpIdentityContract identity)
    {
        const string module = "CommunityShaders.dll";
        var path = Path.Combine(root, "waiter-summary.json");
        var node = JsonNode.Parse(BuildSummary(identity))!.AsObject();
        node["analysis"]!["is_crash_like"] = false;
        node["analysis"]!["is_hang_like"] = true;
        foreach (var korean in new[] { false, true })
        {
            var grade = korean ? "중간" : "Medium";
            var agreement = korean ? "콜스택에서 확인한 메인 스레드 대기" : "Main-thread wait on the call stack";
            node["actionable_candidates"] = new JsonArray(new JsonObject
            {
                ["status_id"] = "main_thread_waiter",
                ["confidence"] = grade,
                ["module_filename"] = module,
                ["primary_identifier"] = module,
                ["supporting_families"] = new JsonArray("main_thread_waiter"),
            });
            await File.WriteAllTextAsync(path, node.ToJsonString());
            var vm = new MainWindowViewModel(isKorean: korean);
            vm.PopulateSummary(AnalysisSummary.LoadFromSummaryFile(path));
            Require(vm.QuickConfidenceValue == agreement, "the header must describe the wait on the call stack");
            Require(vm.Suspects.Count == 1 && vm.Suspects[0].Module == module && vm.Suspects[0].Confidence == grade,
                "the main-thread wait row must show the module and its confidence");
            foreach (var text in new[] { vm.BuildCommunityShareText(), vm.BuildSummaryClipboardText() })
            {
                Require(text is not null && text.Contains((korean ? "메인 스레드 대기: " : "Main-thread wait: ") + module) &&
                        !text.Contains(korean ? "CrashLogger 기준:" : "CrashLogger context:"),
                    "shared evidence must identify the main-thread wait");
                Require(text!.Contains(korean ? "근거 합의: 콜스택에서 확인한 메인 스레드 대기"
                                              : "Evidence agreement: Main-thread wait on the call stack"),
                    "shared evidence agreement must describe the wait on the call stack");
            }

            var candidates = node["actionable_candidates"]!.AsArray();
            var first = candidates[0]!.AsObject();
            candidates.Add(new JsonObject
            {
                ["status_id"] = "reference_clue",
                ["primary_identifier"] = "SmoothCam.dll",
                ["supporting_families"] = new JsonArray("actionable_stack"),
            });
            await File.WriteAllTextAsync(path, node.ToJsonString());
            vm.PopulateSummary(AnalysisSummary.LoadFromSummaryFile(path));
            var community = vm.BuildCommunityShareText();
            var clipboard = vm.BuildSummaryClipboardText();

            first["has_conflict"] = true;
            await File.WriteAllTextAsync(path, node.ToJsonString());
            var conflictingWaiter = AnalysisSummary.LoadFromSummaryFile(path);
            Require(conflictingWaiter.ActionableCandidates[0].HasConflict, "the fixture must load the conflict flag");
            vm.PopulateSummary(conflictingWaiter);
            Require(vm.QuickConfidenceValue == agreement && vm.Suspects[0].Confidence == grade &&
                    vm.ConflictComparisonRows.Count == 0,
                "the waiter header and row must keep their labels when the conflict flag is set");
            Require(vm.BuildCommunityShareText() == community && vm.BuildSummaryClipboardText() == clipboard,
                "the conflict flag must leave both waiter share texts unchanged");

            foreach (var status in new[] { "related", "conflicting" })
            {
                first["status_id"] = status;
                first["has_conflict"] = status == "related";
                first["supporting_families"] = new JsonArray("crash_logger_frame");
                await File.WriteAllTextAsync(path, node.ToJsonString());
                vm.PopulateSummary(AnalysisSummary.LoadFromSummaryFile(path));
                var conflictAgreement = korean ? "Crash Logger 프레임 대 스택 분석" : "Crash Logger frame vs actionable stack";
                var firstLine = module + (korean ? " <- Crash Logger 프레임" : " <- Crash Logger frame");
                var secondLine = korean ? "SmoothCam.dll <- 스택 분석" : "SmoothCam.dll <- actionable stack";
                var clipboardLabel = korean ? "충돌 세부: " : "Conflict detail: ";
                Require(vm.QuickConfidenceValue == conflictAgreement && vm.ConflictComparisonRows.Count == 2,
                    "the usual conflicting candidates must retain their header and comparison rows");
                community = vm.BuildCommunityShareText()!;
                clipboard = vm.BuildSummaryClipboardText()!;
                Require(community.Contains(conflictAgreement) && community.Contains("⚖️ " + firstLine) &&
                        community.Contains("⚖️ " + secondLine) && clipboard.Contains(conflictAgreement) &&
                        clipboard.Contains(clipboardLabel + firstLine) && clipboard.Contains(clipboardLabel + secondLine),
                    "the usual conflicting candidates must retain both conflict lines in each share text");
            }

            // The analyzer names the candidate it compared. The list order
            // alone would name the one in between.
            candidates.Add(new JsonObject
            {
                ["status_id"] = "related",
                ["primary_identifier"] = "Rival.dll",
                ["has_conflict"] = true,
                ["supporting_families"] = new JsonArray("crash_logger_object_ref"),
            });
            node["conflict_peer_index"] = 2;
            await File.WriteAllTextAsync(path, node.ToJsonString());
            vm.PopulateSummary(AnalysisSummary.LoadFromSummaryFile(path));
            foreach (var text in new[] { vm.BuildCommunityShareText()!, vm.BuildSummaryClipboardText()! })
            {
                Require(text.Contains($"{module} / Rival.dll") && text.Contains("Rival.dll <- ") && !text.Contains("SmoothCam.dll <- "),
                    "both share texts must compare the pair the analyzer compared");
            }
            Require(vm.ConflictComparisonRows.Count == 2 && vm.ConflictComparisonRows[1].Candidate == "Rival.dll" &&
                    vm.PlainClueItems.Any(clue => clue.Contains("Rival.dll")) && !vm.PlainClueItems.Any(clue => clue.Contains("SmoothCam.dll")),
                "the comparison and the plain clue must name the same pair");
            candidates.Add(new JsonObject { ["has_conflict"] = true });  // index 3 has no name
            foreach (var bad in new[] { 0, 3, 4, -1 })
            {
                node["conflict_peer_index"] = bad;
                await File.WriteAllTextAsync(path, node.ToJsonString());
                vm.PopulateSummary(AnalysisSummary.LoadFromSummaryFile(path));
                Require(vm.BuildCommunityShareText()!.Contains("SmoothCam.dll <- "), "an unusable index falls back to the next candidate");
            }
        }
    }

    private static void CheckPlainDetails(string root, DumpIdentityContract identity)
    {
        const string primary = "FirstMod.dll";
        const string secondary = "SecondMod.dll";
        var path = Path.Combine(root, "plain-details-summary.json");

        AnalysisSummary Load(JsonObject node)
        {
            File.WriteAllText(path, node.ToJsonString());
            return AnalysisSummary.LoadFromSummaryFile(path);
        }

        static JsonObject Candidate(string name, string grade, string status, params string[] families) => new()
        {
            ["status_id"] = status,
            ["confidence"] = grade,
            ["module_filename"] = name,
            ["primary_identifier"] = name,
            ["explanation"] = "actionable_stack at 0x1234 [machine detail]",
            ["supporting_families"] = new JsonArray(families.Select(family => JsonValue.Create(family)).ToArray()),
        };

        foreach (var korean in new[] { false, true })
        {
            var vm = new MainWindowViewModel(isKorean: korean);
            var node = JsonNode.Parse(BuildSummary(identity))!.AsObject();
            var action = korean ? "게임을 다시 켜 보세요." : "Restart the game.";
            var firstCheck = korean ? "같은 위치에서 재현되나요?" : "Does it happen in the same place?";
            var secondCheck = korean ? "그래픽 드라이버를 확인하세요." : "Check the graphics driver.";
            var lastCheck = korean ? "최근 업데이트한 모드를 확인하세요." : "Check mods you updated recently.";
            var answer = new JsonObject
            {
                ["kind"] = "crash",
                ["case"] = "candidate",
                ["headline"] = primary,
                ["suspect_file"] = primary,
                ["action"] = action,
            };
            var top = Candidate(primary, "High", "cross_validated", "crash_logger_frame", "actionable_stack");
            var candidates = new JsonArray(top,
                Candidate(secondary, "High", "related", "actionable_stack"),
                Candidate("Ref.esp", "High", "reference_clue", "crash_logger_object_ref"),
                Candidate("ThirdMod.dll", "중간", "related", "crash_logger_frame"),
                Candidate("FourthMod.dll", "Low", "related", "actionable_stack"));
            var crashLogger = new JsonObject
            {
                ["object_refs"] = new JsonArray(
                    new JsonObject { ["esp_name"] = "Nearby.esp", ["best_object_type"] = "NPC", ["relevance_score"] = 14 }),
            };
            node["quick_answer"] = answer;
            node["actionable_candidates"] = candidates;
            node["crash_logger"] = crashLogger;
            node["history_correlation"] = new JsonObject { ["count"] = 4 };
            node["recommendations"] = new JsonArray(
                $"[Check] 12. {action}", $"[Check] {firstCheck}", $"[Verify] {firstCheck}",
                $"[Verify]   {secondCheck}", " ", "[Check]",
                "No recommendation text was generated.", "권장 조치 문구가 생성되지 않았습니다.");
            node["troubleshooting_steps"] = new JsonObject
            {
                ["steps"] = new JsonArray($"[Verify] {secondCheck}", $"17. [Check] {lastCheck}", "Extra step"),
            };

            vm.PopulateSummary(Load(node), hasRelatedLogs: true);
            Require(vm.PlainCluesHeading == (korean ? "왜 이 모드를 의심했나요?" : "Why this mod?"),
                "the plain clue heading should identify a named mod");
            Require(vm.PlainClueItems.Count == 3 &&
                    vm.PlainClueItems[0].Contains("Crash Logger") && vm.PlainClueItems[0].Contains(primary) &&
                    vm.PlainClueItems[0].Contains(korean ? "모두" : "Both") &&
                    vm.PlainClueItems[1].Contains("Nearby.esp") && vm.PlainClueItems[2].Contains("4"),
                "the simple CTD explanation should show the two sources, the different ESP and the repeat count");
            Require(vm.PlainLeadItems.Select(item => item.Name).SequenceEqual(new[] { secondary, "Ref.esp", "ThirdMod.dll" }) &&
                    vm.PlainLeadItems.Select(item => item.ConfidenceLabel).SequenceEqual(korean
                        ? new[] { "가능성 높음", "참고 단서", "가능성 중간" }
                        : new[] { "High", "Reference clue", "Medium" }) &&
                    vm.PlainLeadItems[1].Summary.Contains(korean ? "참고 단서" : "a clue to check"),
                "only three other leads should appear in source order with localized labels and short explanations");
            Require(vm.PlainClueItems.Concat(vm.PlainLeadItems.Select(item => item.Summary)).All(text =>
                    !text.Contains("actionable_stack") && !text.Contains("0x1234") && !text.Contains("[machine detail]")),
                "the plain explanation should never echo analyzer IDs, addresses or machine tags");
            Require(vm.PlainCheckItems.SequenceEqual(new[]
                {
                    new PlainCheckItem("1", firstCheck), new PlainCheckItem("2", secondCheck), new PlainCheckItem("3", lastCheck),
                }), "additional checks should be de-tagged, deduplicated against the first action and capped at three");
            Require(vm.PlainDetailsHint == (korean
                    ? "핵심 단서 요약 · 함께 볼 후보 · 추가 확인 · 관련 로그"
                    : "Key clues · Other leads · More checks · Related logs"),
                "the localized hint should list only sections the current result contains");

            top["has_conflict"] = true;
            candidates[1]!["has_conflict"] = true;
            crashLogger["pairing"] = new JsonObject { ["ambiguous"] = true };
            vm.PopulateSummary(Load(node));
            Require(vm.PlainClueItems.Count == 2 && vm.PlainClueItems[0].Contains(primary) &&
                    vm.PlainClueItems[0].Contains(secondary) && vm.PlainClueItems[0].Contains(korean ? "갈려" : "split") &&
                    !vm.PlainClueItems.Any(clue => clue.Contains("Nearby.esp")) &&
                    !vm.PlainDetailsHint.Contains(korean ? "관련 로그" : "Related logs"),
                "conflicts should name both leads and omit an ambiguously paired ESP and unavailable log links");
            Require(vm.PlainLeadItems.Count > 0 && vm.PlainLeadItems[0].Name == secondary &&
                    !vm.PlainLeadItems[0].Summary.Contains(korean ? "다른 원인을 가리키는 단서" : "while others point elsewhere") &&
                    vm.PlainLeadItems[0].Summary.Contains(korean ? "실행 기록" : "what the game was running"),
                "the second conflicting lead should describe its own signal rather than repeating generic conflict text");

            // Conflict where the other candidate IS the CrashLogger culprit ESP must not duplicate that ESP in clues.
            candidates[1]!["primary_identifier"] = "Nearby.esp";
            candidates[1]!["module_filename"] = "Nearby.esp";
            crashLogger["pairing"] = new JsonObject { ["ambiguous"] = false };
            vm.PopulateSummary(Load(node));
            Require(vm.PlainClueItems.Count(clue => clue.Contains("Nearby.esp")) == 1,
                "conflict clue already naming the culprit ESP must not duplicate it as a nearby-data clue");
            candidates[1]!["primary_identifier"] = secondary;
            candidates[1]!["module_filename"] = secondary;
            candidates[1]!["has_conflict"] = false;
            crashLogger["pairing"] = new JsonObject { ["ambiguous"] = true };

            // Unsafe disable recommendations, technical jargon, and partial primary-action duplicates must be filtered out.
            node["recommendations"] = new JsonArray(
                $"[Check] {action} Extra context after primary action.",
                "[Check] Disable or remove BadMod.dll to test.",
                "[Check] BadMod.dll 모드를 비활성화하고 다시 테스트하세요.",
                "[Check] ExceptionCode=0xC0000005 (Access Violation). Check the WCT tab.",
                "[Check] Crash Logger frame first: inspect stackwalk.",
                $"[Verify] {firstCheck}");
            node.Remove("troubleshooting_steps");
            vm.PopulateSummary(Load(node));
            Require(vm.PlainCheckItems.Count == 1 && vm.PlainCheckItems[0].Text == firstCheck,
                "plain checks must filter out wrapped duplicates, unsafe mod-disabling advice, and technical jargon");

            var technicalChecks = korean
                ? new[]
                {
                    $"Tullius 콜스택이 DLL 후보 {primary}을(를) 가리킵니다.",
                    "콜 스택에서 시스템 DLL이 아닌 첫 모듈을 확인하세요.",
                    "Crash Logger의 오브젝트 참조 목록을 확인하세요.",
                    "RSI/BSTriShape 충돌 지점을 확인하세요.",
                    "xEdit에서 연결된 MGEF에 투사체(PROJ)가 있는지 확인하세요.",
                    "WCT cycle이 없으면 무한루프/바쁜 대기(busy wait) 가능성도 있습니다.",
                    "신호 하나가 winmm.dll을(를) 가리킵니다(근거: 스택 분석).",
                    "신호 하나가 PrismaUI.dll을(를) 가리킵니다(근거: 후킹 점프 코드 주인).",
                }
                : new[]
                {
                    $"Tullius callstack points to DLL candidate {primary}.",
                    "Check the first non-system module in the CALL STACK.",
                    "Inspect Crash Logger object references for the spell.",
                    "Check the SpellItem* in register RSI.",
                    "Check the linked MGEF for an empty Projectile (PROJ) field.",
                    "No WCT cycle: possible infinite loop / busy wait.",
                    "One signal points to winmm.dll (actionable stack).",
                    "One signal points to PrismaUI.dll (hook stub owner).",
                };
            var fileNameCheck = korean
                ? "CallstackTools.dll이 현재 게임 버전과 맞는지 확인하세요."
                : "Check whether CallstackTools.dll supports your game version.";
            var taggedTechnicalChecks = technicalChecks.Select(text => $"[Check] {text}").ToArray();
            node["recommendations"] = new JsonArray(taggedTechnicalChecks
                .Concat(new[] { $"[Check] {firstCheck}", $"[Verify] {lastCheck}", $"[Verify] {fileNameCheck}" })
                .Select(text => JsonValue.Create(text)).ToArray());
            vm.PopulateSummary(Load(node));
            Require(vm.PlainCheckItems.Select(item => item.Text).SequenceEqual(new[] { firstCheck, lastCheck, fileNameCheck }),
                "plain checks must hide stack and object analysis while keeping repeat, update and version checks");
            Require(vm.ImmediateRecommendations.SequenceEqual(technicalChecks.Append(firstCheck)) &&
                    vm.Recommendations.Take(technicalChecks.Length).SequenceEqual(taggedTechnicalChecks) &&
                    vm.VerificationRecommendations.SequenceEqual(new[] { lastCheck, fileNameCheck }),
                "raw diagnostics must keep the original technical and ordinary recommendations");

            // Freeze history correlation must say freeze/프리징, not crash/크래시.
            node["history_correlation"] = new JsonObject { ["count"] = 3 };
            node.Remove("recommendations");
            node.Remove("troubleshooting_steps");
            top["status_id"] = "main_thread_waiter";
            top["has_conflict"] = false;
            top["supporting_families"] = new JsonArray("main_thread_waiter");
            answer["kind"] = "freeze";
            answer["case"] = "main_thread_waiter";
            node["analysis"]!["is_hang_like"] = true;
            vm.PopulateSummary(Load(node));
            Require(vm.PlainClueItems.Count == 2 && vm.PlainClueItems[0].Contains(primary) &&
                    vm.PlainClueItems[0].Contains(korean ? "기다리며" : "waiting") &&
                    vm.PlainClueItems[1].Contains(korean ? "프리징" : "freeze pattern") &&
                    vm.PlainCheckItems.Count == 0,
                "a freeze should explain what the game was waiting for, use freeze wording for repeats, and discard earlier steps");

            var oldFreeze = node["freeze_analysis"]?.DeepClone();
            node["freeze_analysis"] = new JsonObject
            {
                ["recurrence"] = new JsonObject { ["occurrences"] = 2, ["match"] = "wait_site" },
            };
            var likelihood = korean ? "가능성 중간" : "possible";
            var note = korean ? "같은 대기 2회. 원인은 다를 수 있습니다." : "Same wait 2 times. Causes may differ.";
            answer["likelihood_text"] = likelihood;
            answer["context_note"] = note;
            var waitSummary = Load(node);
            vm.PopulateSummary(waitSummary);
            var sharedLines = vm.BuildQuickAnswerLines(waitSummary);
            Require(sharedLines[0] == primary + " — " + likelihood && sharedLines[1] == note &&
                    vm.QuickAnswerContextNote == note, "display and share the repeat caveat after the graded suspect");
            Require(vm.ShowCorrelationBadge && vm.CorrelationBadgeText.Contains("2") &&
                    vm.CorrelationBadgeText.Contains(korean ? "원인은 다를" : "Causes may differ") &&
                    vm.PlainClueItems.Last().Contains(korean ? "원인은 서로 다를" : "causes may differ"),
                "the badge and clue must distinguish a repeated wait from a shared cause");
            answer.Remove("context_note");
            answer.Remove("likelihood_text");
            node["freeze_analysis"]!["recurrence"]!["match"] = "mechanism";
            vm.PopulateSummary(Load(node));
            Require(vm.ShowCorrelationBadge && vm.CorrelationBadgeText.Contains("2") &&
                    vm.PlainClueItems.Last().Contains("2") && vm.QuickAnswerContextNote.Length == 0 &&
                    !vm.CorrelationBadgeText.Contains(korean ? "원인은 다를" : "Causes may differ"),
                "mechanism counts must use episodes instead of raw buckets");
            node["freeze_analysis"]!["recurrence"] = null;
            vm.PopulateSummary(Load(node));
            Require(!vm.ShowCorrelationBadge && vm.PlainClueItems.Count == 1,
                "a weak freeze signature must not show the generic repeat count");
            node["freeze_analysis"] = oldFreeze;

            // lock_owner freeze where QuickAnswerModFile != ActionableCandidates[0] must explain QuickAnswer's mod.
            node.Remove("history_correlation");
            answer["case"] = "lock_owner";
            answer["suspect_mod"] = "LockHolder";
            answer["suspect_file"] = "LockHolder.dll";
            vm.PopulateSummary(Load(node));
            Require(vm.PlainClueItems.Single().Contains("LockHolder") &&
                    !vm.PlainClueItems[0].Contains(primary),
                "when QuickAnswer names a mod absent from ActionableCandidates[0], the primary clue must match QuickAnswer");
            answer["suspect_mod"] = primary;
            answer["suspect_file"] = primary;

            answer["case"] = "modal_dialog";
            vm.PopulateSummary(Load(node));
            Require(vm.PlainClueItems.Single().Contains(korean ? "오류 창" : "error window"),
                "an error dialog should take precedence over candidate-specific freeze wording");

            // Non-mod causes keep suspect_file in real summaries (e.g. external_software, gpu_driver, second_fault_crash)
            // and must still hide residual candidates and keep "Why this result?".
            foreach (var cause in new[]
            {
                "gpu_driver", "external_software", "crash_logger_thread_dump", "damaged_save",
                "deadlock", "engine_lock_deadlock", "engine_spin_nan", "second_fault_crash", "crash_logger_later_crash",
                "known_issue", "known_mechanism",
            })
            {
                answer["case"] = cause;
                answer["suspect_file"] = cause is "gpu_driver" or "external_software" or "crash_logger_thread_dump"
                    or "second_fault_crash" or "crash_logger_later_crash" ? "ExternalOrSecond.dll" : "";
                vm.PopulateSummary(Load(node));
                Require(vm.PlainLeadItems.Count == 0 && vm.PlainClueItems.Count is 1 or 2 &&
                        !vm.PlainClueItems.Any(clue => clue.Contains(primary)) &&
                        vm.PlainCluesHeading == (korean ? "왜 이렇게 판단했나요?" : "Why this result?") &&
                        vm.PlainDetailsHint == (korean ? "핵심 단서 요약" : "Key clues"),
                    $"non-mod cause {cause} should explain the incident without surfacing residual candidates");
            }
            answer.Remove("suspect_file");
            answer["case"] = "candidate";
            // Non-incidents must suppress PlainCheckItems even when recommendations exist.
            node["recommendations"] = new JsonArray("[Forced close] ExceptionCode=0xC0000005", "[Check] Extra step");
            foreach (var kind in new[] { "clean_exit", "forced_close", "slow_shutdown", "snapshot" })
            {
                answer["kind"] = kind;
                vm.PopulateSummary(Load(node));
                Require(vm.PlainLeadItems.Count == 0 && vm.PlainCheckItems.Count == 0 &&
                        vm.PlainClueItems.Count is 1 or 2 &&
                        !vm.PlainClueItems.Any(clue => clue.Contains(primary)),
                    $"non-incident {kind} should have a tailored clue and no mod candidates or extra checks");
            }
            answer["kind"] = "process_exit_crash";
            vm.PopulateSummary(Load(node));
            Require(vm.PlainLeadItems.Count == 0 && vm.PlainClueItems.Count is 1 or 2 &&
                    !vm.PlainClueItems.Any(clue => clue.Contains(primary)),
                "process_exit_crash should have a tailored clue and no mod candidates");
            node.Remove("recommendations");

            node.Remove("actionable_candidates");
            node.Remove("crash_logger");
            node["analysis"]!["is_hang_like"] = false;
            answer["kind"] = "crash";
            answer["why_not_certain"] = korean ? "단서가 하나만 남았습니다." : "Only one clue survived.";
            vm.PopulateSummary(Load(node));
            Require(vm.PlainClueItems.Single() == answer["why_not_certain"]!.GetValue<string>() &&
                    vm.PlainLeadItems.Count == 0, "sparse results should fall back to the plain reason and hide placeholder leads");

            // Truly legacy summary with quick_answer == null must fall back cleanly without crashing.
            var legacyNode = JsonNode.Parse(node.ToJsonString())!.AsObject();
            legacyNode.Remove("quick_answer");
            legacyNode["summary_sentence"] = korean ? "이전 요약 결론입니다." : "Legacy summary conclusion.";
            vm.PopulateSummary(Load(legacyNode));
            Require(vm.PlainClueItems.Single() == legacyNode["summary_sentence"]!.GetValue<string>(),
                "summaries without quick_answer must fall back cleanly to SummarySentence");

            node["suspects"] = new JsonArray(new JsonObject
            {
                ["module_filename"] = "LegacyMod.dll",
                ["confidence"] = "Low",
            });
            vm.PopulateSummary(Load(node));
            Require(vm.PlainLeadItems.Single().Name == "LegacyMod.dll" &&
                    vm.PlainLeadItems[0].ConfidenceLabel == (korean ? "가능성 낮음" : "Low"),
                "legacy module suspects should still appear as an alternative when structured candidates are absent");

            answer["kind"] = "freeze";
            answer["case"] = "main_thread_waiter";
            answer["suspect_file"] = primary;
            answer["suspect_mod"] = "First Mod";
            node["analysis"]!["is_hang_like"] = true;
            vm.PopulateSummary(Load(node));
            Require(vm.Suspects[0].Module.Contains(primary) && vm.PlainLeadItems.Count == 0,
                "a legacy freeze must not repeat the primary mod or suggest stack entries marked as non-candidates");
            vm.ClearSummary();
            Require(vm.PlainClueItems.Count == 0 && vm.PlainLeadItems.Count == 0 && vm.PlainCheckItems.Count == 0 &&
                    vm.PlainCluesHeading.Length == 0 && vm.PlainDetailsHint.Length == 0,
                "clearing the result must also clear all plain details");

            // Real share_text_cases fixtures must stay jargon-free and non-contradictory.
            var casesDir = Path.Combine(Directory.GetCurrentDirectory(), "tests", "data", "share_text_cases");
            if (Directory.Exists(casesDir))
            {
                var forced = AnalysisSummary.LoadFromSummaryFile(Path.Combine(casesDir, "forced_close_summary.json"));
                vm.PopulateSummary(forced);
                Require(vm.PlainLeadItems.Count == 0 && vm.PlainCheckItems.Count == 0,
                    "real forced_close fixture must emit no leads or extra checks in Tier 2");

                var slow = AnalysisSummary.LoadFromSummaryFile(Path.Combine(casesDir, "slow_shutdown_summary.json"));
                vm.PopulateSummary(slow);
                Require(vm.PlainLeadItems.Count == 0 && vm.PlainCheckItems.Count == 0,
                    "real slow_shutdown fixture must emit no leads or extra checks in Tier 2");

                var freezeEsp = AnalysisSummary.LoadFromSummaryFile(Path.Combine(casesDir, "freeze_scan_esp_reference_summary.json"));
                vm.PopulateSummary(freezeEsp);
                Require(vm.PlainLeadItems.Count == 0 &&
                        !vm.PlainClueItems.Any(c => c.Contains("튕길 때") || c.Contains("crash log also mentions")),
                    "real freeze_scan_esp_reference fixture must not emit crash wording or ESP leads");

                var qaFixture = AnalysisSummary.LoadFromSummaryFile(Path.Combine(casesDir, "quick_answer_summary.json"));
                vm.PopulateSummary(qaFixture);
                Require(!vm.PlainCheckItems.Any(c => c.Text.Contains("Crash Logger frame") || c.Text.Contains("0x")),
                    "real quick_answer fixture must filter technical recommendations from Tier 2 checks");

                var conflictFixture = AnalysisSummary.LoadFromSummaryFile(Path.Combine(casesDir, "conflicting_summary.json"));
                vm.PopulateSummary(conflictFixture);
                Require(vm.PlainClueItems.Count == 1 && vm.PlainLeadItems.Count >= 1 &&
                        !vm.PlainLeadItems[0].Summary.Contains(korean ? "다른 원인을 가리키는 단서" : "while others point elsewhere"),
                    "real conflicting fixture must not duplicate the conflicting ESP and must explain the secondary lead's own signal");
            }
        }
    }

    private static void Require(bool condition, string message)
    {
        if (!condition)
        {
            throw new InvalidOperationException(message);
        }
    }
}
