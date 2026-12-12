#!/usr/bin/env python3
"""Compare two analyzer builds on the same dumps: what a change did to the output.

Runs a baseline and a new SkyrimDiagDumpToolCli.exe on every dump (Korean and
English by default) and lists, per dump and language, the fields that changed:
the conclusion, freeze state and confidence, bucket, known signature, fault
location and instruction, quick answer including its kind, suspects, actionable
candidates, recommendations and their groups, the selected next action,
troubleshooting title and steps, and summary keys that appeared or disappeared
at any depth (forced_close.window_seconds, suspects[].score). The values of
everything else in a summary (evidence details, events, paths, the analysis
time) are left out on purpose: those move with every run. Dumps of the same
name from different folders are numbered (crash-1, crash-2) in the output and
its folders, and every changed analysis prints the dump's path.

  python scripts/compare_analyses.py --dumps <dir or .dmp> [...] \
      --base-cli <old build-win/bin/SkyrimDiagDumpToolCli.exe> \
      --new-cli build-win/bin/SkyrimDiagDumpToolCli.exe [--lang ko en] [--jobs 2]

Dumps and the summaries written for them carry mod lists and local paths:
point --dumps at them where they are and keep --out outside the repo (the
default is a new folder under the system temp directory, kept so the full
summaries and reports can be opened; remove it yourself afterwards).
Exit code: 0, or 1 with --fail-on-diff when anything changed.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
import tempfile
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parent))
from accuracy_benchmark import candidate_labels, run_analyzer  # noqa: E402
from candidate_rows import CandidateRows  # noqa: E402

QUICK_ANSWER_FIELDS = (
    "kind", "case", "suspect_mod", "suspect_file", "likelihood", "headline", "action",
    "why_not_certain", "how_it_crashed",
)


def _get(obj: Any, *path: str) -> Any:
    for key in path:
        if not isinstance(obj, dict):
            return None
        obj = obj.get(key)
    return obj


def key_fields(summary: dict[str, Any]) -> dict[str, Any]:
    """The fields a reader acts on, in a comparable form."""
    fields: dict[str, Any] = {
        "summary_sentence": summary.get("summary_sentence"),
        "crash_bucket_key": summary.get("crash_bucket_key"),
        "signature": _get(summary, "signature_match", "id"),
        "freeze_state": _get(summary, "freeze_analysis", "state_id"),
        "freeze_confidence": _get(summary, "freeze_analysis", "confidence"),
        "fault_location": _get(summary, "exception", "module_plus_offset"),
        "fault_instruction": _get(summary, "fault_instruction", "verdict"),
    }
    for name in QUICK_ANSWER_FIELDS:
        fields[f"quick_answer.{name}"] = _get(summary, "quick_answer", name)
    fields["suspects"] = [
        f"{s.get('module_filename', '')} ({s.get('confidence', '')})"
        for s in summary.get("suspects") or [] if isinstance(s, dict)
    ][:5]
    fields["actionable_candidates"] = [
        f"{c.get('display_name', '')} [{c.get('status_id', '')}] ({c.get('confidence', '')})"
        for c in summary.get("actionable_candidates") or [] if isinstance(c, dict)
    ][:5]
    selection = CandidateRows(summary)
    fields["candidate_rows"] = [f"{r['kind']}[{r['index']}]" for r in selection.ordered()]
    fields["ranked_candidates"] = [
        f"{' / '.join(dict.fromkeys(candidate_labels(c)))} ({c.get('confidence', '')})"
        for c in selection.predictions()
    ]
    fields["recommendations"] = list(summary.get("recommendations") or [])
    fields["recommendation_groups"] = [
        c.get("group", "") for c in summary.get("recommendation_classes") or [] if isinstance(c, dict)
    ]
    # Compare the entry the analyzer picked. Its index can change on a reorder.
    index = summary.get("next_action_index")
    fields["next_action.text"] = fields["next_action.kind"] = None
    if type(index) is int and 0 <= index < len(fields["recommendations"]):
        fields["next_action.text"] = fields["recommendations"][index]
        classes = summary.get("recommendation_classes")
        if isinstance(classes, list) and index < len(classes):
            fields["next_action.kind"] = _get(classes[index], "kind")
    fields["troubleshooting.title"] = _get(summary, "troubleshooting_steps", "title")
    fields["troubleshooting.steps"] = _get(summary, "troubleshooting_steps", "steps") or []
    return fields


KeyPath = tuple[str, ...]
# A key that is not a snake_case name is data, not schema (resolved_functions
# is keyed by module offset, "0xCD8FC0"): all such keys of one object read as "*".
_SCHEMA_KEY = re.compile(r"[a-z][a-z0-9_]*")


def key_paths(obj: Any) -> tuple[set[KeyPath], set[KeyPath]]:
    """Every key path in a summary, at any depth, and the lists that have items.

    A path is the keys from the root, with "[]" for a list's items: the keys
    of all items of a list are pooled under it.
    """
    paths: set[KeyPath] = set()
    filled: set[KeyPath] = set()

    def walk(node: Any, prefix: KeyPath) -> None:
        if isinstance(node, dict):
            for key, value in node.items():
                path = prefix + (key if _SCHEMA_KEY.fullmatch(key) else "*",)
                paths.add(path)
                walk(value, path)
        elif isinstance(node, list):
            path = prefix + ("[]",)
            if node:
                filled.add(path)
            for item in node:
                walk(item, path)

    walk(obj, ())
    return paths, filled


def format_path(path: KeyPath) -> str:
    return ".".join(path).replace(".[]", "[]")


def changed_keys(base: Any, new: Any) -> list[str]:
    """Keys that appeared or went anywhere in the summary, as "summary keys +/- path".

    Only the outermost one is named: a new object is one line, not one per key
    in it. A list's item keys count only when that list has items on both
    sides; a list that filled or emptied changed its value, not its keys.
    """
    old_paths, old_filled = key_paths(base)
    new_paths, new_filled = key_paths(new)
    both_filled = old_filled & new_filled
    lines: list[str] = []
    for sign, diff in (("+", new_paths - old_paths), ("-", old_paths - new_paths)):
        for path in sorted(diff):
            if any(path[:i] in diff for i in range(1, len(path))):
                continue
            if any(seg == "[]" and path[:i + 1] not in both_filled for i, seg in enumerate(path)):
                continue
            lines.append(f"summary keys {sign} {format_path(path)}")
    return lines


def compare(base: dict[str, Any], new: dict[str, Any]) -> list[str]:
    """Changed fields as readable lines; empty when the two read the same."""
    lines: list[str] = []
    a, b = key_fields(base), key_fields(new)
    for name in a:
        if a[name] == b[name]:
            continue
        if isinstance(a[name], list) and isinstance(b[name], list) and name != "recommendation_groups":
            # Match each occurrence once, keeping the order of the unmatched entries.
            added = b[name].copy()
            gone = []
            for entry in a[name]:
                try:
                    added.remove(entry)
                except ValueError:
                    gone.append(entry)
            if not gone and not added:
                lines.append(f"{name}: same entries, new order")
            for x in gone:
                lines.append(f"{name} - {x}")
            for x in added:
                lines.append(f"{name} + {x}")
        else:
            lines.append(f"{name}: {a[name]!r} -> {b[name]!r}")
    lines.extend(changed_keys(base, new))
    return lines


def only_keys(lines: list[str]) -> bool:
    """Only keys appeared or went (an additive field), nothing a reader sees changed."""
    return bool(lines) and all(line.startswith("summary keys ") for line in lines)


def find_dumps(paths: list[Path]) -> list[Path]:
    """The dumps to compare, each file once (a folder and a file in it can both be given)."""
    dumps: list[Path] = []
    seen: set[Path] = set()
    for path in paths:
        if path.is_dir():
            found = sorted(path.glob("*.dmp"))
        elif path.suffix.lower() == ".dmp" and path.is_file():
            found = [path]
        else:
            raise SystemExit(f"not a dump or a folder of dumps: {path}")
        for dump in found:
            if dump.resolve() not in seen:
                seen.add(dump.resolve())
                dumps.append(dump)
    return dumps


def dump_labels(dumps: list[Path]) -> list[str]:
    """A name per dump for its results and its output folder: the file name
    without .dmp, numbered when dumps from different folders share it (dumps
    from several players are often all crash.dmp)."""
    stems = Counter(dump.stem for dump in dumps)
    labels: list[str] = []
    used: set[str] = set()
    for dump in dumps:
        label = dump.stem
        if stems[dump.stem] > 1:
            n = 1
            while f"{dump.stem}-{n}" in used or f"{dump.stem}-{n}" in stems:
                n += 1
            label = f"{dump.stem}-{n}"
        used.add(label)
        labels.append(label)
    return labels


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dumps", type=Path, nargs="+", required=True, help="dump files or folders of dumps")
    parser.add_argument("--base-cli", type=Path, required=True, help="baseline SkyrimDiagDumpToolCli.exe")
    parser.add_argument("--new-cli", type=Path, required=True, help="changed SkyrimDiagDumpToolCli.exe")
    parser.add_argument("--lang", nargs="+", default=["ko", "en"], choices=("ko", "en"))
    parser.add_argument("--jobs", type=int, default=2, help="analyses run at once (each maps a whole dump)")
    parser.add_argument("--out", type=Path, help="where the summaries go (default: a new temp folder)")
    parser.add_argument("--fail-on-diff", action="store_true")
    args = parser.parse_args(argv)

    dumps = find_dumps(args.dumps)
    if not dumps:
        raise SystemExit("no dumps found")
    for cli in (args.base_cli, args.new_cli):
        if not cli.is_file():
            raise SystemExit(f"analyzer not found: {cli}")
    out = args.out or Path(tempfile.mkdtemp(prefix="sdcmp-"))
    labels = dump_labels(dumps)

    jobs = [(side, cli, lang, label, dump)
            for label, dump in zip(labels, dumps) for lang in args.lang
            for side, cli in (("base", args.base_cli), ("new", args.new_cli))]

    def run(job: tuple[str, Path, str, str, Path]) -> tuple[tuple[str, str, str], dict[str, Any]]:
        side, cli, lang, label, dump = job
        summary = run_analyzer([str(cli)], dump, out / side / lang / label, with_crash_logger=True, lang=lang)
        return (side, lang, label), summary

    with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        results = dict(pool.map(run, jobs))

    changed = keys_only = 0
    for label, dump in zip(labels, dumps):
        for lang in args.lang:
            lines = compare(results[("base", lang, label)], results[("new", lang, label)])
            state = "same" if not lines else ("keys only" if only_keys(lines) else f"{len(lines)} change(s)")
            print(f"{lang} {label}: {state}")
            if lines:
                print(f"    dump: {dump}")
            for line in lines:
                print(f"    {line}")
            keys_only += only_keys(lines)
            changed += bool(lines) and not only_keys(lines)
    total = len(dumps) * len(args.lang)
    print(f"\n{changed} of {total} analyses changed, {keys_only} only gained or lost keys; summaries in {out}")
    return 1 if args.fail_on_diff and (changed or keys_only) else 0


if __name__ == "__main__":
    raise SystemExit(main())
