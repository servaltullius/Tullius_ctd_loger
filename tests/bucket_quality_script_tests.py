#!/usr/bin/env python3
"""Behavioral tests for scripts/analyze_bucket_quality.py."""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from analyze_bucket_quality import aggregate, evaluate_quality_gate
from write_analyzer_build import analyzer_build_id


def _write_summary(path: Path, payload: dict) -> None:
    path.write_text(json.dumps(payload, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def _run_script(root: Path, out_json: Path, *extra_args: str, expected_exit: int = 0) -> dict:
    repo_root = Path(__file__).resolve().parent.parent
    script = repo_root / "scripts" / "analyze_bucket_quality.py"
    python = sys.executable or "python3"
    result = subprocess.run(
        [
            python,
            str(script),
            "--root",
            str(root),
            "--non-recursive",
            "--out-json",
            str(out_json),
            "--top",
            "5",
            *extra_args,
        ],
        cwd=str(repo_root),
        check=False,
    )
    assert result.returncode == expected_exit
    return json.loads(out_json.read_text(encoding="utf-8"))


def test_freeze_predictions_follow_the_quick_answer() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        stack = [{"module_filename": "Victim.dll", "confidence": "High"},
                 {"module_path": "mods/Promoted.dll", "confidence": "Low"}]
        for i, (file, case) in enumerate((("", "none"), ("Owner.dll", "lock_owner"),
                                          ("Promoted.dll", "blocked_thread"))):
            _write_summary(root / f"case{i}_SkyrimDiagSummary.json", {
                "triage": {"ground_truth_mod": file or "Victim.dll"},
                "quick_answer": {"headline": "Freeze", "kind": "freeze", "case": case,
                                 "suspect_file": file, "likelihood": "medium"},
                "suspects": stack,
            })
        report = _run_script(root, root / "report.json")
        assert report["gt_top1_match_total"] == report["gt_top3_match_total"] == 2
        assert report["abstained_with_ground_truth_total"] == 1
        assert report["high_confidence_predictions_total"] == 0


def test_reviewed_corpus_requires_current_incidents() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        out = root / "report.json"
        target = root / "case_SkyrimDiagSummary.json"
        build = analyzer_build_id(Path(__file__).resolve().parents[1])
        summary = {"triage": {"ground_truth_mod": "Real.dll", "origin": "incident"}, "analyzer_build": build,
                   "dump_identity": {"sha256": "a" * 64},
                   "suspects": [{"module_filename": "Real.dll"}]}
        flags = ("--require-current-incidents", "--min-top1-accuracy", "1")
        _write_summary(target, summary)
        assert _run_script(root, out, *flags)["quality_gate"]["passed"]
        for patch, reason in (({"synthetic_regression_fixture": True}, "synthetic"),
                              ({"origin": "controlled"}, "controlled"),
                              ({"triage": {"ground_truth_mod": "Real.dll"}}, "unknown origin"),
                              ({"dump_identity": {}, "dump_path": "same.dmp"}, "unverified incident identity"),
                              ({"analyzer_build": "old"}, "analyzer_build"),
                              ({"analyzer_build": None}, "analyzer_build")):
            _write_summary(target, dict(summary, **patch))
            report = _run_script(root, out, *flags, expected_exit=2)
            assert report["gt_with_mod_total"] == 0 and report["excluded_files"] == 1
            gate = report["quality_gate"]
            assert not gate["passed"] and any(reason in s for s in gate["failures"]), gate
        # A standalone regression gate can still use fixtures from the test runner.
        _write_summary(target, dict(summary, synthetic_regression_fixture=True))
        assert _run_script(root, out, "--min-top1-accuracy", "1")["quality_gate"]["passed"]


def _current(digest: str | None) -> dict:
    return {"analyzer_build": "current", "origin": "incident",
            "dump_path": r"<redacted>\same.dmp", "dump_identity": {"sha256": digest},
            "triage": {"ground_truth_mod": "Actual.dll"},
            "suspects": [{"module_filename": "Actual.dll", "confidence": "High"}]}


def _reviewed_report(root: Path, minimum: int = 1) -> dict:
    report = aggregate(root, True, "*_SkyrimDiagSummary.json", required_build="current")
    assert report["files_parsed"] == (
        report["excluded_files"] + report["duplicate_files_skipped"] + report["unique_incidents_analyzed"])
    report["quality_gate"] = evaluate_quality_gate(
        report, required_build="current", min_ground_truth=minimum, min_high_confidence_predictions=None,
        min_top1_accuracy=None, min_top3_recall=None, min_high_confidence_precision=None, max_abstention_rate=None)
    return report


def test_hash_survives_renaming_redaction_and_old_manifest_aliases() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        first = dict(_current("a" * 64), incident={"incident_id": "old-id"})
        copy = dict(_current("A" * 64), dump_path=r"D:\renamed.dmp",
                    suspects=[{"module_filename": "Actual.dll", "confidence": "높음"}])
        _write_summary(root / "first_SkyrimDiagSummary.json", first)
        _write_summary(root / "copy_SkyrimDiagSummary.json", copy)
        report = _reviewed_report(root, 2)
        assert report["unique_incidents_analyzed"] == report["gt_with_mod_total"] == 1
        assert report["duplicate_files_skipped"] == 1
        assert not report["quality_gate"]["passed"]
        # The same redacted path and legacy incident ID cannot join different dumps.
        _write_summary(root / "new_SkyrimDiagSummary.json", dict(first, dump_identity={"sha256": "b" * 64}))
        report = _reviewed_report(root, 2)
        assert report["quality_gate"]["passed"] and report["gt_with_mod_total"] == 2, report
        _write_summary(root / "copy_SkyrimDiagSummary.json", dict(copy, triage={"ground_truth_mod": "Other.dll"}))
        report = _reviewed_report(root)
        assert report["duplicate_conflicting_ground_truth_count"] == 1 and not report["quality_gate"]["passed"]
        assert report["gt_with_mod_total"] == 1 and report["excluded_files"] == 2


def test_weak_and_unclassified_copies_cannot_hide_behind_reviewed_summaries() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        valid = _current("a" * 64)
        unknown = dict(valid, dump_path="renamed.dmp")
        del unknown["origin"]
        for i, summary in enumerate((valid, unknown, dict(valid, origin="unclassified"),
                                     _current("Z" * 64), _current("f" * 63),
                                     dict(_current(None), incident={"incident_id": "legacy-only"}))):
            _write_summary(root / f"{i}_SkyrimDiagSummary.json", summary)
        report = _reviewed_report(root)
        assert report["identity_kinds"] == {"sha256": 3, "path": 2, "incident_id": 1}
        assert report["weak_identity_files"] == 3 and report["unknown_origin_files"] == 2
        assert report["excluded_files"] == 5 and report["gt_with_mod_total"] == 1
        assert not report["quality_gate"]["passed"]


def test_verified_recapture_is_one_event_in_either_order() -> None:
    original_id = "crash_20261212_134500_002_pid42"
    for suffix in ("Richer", "Full"):
        for language in ("en", "ko"):
            for reverse in (False, True):
                with tempfile.TemporaryDirectory() as tmp:
                    root = Path(tmp)
                    original = dict(_current("a" * 64), pid=42, lang=language, incident={
                        "incident_id": original_id, "capture_kind": "crash", "root_incident_id": original_id})
                    recapture = dict(_current("b" * 64), pid=42, lang=language, dump_path=f"same_{suffix}.dmp",
                                     suspects=[{"module_filename": "Another.dll"}], incident={
                                         "incident_id": original_id.replace("crash_", "crash_recapture_"),
                                         "capture_kind": "crash_recapture", "root_incident_id": original_id})
                    if language == "ko":
                        original["suspects"][0]["confidence"] = "높음"
                    pair = [recapture, original] if reverse else [original, recapture]
                    _write_summary(root / "a_SkyrimDiagSummary.json", pair[0])
                    _write_summary(root / "b_SkyrimDiagSummary.json", pair[1])
                    report = _reviewed_report(root)
                    assert report["files_parsed"] == 2 and report["gt_with_mod_total"] == 1
                    assert report["gt_top1_match_total"] == 1 and report["quality_gate"]["passed"], report
                    assert report["recapture_prediction_difference_count"] == 1
                    # An extra copy has no manifest. Its hash still connects it
                    # to the same observation, independently of iteration order.
                    _write_summary(root / "0_SkyrimDiagSummary.json", dict(recapture, incident={}))
                    report = _reviewed_report(root)
                    assert report["gt_with_mod_total"] == 1 and report["quality_gate"]["passed"]
                    assert report["gt_top1_match_total"] == 1
                    recapture["triage"] = {"ground_truth_mod": "Different.dll"}
                    _write_summary(root / "c_SkyrimDiagSummary.json", recapture)
                    report = _reviewed_report(root)
                    assert report["duplicate_conflicting_ground_truth_count"] == 1
                    assert report["gt_with_mod_total"] == 0
                    assert not report["quality_gate"]["passed"]


def test_shifted_recapture_needs_an_explicit_source_and_non_game_is_excluded() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        event = "crash_20261212_235959_999_pid42"
        original = dict(_current("a" * 64), pid=42, incident={"root_incident_id": event})
        extra = dict(_current("b" * 64), pid=42, incident={
            "incident_id": "crash_recapture_20261213_000000_000_pid42",
            "capture_kind": "crash_recapture", "root_incident_id": event})
        _write_summary(root / "a_SkyrimDiagSummary.json", original)
        path = root / "b_SkyrimDiagSummary.json"
        _write_summary(path, extra)
        assert _reviewed_report(root)["invalid_root_files"] == 1
        extra["incident"]["source_incident_id"] = event
        _write_summary(path, extra)
        report = _reviewed_report(root)
        assert report["quality_gate"]["passed"] and report["gt_with_mod_total"] == 1
        _write_summary(path, dict(_current("c" * 64), analysis={"target_status": "other"}))
        report = _reviewed_report(root)
        assert report["other_process_files"] == 1 and report["gt_with_mod_total"] == 1
        assert not report["quality_gate"]["passed"]


def test_invalid_recapture_and_conflicting_roots_do_not_join_unrelated_events() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        one, other = "crash_20261212_134500_pid42", "crash_20261212_134515_pid42"
        first = dict(_current("a" * 64), pid=42, incident={"root_incident_id": one})
        second = dict(_current("b" * 64), pid=42, incident={"root_incident_id": other})
        _write_summary(root / "a_SkyrimDiagSummary.json", first)
        _write_summary(root / "b_SkyrimDiagSummary.json", second)
        assert _reviewed_report(root, 2)["quality_gate"]["passed"]
        path = root / "c_SkyrimDiagSummary.json"
        for supplied in ("", "invalid", one):
            _write_summary(path, dict(_current("c" * 64), pid=99, incident={
                "root_incident_id": supplied, "capture_kind": "crash_recapture", "source_dump": "same.dmp"}))
            report = _reviewed_report(root)
            assert report["unlinked_recapture_files"] == 1
            assert report["gt_with_mod_total"] == 2 and not report["quality_gate"]["passed"]
        _write_summary(path, dict(first, incident={"root_incident_id": other}))
        report = _reviewed_report(root)
        assert report["conflicting_root_count"] == 1 and not report["quality_gate"]["passed"]
        assert report["gt_with_mod_total"] == 1 and report["excluded_files"] == 2


def test_rejected_logger_refs_cannot_score_in_legacy_or_explicit_rows() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        for flag in ("conflicting_reports", "evidence_excluded"):
            summary = {"triage": {"ground_truth_mod": "Other.esp"},
                       "crash_logger": {"pairing": {flag: True}, "object_refs": [{"esp_name": "Other.esp"}]}}
            for i in range(2):
                _write_summary(root / f"{flag}{i}_SkyrimDiagSummary.json", summary)
                summary["candidate_rows"] = [{"kind": "object_ref", "index": 0}]
        report = aggregate(root, True, "*.json")
        assert report["abstained_with_ground_truth_total"] == report["gt_with_mod_total"] == 4


def test_ground_truth_mod_matches_inferred_mod_name() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        summary = {
            "crash_bucket_key": "bucket-a",
            "triage": {
                "review_status": "reviewed",
                "ground_truth_mod": "my texture overhaul",
            },
            "exception": {"module_plus_offset": "unknown"},
            "suspects": [
                {
                    "module_filename": "SomeDll.dll",
                    "inferred_mod_name": "My Texture Overhaul",
                }
            ],
        }
        _write_summary(root / "case1_SkyrimDiagSummary.json", summary)
        report = _run_script(root=root, out_json=root / "report.json")

        assert report["gt_with_mod_total"] == 1
        assert report["gt_top1_match_total"] == 1
        assert report["overall_top1_precision_vs_ground_truth_mod"] == 1.0


def test_user_visible_actionable_candidate_is_graded_before_raw_suspect() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        summary = {
            "crash_bucket_key": "bucket-user-visible",
            "triage": {
                "review_status": "reviewed",
                "ground_truth_mod": "Actual Cause",
            },
            "exception": {"module_plus_offset": "SkyrimSE.exe+0x1234"},
            "actionable_candidates": [
                {
                    "mod_name": "Wrong Candidate",
                    "module_filename": "Wrong.dll",
                    "confidence": "High",
                },
                {"mod_name": "Actual Cause", "module_filename": "Actual.dll", "confidence": "Medium"},
            ],
            "suspects": [
                {"inferred_mod_name": "Actual Cause", "module_filename": "Actual.dll"}
            ],
        }
        _write_summary(root / "case_visible_SkyrimDiagSummary.json", summary)
        report = _run_script(root=root, out_json=root / "report.json")

        assert report["gt_top1_match_total"] == 0
        assert report["gt_top3_match_total"] == 1
        assert report["overall_top1_precision_vs_ground_truth_mod"] == 0.0
        assert report["overall_top1_accuracy_vs_ground_truth_mod"] == 0.0
        assert report["overall_top1_precision_when_predicted"] == 0.0
        assert report["overall_top3_recall_vs_ground_truth_mod"] == 1.0
        assert report["high_confidence_predictions_total"] == 1
        assert report["high_confidence_matches_total"] == 0
        assert report["overall_high_confidence_precision_vs_ground_truth_mod"] == 0.0
        assert report["buckets"][0]["gt_top1_legacy_suspect_match"] == 1


def test_user_visible_object_ref_is_graded_before_raw_suspect_fallback() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        summary = {
            "crash_bucket_key": "bucket-object-ref-fallback",
            "triage": {
                "review_status": "reviewed",
                "ground_truth_mod": "Actual Cause.esp",
            },
            "exception": {"module_plus_offset": "unknown"},
            "actionable_candidates": [],
            "crash_logger": {
                "object_refs": [
                    {
                        "esp_name": "Actual Cause.esp",
                        "relevance_score": 16,
                    }
                ]
            },
            "suspects": [
                {
                    "inferred_mod_name": "Wrong DLL Mod",
                    "module_filename": "Wrong.dll",
                    "confidence": "High",
                }
            ],
        }
        _write_summary(root / "case_object_ref_SkyrimDiagSummary.json", summary)
        report = _run_script(root=root, out_json=root / "report.json")

        assert report["gt_top1_match_total"] == 1
        assert report["gt_top3_match_total"] == 1
        assert report["high_confidence_predictions_total"] == 1
        assert report["overall_high_confidence_precision_vs_ground_truth_mod"] == 1.0


def test_location_and_ambiguous_object_refs_are_graded_as_the_viewer_shows_them() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        # The cell's plugin is first in the list, but the viewer leaves a
        # location out: the first reference it shows is the actual cause.
        located = {
            "crash_bucket_key": "bucket-location-ref",
            "triage": {"review_status": "reviewed", "ground_truth_mod": "Actual Cause.esp"},
            "exception": {"module_plus_offset": "unknown"},
            "actionable_candidates": [],
            "crash_logger": {
                "object_refs": [
                    {"esp_name": "Where It Happened.esp", "best_object_type": "TESObjectCELL", "relevance_score": 18},
                    {"esp_name": "Actual Cause.esp", "best_object_type": "Character", "relevance_score": 16},
                ]
            },
            "suspects": [],
        }
        _write_summary(root / "case_location_SkyrimDiagSummary.json", located)
        report = _run_script(root=root, out_json=root / "report.json")
        assert report["gt_top1_match_total"] == 1
        assert report["high_confidence_predictions_total"] == 1

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        # A log that may be another crash's is shown as a low reference.
        ambiguous = {
            "crash_bucket_key": "bucket-ambiguous-ref",
            "triage": {"review_status": "reviewed", "ground_truth_mod": "Actual Cause.esp"},
            "exception": {"module_plus_offset": "unknown"},
            "actionable_candidates": [],
            "crash_logger": {
                "pairing": {"ambiguous": True},
                "object_refs": [{"esp_name": "Other Crash.esp", "best_object_type": "Character", "relevance_score": 18}],
            },
            "suspects": [],
        }
        _write_summary(root / "case_ambiguous_SkyrimDiagSummary.json", ambiguous)
        report = _run_script(root=root, out_json=root / "report.json")
        assert report["high_confidence_predictions_total"] == 0


def test_abstention_is_measured_when_no_candidate_is_shown() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        summary = {
            "crash_bucket_key": "bucket-abstain",
            "triage": {
                "review_status": "reviewed",
                "ground_truth_mod": "Unknown Until Repro",
            },
            "exception": {"module_plus_offset": "unknown"},
            "actionable_candidates": [],
            "suspects": [],
        }
        _write_summary(root / "case_abstain_SkyrimDiagSummary.json", summary)
        report = _run_script(root=root, out_json=root / "report.json")

        assert report["abstained_with_ground_truth_total"] == 1
        assert report["overall_abstention_rate_with_ground_truth_mod"] == 1.0


def test_quality_gate_fails_closed_when_samples_or_precision_are_missing() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        summary = {
            "crash_bucket_key": "bucket-gate-fail",
            "triage": {
                "review_status": "reviewed",
                "ground_truth_mod": "Actual Cause",
            },
            "exception": {"module_plus_offset": "SkyrimSE.exe+0x1234"},
            "actionable_candidates": [
                {"mod_name": "Wrong Candidate", "confidence": "High"}
            ],
        }
        _write_summary(root / "gate_fail_SkyrimDiagSummary.json", summary)
        report = _run_script(
            root,
            root / "report.json",
            "--min-ground-truth",
            "2",
            "--min-high-confidence-precision",
            "0.9",
            expected_exit=2,
        )

        assert report["quality_gate"]["configured"] is True
        assert report["quality_gate"]["passed"] is False
        assert len(report["quality_gate"]["failures"]) == 2


def test_quality_gate_passes_when_configured_thresholds_are_met() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        summary = {
            "crash_bucket_key": "bucket-gate-pass",
            "triage": {
                "review_status": "reviewed",
                "ground_truth_mod": "Actual Cause",
            },
            "exception": {"module_plus_offset": "Actual.dll+0x10"},
            "actionable_candidates": [
                {"mod_name": "Actual Cause", "module_filename": "Actual.dll", "confidence": "High"}
            ],
        }
        _write_summary(root / "gate_pass_SkyrimDiagSummary.json", summary)
        report = _run_script(
            root,
            root / "report.json",
            "--min-ground-truth",
            "1",
            "--min-high-confidence-predictions",
            "1",
            "--min-top1-accuracy",
            "1.0",
            "--min-top3-recall",
            "1.0",
            "--min-high-confidence-precision",
            "1.0",
            "--max-abstention-rate",
            "0.0",
        )

        assert report["quality_gate"]["configured"] is True
        assert report["quality_gate"]["passed"] is True
        assert report["quality_gate"]["failures"] == []


def test_korean_high_confidence_is_included_in_precision() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        summary = {
            "crash_bucket_key": "bucket-korean-confidence",
            "triage": {
                "review_status": "reviewed",
                "ground_truth_mod": "한글 모드",
            },
            "exception": {"module_plus_offset": "KoreanMod.dll+0x10"},
            "actionable_candidates": [
                {"mod_name": "한글 모드", "module_filename": "KoreanMod.dll", "confidence": "높음"}
            ],
        }
        _write_summary(root / "korean_SkyrimDiagSummary.json", summary)
        report = _run_script(root, root / "report.json")

        assert report["high_confidence_predictions_total"] == 1
        assert report["high_confidence_matches_total"] == 1
        assert report["overall_high_confidence_precision_vs_ground_truth_mod"] == 1.0


def test_json_null_cannot_fabricate_ground_truth_or_candidate_match() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        summary = {
            "crash_bucket_key": "bucket-null-fields",
            "triage": {
                "review_status": "reviewed",
                "ground_truth_mod": None,
            },
            "exception": {"module_plus_offset": None},
            "actionable_candidates": [
                {"mod_name": None, "module_filename": None, "confidence": "High"}
            ],
        }
        _write_summary(root / "null_SkyrimDiagSummary.json", summary)
        report = _run_script(
            root,
            root / "report.json",
            "--min-ground-truth",
            "1",
            expected_exit=2,
        )

        assert report["reviewed_total"] == 1
        assert report["gt_with_mod_total"] == 0
        assert report["gt_top1_match_total"] == 0
        assert report["high_confidence_predictions_total"] == 0
        assert report["quality_gate"]["passed"] is False


def test_duplicate_incident_cannot_inflate_minimum_sample_count() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        summary = {
            "dump_path": r"C:\Crashes\same.dmp",
            "incident": {"incident_id": "same-incident"},
            "crash_bucket_key": "bucket-duplicate",
            "triage": {
                "review_status": "reviewed",
                "ground_truth_mod": "Actual Cause",
            },
            "exception": {"module_plus_offset": "Actual.dll+0x10"},
            "actionable_candidates": [
                {"mod_name": "Actual Cause", "confidence": "High"}
            ],
        }
        _write_summary(root / "copy_a_SkyrimDiagSummary.json", summary)
        _write_summary(root / "copy_b_SkyrimDiagSummary.json", summary)
        report = _run_script(
            root,
            root / "report.json",
            "--min-ground-truth",
            "2",
            expected_exit=2,
        )

        assert report["files_parsed"] == 2
        assert report["unique_incidents_analyzed"] == 1
        assert report["duplicate_files_skipped"] == 1
        assert report["duplicate_identity_count"] == 1
        assert report["gt_with_mod_total"] == 1


def test_duplicate_incident_with_conflicting_labels_fails_configured_gate() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        base = {
            "dump_path": r"C:\Crashes\conflict.dmp",
            "incident": {"incident_id": "conflicting-incident"},
            "crash_bucket_key": "bucket-conflicting-label",
            "exception": {"module_plus_offset": "Example.dll+0x10"},
        }
        first = {
            **base,
            "triage": {"review_status": "reviewed", "ground_truth_mod": "Cause A"},
            "actionable_candidates": [{"mod_name": "Cause A", "confidence": "High"}],
        }
        second = {
            **base,
            "triage": {"review_status": "reviewed", "ground_truth_mod": "Cause B"},
            "actionable_candidates": [{"mod_name": "Cause B", "confidence": "High"}],
        }
        _write_summary(root / "a_SkyrimDiagSummary.json", first)
        _write_summary(root / "z_SkyrimDiagSummary.json", second)
        report = _run_script(
            root,
            root / "report.json",
            "--min-ground-truth",
            "1",
            expected_exit=2,
        )

        assert report["duplicate_conflicting_ground_truth_count"] == 1
        assert report["quality_gate"]["passed"] is False
        assert any(
            "conflicting ground truth" in failure
            for failure in report["quality_gate"]["failures"]
        )


def test_duplicate_incident_with_different_predictions_fails_configured_gate() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        base = {
            "dump_path": r"C:\Crashes\reanalyzed.dmp",
            "incident": {"incident_id": "reanalyzed-incident"},
            "crash_bucket_key": "bucket-reanalysis",
            "triage": {
                "review_status": "reviewed",
                "reviewed_at_utc": "2026-07-13T00:00:00Z",
                "ground_truth_mod": "Actual Cause",
            },
            "exception": {"module_plus_offset": "Example.dll+0x10"},
        }
        first = {
            **base,
            "actionable_candidates": [{"mod_name": "Actual Cause", "confidence": "High"}],
        }
        second = {
            **base,
            "actionable_candidates": [{"mod_name": "Wrong Cause", "confidence": "High"}],
        }
        _write_summary(root / "a_SkyrimDiagSummary.json", first)
        _write_summary(root / "z_SkyrimDiagSummary.json", second)
        report = _run_script(
            root,
            root / "report.json",
            "--min-ground-truth",
            "1",
            expected_exit=2,
        )

        assert report["duplicate_conflicting_prediction_count"] == 1
        assert report["quality_gate"]["passed"] is False
        assert any(
            "conflicting analyzer predictions" in failure
            for failure in report["quality_gate"]["failures"]
        )


def test_feedback_fields_mark_summary_as_reviewed() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        summary = {
            "crash_bucket_key": "bucket-b",
            "triage": {
                "review_status": "unreviewed",
                "actual_cause": "Bad mesh in custom armor",
                "verdict": "Confirmed mod-side CTD",
                "notes": "Top suspect matched manual repro",
            },
            "exception": {"module_plus_offset": "SkyrimSE.exe+0xD6DDDA"},
            "suspects": [],
        }
        _write_summary(root / "case2_SkyrimDiagSummary.json", summary)
        report = _run_script(root=root, out_json=root / "report.json")

        assert report["reviewed_total"] == 1


if __name__ == "__main__":
    test_freeze_predictions_follow_the_quick_answer()
    test_reviewed_corpus_requires_current_incidents()
    test_hash_survives_renaming_redaction_and_old_manifest_aliases()
    test_weak_and_unclassified_copies_cannot_hide_behind_reviewed_summaries()
    test_verified_recapture_is_one_event_in_either_order()
    test_shifted_recapture_needs_an_explicit_source_and_non_game_is_excluded()
    test_invalid_recapture_and_conflicting_roots_do_not_join_unrelated_events()
    test_rejected_logger_refs_cannot_score_in_legacy_or_explicit_rows()
    test_ground_truth_mod_matches_inferred_mod_name()
    test_user_visible_actionable_candidate_is_graded_before_raw_suspect()
    test_user_visible_object_ref_is_graded_before_raw_suspect_fallback()
    test_location_and_ambiguous_object_refs_are_graded_as_the_viewer_shows_them()
    test_abstention_is_measured_when_no_candidate_is_shown()
    test_quality_gate_fails_closed_when_samples_or_precision_are_missing()
    test_quality_gate_passes_when_configured_thresholds_are_met()
    test_korean_high_confidence_is_included_in_precision()
    test_json_null_cannot_fabricate_ground_truth_or_candidate_match()
    test_duplicate_incident_cannot_inflate_minimum_sample_count()
    test_duplicate_incident_with_conflicting_labels_fails_configured_gate()
    test_duplicate_incident_with_different_predictions_fails_configured_gate()
    test_feedback_fields_mark_summary_as_reviewed()
    print("bucket_quality_script_tests: OK")
