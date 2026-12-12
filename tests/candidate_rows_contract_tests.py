#!/usr/bin/env python3
"""Exercise one ranking through the analyzer, the WinUI model and both graders."""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import tempfile
from pathlib import Path

from share_text_fixture_tests import DATA_DIR, _run_harness_on

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from accuracy_benchmark import tullius_view
from candidate_rows import CandidateRows


def row(kind, index):
    return {"kind": kind, "index": index}


def check_consumers(path, name, summary, rows, predictions):
    path.write_text(json.dumps(summary), encoding="utf-8")
    viewer = json.loads(_run_harness_on(path, "candidate-rows"))
    assert viewer == rows, (name, "viewer", viewer, rows)
    selection = CandidateRows(summary)
    assert selection.ordered() == rows, (name, "grader", selection.ordered(), rows)
    visible = [c.get("module_filename") or c.get("plugin_name") for c in selection.predictions()]
    assert visible == predictions, (name, "predictions", visible, predictions)
    labels = [item[0] for item in tullius_view(summary)["ranked"]]
    assert labels == [p.lower() for p in predictions], (name, "benchmark", labels)


def check_contract(runner, path):
    def check(name, summary, rows, predictions):
        result = subprocess.run([runner, "--candidate-rows"], input=json.dumps(summary),
                                text=True, capture_output=True, check=True, timeout=30)
        native = json.loads(result.stdout)
        assert native == rows, (name, "analyzer", native, rows)
        check_consumers(path, name + " (legacy)", summary, rows, predictions)
        check_consumers(path, name, dict(summary, candidate_rows=native), rows, predictions)

    passive = json.loads((DATA_DIR / "freeze_scan_passive_hook_summary.json").read_text(encoding="utf-8"))
    check("no named cause", passive, [], [])
    check("legacy paths", {"suspects": [{"module_path": "C:\\Private\\"},
                                         {"module_path": "C:\\Private\\플러그인.dll"}]},
          [row("suspect", 1)], ["플러그인.dll"])
    assert "Private" not in _run_harness_on(path, "suspect-list")
    stack = [{"module_filename": "Caller.dll", "confidence": "High"},
             {"module_path": r"C:\mods\One\Example.dll", "confidence": "Low"},
             {"module_filename": "example.dll"}]
    answer = dict(passive["quick_answer"], case="blocked_thread", suspect_file="EXAMPLE.dll", likelihood="medium")
    check("promote and deduplicate", dict(passive, suspects=stack, quick_answer=answer),
          [row("freeze_module", 1), row("suspect", 0)], ["Example.dll", "Caller.dll"])
    owner = dict(answer, case="lock_owner", suspect_file="Owner.dll")
    check("owner on another thread", dict(passive, suspects=stack, quick_answer=owner),
          [row("freeze_module", -1)] + [row("stack_context", i) for i in range(3)], ["Owner.dll"])
    check("GPU driver", dict(passive, suspects=stack, quick_answer=dict(answer, case="gpu_driver")), [], [])

    types = ["TESObjectCELL*", "TESWorldSpace", "BGSLocation **", "TESRegion*",
             "TESRegionDataWeather*", "Actor", "Actor", "Actor"]
    refs = [{"esp_name": f"Ref{i}.esp", "best_object_type": kind, "relevance_score": 19}
            for i, kind in enumerate(types)]
    logger = {"object_refs": refs, "process_id": 8}
    plain = {"pid": 8, "suspects": [{"module_filename": f"Frame{i}.dll"} for i in range(8)]}
    frames = [row("suspect", i) for i in range(7)]
    files = [f"Frame{i}.dll" for i in range(7)]
    check("locations and caps", dict(plain, crash_logger=logger),
          [row("object_ref", i) for i in range(4, 7)] + frames[:4],
          ["Ref4.esp", "Ref5.esp", "Ref6.esp"] + files[:4])
    mismatch = dict(plain, crash_logger=dict(logger, pairing={"process_mismatch": True}))
    check("pair rejected", mismatch, frames, files)
    check("legacy rejection flag", dict(plain, crash_logger=dict(logger, pairing={"process_mismatch": 1})),
          frames, files)
    check("old PID mismatch", dict(plain, pid=9, crash_logger=logger), frames, files)
    actions = [None, {}, {"primary_identifier": " "}] + [{"plugin_name": f"Mod{i}.esp"} for i in range(6)]
    ranked = dict(plain, actionable_candidates=actions, crash_logger=logger)
    check("first five named candidates", ranked, [row("actionable", i) for i in range(3, 8)],
          [f"Mod{i}.esp" for i in range(5)])
    check("clean exit", dict(ranked, analysis={"is_filtered_clean_exit": True},
                             clean_exit_evidence={"validated": True}), [], [])
    check("process exit", dict(ranked, analysis={"is_process_exit_crash": True}), [], [])

    # New summaries are authoritative even when a down-level consumer would
    # have selected something else, or a row points at a rejected log.
    for value in ([], None, {}, [row("unknown", 0), row("object_ref", 4), row("suspect", 99),
                                row("suspect", -1), row("suspect", True), row("suspect", "0")]):
        check_consumers(path, "no fallback", dict(mismatch, candidate_rows=value), [], [])
    selected = [frames[1], row("stack_context", 0)]
    check_consumers(path, "explicit order", dict(plain, candidate_rows=selected), selected, files[1:2])


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--runner", required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as temp:
        check_contract(args.runner, Path(temp) / "summary.json")
