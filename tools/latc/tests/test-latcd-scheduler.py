#!/usr/bin/env python3
"""Verify deterministic closed-session batch scheduling and thread bounds."""

import array
from file_digest import file_hash
import json
import os
from pathlib import Path
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

import tb_key_set
from latcd_config import PROTOCOL_VERSION, capture_config, sealed_fd


REQUEST_MAGIC = 0x4C415444
RESPONSE_SIZE = 264
SESSION_ATTACH = 12
SESSION_DETACH = 14
SUBMIT_SESSION_KEYS = 15


def request(config_fd, socket_path, operation, request_id, sequence,
            source=None, tbset=None, priority=100):
    connection = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    connection.connect(str(socket_path))
    payload = struct.pack("=IHHIIQQ", REQUEST_MAGIC, PROTOCOL_VERSION, 32,
                          operation, priority, request_id, sequence)
    source_fd = tbset_fd = -1
    try:
        fds = []
        if source is not None:
            source_fd = os.open(source, os.O_RDONLY)
            fds.append(source_fd)
        if tbset is not None:
            tbset_fd = os.open(tbset, os.O_RDONLY)
            fds.append(tbset_fd)
        if operation == SUBMIT_SESSION_KEYS:
            assert config_fd is not None
            fds.append(config_fd)
        ancillary = []
        if fds:
            ancillary = [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                          array.array("i", fds))]
        connection.sendmsg([payload], ancillary)
        response = connection.recv(RESPONSE_SIZE)
        assert len(response) == RESPONSE_SIZE, len(response)
        magic, version, size, status = struct.unpack_from("=IHHi", response)
        assert (magic, version, size, status) == (0x4C415452, PROTOCOL_VERSION, RESPONSE_SIZE, 0)
        return response
    finally:
        if source_fd >= 0:
            os.close(source_fd)
        if tbset_fd >= 0:
            os.close(tbset_fd)
        connection.close()


def entry_rva(path):
    with open(path, "rb") as source:
        source.seek(24)
        entry = struct.unpack("<Q", source.read(8))[0]
        source.seek(32)
        program_offset = struct.unpack("<Q", source.read(8))[0]
        source.seek(54)
        entry_size, count = struct.unpack("<HH", source.read(4))
        loads = []
        for index in range(count):
            source.seek(program_offset + index * entry_size)
            header = source.read(entry_size)
            if struct.unpack_from("<I", header)[0] == 1:
                loads.append(struct.unpack_from("<Q", header, 16)[0])
    assert loads and entry >= min(loads)
    return entry - min(loads)


def wait_for(predicate, timeout=30):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = predicate()
        if value:
            return value
        time.sleep(0.02)
    raise AssertionError("timed out waiting for scheduler test condition")


def main():
    if len(sys.argv) != 4:
        raise SystemExit(
            "usage: test-latcd-scheduler.py INSTALL_PREFIX X86_GUEST WORK")
    prefix = Path(sys.argv[1]).resolve()
    guest = Path(sys.argv[2]).resolve()
    work = Path(sys.argv[3]).resolve()
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(mode=0o700, parents=True)
    cache = work / "cache"
    tmp = work / "tmp"
    tmp.mkdir()
    socket_path = work / "latcd.sock"
    stats_path = work / "stats.json"
    trace = work / "compiler.trace"
    nice_trace = work / "compiler.nice"
    io_trace = work / "compiler.io"
    compiler = work / "ordered-latc"
    real_latc = prefix / "bin/latc"
    compiler.write_text(
        "#!/bin/sh\n"
        "set -eu\n"
        f"if [ \"${{1:-}}\" = build-id ]; then exec {real_latc} \"$@\"; fi\n"
        "source=$2\n"
        f"{real_latc} file-digest \"$source\" | cut -d' ' -f1 >>{trace}\n"
        f"awk '{{print $19}}' /proc/self/stat >>{nice_trace}\n"
        f"ionice -p $$ >>{io_trace} 2>/dev/null || echo unknown >>{io_trace}\n"
        "size=$(stat -c %s \"$source\")\n"
        "if [ \"$size\" -ge 100000 ]; then sleep 3; else sleep 1; fi\n"
        f"exec {real_latc} \"$@\"\n")
    compiler.chmod(0o755)

    sources = {}
    original_size = guest.stat().st_size
    for name, size in (("small", original_size),
                       ("medium", original_size + 8192),
                       ("large", original_size + 16384)):
        path = work / f"{name}.elf"
        shutil.copyfile(guest, path)
        path.chmod(0o755)
        with path.open("r+b") as stream:
            stream.truncate(size)
        tbset_path = work / f"{name}.tbset"
        tb_key_set.write_key_set(path, tbset_path, [(entry_rva(path), 3)])
        sources[name] = {
            "path": path,
            "tbset": tbset_path,
            "sha256": file_hash(path.read_bytes()).hex(),
        }

    environment = dict(os.environ)
    environment.update({
        "TMPDIR": str(tmp),
        "LATCD_COMPILE_TMPDIR": str(tmp),
        "LD_LIBRARY_PATH": str(prefix / "lib"),
        "LATCD_COMPILE_TIMING": "1",
    })
    config_path = work / "translation-config"
    capture_config(prefix / "bin/latx-x86_64", guest, config_path, environment)
    config_fd = sealed_fd(config_path)
    daemon_stderr = (work / "daemon.stderr").open("w")
    daemon = subprocess.Popen([
        str(prefix / "bin/latcd"), "--serve", "--socket", str(socket_path),
        "--cache-dir", str(cache), "--latc", str(compiler),
        "--runner", str(prefix / "bin/latx-x86_64"),
        "--runtime-dir", str(prefix / "lib"), "--stats", str(stats_path),
        "--workers", "2", "--session-lease-ms", "1500",
        "--session-close-ms", "300",
    ], env=environment, stdout=subprocess.DEVNULL, stderr=daemon_stderr)
    try:
        wait_for(socket_path.exists)
        session = 0x1111222233334444
        participant = 0x5555666677778888
        request(config_fd, socket_path, SESSION_ATTACH, session, participant)
        for index, name in enumerate(("small", "large", "medium"), 1):
            item = sources[name]
            request(config_fd, socket_path, SUBMIT_SESSION_KEYS, session, 1000 + index,
                    item["path"], item["tbset"])
        request(config_fd, socket_path, SESSION_DETACH, session, participant)

        def complete():
            if not stats_path.exists():
                return False
            stats = json.loads(stats_path.read_text())
            return stats if (stats["compiled"] == 3 and stats["failed"] == 0 and
                             stats["active_jobs"] == 0 and
                             stats["queue_depth"] == 0 and
                             stats["deferred_sources"] == 0 and
                             stats["session_close_events"] == 1) else False

        stats = wait_for(complete, timeout=60)
        order = trace.read_text().splitlines()
        expected = {name: item["sha256"] for name, item in sources.items()}
        assert set(order[:2]) == {expected["large"], expected["medium"]}, order
        assert order[2:] == [expected["small"]], order
        assert len(order) == 3 and stats["source_snapshots"] == 3, (order, stats)
    finally:
        daemon.terminate()
        daemon.wait(timeout=10)
        daemon_stderr.close()

    log = (work / "daemon.stderr").read_text()
    starts = re.findall(
        r"latcd: timing scheduler event=start source=([0-9a-f]{64}) "
        r"worker=(\d+) batch=(\d+) exclusive=(\d+) work_score=(\d+) "
        r"queue_wait_ms=(\d+)", log)
    assert len(starts) == 3, starts
    assert {int(worker) for _, worker, _, _, _, _ in starts} == {0, 1}, starts
    assert all(batch == "1" for _, _, batch, _, _, _ in starts), starts
    assert all(exclusive == "0" for _, _, _, exclusive, _, _ in starts), starts
    first_two_scores = [
        int(score) for _, _, _, _, score, _ in starts[:2]]
    assert first_two_scores == sorted(first_two_scores, reverse=True), starts

    online = os.cpu_count() or 1
    expected_threads = max(1, min(8, online // 2))
    assert expected_threads * 2 <= max(1, online), (expected_threads, online)
    compiler_threads = [int(value) for value in re.findall(
        r"latcd: timing compiler .* threads=(\d+)", log)]
    assert compiler_threads == [expected_threads] * 3, compiler_threads
    assert nice_trace.read_text().splitlines() == ["0", "0", "0"]
    assert all(value != "idle" for value in io_trace.read_text().splitlines())

    exclusive_root = work / "exclusive"
    exclusive_root.mkdir(mode=0o700)
    exclusive_root.chmod(0o700)
    exclusive_trace = trace
    exclusive_trace.unlink()
    nice_trace.unlink()
    io_trace.unlink()
    exclusive_sources = {}
    for name, size in (("other-a", original_size + 32768),
                       ("other-b", original_size + 49152),
                       ("heavy", original_size + 262144)):
        path = exclusive_root / f"{name}.elf"
        shutil.copyfile(guest, path)
        path.chmod(0o755)
        with path.open("r+b") as stream:
            stream.truncate(size)
        tbset_path = exclusive_root / f"{name}.tbset"
        tb_key_set.write_key_set(path, tbset_path, [(entry_rva(path), 3)])
        exclusive_sources[name] = {
            "path": path,
            "tbset": tbset_path,
            "sha256": file_hash(path.read_bytes()).hex(),
        }
    exclusive_tmp = exclusive_root / "tmp"
    exclusive_tmp.mkdir()
    exclusive_socket = exclusive_root / "latcd.sock"
    exclusive_stats = exclusive_root / "stats.json"
    exclusive_env = dict(environment)
    exclusive_env.update({"TMPDIR": str(exclusive_tmp),
                          "LATCD_COMPILE_TMPDIR": str(exclusive_tmp),
                          "LATCD_EXCLUSIVE_WORK_BYTES": "100000"})
    exclusive_stderr = (exclusive_root / "daemon.stderr").open("w")
    exclusive_daemon = subprocess.Popen([
        str(prefix / "bin/latcd"), "--serve", "--socket",
        str(exclusive_socket), "--cache-dir", str(exclusive_root / "cache"),
        "--latc", str(compiler), "--runner", str(prefix / "bin/latx-x86_64"),
        "--runtime-dir", str(prefix / "lib"), "--stats", str(exclusive_stats),
        "--max-jobs", "2", "--workers", "2", "--session-lease-ms", "1500",
        "--session-close-ms", "300",
    ], env=exclusive_env, stdout=subprocess.DEVNULL,
       stderr=exclusive_stderr)
    try:
        wait_for(exclusive_socket.exists)
        exclusive_session = 0xAAAABBBBCCCCDDDD
        exclusive_participant = 0x1234567890ABCDEF
        request(config_fd, exclusive_socket, SESSION_ATTACH, exclusive_session,
                exclusive_participant)
        for index, name in enumerate(("other-a", "other-b", "heavy"), 1):
            item = exclusive_sources[name]
            request(config_fd, exclusive_socket, SUBMIT_SESSION_KEYS, exclusive_session,
                    2000 + index, item["path"], item["tbset"])
        request(config_fd, exclusive_socket, SESSION_DETACH, exclusive_session,
                exclusive_participant)

        def exclusive_complete():
            if not exclusive_stats.exists():
                return False
            stats_data = json.loads(exclusive_stats.read_text())
            return stats_data if (
                stats_data["compiled"] == 3 and stats_data["failed"] == 0 and
                stats_data["active_jobs"] == 0 and
                stats_data["deferred_sources"] == 0 and
                stats_data["session_close_events"] == 1) else False

        exclusive_stats_data = wait_for(exclusive_complete, timeout=60)
        exclusive_order = exclusive_trace.read_text().splitlines()
        assert exclusive_order[0] == exclusive_sources["heavy"]["sha256"], \
            exclusive_order
        assert set(exclusive_order[1:]) == {
            exclusive_sources["other-a"]["sha256"],
            exclusive_sources["other-b"]["sha256"],
        }, exclusive_order
        assert exclusive_stats_data["compiled"] == 3
    finally:
        exclusive_daemon.terminate()
        exclusive_daemon.wait(timeout=10)
        exclusive_stderr.close()
    exclusive_log = (exclusive_root / "daemon.stderr").read_text()
    exclusive_starts = re.findall(
        r"latcd: timing scheduler event=start source=([0-9a-f]{64}) "
        r"worker=(\d+) batch=(\d+) exclusive=(\d+) work_score=(\d+) "
        r"queue_wait_ms=(\d+)", exclusive_log)
    assert len(exclusive_starts) == 3, exclusive_starts
    assert exclusive_starts[0][0] == exclusive_sources["heavy"]["sha256"], \
        exclusive_starts
    assert exclusive_starts[0][3] == "1", exclusive_starts
    assert all(start[3] == "0" for start in exclusive_starts[1:]), \
        exclusive_starts
    exclusive_threads = expected_threads
    logged_threads = [int(value) for value in re.findall(
        r"latcd: timing compiler .* threads=(\d+)", exclusive_log)]
    assert logged_threads == [exclusive_threads, expected_threads,
                              expected_threads], logged_threads
    assert nice_trace.read_text().splitlines() == ["0", "0", "0"]
    assert all(value != "idle" for value in io_trace.read_text().splitlines())

    dominance_root = work / "dominance"
    dominance_root.mkdir(mode=0o700)
    dominance_root.chmod(0o700)
    trace.unlink()
    nice_trace.unlink()
    io_trace.unlink()
    dominance_tmp = dominance_root / "tmp"
    dominance_tmp.mkdir()
    dominance_socket = dominance_root / "latcd.sock"
    dominance_stats = dominance_root / "stats.json"
    dominance_env = dict(environment)
    dominance_env.update({"TMPDIR": str(dominance_tmp),
                          "LATCD_COMPILE_TMPDIR": str(dominance_tmp)})
    dominance_stderr = (dominance_root / "daemon.stderr").open("w")
    dominance_daemon = subprocess.Popen([
        str(prefix / "bin/latcd"), "--serve", "--socket",
        str(dominance_socket), "--cache-dir", str(dominance_root / "cache"),
        "--latc", str(compiler), "--runner", str(prefix / "bin/latx-x86_64"),
        "--runtime-dir", str(prefix / "lib"), "--stats", str(dominance_stats),
        "--max-jobs", "2", "--workers", "2", "--session-lease-ms", "1500",
        "--session-close-ms", "300",
    ], env=dominance_env, stdout=subprocess.DEVNULL,
       stderr=dominance_stderr)
    try:
        wait_for(dominance_socket.exists)
        dominance_session = 0xDDDDEEEEFFFF0000
        dominance_participant = 0x0F1E2D3C4B5A6978
        request(config_fd, dominance_socket, SESSION_ATTACH, dominance_session,
                dominance_participant)
        for index, name in enumerate(("other-a", "other-b", "heavy"), 1):
            item = exclusive_sources[name]
            request(config_fd, dominance_socket, SUBMIT_SESSION_KEYS, dominance_session,
                    3000 + index, item["path"], item["tbset"])
        request(config_fd, dominance_socket, SESSION_DETACH, dominance_session,
                dominance_participant)

        def dominance_complete():
            if not dominance_stats.exists():
                return False
            stats_data = json.loads(dominance_stats.read_text())
            return stats_data if (
                stats_data["compiled"] == 3 and stats_data["failed"] == 0 and
                stats_data["active_jobs"] == 0 and
                stats_data["deferred_sources"] == 0 and
                stats_data["session_close_events"] == 1) else False

        wait_for(dominance_complete, timeout=60)
    finally:
        dominance_daemon.terminate()
        dominance_daemon.wait(timeout=10)
        dominance_stderr.close()
    dominance_log = (dominance_root / "daemon.stderr").read_text()
    dominance_starts = re.findall(
        r"latcd: timing scheduler event=start source=([0-9a-f]{64}) "
        r"worker=(\d+) batch=(\d+) exclusive=(\d+) work_score=(\d+) "
        r"queue_wait_ms=(\d+)", dominance_log)
    assert len(dominance_starts) == 3, dominance_starts
    assert dominance_starts[0][0] == exclusive_sources["heavy"]["sha256"], \
        dominance_starts
    dominance_threads = [int(value) for value in re.findall(
        r"latcd: timing compiler .* threads=(\d+)", dominance_log)]
    dominant_threads = expected_threads
    expected_dominance_threads = [1, 1, dominant_threads]
    assert sorted(dominance_threads) == expected_dominance_threads, \
        dominance_threads
    assert sorted(nice_trace.read_text().splitlines(), key=int) == \
        ["0", "10", "10"]
    assert io_trace.read_text().splitlines().count("idle") == 2

    tail_root = work / "single-tail"
    tail_root.mkdir(mode=0o700)
    tail_root.chmod(0o700)
    trace.unlink()
    nice_trace.unlink()
    io_trace.unlink()
    tail_tmp = tail_root / "tmp"
    tail_tmp.mkdir()
    tail_socket = tail_root / "latcd.sock"
    tail_stats = tail_root / "stats.json"
    tail_env = dict(environment)
    tail_env.update({"TMPDIR": str(tail_tmp),
                     "LATCD_COMPILE_TMPDIR": str(tail_tmp)})
    tail_stderr = (tail_root / "daemon.stderr").open("w")
    tail_daemon = subprocess.Popen([
        str(prefix / "bin/latcd"), "--serve", "--socket", str(tail_socket),
        "--cache-dir", str(tail_root / "cache"), "--latc", str(compiler),
        "--runner", str(prefix / "bin/latx-x86_64"),
        "--runtime-dir", str(prefix / "lib"), "--stats", str(tail_stats),
        "--max-jobs", "2", "--workers", "2", "--session-lease-ms", "1500",
        "--session-close-ms", "300",
    ], env=tail_env, stdout=subprocess.DEVNULL, stderr=tail_stderr)
    try:
        wait_for(tail_socket.exists)
        tail_session = 0xABCDEF0123456789
        tail_participant = 0x9876543210FEDCBA
        request(config_fd, tail_socket, SESSION_ATTACH, tail_session, tail_participant)
        for index, name in enumerate(("other-a", "heavy"), 1):
            item = exclusive_sources[name]
            request(config_fd, tail_socket, SUBMIT_SESSION_KEYS, tail_session,
                    4000 + index, item["path"], item["tbset"])
        request(config_fd, tail_socket, SESSION_DETACH, tail_session, tail_participant)

        def tail_complete():
            if not tail_stats.exists():
                return False
            stats_data = json.loads(tail_stats.read_text())
            return stats_data if (
                stats_data["compiled"] == 2 and stats_data["failed"] == 0 and
                stats_data["active_jobs"] == 0 and
                stats_data["deferred_sources"] == 0 and
                stats_data["session_close_events"] == 1) else False

        wait_for(tail_complete, timeout=60)
    finally:
        tail_daemon.terminate()
        tail_daemon.wait(timeout=10)
        tail_stderr.close()
    tail_log = (tail_root / "daemon.stderr").read_text()
    tail_starts = re.findall(
        r"latcd: timing scheduler event=start source=([0-9a-f]{64}) "
        r"worker=(\d+) batch=(\d+) exclusive=(\d+) work_score=(\d+) "
        r"queue_wait_ms=(\d+)", tail_log)
    assert len(tail_starts) == 2, tail_starts
    assert tail_starts[0][0] == exclusive_sources["heavy"]["sha256"], \
        tail_starts
    assert all(start[3] == "0" for start in tail_starts), tail_starts
    tail_threads = [int(value) for value in re.findall(
        r"latcd: timing compiler .* threads=(\d+)", tail_log)]
    assert sorted(tail_threads) == [1, dominant_threads], tail_threads
    assert sorted(nice_trace.read_text().splitlines(), key=int) == \
        ["0", "10"]
    assert io_trace.read_text().splitlines().count("idle") == 1

    solo_root = work / "solo"
    solo_root.mkdir(mode=0o700)
    solo_root.chmod(0o700)
    trace.unlink()
    nice_trace.unlink()
    io_trace.unlink()
    solo_tmp = solo_root / "tmp"
    solo_tmp.mkdir()
    solo_socket = solo_root / "latcd.sock"
    solo_stats = solo_root / "stats.json"
    solo_env = dict(environment)
    solo_env.update({"TMPDIR": str(solo_tmp),
                     "LATCD_COMPILE_TMPDIR": str(solo_tmp)})
    solo_stderr = (solo_root / "daemon.stderr").open("w")
    solo_daemon = subprocess.Popen([
        str(prefix / "bin/latcd"), "--serve", "--socket", str(solo_socket),
        "--cache-dir", str(solo_root / "cache"), "--latc", str(compiler),
        "--runner", str(prefix / "bin/latx-x86_64"),
        "--runtime-dir", str(prefix / "lib"), "--stats", str(solo_stats),
        "--workers", "2", "--session-lease-ms", "1500",
        "--session-close-ms", "300",
    ], env=solo_env, stdout=subprocess.DEVNULL, stderr=solo_stderr)
    try:
        wait_for(solo_socket.exists)
        solo_session = 0x0A0B0C0D0E0F1011
        solo_participant = 0x1112131415161718
        request(config_fd, solo_socket, SESSION_ATTACH, solo_session, solo_participant)
        item = exclusive_sources["other-a"]
        request(config_fd, solo_socket, SUBMIT_SESSION_KEYS, solo_session, 5001,
                item["path"], item["tbset"])
        request(config_fd, solo_socket, SESSION_DETACH, solo_session, solo_participant)

        def solo_complete():
            if not solo_stats.exists():
                return False
            stats_data = json.loads(solo_stats.read_text())
            return stats_data if (
                stats_data["compiled"] == 1 and stats_data["failed"] == 0 and
                stats_data["active_jobs"] == 0 and
                stats_data["deferred_sources"] == 0 and
                stats_data["session_close_events"] == 1) else False

        wait_for(solo_complete, timeout=60)
    finally:
        solo_daemon.terminate()
        solo_daemon.wait(timeout=10)
        solo_stderr.close()
    solo_log = (solo_root / "daemon.stderr").read_text()
    solo_threads = [int(value) for value in re.findall(
        r"latcd: timing compiler .* threads=(\d+)", solo_log)]
    solo_expected = min(8, max(1, online))
    assert solo_threads == [solo_expected], solo_threads
    assert nice_trace.read_text().splitlines() == ["0"]
    solo_io = io_trace.read_text().splitlines()
    assert len(solo_io) == 1 and solo_io[0].startswith("none"), solo_io
    os.close(config_fd)
    print(f"test-latcd-scheduler: PASS workers=2 threads={expected_threads} "
          f"exclusive_threads={exclusive_threads} competing_threads=1 "
          f"solo_threads={solo_expected} "
          f"order=large,medium,small,heavy-first")


if __name__ == "__main__":
    main()
