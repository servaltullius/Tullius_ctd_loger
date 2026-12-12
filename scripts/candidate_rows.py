"""Resolve the analyzer's ordered candidate_rows for both quality reports (ADR-0047)."""
from __future__ import annotations

from typing import Any

Record = dict[str, Any]
_CANDIDATE_KEYS = ("primary_identifier", "display_name", "plugin_name", "mod_name", "module_filename")
MATCH_FIELDS = ("module_filename", "display_name", "primary_identifier", "mod_name",
                "inferred_mod_name", "secondary_label", "plugin_name")


def _object(value: Any) -> Record:
    return value if isinstance(value, dict) else {}


def _text(value: Any) -> str:
    return value.strip() if isinstance(value, str) else ""


def _flag(value: Any) -> bool:
    return value is True or (type(value) is int and value != 0)


def _filename(row: Record) -> str:
    return _text(row.get("module_filename")) or _text(row.get("module_path")).replace("\\", "/").split("/")[-1]


def _has_name(row: Record) -> bool:
    return any(_text(row.get(key)) for key in _CANDIDATE_KEYS)


def _is_location(ref: Record) -> bool:
    kind = _text(ref.get("best_object_type")).lower().rstrip("* ")
    return "tesobjectcell" in kind or "tesworldspace" in kind or kind in {"bgslocation", "tesregion"}


class CandidateRows:
    def __init__(self, summary: Record):
        self.summary = summary
        logger = _object(summary.get("crash_logger"))
        self.pairing = _object(logger.get("pairing"))
        pid, log_pid = summary.get("pid"), logger.get("process_id")
        self.mismatch = _flag(self.pairing.get("process_mismatch")) or (
            type(pid) is int and type(log_pid) is int and pid > 0 and log_pid > 0 and pid != log_pid)
        self.excluded = (self.mismatch or _flag(self.pairing.get("conflicting_reports"))
                         or _flag(self.pairing.get("evidence_excluded")))
        self.refs = logger.get("object_refs") if isinstance(logger.get("object_refs"), list) else []
        self.suspects = summary.get("suspects") if isinstance(summary.get("suspects"), list) else []
        actionable = summary.get("actionable_candidates")
        self.actionable = actionable if isinstance(actionable, list) else []
        answer = _object(summary.get("quick_answer"))
        self.answer = answer if _text(answer.get("headline")) else {}
        self.freeze = _text(self.answer.get("kind")) in ("freeze", "loading")
        self.case = _text(self.answer.get("case"))
        self.module = (_text(self.answer.get("suspect_file"))
                       if self.freeze and self.case != "gpu_driver" else "")

    def _usable_ref(self, ref: Record) -> bool:
        return not self.excluded and bool(_text(ref.get("esp_name"))) and not _is_location(ref)

    def _legacy_rows(self) -> list[Record]:
        """Reconstruct only summaries predating candidate_rows, matching the viewer."""
        actions = [i for i, item in enumerate(self.actionable) if _has_name(_object(item))]
        if actions:
            return [{"kind": "actionable", "index": i} for i in actions[:5]]

        rows: list[Record] = []
        matching = {i for i, item in enumerate(self.suspects)
                    if self.module and _filename(_object(item)).lower() == self.module.lower()}
        if self.module:
            rows.append({"kind": "freeze_module", "index": min(matching, default=-1)})
        refs = [i for i, ref in enumerate(self.refs) if self._usable_ref(_object(ref))]
        rows.extend({"kind": "object_ref", "index": i} for i in refs[:3])

        if self.freeze and not self.module and (
                self.case != "none" or not _text(self.answer.get("suspect_mod"))):
            return rows
        for i, item in enumerate(self.suspects):
            suspect = _object(item)
            if i in matching or not (_filename(suspect) or _text(suspect.get("inferred_mod_name"))):
                continue
            rows.append({"kind": "stack_context" if self.module and not matching else "suspect", "index": i})
            if len(rows) == 7:
                break
        return rows

    def ordered(self) -> list[Record]:
        analysis = _object(self.summary.get("analysis"))
        if _flag(analysis.get("is_process_exit_crash")) or (
            _flag(analysis.get("is_filtered_clean_exit"))
            and _flag(_object(self.summary.get("clean_exit_evidence")).get("validated"))
        ):
            return []
        if "candidate_rows" not in self.summary:
            return self._legacy_rows()
        # An explicit empty ranking is a decision. Never fill it from the raw stack.
        rows = self.summary["candidate_rows"]
        if not isinstance(rows, list):
            return []
        valid: list[Record] = []
        for row in rows:
            kind = _object(row).get("kind")
            i = _object(row).get("index")
            if type(i) is not int:
                continue
            if kind == "freeze_module":
                if not self.module or (i != -1 and not (0 <= i < len(self.suspects)
                        and _filename(_object(self.suspects[i])).lower() == self.module.lower())):
                    continue
            elif kind == "object_ref":
                if not (0 <= i < len(self.refs) and self._usable_ref(_object(self.refs[i]))):
                    continue
            elif kind in ("suspect", "stack_context", "actionable"):
                source = self.actionable if kind == "actionable" else self.suspects
                if not (0 <= i < len(source) and isinstance(source[i], dict)):
                    continue
                if kind == "actionable" and not _has_name(source[i]):
                    continue
                if kind != "actionable" and not (_filename(source[i]) or _text(source[i].get("inferred_mod_name"))):
                    continue
            else:
                continue
            valid.append({"kind": kind, "index": i})
            if len(valid) == 7:
                break
        return valid

    def predictions(self) -> list[Record]:
        predictions: list[Record] = []
        for row in self.ordered():
            kind, i = row["kind"], row["index"]
            if kind == "stack_context":
                continue
            if kind == "freeze_module":
                stack = self.suspects[i] if i >= 0 else {}
                predictions.append({
                    **stack,
                    "module_filename": _filename(stack) or self.module,
                    "mod_name": _text(self.answer.get("suspect_mod")),
                    "confidence": _text(self.answer.get("likelihood")),
                })
            elif kind == "object_ref":
                ref = self.refs[i]
                score = ref.get("relevance_score")
                ambiguous = _flag(self.pairing.get("ambiguous"))
                high = type(score) is int and score >= 16 and not ambiguous
                predictions.append({"plugin_name": ref["esp_name"], "display_name": ref["esp_name"],
                                    "confidence": "High" if high else ""})
            elif kind == "suspect":
                item = self.suspects[i]
                predictions.append({**item, "module_filename": _filename(item)})
            elif kind == "actionable" and isinstance(self.actionable[i], dict):
                predictions.append(self.actionable[i])
        return predictions


def user_visible_candidates(summary: Record) -> list[Record]:
    return CandidateRows(summary).predictions()
