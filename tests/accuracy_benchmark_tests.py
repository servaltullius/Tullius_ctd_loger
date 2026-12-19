"""Tests for scripts/accuracy_benchmark.py.

The benchmark compares three views of the same confirmed incident; each test
pins one part of how a view's answer is read and scored, using shapes taken
from the real summaries and Crash Logger logs of 2026-10-12/13.
"""

import hashlib
import json
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO_ROOT / "scripts"))
import accuracy_benchmark as bench  # noqa: E402

CONTENT_CATALOG_LOG = """CRASH TIME: 2026-10-13 11:34:03
Unhandled exception "C++ Exception" at 0x7FFB541B483A KERNELBASE.dll+00C483A
CALL STACK ([P]robable / [S]tack scan):
\t[ 0][P] 0x7FFB541B483A    KERNELBASE.dll+00C483A
\t[ 1][P] 0x7FFB378755A9  VCRUNTIME140.dll+00055A9
\t[ 2][P] 0x7FFB377F4E92      MSVCP140.dll+0044E92
\t[ 3][P] 0x7FF6ABA95AE9      SkyrimSE.exe+1235AE9 -> 443464+0x119\tint3
\t[13][P] 0x7FF9BE614153 NPCWaterAIFix.dll+0024153
\t[14][P] 0x7FF99793FA07        Trails.dll+004FA07\tmov rcx, rbx
\t[16][P] 0x7FFB55EACDF7      KERNEL32.DLL+002CDF7
\t[18][S] 0x7FFAD3BD05D6   EngineFixes.dll+00F05D6\tmov r8d, [rdi+0x68]

REGISTERS:
\tRAX 0x0
"""


def test_crash_logger_view_reads_probable_frames_only():
    modules = bench.crash_logger_probable_modules(CONTENT_CATALOG_LOG)
    assert modules == ["KERNELBASE.dll", "VCRUNTIME140.dll", "MSVCP140.dll", "SkyrimSE.exe",
                       "NPCWaterAIFix.dll", "Trails.dll", "KERNEL32.DLL"], modules
    view = bench.crash_logger_view(CONTENT_CATALOG_LOG)
    # A reader skips Windows, the runtime and the game EXE; [S] rows are not frames.
    assert view == {"ranked": ["NPCWaterAIFix.dll", "Trails.dll"], "lead": "NPCWaterAIFix.dll"}, view
    assert bench.crash_logger_view(None) == {"ranked": [], "lead": ""}


def test_system_module_lists_stay_in_sync():
    def modules(filename, declaration):
        text = (REPO_ROOT / "dump_tool" / "src" / filename).read_text(encoding="utf-8")
        match = re.search(re.escape(declaration) + r"(.*?)\};", text, re.DOTALL)
        assert match is not None, filename
        return set(re.findall(r'"([^"]+\.dll)"', match[1]))

    crash_logger = modules("CrashLoggerParseCore.cpp", "const char* k[] = {")
    minidump = modules("MinidumpUtil.cpp", "const wchar_t* k[] = {")
    main_thread_wait = modules("MainThreadWait.cpp", "kGraphicsRuntimes[] = {")
    assert crash_logger == minidump == bench.SYSTEM_MODULES, (
        crash_logger ^ minidump, crash_logger ^ bench.SYSTEM_MODULES)
    directx_runtimes = {
        name for name in minidump
        if name.startswith(("d3d", "dx")) and not name.startswith("d3dcompiler_")
    }
    assert directx_runtimes == main_thread_wait, directx_runtimes ^ main_thread_wait


def test_tullius_view_leads_with_the_actionable_candidate():
    summary = {
        "actionable_candidates": [{"module_filename": "CrashTester.dll", "mod_name": "CrashTester (dev test)"}],
        "suspects": [
            {"module_filename": "CrashTester.dll", "inferred_mod_name": "CrashTester (dev test)"},
            {"module_filename": "Other.dll"},
        ],
        "signature_match": {"id": "CONTENT_CATALOG_FORMAT_MISMATCH"},
    }
    view = bench.tullius_view(summary)
    assert view["lead"][0] == "crashtester.dll"
    # The viewer has an actionable list, so neither raw stack entry is a prediction.
    assert len(view["ranked"]) == 1, view["ranked"]
    assert not bench.score_view(view, {"modules": ["Other.dll"]})["top3"]
    assert view["known_cause"] == "CONTENT_CATALOG_FORMAT_MISMATCH"
    empty = bench.tullius_view({"actionable_candidates": [], "suspects": [], "signature_match": None})
    assert empty["lead"] == [] and empty["known_cause"] == ""


def test_scoring_outcomes():
    truth = {"modules": ["CrashTester.dll"]}
    lead_right = {"lead": ["crashtester.dll"], "ranked": [["crashtester.dll"]]}
    lead_wrong = {"lead": ["other.dll"], "ranked": [["other.dll"], ["crashtester.dll"]]}
    assert bench.score_view(lead_right, truth)["outcome"] == "correct"
    wrong = bench.score_view(lead_wrong, truth)
    assert wrong["outcome"] == "wrong" and wrong["top3"] is True
    assert bench.score_view({"lead": [], "ranked": []}, truth)["outcome"] == "abstain"
    # Crash Logger's view carries a string lead.
    assert bench.score_view({"lead": "CrashTester.dll", "ranked": ["CrashTester.dll"]}, truth)["outcome"] == "correct"

    # "No plugin caused it": naming nothing is right, naming a plugin is wrong.
    none_truth = {"none": True, "known_cause": "CONTENT_CATALOG_FORMAT_MISMATCH"}
    quiet = bench.score_view({"lead": [], "ranked": [], "known_cause": "CONTENT_CATALOG_FORMAT_MISMATCH"}, none_truth)
    assert quiet == {"outcome": "correct", "top3": None, "lead": "", "known_cause_hit": True}, quiet
    blamed = bench.score_view({"lead": "NPCWaterAIFix.dll", "ranked": ["NPCWaterAIFix.dll"]}, none_truth)
    assert blamed["outcome"] == "wrong" and "known_cause_hit" not in blamed


def test_quick_answer_is_scored_apart_from_the_ranking():
    # A forced close: the analysis below still ranks the plugin that called
    # freed code, but the quick answer names no mod. With "no plugin caused it"
    # the ranking leads wrong and the quick answer is right.
    forced = {
        "actionable_candidates": [{"module_filename": "PrismaUI.dll"}],
        "suspects": [{"module_filename": "PrismaUI.dll"}],
        "signature_match": None,
        "quick_answer": {"kind": "forced_close", "case": "forced_close", "suspect_mod": "", "suspect_file": ""},
    }
    none_truth = {"none": True}
    assert bench.score_view(bench.tullius_view(forced), none_truth)["outcome"] == "wrong"
    qa = bench.score_view(bench.quick_answer_view(forced), none_truth)
    assert qa == {"outcome": "correct", "top3": None, "lead": "", "case": "forced_close"}, qa

    # A named lead is matched by its file or its mod name; naming none when a
    # mod was at fault is an abstention, not a hit.
    named = {"quick_answer": {"case": "candidate", "suspect_mod": "Real Mod", "suspect_file": "Real.dll"}}
    assert bench.score_view(bench.quick_answer_view(named), {"modules": ["Real Mod"]})["outcome"] == "correct"
    assert bench.score_view(bench.quick_answer_view(named), {"modules": ["Other.dll"]})["outcome"] == "wrong"
    quiet = bench.score_view(bench.quick_answer_view(forced), {"modules": ["PrismaUI.dll"]})
    assert quiet["outcome"] == "abstain" and quiet["top3"] is None, quiet

    # A known cause the quick answer leads with is checked against the
    # expected signature; a signature it does not lead with is not counted.
    known = {"signature_match": {"id": "CONTENT_CATALOG_FORMAT_MISMATCH"},
             "quick_answer": {"case": "known_issue", "suspect_mod": "", "suspect_file": ""}}
    cause_truth = {"none": True, "known_cause": "CONTENT_CATALOG_FORMAT_MISMATCH"}
    assert bench.score_view(bench.quick_answer_view(known), cause_truth)["known_cause_hit"] is True
    other_lead = dict(known, quick_answer={"case": "damaged_save", "suspect_mod": "", "suspect_file": ""})
    assert bench.score_view(bench.quick_answer_view(other_lead), cause_truth)["known_cause_hit"] is False

    # A summary from before the quick answer existed names nothing.
    assert bench.quick_answer_view({"actionable_candidates": []})["lead"] == []


def _write(path: Path, payload) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(payload), encoding="utf-8")


def test_reviewed_quick_answer_guidance():
    truth = {"none": True, "quick_answer": {"case": "forced_close", "action": "Nothing to do."}}
    for qa, case_score, action_score in (
        ({"case": "forced_close", "action": "Nothing to do."}, "correct", "correct"),
        ({"case": "forced_close", "action": "Nothing  to do. "}, "correct", "correct"),
        ({"case": "forced_close", "action": "Load another save."}, "correct", "wrong"),
        ({"case": "damaged_save", "action": "Load another save."}, "wrong", "wrong"),
        ({"case": "forced_close"}, "correct", "missing"),
        ({}, "missing", "missing"),
    ):
        result = bench.score_view(bench.quick_answer_view({"quick_answer": qa}), truth)
        assert result["guidance"] == {"case": case_score, "action": action_score}, result
        assert result["outcome"] == "correct"  # the separate attribution score
    partial = {"none": True, "quick_answer": {"case": "forced_close"}}
    assert bench.score_view(bench.quick_answer_view({}), partial)["guidance"] == {"case": "missing"}
    assert "guidance" not in bench.score_view(bench.tullius_view({}), truth)


FAKE_CLI = """import hashlib, json, sys
from pathlib import Path
dump = Path(sys.argv[1]); out = Path(sys.argv[sys.argv.index("--out-dir") + 1])
with_cl = "--no-crash-logger" not in sys.argv
summary = {"actionable_candidates": [{"module_filename": "Real.dll"}] if with_cl else [],
           "dump_identity": {"sha256": hashlib.sha256(dump.read_bytes()).hexdigest()},
           "suspects": [{"module_filename": "Victim.dll"}],
           "signature_match": None,
           "quick_answer": {"case": "candidate", "suspect_mod": "", "suspect_file": "Real.dll" if with_cl else ""}}
log = dump.with_name("crash.log")
if with_cl and log.exists():  # the analyzer finds the log next to the dump on its own
    summary["crash_logger"] = {"log_path": "<redacted>\\\\crash.log",
                              "log_sha256": hashlib.sha256(log.read_bytes()).hexdigest()}
(out / (dump.stem + "_SkyrimDiagSummary.json")).write_text(json.dumps(summary), encoding="utf-8")
"""


def test_add_case_and_score_end_to_end():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        fake_cli = root / "fake_cli.py"
        fake_cli.write_text(FAKE_CLI, encoding="utf-8")
        dump = root / "SkyrimDiag_Crash_1.dmp"
        dump.write_bytes(b"MDMP")
        log = root / "crash.log"
        log.write_text(CONTENT_CATALOG_LOG, encoding="utf-8")
        corpus = root / "corpus"
        rc = bench.main(["add-case", "--corpus", str(corpus), "--id", "case-1", "--kind", "ctd",
                         "--origin", "controlled",
                         "--dump", str(dump), "--crash-logger-log", str(log), "--expect-module", "Real.dll",
                         "--expect-quick-case", "candidate", "--expect-quick-action", "Check Real.dll.",
                         "--cli", sys.executable, str(fake_cli)])
        assert rc == 0
        manifest = json.loads((corpus / "manifest.json").read_text(encoding="utf-8"))
        assert manifest["cases"][0]["ground_truth"] == {
            "modules": ["Real.dll"], "quick_answer": {"case": "candidate", "action": "Check Real.dll."}}
        report = bench.score_corpus(corpus)
        assert report["cases_scored"] == 1 and report["cases"][0]["log_verification"] == "verified"
        assert report["analyzer_builds"] == {"unknown": 2}
        assert report["matches_current_analyzer"] is False
        assert list(report["by_origin"]) == ["controlled"]
        views = report["cases"][0]["views"]
        assert views["tullius_only"]["outcome"] == "wrong"  # without the log only the victim shows
        assert views["tullius_with_crash_logger"]["outcome"] == "correct"
        assert views["crash_logger"]["outcome"] == "wrong"
        assert report["overall"]["tullius_with_crash_logger"]["top1_accuracy"] == 1.0
        # The quick answer is scored apart, in its own group.
        assert report["schema_version"] == 2
        assert report["view_groups"] == {
            "candidate_ranking": ["tullius_only", "tullius_with_crash_logger", "crash_logger"],
            "quick_answer": ["tullius_only_quick_answer", "tullius_with_crash_logger_quick_answer"],
        }
        assert views["tullius_only_quick_answer"]["outcome"] == "abstain"  # names nothing without the log
        assert views["tullius_with_crash_logger_quick_answer"]["outcome"] == "correct"
        assert report["overall"]["tullius_with_crash_logger_quick_answer"]["top3_recall"] is None
        # An older/unlabelled case changes the attribution denominator only.
        unlabelled = dict(manifest["cases"][0], id="older", ground_truth={"modules": ["Real.dll"]})
        del unlabelled["origin"]
        unlabelled["note"] = "real: confirmed by rollback"
        manifest["cases"].append(unlabelled)
        shutil.copytree(corpus / "cases" / "case-1", corpus / "cases" / "older")
        for name in bench.CANDIDATE_VIEWS[:2]:
            path = corpus / "cases" / "older" / f"{name}_summary.json"
            # It is an independent incident even though the candidates are the same.
            _write(path, dict(json.loads(path.read_text(encoding="utf-8")), dump_identity={"sha256": "c" * 64}))
        _write(corpus / "manifest.json", manifest)
        report = bench.score_corpus(corpus)
        assert list(report["by_origin"]) == ["incident", "controlled"]
        assert report["by_origin"]["incident"]["tullius_only"]["cases"] == 1
        assert "guidance" not in report["by_origin"]["incident"]["tullius_only_quick_answer"]
        overall = report["overall"]["tullius_only_quick_answer"]
        assert overall["cases"] == 2
        assert overall["guidance"]["case"] == {"correct": 1, "wrong": 0, "missing": 0, "accuracy": 1.0}
        assert overall["guidance"]["action"] == {"correct": 0, "wrong": 0, "missing": 1, "accuracy": 0.0}
        printed = subprocess.run([sys.executable, str(REPO_ROOT / "scripts" / "accuracy_benchmark.py"), "score",
                                  "--corpus", str(corpus)], capture_output=True, text=True)
        assert printed.returncode == 0
        assert "--- incident ---" in printed.stdout and "--- controlled ---" in printed.stdout
        assert "Current analyzer accuracy is unverified" in printed.stdout
        assert "Candidate ranking" in printed.stdout and "Quick answer" in printed.stdout, printed.stdout
        assert "missing=1" in printed.stdout, printed.stdout
        assert "guidance: case=correct, action=missing" in printed.stdout, printed.stdout
        # A case id is not silently overwritten.
        result = subprocess.run([sys.executable, str(REPO_ROOT / "scripts" / "accuracy_benchmark.py"), "add-case",
                                 "--corpus", str(corpus), "--id", "case-1", "--kind", "ctd", "--dump", str(dump),
                                 "--expect-none", "--cli", sys.executable, str(fake_cli)],
                                capture_output=True, text=True)
        assert result.returncode != 0 and "exists" in (result.stderr + result.stdout)
        # The crash_logger view must read the log the analyzer paired.
        other = root / "other" / log.name
        other.parent.mkdir()
        other.write_text(CONTENT_CATALOG_LOG.replace("NPCWaterAIFix.dll", "WrongFrame.dll"), encoding="utf-8")
        for log_args in (["--crash-logger-log", str(other)], []):
            result = subprocess.run([sys.executable, str(REPO_ROOT / "scripts" / "accuracy_benchmark.py"), "add-case",
                                     "--corpus", str(corpus), "--id", "case-2", "--kind", "ctd", "--dump", str(dump),
                                     *log_args, "--expect-none", "--cli", sys.executable, str(fake_cli)],
                                    capture_output=True, text=True)
            assert result.returncode != 0 and "crash.log" in (result.stderr + result.stdout), result
            if log_args:
                assert "SHA-256 mismatch" in result.stderr
            assert not (corpus / "cases" / "case-2").exists()
            assert json.loads((corpus / "manifest.json").read_text(encoding="utf-8")) == manifest


def test_mechanism_only_never_becomes_a_mod_attribution():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        cli = root / "cli.py"
        cli.write_text(FAKE_CLI, encoding="utf-8")
        dump = root / "case.dmp"
        dump.write_bytes(b"MDMP")
        log = root / "crash.log"
        log.write_text(CONTENT_CATALOG_LOG, encoding="utf-8")
        corpus = root / "corpus"
        opts = ["add-case", "--corpus", str(corpus), "--id", "only-guidance", "--kind", "ctd",
                "--dump", str(dump), "--crash-logger-log", str(log), "--origin", "incident"]
        for bad in ([], ["--expect-module", " "], ["--expect-quick-case", ""]):
            try:
                bench.main([*opts, *bad, "--cli", sys.executable, str(cli)])
            except SystemExit:
                pass
            else:
                raise AssertionError("a case needs at least one independent label")
        assert not corpus.exists()
        assert bench.main([*opts, "--expect-quick-case", "candidate", "--cli", sys.executable, str(cli)]) == 0
        report = bench.score_corpus(corpus)
        assert report["cases"][0]["truth"] == {"quick_answer": {"case": "candidate"}}
        for name, metrics in report["by_origin"]["incident"].items():
            assert metrics["cases"] == 0 and metrics["unlabelled"] == 1
            assert metrics["top1_accuracy"] is None and metrics["top3_recall"] is None
            assert metrics["wrong_lead_rate"] is None and metrics["abstain_rate"] is None
            assert report["cases"][0]["views"][name]["outcome"] == "unlabelled"
            if name in bench.QUICK_ANSWER_VIEWS:
                assert metrics["guidance"]["case"]["accuracy"] == 1.0


def test_case_provenance_and_rejected_log():
    assert bench._origin({"note": "crash test manually triggered"}) == "controlled"
    assert bench._origin({"note": "crash test: engine lock"}) == "controlled"
    assert bench._origin({"note": "unspecified"}) == "unclassified"
    assert bench._origin({"origin": "controlled", "note": "real: older note"}) == "controlled"
    for logger in ({"process_id": 15}, {"pairing": {"process_mismatch": True}}):
        try:
            bench.check_paired_log({"pid": 8, "crash_logger": dict(logger, log_path="crash.log")},
                                   Path("crash.log"))
        except SystemExit as exc:
            assert "process ID mismatch" in str(exc)
        else:
            raise AssertionError("a matching filename is insufficient for a rejected log")


def test_log_verification_uses_the_raw_bytes_of_the_parsed_log():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        dump = root / "example.dmp"
        dump.write_bytes(b"MDMP")
        log = root / "crash.log"
        raw = b"\xef\xbb\xbf" + CONTENT_CATALOG_LOG.replace("\n", "\r\n").encode()
        log.write_bytes(raw)
        copy = root / "reviewed" / log.name
        copy.parent.mkdir()
        copy.write_bytes(raw)
        cli = root / "cli.py"
        cli.write_text(FAKE_CLI, encoding="utf-8")
        corpus = root / "corpus"
        options = ["add-case", "--corpus", str(corpus), "--id", "copy", "--kind", "ctd",
                   "--origin", "controlled", "--dump", str(dump), "--crash-logger-log", str(copy),
                   "--expect-module", "Real.dll", "--replace", "--cli", sys.executable, str(cli)]
        assert bench.main(options) == 0
        base = corpus / "cases" / "copy"
        view_path = base / "crash_logger_view.json"
        view = json.loads(view_path.read_text(encoding="utf-8"))
        assert view["log_sha256"] == hashlib.sha256(raw).hexdigest()
        assert view["lead"] == "NPCWaterAIFix.dll"
        before = {p: p.read_bytes() for p in corpus.rglob("*.json")}
        copy.write_bytes(raw.replace(b"\r\n", b"\n"))  # read_text() would normalize these differences.
        try:
            bench.main(options)
        except SystemExit as exc:
            assert "SHA-256 mismatch" in str(exc)
        else:
            raise AssertionError("logs with different bytes must not replace the recorded case")
        assert all(path.read_bytes() == old for path, old in before.items())
        for value, status in ((None, "unverified"), ("z" * 64, "unverified"), ("1" * 64, "mismatch")):
            _write(view_path, dict(view, log_sha256=value))
            report = bench.score_corpus(corpus)
            assert report["cases_scored"] == 0
            assert report["cases"][0]["log_verification"] == status
            assert report["overall"]["crash_logger"]["top1_accuracy"] is None
        _write(view_path, view)
        summary_path = base / "tullius_with_crash_logger_summary.json"
        summary = json.loads(summary_path.read_text(encoding="utf-8"))
        logger = summary["crash_logger"]
        for changes, expected in (({"log_sha256": None}, "log_sha256"),
                                  ({"pairing": {"conflicting_reports": True}}, "excluded"),
                                  ({"pairing": {"evidence_excluded": True}}, "excluded")):
            changed = dict(summary, crash_logger=dict(logger, **changes))
            try:
                bench.check_paired_log(changed, log)
            except SystemExit as exc:
                assert expected in str(exc)
            else:
                raise AssertionError("labelled cases require usable paired evidence")
            _write(summary_path, changed)
            report = bench.score_corpus(corpus)
            assert report["cases_scored"] == 0
            assert report["cases"][0]["log_verification"] == ("unverified" if "log_sha256" in changes else "rejected")


def test_multi_report_log_scores_only_the_section_the_analyzer_used():
    with tempfile.TemporaryDirectory() as tmp:
        log = Path(tmp) / "mixed.log"
        parts = [CONTENT_CATALOG_LOG.replace("CRASH TIME:", heading).replace("NPCWaterAIFix.dll", f"Case{i}.dll")
                 .replace("\n", "\r\n").encode() for i, heading in enumerate(("CRASH TIME:", "\tcrash time:", "CRASH TIME:"))]
        raw = b"preamble\r\n" + b"".join(parts)
        log.write_bytes(raw)
        logger = {"log_path": log.name, "log_sha256": hashlib.sha256(raw).hexdigest(),
                  "pairing": {"report_isolated": True}}
        summary = {"crash_logger": logger}
        for index, part in enumerate(parts):
            logger["report_sha256"] = hashlib.sha256(part).hexdigest()
            view = bench.check_paired_log(summary, log)
            assert view["lead"] == f"Case{index}.dll"
            assert bench._log_verification({}, summary, view) == "verified"
            assert bench._log_verification({}, summary, dict(view, report_sha256=None)) == "unverified"
            assert bench._log_verification({}, summary, dict(view, report_sha256="0" * 64)) == "mismatch"
        for raw, digest in ((raw, None), (raw, "0" * 64), (parts[0] * 2, hashlib.sha256(parts[0]).hexdigest())):
            log.write_bytes(raw)
            logger.update(log_sha256=hashlib.sha256(raw).hexdigest(), report_sha256=digest)
            try:
                bench.check_paired_log(summary, log)
            except SystemExit as exc:
                assert "isolated Crash Logger report" in str(exc)
            else:
                raise AssertionError("a matching file digest cannot stand in for a verified report")


def test_score_preserves_observations_but_counts_each_event_once():
    with tempfile.TemporaryDirectory() as tmp:
        corpus = Path(tmp)
        manifest = {"cases": []}
        root_id = "crash_20261212_190001_123_pid72"
        for case_id, sha, kind in (("rich", "b", "crash_recapture"), ("primary", "a", "crash"),
                                   ("z_alias", "b", ""), ("other", "c", "crash")):
            base = corpus / "cases" / case_id
            manifest["cases"].append({"id": case_id, "origin": "incident", "kind": "ctd",
                                      "ground_truth": {"modules": ["Actual.dll"]}})
            summary = {"dump_path": "same.dmp", "dump_identity": {"sha256": sha * 64},
                       "suspects": [{"module_filename": "Other.dll" if sha == "b" else "Actual.dll"}]}
            if kind:
                event = root_id if case_id != "other" else root_id.replace("190001", "190002")
                summary["incident"] = {"capture_kind": kind, "root_incident_id": event,
                                       "incident_id": event.replace("crash_", kind + "_")}
            for name in bench.CANDIDATE_VIEWS[:2]:
                _write(base / f"{name}_summary.json", summary)
            _write(base / "crash_logger_view.json", bench.crash_logger_view(None))
        for _ in range(2):
            manifest["cases"].reverse()
            _write(corpus / "manifest.json", manifest)
            report = bench.score_corpus(corpus)
            assert len(report["cases"]) == 4 and report["cases_scored"] == 2
            assert report["excluded_cases"] == {"duplicate incident": 2}
            assert report["overall"]["tullius_only"]["top1_accuracy"] == 1.0
            assert report["by_origin"]["incident"]["tullius_only"]["cases"] == 2
            assert all(case["log_verification"] == "no_log" for case in report["cases"])
        rich = manifest["cases"][0]
        assert rich["id"] == "rich"
        for patch, reason in (({"ground_truth": {"none": True}}, "conflicting ground truth"),
                              ({"ground_truth": {"modules": ["Other.dll"]}}, "conflicting ground truth"),
                              ({"origin": "controlled"}, "conflicting origins")):
            _write(corpus / "manifest.json", {"cases": [dict(rich, **patch), *manifest["cases"][1:]]})
            report = bench.score_corpus(corpus)
            assert report["cases_scored"] == 1 and report["excluded_cases"] == {reason: 3}
        _write(corpus / "manifest.json", {"cases": manifest["cases"][-1:]})
        _write(corpus / "cases" / "other" / "tullius_only_summary.json", {"dump_identity": {"sha256": "1" * 64}})
        report = bench.score_corpus(corpus)
        assert report["cases_scored"] == 0 and report["excluded_cases"] == {"dump SHA-256 mismatch": 1}


def test_verified_pair_denominators_and_unlabelled_coverage():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        cli = root / "fake_cli.py"
        cli.write_text(FAKE_CLI, encoding="utf-8")
        corpus = root / "corpus"
        for i, label in enumerate((["--expect-module", "Real.dll"], ["--expect-module", "real.dll"],
                                   ["--fault-site-module", "Real.dll"], ["--expect-none"], ["--unlabelled"])):
            case_dir = root / str(i)
            case_dir.mkdir()
            dump = case_dir / "incident.dmp"
            dump.write_bytes(str(i).encode())
            opts = ["add-case", "--corpus", str(corpus), "--id", str(i), "--kind", "ctd" if i < 4 else "freeze",
                    "--origin", "incident", "--dump", str(dump)]
            if i < 3:
                log = case_dir / "crash.log"
                log.write_text(CONTENT_CATALOG_LOG, encoding="utf-8")
                opts += ["--crash-logger-log", str(log)]
            assert bench.main([*opts, *label, "--cli", sys.executable, str(cli)]) == 0
        report = bench.score_corpus(corpus)
        comparison = report["comparison"]["incident"]
        ctd = comparison["ctd"]
        assert ctd["incidents"] == 4 and ctd["verified_pairs"] == 3 and ctd["no_log"] == 1
        assert len(ctd["paired_by_attribution"]) == 1 and ctd["paired_by_attribution"][0]["incidents"] == 2
        assert all(view["cases"] == 2 and view["unlabelled"] == 1 for view in ctd["paired_metrics"].values())
        assert ctd["paired_metrics"]["tullius_with_crash_logger"]["unlabelled_leads"] == 1
        sites = ctd["paired_by_fault_site"]["real.dll"]
        assert sites["tullius_only"]["different"] == 1 and sites["tullius_with_crash_logger"]["same"] == 1
        assert comparison["freeze"]["verified_pairs"] == 0
        assert report["overall"]["crash_logger"]["unavailable"] == 2
        assert report["overall"]["crash_logger"]["cases"] == 2
        assert report["overall"]["tullius_only"]["cases"] == 3


def main() -> int:
    tests = [v for k, v in sorted(globals().items()) if k.startswith("test_") and callable(v)]
    for test in tests:
        test()
    print(f"{len(tests)} tests passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
