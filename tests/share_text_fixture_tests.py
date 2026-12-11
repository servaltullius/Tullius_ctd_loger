#!/usr/bin/env python3
from __future__ import annotations

import json
import tempfile
from pathlib import Path

from dotnet_harness import Harness, dotnet_path


REPO_ROOT = Path(__file__).resolve().parents[1]
HARNESS_PROJECT = REPO_ROOT / "tests" / "share_text_fixture_harness" / "ShareTextFixtureHarness.csproj"
DATA_DIR = REPO_ROOT / "tests" / "data" / "share_text_cases"


HARNESS = Harness(HARNESS_PROJECT)


def _run_harness(summary_name: str, mode: str) -> str:
    return _run_harness_on(DATA_DIR / summary_name, mode)


def _run_harness_on(summary_path: Path, mode: str) -> str:
    summary_name = summary_path.name
    completed = HARNESS.run(dotnet_path(summary_path), mode)
    if completed.returncode != 0:
        raise RuntimeError(
            f"dotnet harness failed for {summary_name} ({mode})\n"
            f"stdout:\n{completed.stdout}\n"
            f"stderr:\n{completed.stderr}"
        )
    return completed.stdout.replace("\r\n", "\n")


def _read_expected(expected_name: str) -> str:
    return (DATA_DIR / expected_name).read_text(encoding="utf-8").replace("\r\n", "\n").rstrip("\n")


def test_frame_first_community_share_fixture() -> None:
    actual = _run_harness("frame_first_summary.json", "community")
    expected = _read_expected("frame_first_community_share.expected.txt")
    assert actual == expected
    assert "Corroborated fault location" in actual
    assert "Cross-validated candidate" not in actual
    assert "Confidence: High" not in actual


def test_frame_first_summary_clipboard_fixture() -> None:
    actual = _run_harness("frame_first_summary.json", "clipboard")
    expected = _read_expected("frame_first_summary_clipboard.expected.txt")
    assert actual == expected
    assert "/tmp/" not in actual
    assert "Corroborated fault location" in actual
    assert "Confidence: High" not in actual


def test_conflicting_community_share_fixture() -> None:
    actual = _run_harness("conflicting_summary.json", "community")
    expected = _read_expected("conflicting_community_share.expected.txt")
    assert actual == expected


def test_conflicting_summary_clipboard_fixture() -> None:
    actual = _run_harness("conflicting_summary.json", "clipboard")
    expected = _read_expected("conflicting_summary_clipboard.expected.txt")
    assert actual == expected


def test_reference_clue_community_share_fixture() -> None:
    actual = _run_harness("reference_clue_summary.json", "community")
    expected = _read_expected("reference_clue_community_share.expected.txt")
    assert actual == expected


def test_reference_clue_summary_clipboard_fixture() -> None:
    actual = _run_harness("reference_clue_summary.json", "clipboard")
    expected = _read_expected("reference_clue_summary_clipboard.expected.txt")
    assert actual == expected


def test_strong_frame_related_community_share_fixture() -> None:
    actual = _run_harness("strong_frame_related_summary.json", "community")
    expected = _read_expected("strong_frame_related_community_share.expected.txt")
    assert actual == expected


def test_strong_frame_related_summary_clipboard_fixture() -> None:
    actual = _run_harness("strong_frame_related_summary.json", "clipboard")
    expected = _read_expected("strong_frame_related_summary_clipboard.expected.txt")
    assert actual == expected


def test_frame_firstchance_related_community_share_fixture() -> None:
    actual = _run_harness("frame_firstchance_related_summary.json", "community")
    expected = _read_expected("frame_firstchance_related_community_share.expected.txt")
    assert actual == expected


def test_frame_firstchance_related_summary_clipboard_fixture() -> None:
    actual = _run_harness("frame_firstchance_related_summary.json", "clipboard")
    expected = _read_expected("frame_firstchance_related_summary_clipboard.expected.txt")
    assert actual == expected


def test_frame_history_related_community_share_fixture() -> None:
    actual = _run_harness("frame_history_related_summary.json", "community")
    expected = _read_expected("frame_history_related_community_share.expected.txt")
    assert actual == expected


def test_frame_history_related_summary_clipboard_fixture() -> None:
    actual = _run_harness("frame_history_related_summary.json", "clipboard")
    expected = _read_expected("frame_history_related_summary_clipboard.expected.txt")
    assert actual == expected


def test_frame_resource_related_community_share_fixture() -> None:
    actual = _run_harness("frame_resource_related_summary.json", "community")
    expected = _read_expected("frame_resource_related_community_share.expected.txt")
    assert actual == expected


def test_frame_resource_related_summary_clipboard_fixture() -> None:
    actual = _run_harness("frame_resource_related_summary.json", "clipboard")
    expected = _read_expected("frame_resource_related_summary_clipboard.expected.txt")
    assert actual == expected


def test_standalone_stackwalk_related_community_share_fixture() -> None:
    actual = _run_harness("standalone_stackwalk_related_summary.json", "community")
    expected = _read_expected("standalone_stackwalk_related_community_share.expected.txt")
    assert actual == expected


def test_standalone_stackwalk_related_summary_clipboard_fixture() -> None:
    actual = _run_harness("standalone_stackwalk_related_summary.json", "clipboard")
    expected = _read_expected("standalone_stackwalk_related_summary_clipboard.expected.txt")
    assert actual == expected


def test_gpu_wait_hang_follows_report_next_action() -> None:
    # The report's NextAction (next_action_index) is the [Main thread] line;
    # neither the candidate, the [Hang] line nor the generic [Conflict] line
    # may replace it in the viewer or the share text.
    for mode in ("community", "clipboard"):
        actual = _run_harness("gpu_wait_hang_summary.json", mode)
        next_lines = [line for line in actual.split("\n") if "Next action:" in line]
        assert len(next_lines) == 1, actual
        assert "The main thread was waiting for the GPU" in next_lines[0], actual
        assert "(detected: ENB)" in next_lines[0], actual


def test_quick_answer_leads_the_share_texts() -> None:
    # Players read the first lines: right under the title come the quick
    # answer's headline, what to try, why it is not certain and how it crashed;
    # the detailed fields follow unchanged.
    community = _run_harness("quick_answer_summary.json", "community")
    assert community == _read_expected("quick_answer_community_share.expected.txt")
    lines = community.split("\n")
    assert lines[1].startswith("💬 Quick answer: The game crashed to desktop (CTD)."), community
    assert lines[1].endswith(" — possible"), community
    assert "What to try: Disable or update Precision - Accurate Melee Collisions" in lines[2], community
    assert "Why not certain:" in lines[3], community
    assert "How it crashed: It crashed while using an object" in lines[4], community

    clipboard = _run_harness("quick_answer_summary.json", "clipboard")
    assert clipboard == _read_expected("quick_answer_summary_clipboard.expected.txt")
    lines = clipboard.split("\n")
    assert lines[1].startswith("Quick answer: The game crashed to desktop (CTD)."), clipboard
    assert lines[2].startswith("What to try: "), clipboard
    assert lines[3].startswith("Why not certain: "), clipboard
    assert lines[4].startswith("How it crashed: "), clipboard
    assert lines[6] == "Details", clipboard
    assert lines[7].startswith("Dump: "), clipboard


def test_summary_without_quick_answer_keeps_its_share_texts() -> None:
    # Summaries written before the quick answer existed read as before.
    for mode in ("community", "clipboard"):
        actual = _run_harness("frame_first_summary.json", mode)
        assert "Quick answer" not in actual, actual


def test_freeze_scan_without_a_quick_answer_suspect_leaves_the_mod_unnamed() -> None:
    fixture = "freeze_scan_passive_hook_summary.json"
    community = _run_harness(fixture, "community")
    assert "The tool could not name a mod." in community, community
    assert "Share this report when asking for help." in community, community
    clipboard = _run_harness(fixture, "clipboard")
    for text in (community, clipboard):
        assert "📌 Primary suspect" not in text and "skse64_1_6_1170.dll" not in text, text
    assert "Inferred mod:" not in clipboard, clipboard
    assert _run_harness(fixture, "mod-name") == "Inferred mod: unavailable"


def test_freeze_scan_preserves_the_referenced_esp() -> None:
    fixture = "freeze_scan_esp_reference_summary.json"
    assert _run_harness(fixture, "mod-name") == "Referenced mod: A.esp"
    community = _run_harness(fixture, "community")
    assert "📌 Referenced mod (ESP): A.esp [0x0A000800]" in community.splitlines(), community
    clipboard = _run_harness(fixture, "clipboard")
    assert "Referenced mod: A.esp" in clipboard.splitlines(), clipboard
    assert "Inferred mod:" not in clipboard, clipboard
    clipboard_ko = _run_harness(fixture, "clipboard-ko")
    assert "참조 모드: A.esp" in clipboard_ko.splitlines(), clipboard_ko


def test_freeze_scan_without_a_quick_answer_suspect_shows_the_empty_list_message() -> None:
    fixture = "freeze_scan_passive_hook_summary.json"
    actual = _run_harness(fixture, "suspect-list")
    assert actual.splitlines() == ["Unknown: No strong suspect was extracted."], actual
    assert _run_harness(fixture, "confidence") == "Unrated"


def test_freeze_scan_with_an_esp_reference_omits_the_raw_dll_suspect() -> None:
    fixture = "freeze_scan_esp_reference_summary.json"
    actual = _run_harness(fixture, "suspect-list")
    assert actual.splitlines() == ["ESP ref (high): A.esp"], actual
    assert _run_harness(fixture, "confidence") == "ESP ref (high)"
    for mode in ("community", "clipboard"):
        shared = _run_harness(fixture, mode)
        assert "A.esp [0x0A000800]" in shared and "CrashLogger context:" in shared, shared
        assert "DLL suspect:" not in shared and "skse64_1_6_1170.dll" not in shared, shared


def test_gpu_driver_freeze_shows_the_non_mod_cause() -> None:
    fixture = "freeze_gpu_driver_summary.json"
    actual = _run_harness(fixture, "suspect-list")
    assert actual.splitlines() == ["No mod candidate: the graphics driver"], actual
    assert _run_harness(fixture, "confidence") == "Unrated"

    def with_driver_file(summary: dict) -> None:
        summary["quick_answer"]["suspect_file"] = "nvwgf2umx.dll"

    assert _run_harness_on_modified(fixture, with_driver_file, "suspect-list") == actual
    assert _run_harness_on_modified(fixture, with_driver_file, "confidence") == "Unrated"


def test_gpu_driver_freeze_with_an_esp_reference_omits_the_dll_suspect_line() -> None:
    def with_esp_ref(summary: dict) -> None:
        fixture = DATA_DIR / "freeze_scan_esp_reference_summary.json"
        summary["crash_logger"] = json.loads(fixture.read_text(encoding="utf-8"))["crash_logger"]

    fixture = "freeze_gpu_driver_summary.json"
    actual = _run_harness_on_modified(fixture, with_esp_ref, "suspect-list")
    assert actual.splitlines() == ["ESP ref (high): A.esp"], actual
    community = _run_harness_on_modified(fixture, with_esp_ref, "community")
    assert "📌 Referenced mod (ESP): A.esp [0x0A000800]" in community.splitlines(), community
    clipboard = _run_harness_on_modified(fixture, with_esp_ref, "clipboard")
    assert "A.esp [0x0A000800]" in clipboard, clipboard
    assert "Referenced mod: A.esp" in clipboard.splitlines(), clipboard
    for shared in (community, clipboard):
        assert "DLL suspect:" not in shared and "Primary suspect" not in shared, shared


def test_freeze_scan_with_a_known_issue_points_to_the_quick_answer() -> None:
    def with_known_issue(summary: dict) -> None:
        summary["quick_answer"].update(
            case="known_issue",
            headline="The game froze on a loading screen. It matches a known problem that has a known fix.",
            action="Install the fix for this known engine deadlock.",
        )

    actual = _run_harness_on_modified("freeze_scan_passive_hook_summary.json", with_known_issue, "suspect-list")
    assert actual.splitlines() == ["No mod candidate: See the quick answer"], actual


def test_freeze_scan_with_an_unnamed_modal_dialog_points_to_the_quick_answer() -> None:
    def with_dialog(summary: dict) -> None:
        summary["quick_answer"].update(
            case="modal_dialog",
            headline="The game froze on a loading screen. It was waiting for a dialog to be dismissed.",
            action="Find and read the dialog behind the game window.",
        )

    actual = _run_harness_on_modified("freeze_scan_passive_hook_summary.json", with_dialog, "suspect-list")
    assert actual.splitlines() == ["No mod candidate: See the quick answer"], actual


def test_freeze_quick_answer_with_both_signals_leaves_the_mod_unnamed() -> None:
    def with_crash_signal(summary: dict) -> None:
        summary["analysis"]["is_crash_like"] = True

    fixture = "freeze_scan_passive_hook_summary.json"
    actual = _run_harness_on_modified(fixture, with_crash_signal, "suspect-list")
    assert actual.splitlines() == ["Unknown: No strong suspect was extracted."], actual
    assert _run_harness_on_modified(fixture, with_crash_signal, "mod-name") == "Inferred mod: unavailable"
    for mode in ("community", "clipboard"):
        shared = _run_harness_on_modified(fixture, with_crash_signal, mode)
        assert "Primary suspect" not in shared and "skse64_1_6_1170.dll" not in shared, shared

        esp_fixture = "freeze_scan_esp_reference_summary.json"
        shared = _run_harness_on_modified(esp_fixture, with_crash_signal, mode)
        assert "A.esp [0x0A000800]" in shared, shared
        assert "DLL suspect:" not in shared and "skse64_1_6_1170.dll" not in shared, shared


def test_crash_scan_keeps_the_raw_dll_suspects() -> None:
    def as_crash(summary: dict) -> None:
        summary["analysis"].update(is_hang_like=False, is_crash_like=True)
        summary["quick_answer"].update(
            kind="crash",
            case="none",
            suspect_mod="",
            suspect_file="",
            likelihood="none",
            likelihood_text="",
            headline="The game crashed to desktop (CTD). The tool could not name a mod.",
            action="Share this report when asking for help.",
            why_not_certain="",
        )

    fixture = "freeze_gpu_driver_summary.json"
    actual = _run_harness_on_modified(fixture, as_crash, "suspect-list")
    assert actual.splitlines() == [
        "Low: EngineFixes.dll",
        "Low: SkyrimUpscaler.dll",
        "Low: CommunityShaders.dll",
        "Low: HitchHunter.dll",
        "Low: hdtsmp64.dll",
    ], actual
    assert _run_harness_on_modified(fixture, as_crash, "confidence") == "Low"


def test_crash_scan_keeps_the_original_primary_suspect() -> None:
    def as_crash(summary: dict) -> None:
        summary["summary_sentence"] = "Dump alone isn't enough to identify a top suspect. (Confidence: Low)"
        summary["analysis"].update(is_hang_like=False, is_crash_like=True)
        summary["quick_answer"].update(
            kind="crash", headline="The game crashed to desktop (CTD). The tool could not name a mod."
        )

    community = _run_harness_on_modified("freeze_scan_passive_hook_summary.json", as_crash, "community")
    assert "📌 Primary suspect: skse64_1_6_1170.dll (Low)" in community.splitlines(), community


def test_freeze_quick_answer_cause_is_not_used_as_an_inferred_mod() -> None:
    fixture = "freeze_gpu_driver_summary.json"
    clipboard = _run_harness(fixture, "clipboard")
    assert "Suspected cause: the graphics driver" in clipboard and "Inferred mod:" not in clipboard, clipboard
    assert _run_harness(fixture, "mod-name") == "Inferred mod: unavailable"


def test_recommendation_classes_decide_the_sections() -> None:
    # ADR-0018: the analyzer's recommendation_classes place each line, whatever
    # its text tag; a group this viewer does not know falls back to the text,
    # and the next action treats an actionable_candidate kind as candidate-level.
    actual = _run_harness("recommendation_classes_summary.json", "groups")
    assert actual == (
        "immediate: Disable Foo.dll and retest.\n"
        "immediate: Look at the load order.\n"
        "verify: Read the linked article first.\n"
        "recapture: ExceptionCode=0xC0000005.\n"
        "next: Check whether Foo.dll shows up again and, if you added it yourself, its version and requirements first\n"
    ), actual

    # Without recommendation_classes (older analyzers) the text tags decide.
    summary = json.loads((DATA_DIR / "recommendation_classes_summary.json").read_text(encoding="utf-8"))
    del summary["recommendation_classes"]
    with tempfile.TemporaryDirectory() as tmp:
        older = Path(tmp) / "older_summary.json"
        older.write_text(json.dumps(summary), encoding="utf-8")
        actual = _run_harness_on(older, "groups")
    assert actual == (
        "immediate: Read the linked article first.\n"
        "immediate: Look at the load order.\n"
        "verify: Disable Foo.dll and retest.\n"
        "verify: ExceptionCode=0xC0000005.\n"
        "next: Disable Foo.dll and retest.\n"
    ), actual


def _as_synchronization_stall(summary: dict) -> None:
    summary["analysis"].update(is_crash_like=False, is_hang_like=True)
    summary["recommendations"][0] = "[Synchronization stall] Check whether the freeze repeats."
    summary["recommendation_classes"][0]["kind"] = "synchronization_stall"
    summary["actionable_candidates"][0].update(
        status_id="related",
        cross_validated=False,
        standalone_callstack=False,
        family_count=1,
        supporting_families=["hang_thread_group"],
    )


def test_candidate_next_actions_do_not_recommend_disabling_mods() -> None:
    fixture = "recommendation_classes_summary.json"
    forbidden = ("isolate", "격리", "disable", "비활성화")
    violations = []
    for mode in ("community", "clipboard", "community-ko", "clipboard-ko"):
        label = "다음 조치: " if mode.endswith("-ko") else "Next action: "
        for case, actual in (
            ("cross_validated", _run_harness(fixture, mode)),
            ("hang_thread_group", _run_harness_on_modified(fixture, _as_synchronization_stall, mode)),
        ):
            next_actions = [line for line in actual.splitlines() if line.startswith((label, f"🛠️ {label}"))]
            assert len(next_actions) == 1 and "Foo.dll" in next_actions[0], actual
            if any(word in next_actions[0].casefold() for word in forbidden):
                violations.append(f"{case} ({mode}): {next_actions[0]}")

    assert not violations, "\n".join(violations)


def test_candidate_next_actions_include_conditional_version_and_requirements_check() -> None:
    fixture = "recommendation_classes_summary.json"
    for suffix, label, cross_validated, stall in (
        (
            "",
            "Next action: ",
            "Check whether Foo.dll shows up again and, if you added it yourself, its version and requirements first",
            "Synchronization stall: check whether Foo.dll shows up in the same freeze again and, "
            "if you added it yourself, its version and requirements first",
        ),
        (
            "-ko",
            "다음 조치: ",
            "Foo.dll이(가) 다시 나오는지, 직접 추가했다면 버전·선행 모드부터 확인",
            "동기화 정지: 같은 프리징에서 Foo.dll이(가) 다시 나오는지, 직접 추가했다면 버전·선행 모드부터 확인",
        ),
    ):
        for mode, prefix in (("community", "🛠️ "), ("clipboard", "")):
            action_label = prefix + label
            for expected, actual in (
                (cross_validated, _run_harness(fixture, mode + suffix)),
                (stall, _run_harness_on_modified(fixture, _as_synchronization_stall, mode + suffix)),
            ):
                actions = [line for line in actual.splitlines() if line.startswith(action_label)]
                assert actions == [action_label + expected], actions


def test_troubleshooting_steps_fit_the_viewer_plain_checks() -> None:
    # Match PopulatePlainChecks in dump_tool_winui/MainWindowViewModel.Recommendations.cs.
    max_step_length = 180
    guide_path = REPO_ROOT / "dump_tool" / "data" / "troubleshooting_guides.json"
    guides = json.loads(guide_path.read_text(encoding="utf-8"))["guides"]
    too_long = []
    for guide in guides:
        for field, steps in guide.items():
            if not field.startswith("steps_"):
                continue
            for index, step in enumerate(steps, start=1):
                # C# string.Length counts UTF-16 code units.
                length = len(step.encode("utf-16-le")) // 2
                if length > max_step_length:
                    too_long.append(f"{guide['id']} {field} step {index}: {length} > {max_step_length}")

    assert not too_long, "\n".join(too_long)


def test_forced_close_is_not_shared_as_a_ctd() -> None:
    # ADR-0022: a crash right after Alt+F4 is shared as a forced-close error,
    # not under the CTD header, with nothing to do as its next action.
    community = _run_harness("forced_close_summary.json", "community")
    lines = community.split("\n")
    assert lines[0] == "⚪ Skyrim Forced-Close Error Report — SkyrimDiag", community
    assert lines[1].startswith("💬 Quick answer: This error happened while you force-quit the game (Alt+F4)."), community
    assert "👉 What to try: Nothing to do." in lines, community
    assert "🔍 Category: FORCED_CLOSE" in lines, community
    assert "CTD Report" not in community, community
    next_action = [line for line in lines if line.startswith("🛠️ Next action: ")]
    assert next_action and next_action[0].startswith("🛠️ Next action: This error happened while you force-quit"), community

    clipboard = _run_harness("forced_close_summary.json", "clipboard")
    assert clipboard.split("\n")[1].startswith("Quick answer: This error happened while you force-quit"), clipboard


def test_slow_shutdown_is_not_shared_as_a_freeze() -> None:
    # ADR-0035: a freeze after the game's quit flag is shared as a slow
    # shutdown, not under the freeze header, and its type is no HANG. Without
    # next_action_index (an older summary) the next action is still its line.
    community = _run_harness("slow_shutdown_summary.json", "community")
    lines = community.split("\n")
    assert lines[0] == "⚪ Skyrim Slow-Shutdown Report — SkyrimDiag", community
    assert lines[1].startswith("💬 Quick answer: The game took long to close after you chose to quit"), community
    assert "🔍 Category: SLOW_SHUTDOWN" in lines, community
    assert "Freeze/ILS Report" not in community and "HANG" not in community, community
    next_action = [line for line in lines if line.startswith("🛠️ Next action: ")]
    assert next_action and next_action[0].startswith("🛠️ Next action: The game took long to close"), community

    clipboard = _run_harness("slow_shutdown_summary.json", "clipboard")
    assert clipboard.split("\n")[1].startswith("Quick answer: The game took long to close"), clipboard

    # The viewer's classification line and summary card say the same.
    assert _run_harness("slow_shutdown_summary.json", "classification") == (
        "Classification: SLOW_SHUTDOWN (not a freeze in play)\n"
        "Classification: Slow shutdown — not a freeze in play\n"
    )
    assert _run_harness("forced_close_summary.json", "classification") == (
        "Classification: FORCED_CLOSE (not CTD)\n"
        "Classification: Forced close — not a CTD\n"
    )


def _run_harness_on_modified(base_name: str, modify, mode: str) -> str:
    summary = json.loads((DATA_DIR / base_name).read_text(encoding="utf-8"))
    modify(summary)
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / base_name
        path.write_text(json.dumps(summary, ensure_ascii=False), encoding="utf-8")
        return _run_harness_on(path, mode)


def test_ambiguous_crash_logger_log_names_no_mod() -> None:
    # A log that may be another crash's names no culprit (the analyzer's
    # FirstCulpritObjectRef); its refs were still shown as "Referenced mod".
    def with_ref(ambiguous: bool):
        def modify(summary: dict) -> None:
            summary["actionable_candidates"] = []
            summary["crash_logger"]["object_refs"] = [{
                "esp_name": "NpcMod.esp",
                "best_object_type": "TESNPC*",
                "best_location": "RCX",
                "object_name": "",
                "form_id": "",
                "ref_count": 1,
                "relevance_score": 18,
            }]
            summary["crash_logger"]["pairing"] = {"ambiguous": ambiguous, "confidence": "low" if ambiguous else "high"}
        return modify

    paired = _run_harness_on_modified("reference_clue_summary.json", with_ref(False), "community")
    assert "📌 Referenced mod (ESP): NpcMod.esp" in paired, paired
    ambiguous = _run_harness_on_modified("reference_clue_summary.json", with_ref(True), "community")
    assert "📌 Referenced mod (ESP): NpcMod.esp" not in ambiguous, ambiguous


def test_crash_logger_pairing_share_fixtures() -> None:
    for case in ("ambiguous_crash_logger", "paired_crash_logger"):
        for mode, expected_suffix in (("community", "community_share"), ("clipboard", "summary_clipboard")):
            actual = _run_harness(f"{case}_summary.json", mode)
            assert actual == _read_expected(f"{case}_{expected_suffix}.expected.txt"), actual

    ambiguous = "ambiguous_crash_logger_summary.json"
    paired = "paired_crash_logger_summary.json"
    for mode in ("community-ko", "clipboard-ko"):
        actual = _run_harness(ambiguous, mode)
        assert "CrashLogger 기준:" not in actual and "ExampleFrame.dll" not in actual, actual
        actual = _run_harness(paired, mode)
        assert "CrashLogger 기준: ExampleFrame.dll — Crash Logger 직접 오류 프레임" in actual, actual
    assert "CrashLogger 참조 모드(다른 크래시의 로그일 수 있음): ExampleRef.esp [0x0A000800]" in _run_harness(
        ambiguous, "clipboard-ko"
    ).splitlines()
    assert "CrashLogger 참조 모드: ExampleRef.esp [0x0A000800]" in _run_harness(paired, "clipboard-ko").splitlines()


def test_crash_logger_pairing_primary_card() -> None:
    ambiguous = "ambiguous_crash_logger_summary.json"
    paired = "paired_crash_logger_summary.json"
    for mode, frame_line in (("classification", "Crash Logger frame:"), ("classification-ko", "Crash Logger 프레임:")):
        actual = _run_harness(ambiguous, mode)
        assert frame_line not in actual and "ExampleFrame.dll" not in actual, actual
        actual = _run_harness(paired, mode)
        assert f"{frame_line} ExampleFrame.dll" in actual, actual


def test_ambiguous_crash_logger_is_not_cited_for_an_independent_candidate() -> None:
    def with_candidate(summary: dict) -> None:
        summary["actionable_candidates"] = [{
            "status_id": "related",
            "display_name": "Independent.dll",
            "module_filename": "Independent.dll",
            "supporting_families": ["actionable_stack", "history_repeat"],
        }]

    for mode in ("community", "clipboard", "community-ko", "clipboard-ko"):
        actual = _run_harness_on_modified("ambiguous_crash_logger_summary.json", with_candidate, mode)
        assert "Independent.dll" in actual, actual
        assert "CrashLogger context:" not in actual and "CrashLogger 기준:" not in actual, actual
        assert "ExampleFrame.dll" not in actual, actual


def test_ambiguous_crash_logger_is_marked_in_detailed_diagnostics() -> None:
    fixture = "ambiguous_crash_logger_summary.json"
    actual = _run_harness(fixture, "detailed-diagnostics")
    assert "## Crash Logger references (log may be another crash's)" in actual.splitlines(), actual
    assert "ExampleRef.esp" in actual and "ExampleFrame.dll" in actual, actual
    actual = _run_harness(fixture, "detailed-diagnostics-ko")
    assert "## Crash Logger 참조(다른 크래시의 로그일 수 있음)" in actual.splitlines(), actual
    assert "ExampleRef.esp" in actual and "ExampleFrame.dll" in actual, actual


def test_ctd_named_freeze_stays_a_ctd() -> None:
    # The header follows the analyzer's flags, not words in the summary
    # sentence: a CTD in "FreezeFix.dll" was shared as a freeze.
    def modify(summary: dict) -> None:
        summary["summary_sentence"] = "Crash in FreezeFix.dll (Freeze Fix): possible snapshot of a freeze."

    community = _run_harness_on_modified("frame_first_summary.json", modify, "community")
    assert community.split("\n")[0] == "🔴 Skyrim CTD Report — SkyrimDiag", community


def test_community_incident_type_follows_quick_answer() -> None:
    fixture = "quick_answer_summary.json"

    def with_hang_signal(summary: dict) -> None:
        summary["analysis"]["is_hang_like"] = True

    community = _run_harness_on_modified(fixture, with_hang_signal, "community").splitlines()
    assert community[0] == "🔴 Skyrim CTD Report — SkyrimDiag", community
    assert "🔍 Type: CTD-precision-direct-fault" in community, community

    for kind in ("freeze", "loading"):
        def with_freeze_answer(summary: dict) -> None:
            summary["quick_answer"]["kind"] = kind

        community = _run_harness_on_modified(fixture, with_freeze_answer, "community").splitlines()
        assert community[0] == "🟠 Skyrim Freeze/ILS Report — SkyrimDiag", community
        assert "🔍 Type: HANG" in community, community

    def without_quick_answer(summary: dict) -> None:
        with_hang_signal(summary)
        summary.pop("quick_answer")

    community = _run_harness_on_modified(fixture, without_quick_answer, "community").splitlines()
    assert community[0] == "🟠 Skyrim Freeze/ILS Report — SkyrimDiag", community
    assert "🔍 Type: HANG" in community, community


def test_freeze_named_module_controls_confidence_and_shared_dll() -> None:
    fixture = "freeze_scan_esp_reference_summary.json"

    def matching_stack_module(summary: dict) -> None:
        summary["quick_answer"].update(kind="freeze", case="blocked_thread",
            suspect_file="EXAMPLEMOD.dll", likelihood="medium")
        summary["suspects"] = [
            {"module_filename": "FirstOnStack.dll", "confidence": "High"},
            {"module_filename": "ExampleMod.dll", "confidence": "Low"},
        ]

    community = _run_harness_on_modified(fixture, matching_stack_module, "community")
    assert "🔧 DLL suspect: EXAMPLEMOD.dll (Medium)" in community.splitlines(), community
    assert _run_harness_on_modified(fixture, matching_stack_module, "confidence") == "Medium"
    community_ko = _run_harness_on_modified(fixture, matching_stack_module, "community-ko")
    assert "🔧 DLL 후보: EXAMPLEMOD.dll (중간)" in community_ko.splitlines(), community_ko
    assert _run_harness_on_modified(fixture, matching_stack_module, "confidence-ko") == "중간"

    def off_stack_lock_owner(summary: dict) -> None:
        matching_stack_module(summary)
        summary["quick_answer"].update(case="lock_owner", suspect_file="Owner.dll")

    community = _run_harness_on_modified(fixture, off_stack_lock_owner, "community")
    assert "🔧 DLL suspect: Owner.dll (Medium)" in community.splitlines(), community
    assert _run_harness_on_modified(fixture, off_stack_lock_owner, "confidence") == "Medium"


def test_freeze_suspect_list_promotes_the_named_stack_module() -> None:
    fixture = "freeze_scan_passive_hook_summary.json"

    def named_second_on_stack(summary: dict) -> None:
        summary["quick_answer"].update(case="blocked_thread", suspect_file="EXAMPLEMOD.dll", likelihood="medium")
        summary["suspects"] = [
            {"module_filename": "FirstOnStack.dll", "confidence": "High", "reason": "First stack frame"},
            {"module_filename": "ExampleMod.dll", "confidence": "Low", "reason": "Second stack frame"},
        ]

    for suffix, grade, quick_reason in (
        ("", "Medium", "The quick answer names this module; it is also on the stack."),
        ("-ko", "중간", "빠른 답이 지목한 모듈입니다. 스택에도 보입니다."),
    ):
        actual = _run_harness_on_modified(fixture, named_second_on_stack, "suspect-list" + suffix)
        assert actual.splitlines() == [f"{grade}: ExampleMod.dll", "High: FirstOnStack.dll"], actual
        assert _run_harness_on_modified(fixture, named_second_on_stack, "confidence" + suffix) == grade
        reasons = _run_harness_on_modified(fixture, named_second_on_stack, "suspect-reasons" + suffix)
        assert reasons.splitlines() == [quick_reason, "First stack frame"], reasons


def test_freeze_suspect_list_shows_the_off_stack_lock_owner() -> None:
    fixture = "freeze_scan_passive_hook_summary.json"

    def named_owner(summary: dict) -> None:
        summary["quick_answer"].update(
            case="lock_owner", suspect_mod="Lock Owner", suspect_file="Owner.dll", likelihood="medium",
        )
        summary["suspects"] = [{"module_filename": "FirstOnStack.dll", "confidence": "High", "reason": "Stack candidate"}]

    for suffix, grade, stack_label, owner_reason, stack_reason in (
        ("", "Medium", "Not a candidate", "another thread", "Not a cause candidate: Stack candidate"),
        ("-ko", "중간", "후보 아님", "다른 스레드", "원인 후보 아님: Stack candidate"),
    ):
        actual = _run_harness_on_modified(fixture, named_owner, "suspect-list" + suffix)
        assert actual.splitlines() == [f"{grade}: Lock Owner (Owner.dll)", f"{stack_label}: FirstOnStack.dll"], actual
        assert _run_harness_on_modified(fixture, named_owner, "confidence" + suffix) == grade
        reasons = _run_harness_on_modified(fixture, named_owner, "suspect-reasons" + suffix).splitlines()
        assert len(reasons) == 2 and owner_reason in reasons[0] and reasons[1] == stack_reason, reasons


def test_freeze_suspect_list_orders_esp_refs_and_merges_same_named_dlls_within_the_cap() -> None:
    fixture = "freeze_scan_esp_reference_summary.json"

    def with_esp_refs_and_duplicate_dlls(summary: dict) -> None:
        summary["quick_answer"].update(case="blocked_thread", suspect_file="Example.dll", likelihood="high")
        esp_refs = summary["crash_logger"]["object_refs"]
        esp_refs.extend({**esp_refs[0], "esp_name": name} for name in ("B.esp", "C.esp", "D.esp"))
        summary["suspects"] = [
            {"module_filename": "Stack.dll", "confidence": "Medium"},
            {"module_filename": "Example.dll", "module_path": r"C:\Mods\One\Example.dll", "confidence": "Low"},
            {"module_filename": "example.dll", "module_path": r"c:\mods\one\example.dll", "confidence": "Low"},
            {"module_path": r"C:\Mods\Two\Example.dll", "confidence": "Low"},
            {"module_filename": "Other.dll", "confidence": "Low"},
            {"module_filename": "Last.dll", "confidence": "Low"},
            {"module_filename": "Overflow.dll", "confidence": "Low"},
        ]

    actual = _run_harness_on_modified(fixture, with_esp_refs_and_duplicate_dlls, "suspect-list")
    assert actual.splitlines() == [
        "High: Example.dll",
        "ESP ref (high): A.esp",
        "ESP ref (high): B.esp",
        "ESP ref (high): C.esp",
        "Medium: Stack.dll",
        "Low: Other.dll",
        "Low: Last.dll",
    ], actual
    assert _run_harness_on_modified(fixture, with_esp_refs_and_duplicate_dlls, "confidence") == "High"


def test_freeze_suspect_list_merges_same_named_rows_without_paths() -> None:
    def with_pathless_stack_match(summary: dict) -> None:
        summary["quick_answer"].update(case="main_thread_waiter", suspect_file="Example.dll", likelihood="medium")
        summary["suspects"] = [
            {"module_filename": "Example.dll", "confidence": "Low"},
            {"module_filename": "EXAMPLE.dll", "confidence": "Low"},
        ]

    actual = _run_harness_on_modified("freeze_scan_passive_hook_summary.json", with_pathless_stack_match, "suspect-list")
    assert actual.splitlines() == ["Medium: Example.dll"], actual


def test_modal_dialog_suspect_list_uses_quick_answer_reason_for_caller_on_stack() -> None:
    fixture = "freeze_scan_passive_hook_summary.json"

    def with_dialog_caller_on_stack(summary: dict) -> None:
        summary["quick_answer"].update(kind="freeze", case="modal_dialog", suspect_file="SmoothCam.dll", likelihood="high")
        summary["actionable_candidates"] = []
        summary.setdefault("freeze_analysis", {})["modal_dialog_wait"] = {"detected": True}
        summary["suspects"] = [
            {"module_filename": "SmoothCam.dll", "confidence": "Low",
             "reason": "Stack module on the waiting main thread (not the hang cause)."},
        ]

    for suffix, grade, quick_reason in (
        ("", "High", "The quick answer names this module; it is also on the stack."),
        ("-ko", "높음", "빠른 답이 지목한 모듈입니다. 스택에도 보입니다."),
    ):
        actual = _run_harness_on_modified(fixture, with_dialog_caller_on_stack, "suspect-list" + suffix)
        assert actual == f"{grade}: SmoothCam.dll", actual
        reasons = _run_harness_on_modified(fixture, with_dialog_caller_on_stack, "suspect-reasons" + suffix)
        assert reasons == quick_reason, reasons


def test_callstack_label_follows_the_analyzer() -> None:
    # The analyzer's standalone_callstack decides (its stack weight); the
    # viewer's own rule compared the total score, history included.
    def not_standalone(summary: dict) -> None:
        summary["actionable_candidates"][0]["standalone_callstack"] = False

    community = _run_harness_on_modified("standalone_stackwalk_related_summary.json", not_standalone, "community")
    assert "🧩 Tullius callstack:" not in community, community
    assert "Next action: Tullius callstack:" not in community, community
    expected = _read_expected("standalone_stackwalk_related_community_share.expected.txt")
    assert "🧩 Tullius callstack:" in expected, expected


def test_viewer_options_match_the_analyzer() -> None:
    # No symbols flag leaves SKYRIMDIAG_ALLOW_ONLINE_SYMBOLS to the analyzer
    # (null), as the CLI does; ko, kor and korean are Korean in both.
    actual = _run_harness("frame_first_summary.json", "options")
    assert actual == "null|True|False|True|True|True|False|False", actual


def test_viewer_survives_fields_of_another_type() -> None:
    # TryGetProperty, TryGetInt32 and GetString throw on a node or value of
    # another kind: an array entry that is a string, or the incident's
    # recapture_evaluation copied as is from another version's manifest.
    def modify(summary: dict) -> None:
        summary["actionable_candidates"].append("not an object")
        summary["crash_logger"].setdefault("object_refs", []).append("not an object")
        summary["incident"] = {"recapture_evaluation": {"escalation_level": "2", "triggered": "yes", "reasons": [1]}}
        summary["dump_identity"] = {"schema": 5, "sha256": 7, "size_bytes": "big", "last_write_time_utc_100ns": "x"}

    community = _run_harness_on_modified("frame_first_summary.json", modify, "community")
    assert community.split("\n")[0] == "🔴 Skyrim CTD Report — SkyrimDiag", community


def test_viewer_reads_helper_ini_like_the_helper() -> None:
    # IniText.h FindValue: one matching pair of " or ' removed, the first
    # section of that name only, a header up to its "]". The viewer stripped
    # double quotes only and searched every section of that name.
    cases = [
        ("[SkyrimDiagHelper]\nOutputDir='D:\\Logs'\n", "D:\\Logs"),
        ("[SkyrimDiagHelper]\nOutputDir=\"D:\\Logs\"\n", "D:\\Logs"),
        ("[SkyrimDiagHelper] ; settings\nOutputDir=D:\\Logs\n", "D:\\Logs"),
        ("[SkyrimDiagHelper]\nMaxCrashDumps=3\n[Other]\nOutputDir=E:\\No\n[SkyrimDiagHelper]\nOutputDir=F:\\Later\n", "<none>"),
        ("[SkyrimDiagHelper]\nOutputDir=\n", ""),
    ]
    with tempfile.TemporaryDirectory() as tmp:
        for i, (text, expected) in enumerate(cases):
            path = Path(tmp) / f"helper_{i}.ini"
            path.write_text(text, encoding="utf-8")
            actual = _run_harness_on(path, "ini-outputdir")
            assert actual == expected, (text, actual)


def test_cleared_summary_produces_no_share_text() -> None:
    actual = _run_harness("frame_first_summary.json", "cleared")
    assert actual == "", actual


def test_modal_dialog_prefers_analyzed_next_action_and_keeps_fallback() -> None:
    # When the analyzer selects a specific recommendation (e.g. Address Library
    # missing), BuildNextActionSummary uses it even when modal_dialog_wait is
    # detected; without next_action_index, it falls back to the modal wording.
    def with_specific_next_action(summary: dict) -> None:
        summary.setdefault("freeze_analysis", {})["modal_dialog_wait"] = {
            "detected": True,
            "dialog_title": "REL/Relocation.h(567)",
        }
        summary["recommendations"] = [
            "[Address Library] Install the matching Address Library for SKSE Plugins version.",
        ]
        summary["next_action_index"] = 0

    groups = _run_harness_on_modified("gpu_wait_hang_summary.json", with_specific_next_action, "groups")
    assert "next: Install the matching Address Library for SKSE Plugins version." in groups, groups

    def without_next_action(summary: dict) -> None:
        summary.setdefault("freeze_analysis", {})["modal_dialog_wait"] = {
            "detected": True,
            "dialog_title": "SKSE Error",
        }
        summary.pop("next_action_index", None)
        summary["recommendations"] = []

    fallback_groups = _run_harness_on_modified("gpu_wait_hang_summary.json", without_next_action, "groups")
    assert 'next: Find and read the "SKSE Error" dialog behind the game window' in fallback_groups, fallback_groups


if __name__ == "__main__":
    test_frame_first_community_share_fixture()
    test_frame_first_summary_clipboard_fixture()
    test_conflicting_community_share_fixture()
    test_conflicting_summary_clipboard_fixture()
    test_reference_clue_community_share_fixture()
    test_reference_clue_summary_clipboard_fixture()
    test_strong_frame_related_community_share_fixture()
    test_strong_frame_related_summary_clipboard_fixture()
    test_frame_firstchance_related_community_share_fixture()
    test_frame_firstchance_related_summary_clipboard_fixture()
    test_frame_history_related_community_share_fixture()
    test_frame_history_related_summary_clipboard_fixture()
    test_frame_resource_related_community_share_fixture()
    test_frame_resource_related_summary_clipboard_fixture()
    test_standalone_stackwalk_related_community_share_fixture()
    test_standalone_stackwalk_related_summary_clipboard_fixture()
    test_gpu_wait_hang_follows_report_next_action()
    test_quick_answer_leads_the_share_texts()
    test_summary_without_quick_answer_keeps_its_share_texts()
    test_freeze_scan_without_a_quick_answer_suspect_leaves_the_mod_unnamed()
    test_freeze_scan_preserves_the_referenced_esp()
    test_freeze_scan_without_a_quick_answer_suspect_shows_the_empty_list_message()
    test_freeze_scan_with_an_esp_reference_omits_the_raw_dll_suspect()
    test_gpu_driver_freeze_shows_the_non_mod_cause()
    test_gpu_driver_freeze_with_an_esp_reference_omits_the_dll_suspect_line()
    test_freeze_scan_with_a_known_issue_points_to_the_quick_answer()
    test_freeze_scan_with_an_unnamed_modal_dialog_points_to_the_quick_answer()
    test_freeze_quick_answer_with_both_signals_leaves_the_mod_unnamed()
    test_crash_scan_keeps_the_raw_dll_suspects()
    test_crash_scan_keeps_the_original_primary_suspect()
    test_freeze_quick_answer_cause_is_not_used_as_an_inferred_mod()
    test_recommendation_classes_decide_the_sections()
    test_candidate_next_actions_do_not_recommend_disabling_mods()
    test_candidate_next_actions_include_conditional_version_and_requirements_check()
    test_troubleshooting_steps_fit_the_viewer_plain_checks()
    test_forced_close_is_not_shared_as_a_ctd()
    test_slow_shutdown_is_not_shared_as_a_freeze()
    test_ambiguous_crash_logger_log_names_no_mod()
    test_crash_logger_pairing_share_fixtures()
    test_crash_logger_pairing_primary_card()
    test_ambiguous_crash_logger_is_not_cited_for_an_independent_candidate()
    test_ambiguous_crash_logger_is_marked_in_detailed_diagnostics()
    test_ctd_named_freeze_stays_a_ctd()
    test_community_incident_type_follows_quick_answer()
    test_freeze_named_module_controls_confidence_and_shared_dll()
    test_freeze_suspect_list_promotes_the_named_stack_module()
    test_freeze_suspect_list_shows_the_off_stack_lock_owner()
    test_freeze_suspect_list_orders_esp_refs_and_merges_same_named_dlls_within_the_cap()
    test_freeze_suspect_list_merges_same_named_rows_without_paths()
    test_modal_dialog_suspect_list_uses_quick_answer_reason_for_caller_on_stack()
    test_callstack_label_follows_the_analyzer()
    test_viewer_options_match_the_analyzer()
    test_viewer_survives_fields_of_another_type()
    test_viewer_reads_helper_ini_like_the_helper()
    test_cleared_summary_produces_no_share_text()
    test_modal_dialog_prefers_analyzed_next_action_and_keeps_fallback()
    print("share_text_fixture_tests: OK")
