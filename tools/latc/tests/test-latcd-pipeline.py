#!/usr/bin/env python3
"""Verify one-source generation boundaries with deterministic compile gates."""

import array
from contextlib import contextmanager
from file_digest import file_hash
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import struct
import subprocess
import sys
import time

import tb_key_set
from latcd_config import PROTOCOL_VERSION, capture_config, sealed_fd


REQUEST_MAGIC = 0x4C415444
RESPONSE_SIZE = 264
SUBMIT_KEYS = 1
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
        if operation in (SUBMIT_KEYS, SUBMIT_SESSION_KEYS):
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
        assert (magic, version, size, status) == (0x4C415452, PROTOCOL_VERSION, 264, 0)
        return response
    finally:
        if source_fd >= 0:
            os.close(source_fd)
        if tbset_fd >= 0:
            os.close(tbset_fd)
        connection.close()


def wait_for(predicate, timeout=60):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = predicate()
        if value:
            return value
        time.sleep(0.02)
    raise AssertionError("timed out waiting for pipeline condition")


def read_stats(path):
    if not path.exists():
        return {}
    return json.loads(path.read_text())


def make_keys(latc, source, output):
    command = [sys.executable, str(Path(__file__).with_name("make-tbset.py")),
               str(source), str(output)]
    result = subprocess.run(command, capture_output=True, text=True)
    assert result.returncode == 0, (command, result.stderr)
    return tb_key_set.read_key_set(output)[2]


def current_keys(cache, source_sha):
    manifest = json.loads((cache / f"{source_sha}.current").read_text())
    return set(tb_key_set.read_key_set(cache / manifest["tbset"])[2])


def main():
    if len(sys.argv) != 4:
        raise SystemExit(
            "usage: test-latcd-pipeline.py INSTALL_PREFIX X86_GUEST WORK")
    prefix = Path(sys.argv[1]).resolve()
    guest = Path(sys.argv[2]).resolve()
    work = Path(sys.argv[3]).resolve()
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(mode=0o700, parents=True)
    latc = prefix / "bin/latc"
    latcd = prefix / "bin/latcd"
    runner = prefix / "bin/latx-x86_64"
    runtime = prefix / "lib"
    cache = work / "cache"
    socket_path = work / "latcd.sock"
    stats_path = work / "stats.json"
    compile_count = work / "compile-count"
    compile_log = work / "compile-log.jsonl"
    wrapper = work / "gated-latc"
    wrapper.write_text(f"""#!/usr/bin/env python3
import json, os, pathlib, shutil, sys, time
root = pathlib.Path({str(work)!r})
real = {str(latc)!r}
count_file = root / 'compile-count'
if len(sys.argv) > 1 and sys.argv[1] == 'compile-module':
    count = int(count_file.read_text()) + 1 if count_file.exists() else 1
    count_file.write_text(str(count))
    with (root / 'compile-log.jsonl').open('a') as stream:
        stream.write(json.dumps({{'count': count, 'args': sys.argv[1:],
            'native_base': os.getenv('LATC_NATIVE_BASE'),
            'native_base_module': os.getenv('LATC_NATIVE_BASE_MODULE')}}) + '\\n')
    if (root / 'fail-next').exists():
        (root / 'fail-next').unlink()
        sys.exit(1)
    tbset = pathlib.Path(sys.argv[sys.argv.index('--tbset') + 1])
    if (root / 'gate-next').exists():
        (root / 'gate-next').unlink()
        shutil.copyfile(tbset, root / 'seen-kill.tbset')
        (root / 'gate-pid').write_text(str(os.getpid()))
        (root / 'entered-kill').touch()
        deadline = time.monotonic() + 60
        while not (root / 'release-kill').exists():
            assert time.monotonic() < deadline, 'restart compile gate expired'
            time.sleep(0.01)
    if count <= 2:
        shutil.copyfile(tbset, root / f'seen-{{count}}.tbset')
        (root / f'entered-{{count}}').touch()
        deadline = time.monotonic() + 60
        while not (root / f'release-{{count}}').exists():
            assert time.monotonic() < deadline, 'pipeline compile gate expired'
            time.sleep(0.01)
os.execv(real, [real, *sys.argv[1:]])
""")
    wrapper.chmod(0o700)
    environment = dict(os.environ)
    environment.update({
        "TMPDIR": str(work),
        "LATCD_COMPILE_TMPDIR": str(work),
        "LD_LIBRARY_PATH": str(runtime),
        "LATCD_COMPILE_TIMING": "1",
    })
    config_path = work / "translation-config"
    capture_config(runner, guest, config_path, environment)
    config_fd = sealed_fd(config_path)
    daemon_stderr = (work / "daemon.stderr").open("w")
    daemon = subprocess.Popen([
        str(latcd), "--serve", "--socket", str(socket_path),
        "--cache-dir", str(cache), "--latc", str(wrapper),
        "--runner", str(runner), "--runtime-dir", str(runtime),
        "--stats", str(stats_path), "--workers", "1",
        "--session-lease-ms", "1000", "--session-close-ms", "100",
        "--negative-ms", "100",
    ], env=environment, stdout=subprocess.DEVNULL, stderr=daemon_stderr)
    flush = None
    try:
        wait_for(socket_path.exists)
        source = work / "pipeline.elf"
        source.write_bytes(guest.read_bytes() + b"pipeline-generation")
        source_sha = file_hash(source.read_bytes()).hex()
        entry = make_keys(latc, source, work / "entry.tbset")[0][0]
        initial = {(entry, 3)}
        late = {(entry + 5, 3), (entry + 10, 3)}
        expected = initial | late
        tb_key_set.write_key_set(source, work / "initial.tbset", initial)
        tb_key_set.write_key_set(source, work / "late.tbset", late)
        tb_key_set.write_key_set(source, work / "expected.tbset", expected)

        session = 0x1111222233334444
        participant = 0x5555666677778888
        request(config_fd, socket_path, SESSION_ATTACH, session, participant)
        request(config_fd, socket_path, SUBMIT_SESSION_KEYS, session, 1001, source,
                work / "initial.tbset")
        request(config_fd, socket_path, SESSION_DETACH, session, participant)
        wait_for(lambda: (work / "entered-1").exists(), timeout=30)
        request(config_fd, socket_path, SUBMIT_KEYS, 1002, 2, source,
                work / "late.tbset")
        flush = subprocess.Popen([
            str(latcd), "--flush-all", "--socket", str(socket_path),
        ], env=environment, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
           text=True)
        (work / "release-1").touch()
        wait_for(lambda: (work / "entered-2").exists(), timeout=60)
        first_keys = current_keys(cache, source_sha)
        assert initial <= first_keys, (initial, first_keys)
        first_manifest = (cache / f"{source_sha}.current").read_bytes()
        (work / "release-2").touch()
        flush_stdout, flush_stderr = flush.communicate(timeout=60)
        assert flush.returncode == 0, (flush_stdout, flush_stderr)
        assert "status=0" in flush_stdout
        wait_for(lambda: read_stats(stats_path).get("compiled") == 2 and
                 read_stats(stats_path).get("active_jobs") == 0 and
                 read_stats(stats_path).get("failed") == 0, timeout=30)
        final_keys = current_keys(cache, source_sha)
        assert expected <= final_keys, (expected, final_keys)
        assert initial <= final_keys
        final_manifest = (cache / f"{source_sha}.current").read_bytes()

        request(config_fd, socket_path, SUBMIT_KEYS, 1003, 3, source,
                work / "expected.tbset")
        wait_for(lambda: read_stats(stats_path).get("cache_hits", 0) >= 1,
                 timeout=10)
        time.sleep(0.2)
        assert compile_count.read_text() == "2"
        assert (cache / f"{source_sha}.current").read_bytes() == final_manifest
        assert first_manifest != final_manifest

        shared = work / "shared.elf"
        shared.write_bytes(guest.read_bytes() + b"shared-session-source")
        shared_sha = file_hash(shared.read_bytes()).hex()
        shared_entry = make_keys(latc, shared, work / "shared-entry.tbset")[0][0]
        shared_sets = [{(shared_entry + delta, 3)} for delta in (0, 5, 10)]
        for index, records in enumerate(shared_sets, 1):
            tb_key_set.write_key_set(shared, work / f"shared-{index}.tbset",
                                     records)
        first_session = 0xAAAA000011112222
        first_participant = 0xBBBB000033334444
        second_session = 0xCCCC000055556666
        second_participant = 0xDDDD000077778888
        request(config_fd, socket_path, SESSION_ATTACH, first_session, first_participant)
        request(config_fd, socket_path, SUBMIT_SESSION_KEYS, first_session, 2001, shared,
                work / "shared-1.tbset")
        request(config_fd, socket_path, SESSION_ATTACH, second_session, second_participant)
        request(config_fd, socket_path, SUBMIT_SESSION_KEYS, second_session, 2002, shared,
                work / "shared-2.tbset")
        request(config_fd, socket_path, SESSION_DETACH, first_session, first_participant)
        wait_for(lambda: read_stats(stats_path).get("session_close_events", 0) >= 1 and
                 read_stats(stats_path).get("sessions_active") == 1, timeout=10)
        assert compile_count.read_text() == "2"
        request(config_fd, socket_path, SUBMIT_SESSION_KEYS, second_session, 2003, shared,
                work / "shared-3.tbset")
        request(config_fd, socket_path, SESSION_DETACH, second_session, second_participant)
        wait_for(lambda: read_stats(stats_path).get("compiled") == 3 and
                 read_stats(stats_path).get("active_jobs") == 0 and
                 read_stats(stats_path).get("sessions_active") == 0,
                 timeout=60)
        shared_expected = set().union(*shared_sets)
        assert shared_expected <= current_keys(cache, shared_sha)

        retry = work / "retry.elf"
        retry.write_bytes(guest.read_bytes() + b"retry-source")
        retry_sha = file_hash(retry.read_bytes()).hex()
        retry_entry = make_keys(latc, retry, work / "retry-entry.tbset")[0][0]
        retry_keys = {(retry_entry, 3)}
        tb_key_set.write_key_set(retry, work / "retry.tbset", retry_keys)
        (work / "fail-next").touch()
        retry_session = 0xEEEE00009999AAAA
        retry_participant = 0xFFFF0000BBBBCCCC
        request(config_fd, socket_path, SESSION_ATTACH, retry_session, retry_participant)
        request(config_fd, socket_path, SUBMIT_SESSION_KEYS, retry_session, 3001,
                retry, work / "retry.tbset")
        request(config_fd, socket_path, SESSION_DETACH, retry_session, retry_participant)
        wait_for(lambda: read_stats(stats_path).get("failed") == 1 and
                 read_stats(stats_path).get("active_jobs") == 0, timeout=30)
        assert not (cache / f"{retry_sha}.current").exists()
        time.sleep(0.2)
        request(config_fd, socket_path, SUBMIT_KEYS, 3002, 2, retry,
                work / "retry.tbset")
        wait_for(lambda: read_stats(stats_path).get("compiled") == 4 and
                 read_stats(stats_path).get("active_jobs") == 0, timeout=60)
        assert retry_keys <= current_keys(cache, retry_sha)

        restart = work / "restart.elf"
        restart.write_bytes(guest.read_bytes() + b"restart-source")
        restart_sha = file_hash(restart.read_bytes()).hex()
        restart_entry = make_keys(latc, restart,
                                  work / "restart-entry.tbset")[0][0]
        restart_keys = {(restart_entry, 3)}
        tb_key_set.write_key_set(restart, work / "restart.tbset", restart_keys)
        old_current = {
            name: (cache / name).read_bytes()
            for name in (f"{source_sha}.current", f"{shared_sha}.current",
                         f"{retry_sha}.current")
        }
        (work / "gate-next").touch()
        restart_session = 0x1234123456785678
        restart_participant = 0x87658765ABCDABCD
        request(config_fd, socket_path, SESSION_ATTACH, restart_session,
                restart_participant)
        request(config_fd, socket_path, SUBMIT_SESSION_KEYS, restart_session, 4001,
                restart, work / "restart.tbset")
        request(config_fd, socket_path, SESSION_DETACH, restart_session,
                restart_participant)
        wait_for(lambda: (work / "entered-kill").exists(), timeout=30)
        daemon.kill()
        daemon.wait(timeout=10)
        assert daemon.returncode == -signal.SIGKILL
        compiler_pid = int((work / "gate-pid").read_text())
        try:
            os.kill(compiler_pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        daemon_stderr.close()
        assert not (cache / f"{restart_sha}.current").exists()
        for name, contents in old_current.items():
            assert (cache / name).read_bytes() == contents, name

        if socket_path.exists():
            socket_path.unlink()
        stats_path = work / "restart-stats.json"
        daemon_stderr = (work / "restart-daemon.stderr").open("w")
        daemon = subprocess.Popen([
            str(latcd), "--serve", "--socket", str(socket_path),
            "--cache-dir", str(cache), "--latc", str(wrapper),
            "--runner", str(runner), "--runtime-dir", str(runtime),
            "--stats", str(stats_path), "--workers", "1",
            "--session-lease-ms", "1000", "--session-close-ms", "100",
            "--negative-ms", "100",
        ], env=environment, stdout=subprocess.DEVNULL, stderr=daemon_stderr)
        wait_for(socket_path.exists, timeout=10)
        request(config_fd, socket_path, SUBMIT_KEYS, 4002, 2, restart,
                work / "restart.tbset")
        wait_for(lambda: read_stats(stats_path).get("compiled") == 1 and
                 read_stats(stats_path).get("active_jobs") == 0, timeout=60)
        assert restart_keys <= current_keys(cache, restart_sha)
        for name, contents in old_current.items():
            assert (cache / name).read_bytes() == contents, name
    finally:
        for index in (1, 2):
            (work / f"release-{index}").touch()
        if flush and flush.poll() is None:
            flush.terminate()
        if daemon.poll() is None:
            daemon.terminate()
        daemon.wait(timeout=30)
        daemon_stderr.close()
    assert daemon.returncode == 0
    os.close(config_fd)

    records = [json.loads(line) for line in compile_log.read_text().splitlines()]
    assert [record["count"] for record in records] == [1, 2, 3, 4, 5, 6, 7], records
    assert records[0]["native_base"] is None, records[0]
    assert records[1]["native_base"] or records[1]["native_base_module"], records[1]
    assert set(tb_key_set.read_key_set(work / "seen-1.tbset")[2]) == initial
    assert set(tb_key_set.read_key_set(work / "seen-2.tbset")[2]) == late
    log = (work / "daemon.stderr").read_text()
    jobs = [line for line in log.splitlines()
            if "latcd: timing job source=" + source_sha in line]
    assert len(jobs) == 2, jobs
    assert " mode=initial " in jobs[0] and " initial_runs=1 " in jobs[0], jobs[0]
    assert " mode=incremental " in jobs[1] and \
        " incremental_runs=1 " in jobs[1], jobs[1]
    assert " zero_delta_runs=0 " in jobs[1], jobs[1]
    assert " dirty_requeues=1" in jobs[1], jobs[1]
    print("test-latcd-pipeline: PASS initial=1 incremental=1 "
          "zero_delta=0 shared_sessions=2 retry=1 restart=1")


if __name__ == "__main__":
    main()
