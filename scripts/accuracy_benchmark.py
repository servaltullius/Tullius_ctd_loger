#!/usr/bin/env python3
"""Accuracy benchmark: how often each view names the right cause of a crash.

A corpus is a directory with manifest.json and cases/<id>/. Every case is a
real or test incident. Only independently labelled fields are scored.
Use --unlabelled for coverage and lead counts without a correctness claim.
--fault-site-module compares a reviewed exception location with the first
lead. This does not label that module as the cause.
Compare the same verified pairs three ways:

- tullius_only: our analyzer without a Crash Logger log (--no-crash-logger)
- tullius_with_crash_logger: our analyzer with the paired Crash Logger log
- crash_logger: what a reader of the Crash Logger log alone would pick, the
  first probable call-stack frame outside Windows, the C/C++ runtime and the
  game EXE

A view "leads" with the first module or mod it tells the user to check. For
our analyzer that is the first candidate shown in the viewer. Rows marked
as stack context do not count as predictions.

The quick answer, the first lines a player reads, is scored apart as two more
views (tullius_only_quick_answer, tullius_with_crash_logger_quick_answer): it
leads with the mod it names, or with none (a forced close, a clean exit, a
snapshot, a damaged save, a known cause with its own fix), whatever the
candidates below it say. A forced close whose candidates name a mod is a
wrong lead in the ranking but a correct "names no mod" in the quick answer;
the two sets of numbers answer different questions and are never mixed.
Ground truth is either the module(s)/mod(s) at fault, or "none" when no
plugin caused it (a game or setup problem, e.g. the 2026-10-13 ContentCatalog
CTD); then the right answer is to lead with no plugin. A case can also name
the known-cause signature our analyzer should report. Reviewers can separately
label the quick answer's case ID and/or its expected English action text.
Only labelled fields enter the guidance scores. If a mechanism was verified
but no mod attribution is known, supply only --expect-quick-case or another
guidance label. Such cases do not enter any mod attribution denominator.

The corpus holds analysis summaries, not dumps: keep it outside the repo (the
summaries carry mod lists and paths) and keep the dumps where they are.

  python scripts/accuracy_benchmark.py add-case --corpus <dir> --id <id> \
      --kind ctd|freeze --origin incident|controlled --dump <dmp> [--crash-logger-log <log>] \
      [--expect-module <dll or mod> ... | --expect-none | --unlabelled] \
      [--expect-known-cause <signature id>] [--expect-quick-case <case id>] \
      [--expect-quick-action <English text>] [--note <text>] \
      --cli build-win/bin/SkyrimDiagDumpToolCli.exe
  python scripts/accuracy_benchmark.py score --corpus <dir> [--out-json <file>]
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import subprocess
import tempfile
from collections import Counter
from pathlib import Path, PureWindowsPath
from typing import Any

from analyze_bucket_quality import IncidentIdentity, incident_groups, incident_identity, other_process, sha256_hex
from candidate_rows import MATCH_FIELDS, CandidateRows, user_visible_candidates
from write_analyzer_build import analyzer_build_id

# The candidate ranking (and Crash Logger read on its own) ...
CANDIDATE_VIEWS = ("tullius_only", "tullius_with_crash_logger", "crash_logger")
# ... and what the quick answer told the player, scored apart.
QUICK_ANSWER_VIEWS = ("tullius_only_quick_answer", "tullius_with_crash_logger_quick_answer")
VIEWS = CANDIDATE_VIEWS + QUICK_ANSWER_VIEWS
VIEW_GROUPS = {"candidate_ranking": CANDIDATE_VIEWS, "quick_answer": QUICK_ANSWER_VIEWS}
SCHEMA_VERSION = 2
ORIGINS = ("incident", "controlled", "unclassified")

# Mirrors IsSystemishModuleAsciiLower / IsGameExeModuleAsciiLower in
# dump_tool/src/CrashLoggerParseCore.cpp: frames a reader skips.
SYSTEM_MODULES = {
    "kernelbase.dll", "ntdll.dll", "kernel32.dll", "ucrtbase.dll",
    "msvcp140.dll", "vcruntime140.dll", "vcruntime140_1.dll", "concrt140.dll",
    "user32.dll", "gdi32.dll", "combase.dll", "ole32.dll",
    "ws2_32.dll", "win32u.dll", "advapi32.dll", "rpcrt4.dll", "sechost.dll",
    "d3d11.dll", "d3d12.dll", "d3d12core.dll", "dxgi.dll", "d3d9.dll",
    "opengl32.dll", "d3dcompiler_47.dll", "dxcore.dll",
    "dbghelp.dll", "dbgcore.dll",
    "clr.dll", "clrjit.dll", "coreclr.dll", "mscoree.dll", "mscoreei.dll",
    "hostfxr.dll", "hostpolicy.dll", "system.private.corelib.dll",
}
GAME_MODULES = {"skyrimse.exe", "skyrimae.exe", "skyrimvr.exe", "skyrim.exe"}
FRAME_RE = re.compile(r"^\s*\[\s*\d+\]\s*(\[[PS]\])?\s*0x[0-9A-Fa-f]+\s+([^\s+]+)\+[0-9A-Fa-f]+")


def norm(value: str) -> str:
    return " ".join(str(value).strip().lower().split())


# ---------------------------------------------------------------- extraction

def crash_logger_probable_modules(log_text: str) -> list[str]:
    """Modules of the probable call-stack frames, innermost first."""
    modules: list[str] = []
    in_stack = False
    mixed = False
    for line in log_text.splitlines():
        stripped = line.strip()
        upper = stripped.upper()
        if not in_stack:
            if upper.startswith("PROBABLE CALL STACK") or upper.startswith("CALL STACK"):
                in_stack = True
                mixed = "[P]ROBABLE" in upper
            continue
        if not stripped:
            if modules:
                break
            continue
        match = FRAME_RE.match(line)
        if not match:
            if stripped.endswith(":") and not line.startswith(("\t", " ")):
                break
            continue
        tag, module = match.group(1), match.group(2)
        if mixed and tag != "[P]":
            continue
        modules.append(module)
    return modules


def crash_logger_view(log_text: str | None) -> dict[str, Any]:
    """What a reader of the Crash Logger log alone would check, in order."""
    ranked: list[str] = []
    if log_text:
        for module in crash_logger_probable_modules(log_text):
            low = module.lower()
            # ".ni.dll": the .NET Framework's precompiled libraries, as there.
            if (low in SYSTEM_MODULES or low in GAME_MODULES or (len(low) > 7 and low.endswith(".ni.dll"))
                    or low in (m.lower() for m in ranked)):
                continue
            ranked.append(module)
    return {"ranked": ranked, "lead": ranked[0] if ranked else ""}


def candidate_labels(candidate: dict[str, Any]) -> list[str]:
    return [norm(candidate[k]) for k in MATCH_FIELDS if isinstance(candidate.get(k), str) and candidate[k].strip()]


def tullius_view(summary: dict[str, Any]) -> dict[str, Any]:
    """Grade the same ordered candidates as the reviewed-corpus gate."""
    ranked: list[list[str]] = []
    for candidate in user_visible_candidates(summary):
        labels = candidate_labels(candidate)
        if labels:
            ranked.append(labels)
    signature = summary.get("signature_match") or {}
    return {
        "ranked": ranked,
        "lead": ranked[0] if ranked else [],
        "known_cause": signature.get("id", "") if isinstance(signature, dict) else "",
    }


def quick_answer_view(summary: dict[str, Any]) -> dict[str, Any]:
    """The quick answer's one lead: the mod it names, or none. A known cause
    it leads with is checked against the expected signature."""
    qa = summary.get("quick_answer") if isinstance(summary.get("quick_answer"), dict) else {}
    labels = [norm(qa[k]) for k in ("suspect_file", "suspect_mod") if isinstance(qa.get(k), str) and qa[k].strip()]
    case = qa.get("case", "") if isinstance(qa.get("case"), str) else ""
    signature = summary.get("signature_match") or {}
    return {
        "ranked": [labels] if labels else [],
        "lead": labels,
        "single_answer": True,
        "case": case,
        "action": qa.get("action", ""),
        "known_cause": (signature.get("id", "") if isinstance(signature, dict) else "") if case == "known_issue" else "",
    }


# ------------------------------------------------------------------- scoring

def _hit(labels: list[str] | str, expected: set[str]) -> bool:
    if isinstance(labels, str):
        labels = [norm(labels)] if labels else []
    return any(label in expected for label in labels)


def score_view(view: dict[str, Any], truth: dict[str, Any]) -> dict[str, Any]:
    modules = truth.get("modules", [])
    expected = {norm(m) for m in modules if isinstance(m, str) and m.strip()} if isinstance(modules, list) else set()
    expect_none = truth.get("none") is True
    lead = view.get("lead")
    has_lead = bool(lead)
    if not expected and not expect_none:
        # Confirming a type of hang does not establish that no mod caused it.
        outcome, top3 = "unlabelled", None
    elif expect_none:
        outcome = "wrong" if has_lead else "correct"
        top3 = None
    else:
        outcome = "abstain" if not has_lead else ("correct" if _hit(lead, expected) else "wrong")
        # The quick answer names one lead at most: no top 3.
        top3 = None if view.get("single_answer") else any(
            _hit(labels, expected) for labels in view.get("ranked", [])[:3])
    result: dict[str, Any] = {"outcome": outcome, "top3": top3,
                              "lead": lead if isinstance(lead, str) else (lead[0] if lead else "")}
    if view.get("single_answer"):
        result["case"] = view.get("case", "")
        guidance = {}
        for field in ("case", "action"):
            expected_text = truth.get("quick_answer", {}).get(field)
            if not expected_text:
                continue
            actual = view.get(field)
            if not isinstance(actual, str) or not actual.strip():
                guidance[field] = "missing"
            else:
                guidance[field] = "correct" if actual.split() == expected_text.split() else "wrong"
            result[field] = actual
        if guidance:
            result["guidance"] = guidance
    site = norm(truth.get("fault_site_module", ""))
    if site:
        result["fault_site_lead"] = "absent" if not has_lead else ("same" if _hit(lead, {site}) else "different")
    want_cause = str(truth.get("known_cause", "")).strip()
    if want_cause and "known_cause" in view:
        result["known_cause_hit"] = view["known_cause"] == want_cause
    return result


def _origin(case: dict[str, Any]) -> str:
    """Read explicit labels and the two note prefixes used by the original corpus."""
    if "origin" in case:
        return case["origin"] if case["origin"] in ORIGINS else "unclassified"
    note = norm(case.get("note", ""))
    if note.startswith("real:"):
        return "incident"
    if note.startswith(("crash test ", "crash test:")):
        return "controlled"
    return "unclassified"


def _metrics(cases_out: list[dict[str, Any]]) -> dict[str, Any]:
    totals = {view: {"cases": 0, "correct": 0, "wrong": 0, "abstain": 0, "top3_cases": 0, "top3_hits": 0,
                     "known_cause_cases": 0, "known_cause_hits": 0} for view in VIEWS}
    for case in cases_out:
        for name, result in case["views"].items():
            t = totals[name]
            if result["outcome"] == "unavailable":
                continue
            if result["outcome"] != "unlabelled":
                t["cases"] += 1
                t[result["outcome"]] += 1
            if result["top3"] is not None:
                t["top3_cases"] += 1
                t["top3_hits"] += 1 if result["top3"] else 0
            if "known_cause_hit" in result:
                t["known_cause_cases"] += 1
                t["known_cause_hits"] += 1 if result["known_cause_hit"] else 0

    def rate(n: int, d: int) -> float | None:
        return round(n / d, 3) if d else None

    overall = {
        name: {
            "cases": t["cases"],
            "unlabelled": sum(c["views"][name]["outcome"] == "unlabelled" for c in cases_out),
            "unavailable": sum(c["views"][name]["outcome"] == "unavailable" for c in cases_out),
            "unlabelled_leads": sum(c["views"][name]["outcome"] == "unlabelled" and bool(c["views"][name]["lead"])
                                    for c in cases_out),
            "top1_accuracy": rate(t["correct"], t["cases"]),
            "wrong_lead_rate": rate(t["wrong"], t["cases"]),
            "abstain_rate": rate(t["abstain"], t["cases"]),
            "top3_recall": rate(t["top3_hits"], t["top3_cases"]),
            "known_cause_rate": rate(t["known_cause_hits"], t["known_cause_cases"]),
        }
        for name, t in totals.items()
    }
    for name in VIEWS:
        sites = Counter(c["views"][name]["fault_site_lead"] for c in cases_out if "fault_site_lead" in c["views"][name])
        if sites:
            overall[name]["fault_site_lead"] = {key: sites[key] for key in ("same", "different", "absent")}
    for name in QUICK_ANSWER_VIEWS:
        guidance = {}
        for field in ("case", "action"):
            counts = {"correct": 0, "wrong": 0, "missing": 0}
            for case in cases_out:
                outcome = case["views"][name].get("guidance", {}).get(field)
                if outcome is not None:
                    counts[outcome] += 1
            labelled = sum(counts.values())
            if labelled:
                guidance[field] = {**counts, "accuracy": rate(counts["correct"], labelled)}
        if guidance:
            overall[name]["guidance"] = guidance
    return overall


def _case_identity(summaries: dict[str, dict[str, Any]]) -> tuple[IncidentIdentity, str]:
    plain = incident_identity(summaries["tullius_only"])
    paired = incident_identity(summaries["tullius_with_crash_logger"])
    if any(other_process(summary) for summary in summaries.values()):
        return plain, "non-game process dump"
    if plain.digest and paired.digest and plain.digest != paired.digest:
        return plain, "dump SHA-256 mismatch"
    if plain.root and paired.root and plain.root != paired.root:
        return plain, "incident root mismatch"
    if plain.invalid_link or paired.invalid_link:
        return plain, "invalid incident root"
    if (plain.recapture or paired.recapture) and not (plain.root and paired.root):
        return plain, "unverified recapture"
    return max((plain, paired), key=lambda item: (bool(item.root), bool(item.digest), bool(item.legacy))), ""


def _paired_log(summary: dict[str, Any]) -> tuple[str, str, str | None]:
    logger = summary.get("crash_logger")
    if not isinstance(logger, dict):
        return "", "", None
    log_path = logger.get("log_path")
    name = PureWindowsPath(log_path).name if isinstance(log_path, str) and log_path else ""
    pairing = logger.get("pairing")
    # None means the CLI used the entire log. An empty digest on an isolated
    # report is an error, never permission to read the first stack in the file.
    isolated = isinstance(pairing, dict) and pairing.get("report_isolated")
    report_hash = sha256_hex(logger.get("report_sha256")) if isolated else None
    return name, sha256_hex(logger.get("log_sha256")), report_hash


def _log_verification(case: dict[str, Any], summary: dict[str, Any], view: dict[str, Any]) -> str:
    name, digest, report_hash = _paired_log(summary)
    recorded = sha256_hex(view.get("log_sha256"))
    if not (name or digest or recorded or report_hash is not None or view.get("report_sha256")
            or case.get("crash_logger_log") or view.get("ranked") or view.get("lead")):
        return "no_log"
    if CandidateRows(summary).excluded:
        return "rejected"
    if not digest or not recorded:
        return "unverified"
    if digest != recorded:
        return "mismatch"
    if report_hash is not None:
        section = sha256_hex(view.get("report_sha256"))
        if not section or not report_hash:
            return "unverified"
        if report_hash != section:
            return "mismatch"
    elif view.get("report_sha256"):
        return "mismatch"
    return "verified"


def _conflicting_labels(cases: list[dict[str, Any]]) -> bool:
    # Missing guidance is not a contrary label. Compare only independent
    # answers to the same question, ignoring the ordering of module aliases.
    labels: dict[str, set] = {"modules": set(), "known_cause": set(), "case": set(), "action": set(), "site": set()}
    for case in cases:
        truth = case["truth"]
        values = truth.get("modules")
        modules = (frozenset(norm(m) for m in values if isinstance(m, str) and m.strip())
                   if isinstance(values, list) else None)
        if modules:
            labels["modules"].add(modules)
        if truth.get("none") is True:
            labels["modules"].add(None)
        if truth.get("fault_site_module"):
            labels["site"].add(norm(truth["fault_site_module"]))
        if truth.get("known_cause"):
            labels["known_cause"].add(truth["known_cause"].strip())
        for field in ("case", "action"):
            text = truth.get("quick_answer", {}).get(field)
            if text:
                labels[field].add(" ".join(text.split()))
    return any(len(values) > 1 for values in labels.values())


def _select_cases(cases: list[dict[str, Any]], identities: list[IncidentIdentity]) -> list[dict[str, Any]]:
    groups, recaptures, conflicting_roots = incident_groups(identities)
    selected = []
    for group in groups:
        copies = [cases[i] for i in group]
        conflict = ""
        if identities[group[0]].digest in conflicting_roots:
            conflict = "conflicting incident roots"
        elif len({case["origin"] for case in copies}) > 1:
            conflict = "conflicting origins"
        elif _conflicting_labels(copies):
            conflict = "conflicting ground truth"
        if conflict:
            for case in copies:
                case["excluded_reason"] = conflict
            continue
        eligible = [i for i in group if not cases[i]["excluded_reason"]]
        if not eligible:
            continue

        def preference(i: int) -> tuple:
            truth = cases[i]["truth"]
            return (bool(truth.get("modules") or truth.get("none")), i not in recaptures,
                    len(truth.get("quick_answer", {})), bool(truth.get("known_cause")),
                    bool(truth.get("fault_site_module")), cases[i]["id"])

        best = max(eligible, key=preference)
        selected.append(cases[best])
        for i in eligible:
            if i != best:
                cases[i]["excluded_reason"] = "duplicate incident"
                cases[i]["duplicate_of"] = cases[best]["id"]
    return selected


def _pair_comparison(cases: list[dict[str, Any]]) -> dict[str, Any]:
    """Same incidents for every view. Expose repetition of one reviewed label."""
    paired = [c for c in cases if c["log_verification"] == "verified"]
    sites: dict[str, list[dict[str, Any]]] = {}
    groups: dict[tuple[str, ...], list[dict[str, Any]]] = {}
    for case in paired:
        truth = case["truth"]
        if site := norm(truth.get("fault_site_module", "")):
            sites.setdefault(site, []).append(case)
        labels = tuple(sorted({norm(m) for m in truth.get("modules", []) if isinstance(m, str) and m.strip()}))
        if labels or truth.get("none") is True:
            groups.setdefault(labels, []).append(case)
    return {
        "incidents": len(cases),
        "verified_pairs": len(paired),
        "no_log": len(cases) - len(paired),
        "paired_metrics": _metrics(paired),
        "paired_by_fault_site": {
            site: {name: view["fault_site_lead"] for name, view in _metrics(rows).items()}
            for site, rows in sorted(sites.items())
        },
        "paired_by_attribution": [
            {"modules": list(labels), "none": not labels, "incidents": len(rows), "metrics": _metrics(rows)}
            for labels, rows in sorted(groups.items())
        ],
    }


def score_corpus(corpus: Path) -> dict[str, Any]:
    manifest = json.loads((corpus / "manifest.json").read_text(encoding="utf-8"))
    cases_out: list[dict[str, Any]] = []
    identities: list[IncidentIdentity] = []
    builds: Counter[str] = Counter()
    for case in manifest.get("cases", []):
        base = corpus / "cases" / case["id"]
        truth = case["ground_truth"]
        views: dict[str, dict[str, Any]] = {}
        summaries = {}
        for name in ("tullius_only", "tullius_with_crash_logger"):
            summary = json.loads((base / f"{name}_summary.json").read_text(encoding="utf-8"))
            summaries[name] = summary
            builds[norm(summary.get("analyzer_build") or "") or "unknown"] += 1
            views[name] = tullius_view(summary)
            views[f"{name}_quick_answer"] = quick_answer_view(summary)
        views["crash_logger"] = json.loads((base / "crash_logger_view.json").read_text(encoding="utf-8"))
        identity, reason = _case_identity(summaries)
        identities.append(identity)
        status = _log_verification(case, summaries["tullius_with_crash_logger"], views["crash_logger"])
        if status not in {"verified", "no_log"}:
            reason = f"Crash Logger log: {status}"
        scored = {name: score_view(view, truth) for name, view in views.items()}
        if status == "no_log":
            scored["crash_logger"] = {"outcome": "unavailable", "lead": "", "top3": None}
        cases_out.append({"id": case["id"], "kind": case.get("kind", ""), "origin": _origin(case),
                          "identity_kind": identity.kind, "log_verification": status, "excluded_reason": reason,
                          "truth": truth, "views": scored})
    selected = _select_cases(cases_out, identities)
    by_origin = {}
    for origin in ORIGINS:
        cohort = [case for case in selected if case["origin"] == origin]
        if cohort:
            by_origin[origin] = _metrics(cohort)
    current = analyzer_build_id(Path(__file__).resolve().parents[1])
    return {
        "schema_version": SCHEMA_VERSION,
        "view_groups": {group: list(views) for group, views in VIEW_GROUPS.items()},
        "analyzer_builds": dict(builds),
        "matches_current_analyzer": set(builds) == {current},
        "by_origin": by_origin,
        "comparison": {
            origin: {kind: _pair_comparison([c for c in selected if c["origin"] == origin and c["kind"] == kind])
                     for kind in sorted({c["kind"] for c in selected if c["origin"] == origin})}
            for origin in by_origin
        },
        "overall": _metrics(selected),  # Kept for existing JSON consumers.
        "cases_scored": len(selected),
        "excluded_cases": dict(Counter(case["excluded_reason"] for case in cases_out if case["excluded_reason"])),
        "cases": cases_out,
    }


def _print_metrics(metrics: dict[str, Any]) -> None:
    def fmt(v: float | None) -> str:
        return "-" if v is None else f"{v:.0%}"
    titles = {
        "candidate_ranking": "Candidate ranking (the analysis: who to check first)",
        "quick_answer": "Quick answer (what the report tells the player first)",
    }
    for group, names in VIEW_GROUPS.items():
        print(titles[group])
        print(f"  {'view':38} {'labelled':>8} {'top1':>6} {'wrong':>6} {'abstain':>8} {'top3':>6} {'cause':>6}")
        for name in names:
            o = metrics[name]
            print(f"  {name:38} {o['cases']:>8} {fmt(o['top1_accuracy']):>6} {fmt(o['wrong_lead_rate']):>6} "
                  f"{fmt(o['abstain_rate']):>8} {fmt(o['top3_recall']):>6} {fmt(o['known_cause_rate']):>6}")
            if site := o.get("fault_site_lead"):
                print(f"    lead vs fault site: same={site['same']} different={site['different']} absent={site['absent']}")
            for field, counts in o.get("guidance", {}).items():
                print(f"    reviewed {field}: {fmt(counts['accuracy'])}  correct={counts['correct']}  "
                      f"wrong={counts['wrong']}  missing={counts['missing']}")
        print()


def print_table(report: dict[str, Any]) -> None:
    print("Summary counts by analyzer build", report["analyzer_builds"])
    print(f"Scored {report['cases_scored']}/{len(report['cases'])} cases")
    if not report["matches_current_analyzer"]:
        print("Some summaries have an older or unknown build. Current analyzer accuracy is unverified.")
    for origin, metrics in report["by_origin"].items():
        counts = metrics["tullius_only"]
        print(f"--- {origin} --- {counts['cases']} with attribution labels, {counts['unlabelled']} without")
        _print_metrics(metrics)
        for kind, cohort in report["comparison"][origin].items():
            print(f"  {kind or 'unknown'}: {cohort['verified_pairs']}/{cohort['incidents']} verified pairs, "
                  f"{len(cohort['paired_by_attribution'])} distinct attribution labels")
            if cohort["verified_pairs"]:
                _print_metrics(cohort["paired_metrics"])
    for case in report["cases"]:
        if case["excluded_reason"]:
            print(f"{case['id']} excluded: {case['excluded_reason']}")
            continue
        for group, names in VIEW_GROUPS.items():
            marks = "  ".join(f"{name}={case['views'][name]['outcome']}({case['views'][name]['lead'] or '-'})"
                              for name in names)
            print(f"{case['id']} [{case['origin']}, {group}]: {marks}")
            for name in names:
                guidance = case["views"][name].get("guidance")
                if guidance:
                    checks = ", ".join(f"{field}={score}" for field, score in guidance.items())
                    print(f"    {name} guidance: {checks}")


# ------------------------------------------------------------------ add-case

def run_analyzer(
    cli: list[str], dump: Path, out_dir: Path, with_crash_logger: bool, lang: str = "en"
) -> dict[str, Any]:
    out_dir.mkdir(parents=True, exist_ok=True)
    # CreateProcess does not search the working directory for "dir/x.exe".
    program = Path(cli[0])
    cli = [str(program.resolve()) if program.is_file() else cli[0], *cli[1:]]
    args = [*cli, str(dump), "--out-dir", str(out_dir), "--lang", lang, "--no-online-symbols"]
    if not with_crash_logger:
        args.append("--no-crash-logger")
    proc = subprocess.run(args, capture_output=True, text=True, encoding="utf-8", errors="replace")
    summary_path = out_dir / f"{dump.stem}_SkyrimDiagSummary.json"
    if proc.returncode != 0 or not summary_path.is_file():
        raise SystemExit(f"analyzer failed ({proc.returncode}) for {dump}:\n{proc.stdout}\n{proc.stderr}")
    return json.loads(summary_path.read_text(encoding="utf-8"))


def _isolated_report(raw: bytes, digest: str) -> bytes:
    # Mirror SelectCrashLoggerReportAscii's line boundaries on the original
    # bytes, including indentation and CRLF. The CLI selects the report by PID
    # and thread ID. Its digest tells us which stack the other view actually saw.
    if not digest:
        raise SystemExit("cannot verify isolated Crash Logger report: missing or invalid report_sha256")
    starts = [m.start() for m in re.finditer(rb"^[ \t]*CRASH TIME:", raw, re.IGNORECASE | re.MULTILINE)]
    if not 2 <= len(starts) <= 16:
        raise SystemExit("cannot verify isolated Crash Logger report boundaries")
    matches = []
    for start, end in zip(starts, [*starts[1:], len(raw)]):
        section = raw[start:end]
        if hashlib.sha256(section).hexdigest() == digest:
            matches.append(section)
    if len(matches) != 1:
        raise SystemExit("isolated Crash Logger report SHA-256 does not identify exactly one report")
    return matches[0]


def check_paired_log(summary: dict[str, Any], expected: Path | None) -> dict[str, Any]:
    """Hash and parse one read of the requested bytes. The analyzer locates
    its log independently, and its redacted filename is only diagnostic."""
    paired, digest, report_hash = _paired_log(summary)
    wanted = expected.name if expected else ""
    selection = CandidateRows(summary)
    if expected and selection.excluded:
        reason = "process ID mismatch" if selection.mismatch else "conflicting or excluded evidence"
        raise SystemExit(f"the analyzer rejected Crash Logger log {wanted!r} due to {reason}")
    if bool(paired or digest or report_hash is not None) != bool(expected):
        raise SystemExit(f"the analyzer paired Crash Logger log {paired or '(none)'!r}, "
                         f"but --crash-logger-log is {wanted or '(none)'!r}")
    if not expected:
        return crash_logger_view(None)
    if not digest:
        raise SystemExit(f"cannot verify Crash Logger log {paired!r}: missing or invalid log_sha256. "
                         "Reanalyze with a current CLI.")
    try:
        raw = expected.read_bytes()
    except OSError as exc:
        raise SystemExit(f"cannot read Crash Logger log {wanted!r}: {exc}") from exc
    actual = hashlib.sha256(raw).hexdigest()
    if actual != digest:
        raise SystemExit(f"Crash Logger SHA-256 mismatch between the analyzer's {paired!r} "
                         f"and --crash-logger-log {wanted!r}. Use a byte-identical copy.")
    content = _isolated_report(raw, report_hash) if report_hash is not None else raw
    view = crash_logger_view(content.decode("utf-8-sig", errors="replace"))
    view["log_sha256"] = actual
    if report_hash is not None:
        view["report_sha256"] = report_hash
    return view


def add_case(args: argparse.Namespace) -> int:
    corpus: Path = args.corpus
    if args.expect_none and args.expect_module:
        raise SystemExit("--expect-none and --expect-module are exclusive")
    if any(not m.strip() for m in args.expect_module):
        raise SystemExit("--expect-module needs a nonempty label")
    if args.expect_known_cause is not None and not args.expect_known_cause.strip():
        raise SystemExit("--expect-known-cause needs a nonempty label")
    guidance = {}
    for field, label in (("case", args.expect_quick_case), ("action", args.expect_quick_action)):
        if label is not None:
            if not label.strip():
                raise SystemExit(f"--expect-quick-{field} needs a nonempty label")
            guidance[field] = label.strip()
    if args.fault_site_module is not None and not args.fault_site_module.strip():
        raise SystemExit("--fault-site-module needs a nonempty module name")
    labelled = bool(args.expect_none or args.expect_module or guidance or args.expect_known_cause or args.fault_site_module)
    if args.unlabelled and labelled:
        raise SystemExit("--unlabelled cannot be combined with an expected result")
    if not (labelled or args.unlabelled):
        raise SystemExit("give an attribution label, a verified quick answer, or a known cause")
    case_dir = corpus / "cases" / args.id
    if case_dir.exists() and not args.replace:
        raise SystemExit(f"case {args.id} exists; pass --replace to rebuild it")
    summaries: dict[str, dict[str, Any]] = {}
    with tempfile.TemporaryDirectory(prefix="skydiag_bench_") as tmp:
        for name, with_cl in (("tullius_only", False), ("tullius_with_crash_logger", True)):
            summaries[name] = run_analyzer(args.cli, args.dump, Path(tmp) / name, with_cl)
    logger_view = check_paired_log(summaries["tullius_with_crash_logger"], args.crash_logger_log)
    _, problem = _case_identity(summaries)
    if problem:
        raise SystemExit(f"cannot compare analyzer runs: {problem}")
    manifest_path = corpus / "manifest.json"
    manifest = (json.loads(manifest_path.read_text(encoding="utf-8")) if manifest_path.is_file()
                else {"schema_version": SCHEMA_VERSION, "cases": []})
    case_dir.mkdir(parents=True, exist_ok=True)
    for name, summary in summaries.items():
        (case_dir / f"{name}_summary.json").write_text(
            json.dumps(summary, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    (case_dir / "crash_logger_view.json").write_text(
        json.dumps(logger_view, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

    truth: dict[str, Any] = {}
    if args.expect_none:
        truth["none"] = True
    elif args.expect_module:
        truth["modules"] = [m.strip() for m in args.expect_module]
    if args.fault_site_module:
        truth["fault_site_module"] = args.fault_site_module.strip()
    if args.expect_known_cause:
        truth["known_cause"] = args.expect_known_cause.strip()
    if guidance:
        truth["quick_answer"] = guidance
    entry = {
        "id": args.id,
        "kind": args.kind,
        "origin": args.origin,
        "dump": args.dump.name,
        "crash_logger_log": args.crash_logger_log.name if args.crash_logger_log else "",
        "ground_truth": truth,
        "note": args.note or "",
    }
    manifest["cases"] = [c for c in manifest.get("cases", []) if c.get("id") != args.id] + [entry]
    manifest_path.write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(f"added {args.id} to {manifest_path}")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)

    add = sub.add_parser("add-case", help="analyze one confirmed incident into the corpus")
    add.add_argument("--corpus", type=Path, required=True)
    add.add_argument("--id", required=True)
    add.add_argument("--kind", choices=("ctd", "freeze"), required=True)
    add.add_argument("--origin", choices=ORIGINS, default="unclassified",
                     help="incident for an actual failure, controlled for a deliberately triggered test")
    add.add_argument("--dump", type=Path, required=True)
    add.add_argument("--crash-logger-log", type=Path)
    add.add_argument("--expect-module", action="append", default=[])
    add.add_argument("--expect-none", action="store_true")
    add.add_argument("--unlabelled", action="store_true", help="include for coverage only, never for accuracy")
    add.add_argument("--fault-site-module", help="reviewed exception module, scored separately from causation")
    add.add_argument("--expect-known-cause")
    add.add_argument("--expect-quick-case", help="reviewed quick-answer case ID")
    add.add_argument("--expect-quick-action", help="reviewed English quick-answer action text")
    add.add_argument("--note")
    add.add_argument("--replace", action="store_true")
    add.add_argument("--cli", nargs="+", required=True, help="analyzer command (SkyrimDiagDumpToolCli.exe)")

    score = sub.add_parser("score", help="score every case in the corpus")
    score.add_argument("--corpus", type=Path, required=True)
    score.add_argument("--out-json", type=Path)

    args = parser.parse_args(argv)
    if args.command == "add-case":
        return add_case(args)
    report = score_corpus(args.corpus)
    if args.out_json:
        args.out_json.parent.mkdir(parents=True, exist_ok=True)
        args.out_json.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print_table(report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
