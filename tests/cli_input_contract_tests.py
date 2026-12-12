"""Exercise the shipped CLI and the quality readers on disposable Windows fixtures.

Only the fixture writer dumps itself. No game, installed mod, real incident or
symbol server is needed. The future timestamp keeps real logs out of the window.
"""
from __future__ import annotations

import hashlib
import json
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import accuracy_benchmark as benchmark
import analyze_bucket_quality as quality

STAMP = "20970713_120000_000"
CRASH = f"SkyrimDiag_Crash_{STAMP}.dmp"


def streams(data: bytes) -> dict[int, int]:
    count, offset = struct.unpack_from("<II", data, 8)
    return {kind: rva for kind, _, rva in struct.iter_unpack("<III", data[offset:offset + count * 12])}


def append_stream(data: bytes, kind: int, payload: bytes) -> bytes:
    count, offset = struct.unpack_from("<II", data, 8)
    output = bytearray(data + payload)
    output.extend(b"\0" * (-len(output) % 4))
    # Move the directory, preserving all existing RVAs and stream data.
    struct.pack_into("<II", output, 8, count + 1, len(output))
    output.extend(data[offset:offset + count * 12])
    output.extend(struct.pack("<III", kind, len(payload), len(data)))
    return bytes(output)


def synthetic_game(seed: bytes) -> bytes:
    """Change only the fixture's recorded main-image name."""
    data = bytearray(seed)
    rva, = struct.unpack_from("<I", seed, streams(seed)[4] + 4 + 20)
    length, = struct.unpack_from("<I", seed, rva)
    image = "SkyrimSE.exe".encode("utf-16le")
    assert len(image) < length and "fixture_writer" in seed[rva + 4:rva + 4 + length].decode("utf-16le")
    struct.pack_into("<I", data, rva, len(image))
    data[rva + 4:rva + 4 + length] = image.ljust(length, b"\0")
    return bytes(data)


def exception_and_log(seed: bytes, pid: int) -> tuple[bytes, bytes]:
    # Reuse the fixture's first thread context and an address in its main image.
    thread = streams(seed)[3] + 4
    tid, = struct.unpack_from("<I", seed, thread)
    base, = struct.unpack_from("<Q", seed, streams(seed)[4] + 4)
    address = base + 0x2000
    payload = struct.pack("<IIIIQQII", tid, 0, 0xC0000005, 0, 0, address, 2, 0)
    payload += bytes(15 * 8) + seed[thread + 40:thread + 48]
    assert len(payload) == 168
    report = f"""CRASH TIME: 2097-07-13 12:00:04
CrashLoggerSSE v1.27.0

Unhandled exception "EXCEPTION_ACCESS_VIOLATION" at 0x{address:X} SkyrimSE.exe+2000\tcmp qword ptr [rax], 0
    Exception Thread ID: {tid}

PROCESS INFO:
    Process ID: {pid}

PROBABLE CALL STACK:
    [ 0] 0x{address:X} SkyrimSE.exe+02000
    [ 1] 0x180004321 CorrectFrame.dll+04321

REGISTERS:
    RAX 0x1234 (TESObjectREFR*)
        File: "ExampleRef.esp"
        Name: "Example"
        FormID: 0x03000004

STACK:
    [RSP+0] 0x0
"""
    return append_stream(seed, 6, payload), report.replace("\n", "\r\n").encode()


def analyze(cli: Path, dump: Path, *, lang="ko", logs=False, out=None) -> dict:
    out = out or dump.parent
    args = [cli, dump, "--no-online-symbols", "--lang", lang, "--out-dir", out]
    if not logs:
        args.append("--no-crash-logger")
    result = subprocess.run(args, cwd=dump.parent, capture_output=True, timeout=60)
    assert result.returncode == 0 and b"ANALYSIS_OK=1" in result.stdout, (result.returncode, result.stderr[-600:])
    summary = json.loads((out / f"{dump.stem}_SkyrimDiagSummary.json").read_text(encoding="utf-8-sig"))
    report = (out / f"{dump.stem}_SkyrimDiagReport.txt").read_bytes()
    assert summary["artifact_hashes"]["report_sha256"] == hashlib.sha256(report).hexdigest()
    return summary


def check_logs(cli: Path, folder: Path, game: bytes, pid: int) -> None:
    folder.mkdir()
    dump = folder / CRASH
    crash, correct = exception_and_log(game, pid)
    dump.write_bytes(crash)
    wrong = correct.replace(f"Process ID: {pid}".encode(), f"Process ID: {pid + 1}".encode())
    wrong = wrong.replace(b"CorrectFrame", b"WrongFrame").replace(b"ExampleRef", b"WrongRef")
    near = folder / "crash-2097-07-13-12-00-01.log"
    far = folder / "crash-2097-07-13-12-00-04.txt"
    near.write_bytes(wrong)
    far.write_bytes(correct)
    selected = analyze(cli, dump, logs=True)
    assert selected["crash_logger"]["log_sha256"] == hashlib.sha256(correct).hexdigest()
    assert benchmark.check_paired_log(selected, far)["lead"] == "CorrectFrame.dll"
    # A large candidate may hide a second header after the ordinary
    # per-file fingerprint budget, or exceed the hard analysis limit.
    for size in (17, 65):
        with near.open("wb") as stream:
            stream.write(correct)
            stream.seek(size * 1024 * 1024)
            stream.write(b"\r\n" + correct)
        fallback = analyze(cli, dump, logs=True)
        assert fallback["crash_logger"]["log_sha256"] == hashlib.sha256(correct).hexdigest()
        assert fallback["crash_logger"]["pairing"]["confidence"] == "high"
    far.rename(far.with_suffix(".control"))
    for lang, combined in (("ko", wrong + correct), ("en", correct + wrong)):
        near.write_bytes(combined)
        summary = analyze(cli, dump, logs=True, lang=lang)
        view = benchmark.check_paired_log(summary, near)
        assert summary["crash_logger"]["pairing"]["report_isolated"]
        assert view["report_sha256"] == hashlib.sha256(correct).hexdigest()
        assert view["lead"] == "CorrectFrame.dll"
        candidates = [c["display_name"] for c in summary["actionable_candidates"]]
        assert "CorrectFrame.dll" in candidates and not any("Wrong" in name for name in candidates)
        near.write_bytes(combined.replace(b"CorrectFrame", b"ChangedFrame"))
        try:
            benchmark.check_paired_log(summary, near)
        except SystemExit as exc:
            assert "SHA-256 mismatch" in str(exc)
        else:
            raise AssertionError("same filename and size accepted despite different contents")
    near.write_bytes(wrong + wrong)
    rejected = analyze(cli, dump, logs=True)
    assert rejected["crash_logger"]["pairing"]["evidence_excluded"]
    assert "Wrong" not in json.dumps(rejected["actionable_candidates"])


def check_history(cli: Path, folder: Path, game: bytes, pid: int) -> None:
    folder.mkdir()
    out = folder / "reports"
    out.mkdir()
    dump = folder / CRASH
    dump.write_bytes(exception_and_log(game, pid)[0])
    root = f"crash_{STAMP}_pid{pid}"
    record = {"incident_id": root, "capture_kind": "crash", "timestamp_local": STAMP,
              "pid": pid, "artifacts": {"dump": dump.name}}
    manifest = f"SkyrimDiag_Incident_Crash_{STAMP}.json"
    (folder / manifest).write_text(json.dumps(record), encoding="utf-8")
    (out / manifest).write_text(json.dumps(dict(record, pid=pid + 1)), encoding="utf-8")
    first = analyze(cli, dump, out=out)
    assert first["incident"]["root_incident_id"] == root
    stamp = dump.stat()
    os.utime(dump, ns=(stamp.st_atime_ns, stamp.st_mtime_ns + 10_000_000_000))
    touched = analyze(cli, dump, out=out)
    assert first["dump_identity"]["sha256"] == touched["dump_identity"]["sha256"]
    later = "20970713_120000_001"
    extra = folder / f"SkyrimDiag_Crash_{later}_Richer.dmp"
    extra.write_bytes(append_stream(dump.read_bytes(), 10, b"extra fixture data\0"))
    recapture = {"incident_id": f"crash_recapture_{later}_pid{pid}", "capture_kind": "crash_recapture",
                 "timestamp_local": later, "pid": pid, "artifacts": {"dump": extra.name},
                 "context": {"reason": "auto_recapture", "source_dump": dump.name, "source_incident_id": root}}
    sidecar = folder / f"SkyrimDiag_Incident_CrashRecapture_{later}.json"
    sidecar.write_text(json.dumps(recapture), encoding="utf-8")
    richer = analyze(cli, extra, lang="en", out=out)
    identities = [quality.incident_identity(s) for s in (first, touched, richer)]
    assert all(key.verified and key.root == root for key in identities)
    assert len(quality.incident_groups(identities)[0]) == 1
    history = json.loads((out / "crash_history.json").read_text(encoding="utf-8-sig"))
    assert len(history["entries"]) == 1, history
    assert richer.get("history_correlation", {}).get("count", 1) == 1


def check_waits(cli: Path, folder: Path, game: bytes, pid: int) -> None:
    folder.mkdir()
    dump = folder / f"SkyrimDiag_Manual_{STAMP}.dmp"
    for first, second, responsive in ((True, False, True), (False, True, True), (True, True, True),
                                      (False, False, True), (False, False, False)):
        passes = [{"threads": [{"tid": 220, "isCycle": c, "nodes": []}]} for c in (first, second)]
        wct = {"pid": pid, "capture_passes": 2, "threads": passes[0]["threads"], "passes": passes,
               "capture": {"kind": "manual", "thresholdSec": 10, "secondsSinceHeartbeat": 17.0,
                           "isLoading": False, "gameInForeground": False, "gameWindowResponsive": responsive}}
        dump.write_bytes(append_stream(game, 0x15743, json.dumps(wct).encode()))
        summary = analyze(cli, dump)
        assert summary["analysis"]["is_hang_like"] == ((first and second) or not responsive)
        assert summary["freeze_analysis"]["wct_consensus"]["transient_cycle"] == (first != second)


def check_other_and_failure(cli: Path, folder: Path, seed: bytes, pid: int) -> None:
    folder.mkdir()
    dump = folder / CRASH
    dump.write_bytes(exception_and_log(seed, pid)[0])
    other = analyze(cli, dump, lang="en")
    assert other["quick_answer"]["case"] == "other_process" and other["exception"]["code"]
    assert not other["actionable_candidates"] and not other.get("suspects")
    assert not (folder / "crash_history.json").exists()
    assert benchmark._case_identity({"tullius_only": other, "tullius_with_crash_logger": other})[1]
    # The helper exited, and a new session owns the active log. Only the
    # old dump's copy still has the matching launch marker.
    active = folder / "SkyrimDiagHelper.log"
    active.write_bytes(b"New session, run=123-91).\r\n")
    copy = folder / "missing_HelperLog.txt"
    copy.write_bytes(b"Previous session, run=123-9).\r\n")
    result = subprocess.run([cli, folder / "missing.dmp", "--helper-run", "123-9", "--no-online-symbols"],
                            cwd=folder, capture_output=True, timeout=30)
    assert result.returncode == 3
    assert b"stage=analyze, exit_code=3, run=123-9" in copy.read_bytes()
    assert active.read_bytes() == b"New session, run=123-91).\r\n"


def main() -> None:
    cli, fixture = (Path(arg).resolve() for arg in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix="skydiag_cli_") as tmp:
        root = Path(tmp)
        source = root / "fixture.dmp"
        with subprocess.Popen([fixture, source], cwd=root) as writer:
            assert writer.wait(timeout=30) == 0
            pid = writer.pid
        seed = source.read_bytes()
        game = synthetic_game(seed)
        check_logs(cli, root / "logs", game, pid)
        check_history(cli, root / "history", game, pid)
        check_waits(cli, root / "waits", game, pid)
        check_other_and_failure(cli, root / "other", seed, pid)


if __name__ == "__main__":
    main()
