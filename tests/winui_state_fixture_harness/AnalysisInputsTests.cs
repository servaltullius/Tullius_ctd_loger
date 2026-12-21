using System.Security.Cryptography;
using System.Text;
using System.Text.Json.Nodes;
using SkyrimDiagDumpToolWinUI;

internal static partial class Program
{
    private static string HashFile(string path) =>
        Convert.ToHexString(SHA256.HashData(File.ReadAllBytes(path))).ToLowerInvariant();

    private static JsonObject Fingerprint(string path, bool sameDirectory = true) => new()
    {
        ["filename"] = Path.GetFileName(path),
        ["sha256"] = HashFile(path),
        ["same_directory"] = sameDirectory,
    };

    private static async Task CheckAnalysisInputs(string root)
    {
        var dir = Directory.CreateDirectory(Path.Combine(root, "inputs")).FullName;
        var output = Directory.CreateDirectory(Path.Combine(root, "inputs-out")).FullName;
        const string timestamp = "20040102_030405_678";
        var dump = Path.Combine(dir, $"SkyrimDiag_Crash_{timestamp}.dmp");
        await File.WriteAllTextAsync(dump, "input fixture");
        var identity = await DumpIdentityContract.ComputeAsync(dump, CancellationToken.None);
        var path = NativeAnalyzerBridge.ResolveSummaryPath(output, identity);
        var node = JsonNode.Parse(BuildSummary(identity))!.AsObject();
        var inputs = new JsonObject
        {
            ["language"] = "ko", ["allow_online_symbols"] = false, ["use_crash_logger"] = true,
            ["crash_logger_searched"] = true,
            ["crash_logger_candidates"] = new JsonArray(), ["incident_candidates"] = new JsonArray(),
        };
        node["analysis_inputs"] = inputs;
        node["privacy"] = new JsonObject { ["path_redaction_applied"] = true };
        node["analyzer_version"] = "0.2.82";
        node["analyzer_build"] = "fixture";
        node["quick_answer"] = new JsonObject { ["headline"] = "Saved result" };
        node["triage"]!["notes"] = "Saved review";
        node["triage"]!["review_status"] = "reviewed";
        var options = new DumpToolInvocationOptions { Language = "KOR", AllowOnlineSymbols = false };
        Task Publish() => AtomicFile.WriteAllTextAsync(path, node.ToJsonString(), CancellationToken.None);
        SavedAnalysis Read() => SavedAnalysis.Read(dump, output, identity, new Version(0, 2, 82), "fixture",
            CancellationToken.None, options) ?? throw new InvalidOperationException("saved analysis missing");

        await Publish();
        var saved = Read();
        Require(!saved.NeedsReanalysis, "identical inputs including a language alias reuse the analysis");
        options.Language = "en";
        Require(Read().NeedsReanalysis, "the requested language changed");
        options.Language = "ko";
        options.Debug = true;
        Require(Read().NeedsReanalysis, "an explicit unredacted request differs from the saved privacy setting");
        options.Debug = false;
        options.AllowOnlineSymbols = true;
        Require(Read().NeedsReanalysis, "symbol options must match the analyzer's effective options");
        options.AllowOnlineSymbols = false;
        node["privacy"]!["path_redaction_applied"] = false;
        await Publish();
        Require(Read().NeedsReanalysis, "a debug summary cannot be reused for a redacted request");
        node["privacy"]!["path_redaction_applied"] = true;
        inputs["use_crash_logger"] = false;
        await Publish();
        Require(Read().NeedsReanalysis, "an explicit CLI opt-out differs from the normal viewer");
        inputs["use_crash_logger"] = true;
        await Publish();

        const string log = "Skyrim SSE v1.6.1170\nCrashLoggerSSE v1\nPROCESS INFO:\nProcess ID: 785\nTestA.esp";
        var near = Path.Combine(dir, "crash-2004-01-02-03-06-05.txt");
        await File.WriteAllTextAsync(Path.Combine(dir, "crash-2004-01-02-03-06-06.log"), log);
        await File.WriteAllTextAsync(Path.Combine(dir, "thread-dump-2004-01-02-03-04-05.log"), log);
        await File.WriteAllTextAsync(Path.Combine(dir, "crash-2004-01-02-03-04-05.log"), "Unrelated log");
        await File.WriteAllTextAsync(Path.Combine(output, Path.GetFileName(near)), log);
        Require(!Read().NeedsReanalysis, "far, wrong-kind, unrelated and output-only logs are ignored");
        await File.WriteAllTextAsync(near, log);
        Require(Read().NeedsReanalysis, "a valid log arriving exactly 120 s away invalidates an empty result");
        inputs["crash_logger_searched"] = false;
        await Publish();
        Require(!Read().NeedsReanalysis, "the analyzer intentionally skipped pairing");
        inputs["crash_logger_searched"] = true;
        inputs["crash_logger_candidates"] = new JsonArray(Fingerprint(near));
        node["crash_logger"] = new JsonObject
        {
            ["log_path"] = "<redacted>\\" + Path.GetFileName(near),
            ["log_sha256"] = HashFile(near),
            ["pairing"] = new JsonObject { ["same_directory"] = true },
        };
        await Publish();
        Require(!Read().NeedsReanalysis, "a recorded near log reuses the analysis");
        inputs["crash_logger_candidates"]![0]!["sha256"] = "";
        await Publish();
        Require(!Read().NeedsReanalysis, "the selected log has a full digest even when candidate hashing was capped");
        var previousTime = File.GetLastWriteTimeUtc(near);
        await File.WriteAllTextAsync(near, log.Replace("TestA", "TestB"));
        File.SetLastWriteTimeUtc(near, previousTime);
        Require(Read().NeedsReanalysis, "changed bytes matter even with the same length, name and write time");
        File.Delete(near);
        Require(Read().NeedsReanalysis, "deleting a co-located log invalidates the result despite an output copy");
        await File.WriteAllTextAsync(near, log);
        var alternate = Path.Combine(dir, "crash-other.log");
        await File.WriteAllTextAsync(alternate, log);
        File.SetLastWriteTime(alternate, new DateTime(2004, 1, 2, 3, 4, 10));
        Require(Read().NeedsReanalysis, "a nearby competitor with only a write time can affect pairing");
        var capped = Fingerprint(alternate);
        capped["sha256"] = "";
        inputs["crash_logger_candidates"]!.AsArray().Add(capped);
        await Publish();
        Require(!Read().NeedsReanalysis, "a recorded competitor outside the hash budget must not force a loop");
        File.Delete(alternate);
        Require(Read().NeedsReanalysis, "a local competitor can disappear even if it had no digest");
        inputs["crash_logger_candidates"]!.AsArray().Remove(capped);
        inputs["crash_logger_candidates"]!.AsArray().Add(new JsonObject {
            ["filename"] = "other-folder.log", ["sha256"] = HashFile(near), ["same_directory"] = false,
        });
        await Publish();
        Require(!Read().NeedsReanalysis, "a hidden custom log directory must not cause a reanalysis loop");

        // The 33rd co-located header was invisible once the bounded list
        // filled up. Enumerating in any order must give the same set key.
        var previous = inputs["crash_logger_candidates"]!.DeepClone();
        var peers = Enumerable.Range(0, 32)
            .Select(i => Path.Combine(dir, $"crash-2004-01-02-03-04-{i:00}.log")).ToArray();
        foreach (var peer in peers)
            await File.WriteAllTextAsync(peer, log);
        var records = new JsonArray(Fingerprint(near));
        foreach (var peer in peers.Take(31))
            records.Add(Fingerprint(peer));
        inputs["crash_logger_candidates"] = records;
        static string Digest(string value) =>
            Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(value))).ToLowerInvariant();
        var keys = peers.Reverse().Append(near)
            .Select(p => Digest($"local\n{Path.GetFileName(p)}\n0\n{HashFile(p)}"))
            .OrderBy(k => k, StringComparer.Ordinal);
        inputs["crash_logger_inventory_sha256"] = Digest(string.Concat(keys));
        await Publish();
        Require(!Read().NeedsReanalysis, "more than 32 unchanged logs still reuse the result");
        await File.WriteAllTextAsync(peers[^1], log.Replace("TestA", "TestB"));
        Require(Read().NeedsReanalysis, "a changed log outside the per-file budget invalidates the result");
        File.Delete(peers[^1]);
        Require(Read().NeedsReanalysis, "a missing 33rd log invalidates the result");
        foreach (var peer in peers.Take(31))
            File.Delete(peer);
        inputs["crash_logger_candidates"] = previous;
        inputs.Remove("crash_logger_inventory_sha256");
        await Publish();

        var manifest = Path.Combine(dir, $"SkyrimDiag_Incident_Crash_{timestamp}.json");
        var outputManifest = Path.Combine(output, Path.GetFileName(manifest));
        await File.WriteAllTextAsync(Path.Combine(dir, "SkyrimDiag_Incident_Crash_20040102_030405_679.json"), "{}");
        Require(!Read().NeedsReanalysis, "the exact incident token includes its fractional suffix");
        await File.WriteAllTextAsync(manifest, """{"incident_id":"one"}""");
        Require(Read().NeedsReanalysis, "a late incident manifest invalidates the cache");
        inputs["incident_candidates"] = new JsonArray(Fingerprint(manifest));
        node["incident"] = new JsonObject { ["manifest_sha256"] = HashFile(manifest) };
        await Publish();
        Require(!Read().NeedsReanalysis, "unchanged manifest reuses the cache");
        node["incident"]!["manifest_sha256"] = new string('1', 64);
        await Publish();
        Require(Read().NeedsReanalysis, "a selected incident digest that disagrees with the source cannot be reused");
        node["incident"]!["manifest_sha256"] = HashFile(manifest);
        await Publish();
        await File.WriteAllTextAsync(outputManifest, """{"incident_id":"two"}""");
        Require(Read().NeedsReanalysis, "the output manifest is compared separately from its same-name input");
        inputs["incident_candidates"]!.AsArray().Add(Fingerprint(outputManifest, false));
        await Publish();
        Require(!Read().NeedsReanalysis, "both recorded manifests are stable");
        inputs["incident_candidates"]![1]!["sha256"] = "";
        await Publish();
        foreach (var size in new[] { 0, 4 * 1024 * 1024 + 1 })
        {
            await File.WriteAllBytesAsync(outputManifest, new byte[size]);
            Require(!Read().NeedsReanalysis, "a consistently unreadable incident must not trigger a refresh loop");
        }
        await File.WriteAllTextAsync(outputManifest, """{"incident_id":"two"}""");
        Require(Read().NeedsReanalysis, "a newly readable incident must invalidate the saved result");
        inputs["incident_candidates"]![1]!["sha256"] = HashFile(outputManifest);
        await Publish();
        await File.WriteAllTextAsync(manifest, """{"incident_id":"new"}""");
        Require(Read().NeedsReanalysis, "edits to incident data invalidate the cache");
        File.Delete(manifest);
        Require(Read().NeedsReanalysis, "deleting a recorded input manifest requires another analysis");

        var drafts = new TriageDrafts();
        var pending = saved.Summary.Triage with { Notes = "Unsaved review", Verdict = "test" };
        drafts.Capture(saved.Summary, pending);
        var refreshed = Read().Summary;
        Require(drafts.ForEditor(refreshed) == pending && refreshed.Triage.Notes == "Saved review",
            "reanalysis restores the unsaved editor separately from the persisted note");
        var other = JsonNode.Parse(node.ToJsonString())!.AsObject();
        other["dump_identity"] = (identity with { LastWriteTimeUtc100ns = identity.LastWriteTimeUtc100ns + 1 }).ToJsonObject();
        await File.WriteAllTextAsync(path, other.ToJsonString());
        Require(drafts.ForEditor(AnalysisSummary.LoadFromSummaryFile(path)).Notes == "Saved review",
            "another dump identity does not inherit the previous editor");
        drafts.Saved(identity, pending with { Notes = "an older concurrent save" });
        Require(drafts.ForEditor(refreshed) == pending, "an earlier save cannot clear newer edits");
        drafts.Saved(identity, pending);
        Require(ReferenceEquals(drafts.ForEditor(refreshed), refreshed.Triage), "saving the draft clears it");
    }

    private static async Task CheckVerifiedArtifacts(
        string root, string dump, DumpIdentityContract identity, DumpIdentityContract other)
    {
        var dir = Directory.CreateDirectory(Path.Combine(root, "archived")).FullName;
        var copy = NativeAnalyzerBridge.ResolveSummaryPath(dump, dir);
        var report = NativeAnalyzerBridge.ResolveReportPath(dump, dir);
        var wct = NativeAnalyzerBridge.ResolveWctPath(dump, dir);
        var blackbox = NativeAnalyzerBridge.ResolveBlackboxPath(dump, dir);
        var family = NativeAnalyzerBridge.ResolveSummaryPath(dir, identity);
        var familyReport = NativeAnalyzerBridge.ResolveReportPath(dir, identity);
        var familyWct = NativeAnalyzerBridge.ResolveWctPath(dir, identity);
        await File.WriteAllTextAsync(report, "검증된 원본", Encoding.UTF8);
        await File.WriteAllTextAsync(wct, """{"title":"응답 없음"}""");
        await File.WriteAllTextAsync(blackbox, """{"i":1,"t_ms":0,"tid":1,"type_name":"event","detail":"verified"}""");
        var node = JsonNode.Parse(BuildSummary(identity))!.AsObject();
        node["quick_answer"] = new JsonObject { ["headline"] = "Archived result" };
        node["artifact_hashes"] = new JsonObject
        {
            ["report_sha256"] = HashFile(report), ["wct_sha256"] = HashFile(wct), ["blackbox_sha256"] = HashFile(blackbox),
        };
        await File.WriteAllTextAsync(copy, node.ToJsonString());
        SavedAnalysis Read() => SavedAnalysis.Read(dump, dir, identity, null, "", CancellationToken.None,
            requireVerifiedReport: true)!;
        var saved = Read();
        Require(saved.SummaryPath == copy && !saved.NeedsReanalysis, "a verified same-stem pair survives missing hidden output");
        MainWindowViewModel.AdvancedArtifactsData Load(AnalysisSummary summary) =>
            MainWindowViewModel.LoadRawDataArtifacts(dump, dir, identity, "missing", "missing", CancellationToken.None, summary);
        var archived = Load(saved.Summary);
        Require(archived.HasReport && archived.ReportText == "검증된 원본" &&
                archived.HasWct && archived.WctText.Contains("응답 없음") && !archived.NeedsRegeneration,
            "verify original bytes before BOM removal and WCT formatting");
        MainWindowViewModel.AdvancedArtifactsData Events() =>
            MainWindowViewModel.LoadBlackboxArtifacts(dump, dir, identity, CancellationToken.None, saved.Summary);
        Require(Events().EventLines.Single().Contains("verified"), "verified archived blackbox events can be restored");
        await File.WriteAllTextAsync(blackbox, "unrelated event");
        Require(Events() is { EventCount: 0, NeedsRegeneration: true }, "reject an overwritten blackbox");
        await AtomicFile.WriteAllTextAsync(family, node.ToJsonString(), CancellationToken.None);
        await File.WriteAllTextAsync(familyReport, "stale report");
        await File.WriteAllTextAsync(familyWct, """{"title":"another capture"}""");
        var fallback = Load(Read().Summary);
        Require(fallback.ReportText == archived.ReportText && fallback.WctText == archived.WctText,
            "a stale identity-family file cannot beat a verified copy");
        await File.WriteAllTextAsync(report, "stale report");
        Require(Read().NeedsReanalysis, "a helper handoff requires a verified report in addition to the summary");
        var staleReport = Load(saved.Summary);
        Require(!staleReport.HasReport && staleReport.HasWct && staleReport.NeedsRegeneration,
            "a report mismatch never hides a separately verified WCT");
        await File.WriteAllTextAsync(wct, """{"title":"another capture"}""");
        node["artifact_hashes"]!["report_sha256"] = HashFile(report);
        node["artifact_hashes"]!["wct_sha256"] = HashFile(wct);
        await File.WriteAllTextAsync(copy, node.ToJsonString());
        Require(Load(saved.Summary) is { HasReport: false, HasWct: false, NeedsRegeneration: true },
            "replacing files and the summary after render must not change the digests used for deferred loading");
        node["dump_identity"] = other.ToJsonObject();
        await File.WriteAllTextAsync(copy, node.ToJsonString());
        Require(Load(AnalysisSummary.LoadFromSummaryFile(copy)) is { HasReport: false, HasWct: false },
            "hashes from another dump may not authorize its files");
        node["dump_identity"] = identity.ToJsonObject();
        node["artifact_hashes"]!.AsObject().Remove("wct_sha256");
        await File.WriteAllTextAsync(copy, node.ToJsonString());
        Require(Load(AnalysisSummary.LoadFromSummaryFile(copy)) is { HasReport: true, HasWct: false },
            "a stale WCT is ignored when the current analysis did not publish one");
        node.Remove("artifact_hashes");
        await File.WriteAllTextAsync(copy, node.ToJsonString());
        Require(Load(AnalysisSummary.LoadFromSummaryFile(copy)) is { HasReport: false, HasWct: false, NeedsRegeneration: true },
            "a legacy copy without digests does not authenticate same-stem files");
    }

    private static async Task CheckHelperAnalysisOptions()
    {
        var options = DumpToolInvocationOptions.Parse(["--wait-analysis-pid", "765", "--lang", "ko", "dump.dmp"]);
        Require(options.WaitAnalysisPid == 765 && options.DumpPath == "dump.dmp" && options.Language == "ko",
            "the helper analyzer PID must not become the selected dump");
        Require(DumpToolInvocationOptions.Parse(["--wait-analysis-pid", "-1", "x.dmp"]).WaitAnalysisPid is null,
            "ignore an invalid process ID");
        Require(DumpToolInvocationOptions.Parse(["x.dmp", "--helper-run", "12-34"]).DumpPath == "x.dmp" &&
                DumpToolInvocationOptions.Parse(["--helper-run", "12-34", "x.dmp"]).DumpPath == "x.dmp",
            "the launcher's helper run token must not become the selected dump");
        Require(await NativeAnalyzerBridge.WaitForHelperAnalysisAsync(int.MaxValue, CancellationToken.None),
            "an exited analyzer cannot delay opening a saved result");
        Require(await NativeAnalyzerBridge.WaitForHelperAnalysisAsync(Environment.ProcessId, CancellationToken.None),
            "never wait for the viewer itself");
        try
        {
            await NativeAnalyzerBridge.WaitForHelperAnalysisAsync(Environment.ProcessId, new CancellationToken(true));
            throw new InvalidOperationException("canceling a helper wait must stop the viewer's analysis");
        }
        catch (OperationCanceledException) { }
    }
}
