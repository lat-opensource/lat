#!/usr/bin/env python3
"""Verify the default one-generation policy ignores late TB keys."""

import array
import hashlib
import json
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import sys
import time

import tb_key_set


REQUEST_MAGIC = 0x4C415444
RESPONSE_SIZE = 264
SUBMIT_KEYS = 1
FLUSH_ALL = 3
SESSION_ATTACH = 12
SESSION_DETACH = 14
SUBMIT_SESSION_KEYS = 15


def request(socket_path, operation, request_id, sequence,
            source=None, tbset=None):
    connection = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    connection.connect(str(socket_path))
    payload = struct.pack("=IHHIIQQ", REQUEST_MAGIC, 2, 32, operation,
                          100, request_id, sequence)
    source_fd = tbset_fd = -1
    try:
        fds = []
        if source is not None:
            source_fd = os.open(source, os.O_RDONLY)
            fds.append(source_fd)
        if tbset is not None:
            tbset_fd = os.open(tbset, os.O_RDONLY)
            fds.append(tbset_fd)
        ancillary = [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                      array.array("i", fds))] if fds else []
        connection.sendmsg([payload], ancillary)
        packet = connection.recv(RESPONSE_SIZE)
        assert len(packet) == RESPONSE_SIZE
        magic, version, size, status = struct.unpack_from("=IHHi", packet)
        assert (magic, version, size) == (0x4C415452, 2, 264)
        return {
            "status": status,
            "accepted": struct.unpack_from("=Q", packet, 24)[0],
            "published": struct.unpack_from("=Q", packet, 32)[0],
            "message": packet[72:].split(b"\0", 1)[0].decode(),
        }
    finally:
        if source_fd >= 0:
            os.close(source_fd)
        if tbset_fd >= 0:
            os.close(tbset_fd)
        connection.close()


def wait_for(predicate, timeout=30):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = predicate()
        if value:
            return value
        time.sleep(0.02)
    raise AssertionError("timed out waiting for single-generation condition")


def read_stats(path):
    return json.loads(path.read_text()) if path.exists() else {}


def current_keys(cache, source_sha):
    manifest = json.loads((cache / f"{source_sha}.current").read_text())
    return set(tb_key_set.read_key_set(cache / manifest["tbset"])[2])


def executable_candidate(source, existing):
    data = source.read_bytes()
    entry, phoff = struct.unpack_from("<QQ", data, 24)
    phentsize, phnum = struct.unpack_from("<HH", data, 54)
    segments = []
    load_bases = []
    for index in range(phnum):
        offset = phoff + index * phentsize
        kind, flags = struct.unpack_from("<II", data, offset)
        file_offset, vaddr, _, file_size = struct.unpack_from(
            "<QQQQ", data, offset + 8)
        if kind == 1:
            load_bases.append(vaddr)
            if flags & 1 and file_size:
                segments.append((vaddr, file_offset, file_size))
    assert segments
    image_base = min(load_bases)
    for vaddr, file_offset, file_size in segments:
        start = (vaddr - image_base + 15) & ~15
        for rva in range(start, vaddr - image_base + file_size - 16, 16):
            key = (rva, 3)
            if key not in existing:
                return rva
    raise AssertionError("no executable candidate outside current tbset")


def start_daemon(command, environment, stderr_path):
    stderr = stderr_path.open("w")
    daemon = subprocess.Popen(command, env=environment,
                              stdout=subprocess.DEVNULL, stderr=stderr)
    return daemon, stderr


def main():
    if len(sys.argv) != 4:
        raise SystemExit(
            "usage: test-latcd-single-generation.py INSTALL_PREFIX X86_GUEST WORK")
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
    restart_stats = work / "restart-stats.json"
    compiler_count = work / "compiler-count"
    wrapper = work / "gated-latc"
    wrapper.write_text(f"""#!/usr/bin/env python3
import os, pathlib, sys, time
root = pathlib.Path({str(work)!r})
real = {str(latc)!r}
if len(sys.argv) > 1 and sys.argv[1] == 'compile-module':
    path = root / 'compiler-count'
    count = int(path.read_text()) + 1 if path.exists() else 1
    path.write_text(str(count))
    (root / f'entered-{{count}}').touch()
    if count == 1:
        deadline = time.monotonic() + 60
        while not (root / 'release').exists():
            assert time.monotonic() < deadline, 'single-generation gate expired'
            time.sleep(0.01)
os.execv(real, [real, *sys.argv[1:]])
""")
    wrapper.chmod(0o700)
    environment = dict(os.environ)
    environment.pop("LATCD_SINGLE_GENERATION", None)
    environment.update({
        "TMPDIR": str(work),
        "LATCD_COMPILE_TMPDIR": str(work),
        "LD_LIBRARY_PATH": str(runtime),
        "LATCD_COMPILE_TIMING": "1",
    })
    source = work / "single.elf"
    source.write_bytes(guest.read_bytes() + b"single-generation")
    source_sha = hashlib.sha256(source.read_bytes()).hexdigest()
    command = [sys.executable, str(Path(__file__).with_name("make-tbset.py")),
               str(source), str(work / "entry.tbset")]
    made = subprocess.run(command, capture_output=True, text=True)
    assert made.returncode == 0, made.stderr
    entry = tb_key_set.read_key_set(work / "entry.tbset")[2][0][0]
    initial = {(entry, 3)}
    tb_key_set.write_key_set(source, work / "initial.tbset", initial)

    daemon_command = [
        str(latcd), "--serve", "--socket", str(socket_path),
        "--cache-dir", str(cache), "--latc", str(wrapper),
        "--runner", str(runner), "--runtime-dir", str(runtime),
        "--stats", str(stats_path), "--workers", "1",
        "--session-lease-ms", "1000", "--session-close-ms", "100",
    ]
    daemon, daemon_stderr = start_daemon(
        daemon_command, environment, work / "daemon.stderr")
    try:
        wait_for(socket_path.exists)
        session = 0x1111222233334444
        participant = 0x5555666677778888
        request(socket_path, SESSION_ATTACH, session, participant)
        request(socket_path, SUBMIT_SESSION_KEYS, session, 1001,
                source, work / "initial.tbset")
        request(socket_path, SESSION_DETACH, session, participant)
        wait_for(lambda: (work / "entered-1").exists(), timeout=30)
        late_response = request(socket_path, SUBMIT_KEYS, 1002, 2,
                                source, work / "initial.tbset")
        assert late_response["status"] == 0, late_response
        assert "frozen" in late_response["message"], late_response
        (work / "release").touch()
        wait_for(lambda: read_stats(stats_path).get("compiled") == 1 and
                 read_stats(stats_path).get("active_jobs") == 0, timeout=60)
        stats = read_stats(stats_path)
        assert stats["single_generation"] == 1, stats
        assert stats["single_generation_complete_sources"] == 1, stats
        assert stats["single_generation_ignored_requests"] == 1, stats
        assert stats["single_generation_ignored_keys"] == 1, stats
        assert stats["compiled"] == 1 and stats["failed"] == 0
        assert compiler_count.read_text() == "1"
        keys = current_keys(cache, source_sha)
        assert initial <= keys
        current = (cache / f"{source_sha}.current").read_bytes()

        late_rva = executable_candidate(source, keys)
        late = {(late_rva, 3)}
        tb_key_set.write_key_set(source, work / "late.tbset", late)

        second_late = request(socket_path, SUBMIT_KEYS, 1003, 3,
                              source, work / "late.tbset")
        assert second_late["status"] == 0, second_late
        assert "complete" in second_late["message"], second_late
        covered = request(socket_path, SUBMIT_KEYS, 1004, 4,
                          source, work / "initial.tbset")
        assert covered["status"] == 0, covered
        assert "cache hit" in covered["message"], covered
        assert compiler_count.read_text() == "1"
        assert (cache / f"{source_sha}.current").read_bytes() == current

        flush = subprocess.run([
            str(latcd), "--flush-all", "--socket", str(socket_path),
        ], env=environment, capture_output=True, text=True, timeout=10)
        assert flush.returncode == 0 and "status=0" in flush.stdout, flush.stderr
    finally:
        (work / "release").touch()
        if daemon.poll() is None:
            daemon.terminate()
        daemon.wait(timeout=30)
        daemon_stderr.close()
    assert daemon.returncode == 0

    if socket_path.exists():
        socket_path.unlink()
    daemon_command[daemon_command.index(str(stats_path))] = str(restart_stats)
    daemon, daemon_stderr = start_daemon(
        daemon_command, environment, work / "restart-daemon.stderr")
    try:
        wait_for(socket_path.exists)
        response = request(socket_path, SUBMIT_KEYS, 2001, 1,
                           source, work / "late.tbset")
        assert response["status"] == 0, response
        assert "complete" in response["message"], response
        wait_for(lambda: read_stats(restart_stats).get(
            "single_generation_complete_sources") == 1, timeout=10)
        stats = read_stats(restart_stats)
        assert stats["single_generation_ignored_requests"] == 1, stats
        assert stats["compiled"] == 0 and stats["failed"] == 0, stats
        assert compiler_count.read_text() == "1"
    finally:
        if daemon.poll() is None:
            daemon.terminate()
        daemon.wait(timeout=30)
        daemon_stderr.close()
    assert daemon.returncode == 0
    print("test-latcd-single-generation: PASS default=1 generations=1 "
          "late_keys=jit restart_frozen=1")


if __name__ == "__main__":
    main()
